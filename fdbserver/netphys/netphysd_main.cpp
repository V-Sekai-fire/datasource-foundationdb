/*
 * netphysd_main.cpp — Plan I: the sealed sidecar binary's own `main` + the two PROD adapters.
 *
 * netphysd links ONLY libnetphys + libfdb_c + fz -- nothing from fdbserver internals, no flow, no
 * Net2. It terminates WebTransport for browsers (fz_quic over a POSIX UDP socket) and routes authority
 * through libfdb_c serializable transactions to a co-located FDB cluster over loopback. This file holds
 * the prod seam-A adapter (a libfdb_c transaction wrapped as the NetphysTxn concept, over a hand-rolled
 * coroutine `CTask<T>` that suspends on `FDBFuture*`), the prod seam-B driver (POSIX UDP + the clock and
 * entropy routed through the IIoDriver hooks, NOT hardcoded in the carved core), and the single-threaded
 * epoll loop.
 *
 * STATUS: build-only this pass. `main` wires fdb_c, the UDP socket and the loop, and drives a carved
 * `netphys::rebacApply` over the prod seam to force the prod instantiation of the layer (the full
 * per-peer fz world loop, cert minting and Fly deploy are later stages). It compiles and links; the
 * Nix `why-depends` seal asserts its closure is flow-free.
 */
#define FDB_API_VERSION 800
#include "foundationdb/fdb_c.h"

#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysWire.h"

#include <arpa/inet.h>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <netinet/in.h>
#include <optional>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

// The loop's resume queue: an FDBFuture callback (fired on the fdb network thread) pushes the suspended
// coroutine handle here and signals the eventfd; the epoll loop drains it and resumes on its own thread.
struct LoopState {
	int completionEventFd = -1;
	std::deque<std::coroutine_handle<>> ready;
};
LoopState* g_loop = nullptr;

// ---- CTask<T>: the prod seam's awaitable (a lazy, symmetric-transfer coroutine over FDBFuture*) -----
// Result<T> for the prod adapter. Its promise defines NO await_transform, so a CTask coroutine can
// co_await any standard awaiter -- the FDBFuture awaiter below, and nested CTasks -- which is exactly
// what lets the carved core (NetphysCore.h) instantiate over this adapter with no Flow dependency.
template <class T>
struct CTask {
	struct promise_type {
		std::optional<T> value;
		std::exception_ptr failure;
		std::coroutine_handle<> continuation;

		CTask get_return_object() { return CTask{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_always initial_suspend() noexcept { return {}; }
		void return_value(T p_value) { value = std::move(p_value); }
		void unhandled_exception() { failure = std::current_exception(); }

		// On completion, transfer control straight to whoever awaited this task (symmetric transfer).
		struct FinalAwaiter {
			bool await_ready() const noexcept { return false; }
			std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> p_self) const noexcept {
				std::coroutine_handle<> next = p_self.promise().continuation;
				return next ? next : std::noop_coroutine();
			}
			void await_resume() const noexcept {}
		};
		FinalAwaiter final_suspend() noexcept { return {}; }
	};

	std::coroutine_handle<promise_type> handle;

	explicit CTask(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	CTask(CTask&& p_other) noexcept : handle(p_other.handle) { p_other.handle = nullptr; }
	CTask(const CTask&) = delete;
	CTask& operator=(const CTask&) = delete;
	~CTask() {
		if (handle) {
			handle.destroy();
		}
	}

	// CTask is itself awaitable (a core coroutine co_awaits txn.get(), which returns a CTask).
	bool await_ready() const noexcept { return !handle || handle.done(); }
	std::coroutine_handle<> await_suspend(std::coroutine_handle<> p_awaiting) noexcept {
		handle.promise().continuation = p_awaiting;
		return handle; // start this task; control returns to p_awaiting via FinalAwaiter
	}
	T await_resume() {
		if (handle.promise().failure) {
			std::rethrow_exception(handle.promise().failure);
		}
		return std::move(*handle.promise().value);
	}
};

// ---- the FDBFuture awaiter: suspend until the future is ready, then surface its error as TxnError ---
struct FutureAwaiter {
	FDBFuture* future = nullptr;

	bool await_ready() const { return fdb_future_is_ready(future); }
	void await_suspend(std::coroutine_handle<> p_handle) {
		// Resume on the loop thread when the future completes: the callback runs on the fdb network
		// thread, so it only enqueues + signals; it never resumes the coroutine directly.
		handleToResume = p_handle;
		fdb_error_t registered = fdb_future_set_callback(future, &FutureAwaiter::onReady, this);
		if (registered != 0) {
			// Could not register: resume on the next loop turn so the coroutine is never stranded.
			g_loop->ready.push_back(p_handle);
		}
	}
	void await_resume() const {}

	std::coroutine_handle<> handleToResume;
	static void onReady(FDBFuture*, void* p_context) {
		FutureAwaiter* self = static_cast<FutureAwaiter*>(p_context);
		g_loop->ready.push_back(self->handleToResume);
		uint64_t one = 1;
		ssize_t written = write(g_loop->completionEventFd, &one, sizeof one);
		(void)written;
	}
};

// Throw TxnError carrying the raw fdb_error_t, unless it is the always-rethrown cancellation code.
void throwIfError(fdb_error_t p_error) {
	if (p_error == 0) {
		return;
	}
	if (p_error == 1101 /* operation_cancelled */) {
		throw netphys::TxnError{ (int)p_error };
	}
	throw netphys::TxnError{ (int)p_error };
}

// ---- seam B (prod): POSIX UDP + the monotonic clock + getrandom entropy, behind IIoDriver ----------
// now_us() and the entropy source live HERE, not in the carved core: a real host uses the NixOS clock
// and getrandom; a seeded/injected driver (the gate) overrides the same two hooks.
class PosixUdpDriver final : public netphys::IIoDriver {
public:
	explicit PosixUdpDriver(uint16_t p_port) { open(p_port); }
	~PosixUdpDriver() override {
		if (socketFd >= 0) {
			close(socketFd);
		}
	}

	int fd() const { return socketFd; }

	uint64_t now_us() override {
		struct timespec clockValue;
		clock_gettime(CLOCK_MONOTONIC, &clockValue);
		return (uint64_t)clockValue.tv_sec * 1000000ull + (uint64_t)clockValue.tv_nsec / 1000ull;
	}

	// Feed `p_count` bytes into the fz TLS entropy pool. Prod pulls those bytes from getrandom (see
	// seedEntropyFromHost); the gate passes deterministicRandom() bytes through the same hook.
	void entropy_feed(const uint8_t* p_bytes, size_t p_count) override {
		// contrib/fz: fz_entropy_feed is the pool sink; left as the integration point for Stage 3 (fz
		// crypto init). Kept non-hardcoded: the bytes arrive through this hook, never read in the core.
		(void)p_bytes;
		(void)p_count;
	}

	// The entropy SOURCE for the guest's getrandom() syscall (the carved FlowRV Linux bridge). Prod draws
	// from the kernel getrandom(2); the sim gate overrides this hook with a seeded deterministicRandom().
	void random_fill(uint8_t* r_buf, size_t p_count) override {
		size_t done = 0;
		while (done < p_count) {
			ssize_t got = getrandom(r_buf + done, p_count - done, 0);
			if (got <= 0) {
				break;
			}
			done += (size_t)got;
		}
	}

	size_t udp_poll(uint32_t* r_from_ip, uint16_t* r_from_port, uint8_t* r_buf, size_t p_cap) override {
		struct sockaddr_in from;
		socklen_t fromLength = sizeof from;
		ssize_t received = recvfrom(socketFd, r_buf, p_cap, MSG_DONTWAIT, (struct sockaddr*)&from, &fromLength);
		if (received <= 0) {
			return 0;
		}
		*r_from_ip = ntohl(from.sin_addr.s_addr);
		*r_from_port = ntohs(from.sin_port);
		return (size_t)received;
	}

	void udp_send(uint32_t p_ip, uint16_t p_port, const uint8_t* p_bytes, size_t p_count) override {
		struct sockaddr_in to;
		std::memset(&to, 0, sizeof to);
		to.sin_family = AF_INET;
		to.sin_addr.s_addr = htonl(p_ip);
		to.sin_port = htons(p_port);
		ssize_t sent = sendto(socketFd, p_bytes, p_count, 0, (struct sockaddr*)&to, sizeof to);
		(void)sent;
	}

	// The prod entropy source: getrandom -> entropy_feed (the hook), never read inside the carved core.
	void seedEntropyFromHost(size_t p_bytes) {
		uint8_t buffer[256];
		size_t remaining = p_bytes;
		while (remaining > 0) {
			size_t chunk = remaining < sizeof buffer ? remaining : sizeof buffer;
			ssize_t got = getrandom(buffer, chunk, 0);
			if (got <= 0) {
				break;
			}
			entropy_feed(buffer, (size_t)got);
			remaining -= (size_t)got;
		}
	}

private:
	int socketFd = -1;
	void open(uint16_t p_port) {
		socketFd = socket(AF_INET, SOCK_DGRAM, 0);
		if (socketFd < 0) {
			return;
		}
		int flags = fcntl(socketFd, F_GETFL, 0);
		fcntl(socketFd, F_SETFL, flags | O_NONBLOCK);
		struct sockaddr_in address;
		std::memset(&address, 0, sizeof address);
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_ANY);
		address.sin_port = htons(p_port);
		if (bind(socketFd, (struct sockaddr*)&address, sizeof address) < 0) {
			close(socketFd);
			socketFd = -1;
		}
	}
};

// ---- seam A (prod): a libfdb_c transaction satisfying the NetphysTxn concept -----------------------
struct FdbCTxn {
	FDBTransaction* transaction = nullptr;

	template <class T>
	using Result = CTask<T>;

	CTask<std::optional<netphys::ByteString>> get(netphys::ByteView key) {
		FDBFuture* future = fdb_transaction_get(transaction, (const uint8_t*)key.data(), (int)key.size(), 0);
		co_await FutureAwaiter{ future };
		throwIfError(fdb_future_get_error(future));
		fdb_bool_t present = 0;
		const uint8_t* value = nullptr;
		int valueLength = 0;
		throwIfError(fdb_future_get_value(future, &present, &value, &valueLength));
		std::optional<netphys::ByteString> result;
		if (present) {
			result = netphys::ByteString((const char*)value, (size_t)valueLength);
		}
		fdb_future_destroy(future);
		co_return result;
	}

	CTask<netphys::RangeResult> getRange(netphys::ByteView beginKey, netphys::ByteView endKey, int limit) {
		FDBFuture* future = fdb_transaction_get_range(transaction,
		                                              (const uint8_t*)beginKey.data(),
		                                              (int)beginKey.size(),
		                                              0,
		                                              1, // begin: firstGreaterOrEqual
		                                              (const uint8_t*)endKey.data(),
		                                              (int)endKey.size(),
		                                              0,
		                                              1, // end: firstGreaterOrEqual
		                                              limit,
		                                              0,
		                                              FDB_STREAMING_MODE_WANT_ALL,
		                                              0,
		                                              0,
		                                              0);
		co_await FutureAwaiter{ future };
		throwIfError(fdb_future_get_error(future));
		const FDBKeyValue* rows = nullptr;
		int rowCount = 0;
		fdb_bool_t more = 0;
		throwIfError(fdb_future_get_keyvalue_array(future, &rows, &rowCount, &more));
		netphys::RangeResult out;
		out.reserve((size_t)rowCount);
		for (int rowIndex = 0; rowIndex < rowCount; rowIndex++) {
			out.push_back(netphys::KeyValue{
			    netphys::ByteString((const char*)rows[rowIndex].key, (size_t)rows[rowIndex].key_length),
			    netphys::ByteString((const char*)rows[rowIndex].value, (size_t)rows[rowIndex].value_length) });
		}
		fdb_future_destroy(future);
		co_return out;
	}

	void set(netphys::ByteView key, netphys::ByteView value) {
		fdb_transaction_set(
		    transaction, (const uint8_t*)key.data(), (int)key.size(), (const uint8_t*)value.data(), (int)value.size());
	}
	void clear(netphys::ByteView key) {
		fdb_transaction_clear(transaction, (const uint8_t*)key.data(), (int)key.size());
	}

	CTask<netphys::Unit> commit() {
		FDBFuture* future = fdb_transaction_commit(transaction);
		co_await FutureAwaiter{ future };
		fdb_error_t error = fdb_future_get_error(future);
		fdb_future_destroy(future);
		throwIfError(error); // 1020 (not_committed) -> the caller's terminal CONFLICT
		co_return netphys::Unit{};
	}

	CTask<netphys::Unit> onError(int code) {
		FDBFuture* future = fdb_transaction_on_error(transaction, (fdb_error_t)code);
		co_await FutureAwaiter{ future };
		fdb_error_t error = fdb_future_get_error(future);
		fdb_future_destroy(future);
		throwIfError(error);
		co_return netphys::Unit{};
	}

	void reset() { fdb_transaction_reset(transaction); }
};

// Drive one root CTask on the epoll loop: resume it, then pump fdb completions until it finishes. With
// no cluster attached this would block on the first future; it is the shape the full loop (Stage 3)
// also uses for the per-peer fz world and the 64 Hz tick. `udpFd` joins epoll alongside the eventfd.
int runToCompletion(LoopState& loop, int epollFd, int udpFd, CTask<int>& task) {
	(void)udpFd;
	task.handle.resume();
	struct epoll_event events[8];
	while (!task.handle.done()) {
		int ready = epoll_wait(epollFd, events, 8, 1000);
		if (ready <= 0) {
			break; // budget/timeout: compile-shape, not a live cluster
		}
		uint64_t drained = 0;
		ssize_t got = read(loop.completionEventFd, &drained, sizeof drained);
		(void)got;
		while (!loop.ready.empty()) {
			std::coroutine_handle<> next = loop.ready.front();
			loop.ready.pop_front();
			next.resume();
		}
	}
	if (task.handle.done() && task.handle.promise().value.has_value()) {
		return *task.handle.promise().value;
	}
	return netphys::OUT_ERR;
}

} // namespace

int main(int argc, char** argv) {
	(void)argc;
	(void)argv;

	// 1. fdb_c network thread.
	if (fdb_select_api_version(FDB_API_VERSION) != 0 || fdb_setup_network() != 0) {
		std::fprintf(stderr, "netphysd: fdb_c network setup failed\n");
		return 1;
	}

	// 2. the prod seam-B driver: a bound UDP socket + the monotonic clock + getrandom entropy.
	const uint16_t NETPHYS_UDP_PORT = 7443;
	PosixUdpDriver ioDriver(NETPHYS_UDP_PORT);
	ioDriver.seedEntropyFromHost(4096);

	// 3. the loop: an eventfd the fdb completion callback signals, drained by epoll.
	LoopState loop;
	loop.completionEventFd = eventfd(0, EFD_NONBLOCK);
	g_loop = &loop;
	int epollFd = epoll_create1(0);
	struct epoll_event registration;
	registration.events = EPOLLIN;
	registration.data.fd = loop.completionEventFd;
	epoll_ctl(epollFd, EPOLL_CTL_ADD, loop.completionEventFd, &registration);

	// 4. the prod seam-A adapter instantiates the carved layer (netphys::rebacApply<FdbCTxn>): the
	//    authority commit now runs over libfdb_c with no flow in the closure. Full per-peer fz world
	//    loop is Stage 3; this drives one authority op to force + exercise the prod instantiation.
	FDBDatabase* database = nullptr;
	fdb_error_t databaseError = fdb_create_database(nullptr, &database);
	FDBTransaction* transaction = nullptr;
	if (databaseError == 0 && database != nullptr) {
		fdb_error_t transactionError = fdb_database_create_transaction(database, &transaction);
		if (transactionError != 0) {
			transaction = nullptr;
		}
	}
	FdbCTxn txn{ transaction };
	CTask<int> authority = netphys::rebacApply(txn, 7777u, 1u, 101u, (int)netphys::ACTION_GRAB);
	int outcome = runToCompletion(loop, epollFd, ioDriver.fd(), authority);

	std::fprintf(stderr,
	             "netphysd: Stage 1 prod seam wired (udp fd %d, clock %lluus, outcome %d)\n",
	             ioDriver.fd(),
	             (unsigned long long)ioDriver.now_us(),
	             outcome);

	if (transaction != nullptr) {
		fdb_transaction_destroy(transaction);
	}
	if (database != nullptr) {
		fdb_database_destroy(database);
	}
	close(epollFd);
	close(loop.completionEventFd);
	fdb_error_t stopError = fdb_stop_network();
	return stopError == 0 ? 0 : 1;
}
