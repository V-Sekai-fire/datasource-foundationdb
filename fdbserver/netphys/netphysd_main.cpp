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
 * STATUS: Plan I Stage 5/6 — the prod server loop. `main` mints the real-clock fz_ca leaf (its SHA-256
 * base64url is printed for serverCertificateHashes pinning), connects libfdb_c to the co-located cube
 * cluster, loads the content-addressed MuJoCo guest ELF out of FDB and steps the real world on the
 * carved FlowRV interpreter, then runs the single-threaded epoll loop: one fz_quic server engine per
 * browser peer (demuxed by source address), inbound GRAB/TAKE/RELEASE/RESET datagrams routed through
 * `netphys::rebacApply` over the prod CTask seam to serializable libfdb_c commits, and the per-cube
 * EntityPacket STATE feed broadcast to every live session. No flow, no Net2; the Nix `why-depends`
 * seal asserts the closure is flow-free (libfdb_c + fz + libc only).
 */
#define FDB_API_VERSION 800
#include "foundationdb/fdb_c.h"

#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysWire.h"
extern "C" {
#include "fz_ca.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

#include <arpa/inet.h>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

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
		auto* self = static_cast<FutureAwaiter*>(p_context);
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
	// p_bindIp is the host-order IPv4 to bind (0 == INADDR_ANY). On Fly, netphysd must bind the
	// fly-global-services address so inbound UDP is received there AND replies egress with that source --
	// Fly's UDP proxy drops replies from any other source. Default 0 keeps run_local.sh unchanged.
	explicit PosixUdpDriver(uint16_t p_port, uint32_t p_bindIp = 0) { open(p_port, p_bindIp); }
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
	void open(uint16_t p_port, uint32_t p_bindIp) {
		socketFd = socket(AF_INET, SOCK_DGRAM, 0);
		if (socketFd < 0) {
			return;
		}
		int flags = fcntl(socketFd, F_GETFL, 0);
		fcntl(socketFd, F_SETFL, flags | O_NONBLOCK);
		struct sockaddr_in address;
		std::memset(&address, 0, sizeof address);
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(p_bindIp); // 0 == INADDR_ANY; a specific IP for Fly's UDP proxy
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

// Drive one root CTask<T> to completion on the loop thread: resume it, then pump fdb completions
// (signalled on the eventfd by the network-thread callback) until it finishes. UDP is NOT serviced
// during a drive -- inbound packets queue in the kernel socket buffer and are drained on the next loop
// turn. Authority ops are short, so the stall is sub-millisecond.
template <class T>
T runToCompletion(LoopState& loop, int epollFd, CTask<T>& task, T onTimeout) {
	task.handle.resume();
	struct epoll_event events[8];
	while (!task.handle.done()) {
		int ready = epoll_wait(epollFd, events, 8, 5000);
		if (ready <= 0) {
			return onTimeout;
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
	if (task.handle.promise().value.has_value()) {
		return *task.handle.promise().value;
	}
	return onTimeout;
}

// ---- the authority keyspace, read side (NetphysServer.cpp snapshotPacket, over the prod CTask seam) --
// The transform a STATE push stored, on its own authority tag (TF_TAG=10, 36 bytes: posUm[3] i64 LE +
// vel[3] i16 LE @24 + rot[3] i16 LE @30), plus owner/clock, assembled into the 100-byte EntityPacket.
constexpr uint8_t TF_TAG = 10;
constexpr int TF_LEN = 36;
constexpr uint8_t CLASS_PROP = 4;

int64_t getI64LE(const uint8_t* p) {
	uint64_t u = 0;
	for (int i = 0; i < 8; i++)
		u |= ((uint64_t)p[i]) << (8 * i);
	return (int64_t)u;
}
int16_t getI16LE(const uint8_t* p) {
	return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

CTask<netphys::EntityPacket> snapshotCube(FdbCTxn& txn, uint32_t zone, uint32_t gid) {
	netphys::EntityPacket packet;
	packet.gid = gid;
	std::optional<netphys::ByteString> owner = co_await txn.get(netphys::detail::authKey(4, zone, gid));
	std::optional<netphys::ByteString> clock = co_await txn.get(netphys::detail::authKey(5, zone, gid));
	std::optional<netphys::ByteString> transform = co_await txn.get(netphys::detail::authKey(TF_TAG, zone, gid));
	uint32_t own = owner.has_value() ? netphys::detail::bigEndianU32(*owner) : 0;
	packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (own & 0xffffff);
	packet.hlc = clock.has_value() ? netphys::detail::bigEndianU64(*clock) : 0;
	if (transform.has_value() && transform->size() >= TF_LEN) {
		const uint8_t* b = (const uint8_t*)transform->data();
		for (int a = 0; a < 3; a++) {
			packet.posUm[a] = getI64LE(b + (size_t)a * 8);
			packet.vel[a] = getI16LE(b + 24 + (size_t)a * 2);
			packet.rot[a] = getI16LE(b + 30 + (size_t)a * 2);
		}
	}
	co_return packet;
}

// ---- a dependency-free SHA-256 + base64url for the serverCertificateHashes pin --------------------
struct Sha256 {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t n;
	Sha256() : len(0), n(0) {
		const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
			                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
		for (int i = 0; i < 8; i++)
			h[i] = iv[i];
	}
	static uint32_t ror(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }
	void block(const uint8_t* p) {
		static const uint32_t k[64] = {
			0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
			0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
			0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
			0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
			0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
			0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
			0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
			0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
		};
		uint32_t w[64];
		for (int i = 0; i < 16; i++) {
			size_t j = (size_t)i * 4;
			w[i] = ((uint32_t)p[j] << 24) | ((uint32_t)p[j + 1] << 16) | ((uint32_t)p[j + 2] << 8) | p[j + 3];
		}
		for (int i = 16; i < 64; i++) {
			uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; i++) {
			uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25), ch = (e & f) ^ (~e & g);
			uint32_t t1 = hh + S1 + ch + k[i] + w[i];
			uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22), maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = S0 + maj;
			hh = g;
			g = f;
			f = e;
			e = d + t1;
			d = c;
			c = b;
			b = a;
			a = t1 + t2;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
		h[5] += f;
		h[6] += g;
		h[7] += hh;
	}
	void update(const uint8_t* p, size_t c) {
		len += c;
		while (c) {
			buf[n++] = *p++;
			c--;
			if (n == 64) {
				block(buf);
				n = 0;
			}
		}
	}
	void finish(uint8_t out[32]) {
		uint64_t bits = len * 8;
		uint8_t pad = 0x80;
		update(&pad, 1);
		uint8_t z = 0;
		while (n != 56)
			update(&z, 1);
		uint8_t lb[8];
		for (int i = 0; i < 8; i++)
			lb[i] = (uint8_t)(bits >> (56 - 8 * i));
		update(lb, 8);
		for (int i = 0; i < 8; i++) {
			size_t j = (size_t)i * 4;
			out[j] = (uint8_t)(h[i] >> 24);
			out[j + 1] = (uint8_t)(h[i] >> 16);
			out[j + 2] = (uint8_t)(h[i] >> 8);
			out[j + 3] = (uint8_t)h[i];
		}
	}
};
std::string base64url(const uint8_t* p, size_t n) {
	static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string o;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)p[i] << 16;
		if (i + 1 < n)
			v |= (uint32_t)p[i + 1] << 8;
		if (i + 2 < n)
			v |= p[i + 2];
		o += t[(v >> 18) & 63];
		o += t[(v >> 12) & 63];
		if (i + 1 < n)
			o += t[(v >> 6) & 63];
		if (i + 2 < n)
			o += t[v & 63];
	}
	return o;
}
std::string certHashB64Url(const char* pem) {
	int8_t dec[256];
	for (int i = 0; i < 256; i++)
		dec[i] = -1;
	const char* alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (int i = 0; i < 64; i++)
		dec[(uint8_t)alpha[i]] = (int8_t)i;
	const char* b = strstr(pem, "-----BEGIN");
	if (b)
		b = strchr(b, '\n');
	const char* e = strstr(pem, "-----END");
	std::string body;
	for (const char* q = b; q && e && q < e; q++)
		if (dec[(uint8_t)*q] >= 0)
			body += *q;
	std::vector<uint8_t> der;
	uint32_t acc = 0;
	int bits = 0;
	for (char ch : body) {
		acc = (acc << 6) | (uint32_t)dec[(uint8_t)ch];
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			der.push_back((uint8_t)(acc >> bits));
		}
	}
	Sha256 s;
	s.update(der.data(), der.size());
	uint8_t h[32];
	s.finish(h);
	return base64url(h, 32);
}

void parseThreeDoubles(const std::string& out, const char* label, double r[3]) {
	r[0] = r[1] = r[2] = 0;
	size_t pos = out.find(label);
	if (pos == std::string::npos)
		return;
	sscanf(out.c_str() + pos + strlen(label), "%lf %lf %lf", &r[0], &r[1], &r[2]);
}

volatile sig_atomic_t g_stop = 0;
volatile sig_atomic_t g_reload = 0; // SIGHUP: re-mint / re-read the TLS leaf without a restart
void onSignal(int s) {
	if (s == SIGHUP)
		g_reload = 1;
	else
		g_stop = 1;
}

void* fdbNetworkThread(void*) {
	fdb_run_network();
	return nullptr;
}

std::string envOr(const char* name, const char* fallback) {
	const char* v = getenv(name);
	return v ? std::string(v) : std::string(fallback);
}

// ---- the live TLS material (hot-reloadable). NOTHING here is baked into the binary: the signing seed
// is injected from a mounted secret (sourced from OpenBao by the orchestration), the leaves are minted
// at runtime into a mounted cert dir, and SIGHUP / the reload tick re-mints the short-lived leaf from
// the SAME seeded CA (stable root, new serial) so rotation needs no restart and drops no live session.
struct CertState {
	char root[8192] = {}, sCert[8192] = {}, sKey[8192] = {}, cCert[8192] = {}, cKey[8192] = {};
	std::string hash; // current server-leaf SHA-256 (base64url), served at the discovery endpoint
	int64_t mintedAt = 0;
};
void writeFile(const std::string& path, const char* pem) {
	std::ofstream f(path, std::ios::binary);
	f.write(pem, (std::streamsize)strlen(pem));
}
bool readFile(const std::string& path, char* out, size_t cap) {
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return false;
	f.read(out, (std::streamsize)cap - 1);
	out[f.gcount()] = '\0';
	return f.gcount() > 0;
}
// Decode a base64 (std alphabet) seed file into up to 32 raw bytes; returns the byte count.
size_t readSeedB64(const std::string& path, unsigned char out[32]) {
	char b64[256];
	if (!readFile(path, b64, sizeof b64))
		return 0;
	int8_t dec[256];
	for (int i = 0; i < 256; i++)
		dec[i] = -1;
	const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (int i = 0; i < 64; i++)
		dec[(uint8_t)a[i]] = (int8_t)i;
	uint32_t acc = 0;
	int bits = 0;
	size_t n = 0;
	for (const char* p = b64; *p && n < 32; p++) {
		if (dec[(uint8_t)*p] < 0)
			continue;
		acc = (acc << 6) | (uint32_t)dec[(uint8_t)*p];
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[n++] = (uint8_t)(acc >> bits);
		}
	}
	return n;
}

// Mint a fresh server + client leaf from the (stable, seeded) CA into `certDir`, update the live state.
// The CA root is stable across calls (same seed), so a rotated leaf keeps every client's trust anchor.
bool mintLeaves(fz_ca* ca, int64_t now, int64_t seconds, const std::string& certDir, CertState& out) {
	char csr[8192];
	if (fz_ca_root_pem(ca, out.root, sizeof out.root) < 0)
		return false;
	fz_key* sk = fz_key_new();
	fz_key_csr_pem(sk, "server.fdb.fabric.internal", csr, sizeof csr);
	fz_key_pem(sk, out.sKey, sizeof out.sKey);
	bool okS = fz_ca_issue(ca, csr, "server.fdb.fabric.internal", now - 60, seconds, out.sCert, sizeof out.sCert) >= 0;
	fz_key_free(sk);
	fz_key* ck = fz_key_new();
	fz_key_csr_pem(ck, "client.fdb.fabric.internal", csr, sizeof csr);
	fz_key_pem(ck, out.cKey, sizeof out.cKey);
	bool okC = fz_ca_issue(ca, csr, "client.fdb.fabric.internal", now - 60, seconds, out.cCert, sizeof out.cCert) >= 0;
	fz_key_free(ck);
	if (!okS || !okC)
		return false;
	writeFile(certDir + "/root.pem", out.root);
	writeFile(certDir + "/server-cert.pem", out.sCert);
	writeFile(certDir + "/server-key.pem", out.sKey);
	writeFile(certDir + "/client-cert.pem", out.cCert);
	writeFile(certDir + "/client-key.pem", out.cKey);
	out.hash = certHashB64Url(out.sCert);
	out.mintedAt = now;
	writeFile(certDir + "/server-cert-hash.b64url", out.hash.c_str());
	return true;
}

} // namespace

int main(int argc, char** argv) {
	(void)argc;
	(void)argv;
	std::string clusterFile = envOr("NETPHYSD_CLUSTER_FILE", "");
	uint16_t port = (uint16_t)atoi(envOr("NETPHYSD_PORT", "7443").c_str());
	uint32_t zone = (uint32_t)strtoul(envOr("NETPHYSD_ZONE", "7777").c_str(), nullptr, 10);
	std::string guestSha = envOr("NETPHYSD_GUEST_SHA", "");
	std::string certDir = envOr("NETPHYSD_CERT_DIR", "/tmp"); // mounted, hot-reloadable
	std::string seedFile = envOr("NETPHYSD_CA_SEED_FILE", ""); // Bao-sourced CA signing seed (base64)
	uint16_t hashPort = (uint16_t)atoi(envOr("NETPHYSD_HASH_PORT", "0").c_str()); // 0 == port+1
	int reloadEvery = atoi(envOr("NETPHYSD_RELOAD_SECONDS", "0").c_str()); // 0 == only on SIGHUP
	int requireClientCert =
	    atoi(envOr("NETPHYSD_MTLS", "1").c_str()); // 1 == mutual TLS; 0 == browser-facing (pin-only)
	int runSeconds = atoi(envOr("NETPHYSD_RUN_SECONDS", "0").c_str()); // 0 == until SIGINT/SIGTERM
	int debugLog = atoi(envOr("NETPHYSD_DEBUG", "0").c_str()); // 1 == verbose per-tick sim log; off in prod
	if (hashPort == 0)
		hashPort = (uint16_t)(port + 1);
	signal(SIGINT, onSignal);
	signal(SIGTERM, onSignal);
	signal(SIGHUP, onSignal);
	signal(SIGPIPE, SIG_IGN);

	// 1. fdb_c network thread (the prod seam-A transport runs on its own thread; its completion callback
	//    enqueues resumes on the loop thread via the eventfd).
	if (fdb_select_api_version(FDB_API_VERSION) != 0 || fdb_setup_network() != 0) {
		std::fprintf(stderr, "netphysd: fdb_c network setup failed\n");
		return 1;
	}
	pthread_t netThread;
	pthread_create(&netThread, nullptr, fdbNetworkThread, nullptr);

	// 2. prod certificates: a real-clock fz_ca root + a server and client leaf, <=13 days. mbedTLS's
	//    x509 validity check reads the clock through the fz_simtime ALT hook; we pin it to the real wall
	//    clock at startup (fixed for this short-lived process) and bracket the cert window around it.
	int64_t now = (int64_t)time(nullptr);
	fz_set_fixed_time(now);
	fz_entropy_force_host(0); // prod: draw the TLS entropy from the OS getrandom source
	if (fz_crypto_init() != 0) {
		std::fprintf(stderr, "netphysd: fz_crypto_init failed\n");
		return 1;
	}
	const int64_t CERT_SECONDS = (int64_t)atoi(envOr("NETPHYSD_CERT_SECONDS", "1123200").c_str()); // <=13 days
	// The CA signing key is NEVER baked in: it is derived (RFC 9180 DeriveKeyPair) from a 32-byte seed
	// injected from a mounted secret file, which the orchestration sources from OpenBao (audited read).
	// Same seed -> same root across restarts AND across leaf rotations, so a rotated leaf never breaks a
	// client's trust anchor. With no seed we fall back to an ephemeral CA and say so (dev only).
	// Config seam for the OPT-IN bring-your-own-domain path: if a trusted-cert domain is configured, the
	// deploy would obtain a public-CA (ACME/Let's Encrypt) leaf -- key still in Bao, auto-renewed -- and
	// the browser trusts it with no pin. That path is left as a seam this pass; the zero-dependency
	// DEFAULT below (self-signed fz_ca leaf + serverCertificateHashes discovery) is what runs now.
	std::string tlsDomain = envOr("NETPHYSD_TLS_DOMAIN", "");
	if (!tlsDomain.empty())
		std::fprintf(stderr,
		             "netphysd: NETPHYSD_TLS_DOMAIN=%s set -> OPT-IN public-CA/ACME path is a seam, not built "
		             "this pass; falling back to the self-signed + discovery default\n",
		             tlsDomain.c_str());

	unsigned char seed[32];
	size_t seedLen = seedFile.empty() ? 0 : readSeedB64(seedFile, seed);
	fz_ca* ca =
	    seedLen == 32 ? fz_ca_new_seeded(seed, seedLen, now - 60, CERT_SECONDS) : fz_ca_new(now - 60, CERT_SECONDS);
	memset(seed, 0, sizeof seed);
	if (!ca) {
		std::fprintf(stderr, "netphysd: CA init failed\n");
		return 1;
	}
	std::fprintf(stderr,
	             "netphysd: CA source = %s (root stable across rotations)\n",
	             seedLen == 32 ? "Bao-sourced seed (mounted secret, DeriveKeyPair)" : "EPHEMERAL (no seed; dev only)");
	CertState cert;
	if (!mintLeaves(ca, now, CERT_SECONDS, certDir, cert)) {
		std::fprintf(stderr, "netphysd: initial leaf mint failed\n");
		return 1;
	}
	std::fprintf(stderr, "netphysd: cert sha-256 (serverCertificateHashes, base64url) = %s\n", cert.hash.c_str());
	std::fprintf(stderr,
	             "netphysd: leaf validity %lld .. %lld (%lld days); cert dir %s; discovery :%u/cert-hash\n",
	             (long long)(now - 60),
	             (long long)(now - 60 + CERT_SECONDS),
	             (long long)(CERT_SECONDS / 86400),
	             certDir.c_str(),
	             (unsigned)hashPort);

	// 3. the prod seam-B driver: a bound UDP socket + the monotonic clock + getrandom entropy. NETPHYSD_BIND
	//    (dotted IPv4) binds a specific local address -- on Fly the entrypoint sets it to the
	//    fly-global-services IP so inbound UDP arrives there and replies egress with that source (Fly's UDP
	//    proxy drops replies from any other source). Empty / unset == INADDR_ANY, so run_local.sh is
	//    unchanged.
	std::string bindAddr = envOr("NETPHYSD_BIND", "");
	uint32_t bindIp = 0;
	if (!bindAddr.empty()) {
		struct in_addr parsed;
		if (inet_aton(bindAddr.c_str(), &parsed) != 0) {
			bindIp = ntohl(parsed.s_addr);
			std::fprintf(stderr, "netphysd: binding UDP to %s (Fly fly-global-services path)\n", bindAddr.c_str());
		} else {
			std::fprintf(
			    stderr, "netphysd: NETPHYSD_BIND=%s is not a valid IPv4; using INADDR_ANY\n", bindAddr.c_str());
		}
	}
	PosixUdpDriver ioDriver(port, bindIp);
	if (ioDriver.fd() < 0) {
		std::fprintf(stderr, "netphysd: UDP bind :%u failed\n", (unsigned)port);
		return 1;
	}
	const uint32_t SERVER_IP = 0x7f000001; // 127.0.0.1 as the clients address it

	// 4. the loop: an eventfd the fdb completion callback signals, plus the UDP socket, both in epoll.
	LoopState loop;
	loop.completionEventFd = eventfd(0, EFD_NONBLOCK);
	g_loop = &loop;
	int epollFd = epoll_create1(0);
	struct epoll_event regEvent{};
	regEvent.events = EPOLLIN;
	regEvent.data.fd = loop.completionEventFd;
	epoll_ctl(epollFd, EPOLL_CTL_ADD, loop.completionEventFd, &regEvent);
	struct epoll_event regUdp{};
	regUdp.events = EPOLLIN;
	regUdp.data.fd = ioDriver.fd();
	epoll_ctl(epollFd, EPOLL_CTL_ADD, ioDriver.fd(), &regUdp);

	// 4b. the cert-hash discovery endpoint: a tiny TCP listener serving the CURRENT server-leaf hash, so
	//     a browser fetches `serverCertificateHashes` at connect time (no baked constant, survives
	//     rotation). GET /cert-hash -> {"serverCertificateHashes":[{"algorithm":"sha-256","value":"..."}]}.
	int hashFd = socket(AF_INET, SOCK_STREAM, 0);
	{
		int one = 1;
		setsockopt(hashFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		int fl = fcntl(hashFd, F_GETFL, 0);
		fcntl(hashFd, F_SETFL, fl | O_NONBLOCK);
		struct sockaddr_in ha{};
		ha.sin_family = AF_INET;
		ha.sin_addr.s_addr = htonl(INADDR_ANY);
		ha.sin_port = htons(hashPort);
		if (bind(hashFd, (struct sockaddr*)&ha, sizeof ha) < 0 || listen(hashFd, 16) < 0) {
			std::fprintf(stderr, "netphysd: discovery bind :%u failed (continuing)\n", (unsigned)hashPort);
			close(hashFd);
			hashFd = -1;
		} else {
			struct epoll_event regHash{};
			regHash.events = EPOLLIN;
			regHash.data.fd = hashFd;
			epoll_ctl(epollFd, EPOLL_CTL_ADD, hashFd, &regHash);
		}
	}

	FDBDatabase* database = nullptr;
	if (fdb_create_database(clusterFile.empty() ? nullptr : clusterFile.c_str(), &database) != 0 || !database) {
		std::fprintf(stderr, "netphysd: fdb_create_database(%s) failed\n", clusterFile.c_str());
		return 1;
	}

	auto freshTxn = [&]() -> FDBTransaction* {
		FDBTransaction* t = nullptr;
		fdb_database_create_transaction(database, &t);
		return t;
	};

	// 5. load the content-addressed MuJoCo guest ELF out of FDB and START the RESIDENT world on the carved
	//    FlowRV interpreter: the guest holds mjModel+mjData across ticks and is driven per tick by the
	//    committed authority inputs (step 6). This REPLACES the old one-shot batch step -- the world is now
	//    real interactive physics (thrown cubes COLLIDE), not an authority-transform overwrite.
	netphys::NetphysCore<FdbCTxn> core(ioDriver);
	core.setWorldZone(zone);
	core.setGuest(netphys::ByteView("mujoco-guest"),
	              netphys::ByteView(guestSha.data(), guestSha.size()),
	              (uint64_t)256 * 1024 * 1024,
	              (uint64_t)8e9);
	bool worldUp = false;
	{
		FDBTransaction* t = freshTxn();
		FdbCTxn txn{ t };
		CTask<bool> begin = core.beginResidentWorld(txn);
		worldUp = runToCompletion(loop, epollFd, begin, false);
		fdb_transaction_destroy(t);
	}
	std::fprintf(stderr,
	             "netphysd: resident MuJoCo world %s (guest sha prefix %.12s)\n",
	             worldUp ? "UP -- stepping per committed-op tick" : "FAILED to load",
	             guestSha.c_str());

	// 6. the server epoll loop: one fz_quic server engine per browser peer (demuxed by source address).
	struct ServerPeer {
		fz_quic* quic = nullptr;
		uint32_t ip = 0;
		uint16_t port = 0;
	};
	std::map<uint64_t, ServerPeer> peers;
	auto pumpPeer = [&](ServerPeer& p, uint64_t t) {
		uint8_t buf[2048];
		for (int round = 0; round < 64; round++) {
			size_t count = 0;
			uint32_t toIp = 0;
			uint16_t toPort = 0;
			fz_quic_prepare(p.quic, t, buf, sizeof buf, &count, &toIp, &toPort);
			if (count == 0)
				break;
			ioDriver.udp_send(toIp, toPort, buf, count);
		}
	};
	auto broadcast = [&](const netphys::EntityPacket& pkt, uint64_t t) {
		uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
		netphys::encodeEntityPacket(pkt, bytes);
		for (auto& kv : peers)
			if (fz_quic_session(kv.second.quic) == FZ_WT_UP)
				fz_quic_send_datagram(kv.second.quic, bytes, netphys::ENTITY_PACKET_BYTES);
		for (auto& kv : peers)
			pumpPeer(kv.second, t);
	};

	// ---- resident-world per-tick state -------------------------------------------------------------
	// Committed authority inputs accumulate here between sim ticks (in the order they commit); each 64 Hz
	// tick they are handed to the guest IN FDB COMMIT ORDER, the guest steps the whole world once with
	// contacts, and the resulting 16 poses are written back to the transforms + broadcast on the STATE
	// feed. The authority (rebacApply, below) is UNCHANGED -- a grab/throw/release only turns into a world
	// op AFTER it commits, so the single-writer authority still gates every input.
	std::vector<netphys::WorldOp> pendingOps;
	struct HeldHand {
		uint32_t player = 0;
		double pos[3] = { 0, 0, 0 };
		double quat[4] = { 1, 0, 0, 0 };
		double prevPos[3] = { 0, 0, 0 };
		bool havePrev = false;
	};
	std::map<uint32_t, HeldHand> held; // gid -> the holder's latest hand pose (for throw-velocity estim.)
	std::vector<netphys::CubePose> poses;
	uint64_t lastSimTickUs = 0;
	uint64_t simTicks = 0;
	bool forceBroadcast = false; // a late joiner needs one FULL STATE snapshot (all cubes, asleep included)
	int loggedAwake = -1; // last awake count we logged (prod logs only on CHANGE, never per tick)
	auto encodeTransform = [](const netphys::CubePose& pose, uint8_t tf[TF_LEN]) {
		std::memset(tf, 0, TF_LEN);
		for (int a = 0; a < 3; a++) {
			int64_t um = (int64_t)(pose.pos[a] * 1e6);
			for (int b = 0; b < 8; b++)
				tf[a * 8 + b] = (uint8_t)((uint64_t)um >> (8 * b));
		}
		int16_t rot[3];
		netphys::encodeRotSwingTwist(pose.quat, rot);
		for (int a = 0; a < 3; a++) {
			tf[30 + a * 2] = (uint8_t)(rot[a] & 0xff);
			tf[30 + a * 2 + 1] = (uint8_t)((rot[a] >> 8) & 0xff);
		}
	};

	std::fprintf(stderr,
	             "netphysd: serving WebTransport on udp 127.0.0.1:%u  zone=%u  (fd %d)\n",
	             (unsigned)port,
	             zone,
	             ioDriver.fd());
	int64_t deadline = runSeconds > 0 ? now + runSeconds : 0;
	uint8_t packet[2048];
	uint64_t served = 0, broadcasts = 0;
	const uint32_t CUBE_COUNT = 16;
	lastSimTickUs = ioDriver.now_us() - netphys::TICK_PERIOD_US; // fire the first sim tick promptly
	while (!g_stop && (deadline == 0 || (int64_t)time(nullptr) < deadline)) {
		struct epoll_event events[8];
		// Event-driven sleep: block until the next real event -- the next 64 Hz sim tick, or a peer's
		// fz_quic timer -- instead of spinning on a fixed poll. With idle sessions the loop sleeps until
		// the next tick (~0% CPU) rather than busy-waiting. PROD ONLY: the sim gate drives its own loop off
		// the injected clock, so determinism is untouched.
		uint64_t nowUs = ioDriver.now_us();
		uint64_t nextTickUs = lastSimTickUs + netphys::TICK_PERIOD_US;
		uint64_t waitUs = nextTickUs > nowUs ? nextTickUs - nowUs : 0;
		for (auto& kv : peers) {
			uint64_t wake = fz_quic_next_wake(kv.second.quic, nowUs);
			if (wake > nowUs && wake - nowUs < waitUs)
				waitUs = wake - nowUs;
		}
		int timeoutMs = (int)((waitUs + 999) / 1000); // round up; 0 only when a tick is due right now
		if (timeoutMs > 1000)
			timeoutMs = 1000; // cap so SIGHUP / cert rotation still gets serviced when fully idle
		int ready = epoll_wait(epollFd, events, 8, timeoutMs);
		uint64_t t = ioDriver.now_us();
		if (ready > 0) {
			uint64_t drained = 0;
			ssize_t got = read(loop.completionEventFd, &drained, sizeof drained);
			(void)got;
		}
		// hot-reload the TLS leaf without a restart: SIGHUP, or the renew-before-expiry tick. The seeded
		// CA root is unchanged, so EXISTING sessions keep their engine (not dropped) and NEW peers mint
		// with the fresh leaf. The discovery endpoint then serves the new hash immediately.
		int64_t wall = (int64_t)time(nullptr);
		if (g_reload || (reloadEvery > 0 && wall - cert.mintedAt >= reloadEvery)) {
			g_reload = 0;
			std::string oldHash = cert.hash;
			if (mintLeaves(ca, wall, CERT_SECONDS, certDir, cert))
				std::fprintf(stderr,
				             "netphysd: ROTATED leaf  %s -> %s  (live sessions=%zu kept, new peers use new leaf)\n",
				             oldHash.c_str(),
				             cert.hash.c_str(),
				             peers.size());
			else
				std::fprintf(stderr, "netphysd: leaf rotation failed (keeping current)\n");
		}
		// discovery endpoint: answer any pending GET with the CURRENT server-leaf hash. Behind Fly's HTTPS
		// edge (an HTTP/2 -> HTTP/1 bridge) the responder must be well-behaved: the connection is accepted
		// on the SYN, often BEFORE the GET bytes land, so we wait briefly for the request, write the WHOLE
		// response, then shutdown(WR) + drain the peer's close before close() -- otherwise close() on a
		// socket with an unread request RESETs the connection and the bridge reports "unexpected internal
		// error". A short per-connection timeout keeps the 64 Hz loop responsive.
		if (hashFd >= 0) {
			for (int a = 0; a < 8; a++) {
				int conn = accept(hashFd, nullptr, nullptr);
				if (conn < 0)
					break;
				struct timeval rcvTimeout = { 0, 100000 }; // 100 ms: wait for the request, never hang the loop
				setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof rcvTimeout);
				setsockopt(conn, SOL_SOCKET, SO_SNDTIMEO, &rcvTimeout, sizeof rcvTimeout);
				// read the request headers (blocking up to the timeout) so the peer's write completes; we
				// only need to consume it, not parse it, since there is a single route.
				char req[2048];
				ssize_t rd = recv(conn, req, sizeof req - 1, 0);
				(void)rd;
				std::string body = "{\"serverCertificateHashes\":[{\"algorithm\":\"sha-256\",\"value\":\"" + cert.hash +
				                   "\"}],\"hash\":\"" + cert.hash + "\"}";
				char hdr[256];
				int hl = snprintf(hdr,
				                  sizeof hdr,
				                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
				                  "Access-Control-Allow-Origin: *\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
				                  body.size());
				std::string response(hdr, (size_t)hl);
				response += body;
				// write the whole response (send can short-write).
				size_t sent = 0;
				while (sent < response.size()) {
					ssize_t w = send(conn, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
					if (w <= 0)
						break;
					sent += (size_t)w;
				}
				// graceful close: FIN our side, drain whatever the peer still sends, THEN close -- so the
				// kernel never RSTs a connection that still has unread bytes.
				shutdown(conn, SHUT_WR);
				char drain[512];
				for (int d = 0; d < 8 && recv(conn, drain, sizeof drain, 0) > 0; d++) {
				}
				close(conn);
			}
		}
		// drain inbound UDP: demux to the engine for the sending address (create one on first contact).
		for (int round = 0; round < 256; round++) {
			uint32_t fromIp = 0;
			uint16_t fromPort = 0;
			size_t n = ioDriver.udp_poll(&fromIp, &fromPort, packet, sizeof packet);
			if (n == 0)
				break;
			uint64_t key = ((uint64_t)fromIp << 16) | fromPort;
			auto it = peers.find(key);
			if (it == peers.end()) {
				ServerPeer sp;
				sp.ip = fromIp;
				sp.port = fromPort;
				sp.quic = fz_quic_new(1, cert.sCert, cert.sKey, cert.root, t);
				if (!sp.quic)
					continue;
				fz_quic_set_require_client_cert(sp.quic, requireClientCert); // 0 => browsers (no client cert) OK
				it = peers.emplace(key, sp).first;
				forceBroadcast = true; // send this late joiner the current world even if it is quiescent
				std::fprintf(stderr,
				             "netphysd: new peer %u.%u.%u.%u:%u\n",
				             (fromIp >> 24) & 255,
				             (fromIp >> 16) & 255,
				             (fromIp >> 8) & 255,
				             fromIp & 255,
				             fromPort);
			}
			fz_quic_incoming(it->second.quic, packet, n, fromIp, fromPort, SERVER_IP, port, t);
		}
		// pump every peer, then serve any authority request / transform push sitting on its engine.
		for (auto& kv : peers)
			pumpPeer(kv.second, t);
		for (auto& kv : peers) {
			ServerPeer& p = kv.second;
			if (fz_quic_session(p.quic) != FZ_WT_UP)
				continue;
			uint8_t got[2048];
			size_t n = fz_quic_take_datagram(p.quic, got, sizeof got);
			if (n == 0)
				continue;
			if (n >= (size_t)netphys::WIRE_REQUEST_BYTES && n < (size_t)netphys::ENTITY_PACKET_BYTES) {
				uint8_t rawAction = got[0];
				uint32_t rzone = ((uint32_t)got[1] << 24) | ((uint32_t)got[2] << 16) | ((uint32_t)got[3] << 8) | got[4];
				uint32_t rgid = ((uint32_t)got[5] << 24) | ((uint32_t)got[6] << 16) | ((uint32_t)got[7] << 8) | got[8];
				uint32_t rplayer =
				    ((uint32_t)got[9] << 24) | ((uint32_t)got[10] << 16) | ((uint32_t)got[11] << 8) | got[12];
				int outcome;
				if (rawAction == 4) {
					// RESET (a netphysd-level opcode above the carved wire): clear holds/owner/clock + the
					// pushed transform on every cube, so both sessions see the world re-init.
					FDBTransaction* t2 = freshTxn();
					for (uint32_t g = 1; g <= CUBE_COUNT; g++) {
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(9, rzone, g).data(), 9);
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(4, rzone, g).data(), 9);
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(5, rzone, g).data(), 9);
					}
					FdbCTxn tx{ t2 };
					CTask<netphys::Unit> c = tx.commit();
					runToCompletion(loop, epollFd, c, netphys::Unit{});
					fdb_transaction_destroy(t2);
					outcome = netphys::OUT_COMMITTED;
					std::fprintf(stderr, "netphysd: RESET by player %u -> world re-init\n", rplayer);
				} else {
					FDBTransaction* t2 = freshTxn();
					FdbCTxn tx{ t2 };
					CTask<int> op = netphys::rebacApply(tx, rzone, rgid, rplayer, (int)rawAction);
					outcome = runToCompletion(loop, epollFd, op, (int)netphys::OUT_ERR);
					fdb_transaction_destroy(t2);
				}
				served++;
				static const char* ON[] = { "COMMITTED", "DENIED", "CONFLICT", "ERR" };
				std::fprintf(
				    stderr, "netphysd: op=%u gid=%u player=%u -> %s\n", rawAction, rgid, rplayer, ON[outcome & 3]);
				// Translate the COMMITTED authority op into a world input for the next sim tick. The
				// authority commit above is the ONLY gate; a DENIED/CONFLICT op never reaches the sim.
				if (outcome == netphys::OUT_COMMITTED) {
					netphys::WorldOp worldOp;
					worldOp.gid = rgid;
					switch (rawAction) {
					case 4: // RESET
						worldOp.opcode = netphys::WORLD_RESET;
						worldOp.p[0] = CUBE_COUNT;
						worldOp.p[1] = 0;
						held.clear();
						pendingOps.push_back(worldOp);
						break;
					case 0: // GRAB
					case 1: { // TAKE: begin velocity-limited hand tracking from the cube's current pose
						HeldHand hand;
						hand.player = rplayer;
						if (rgid >= 1 && rgid <= poses.size()) {
							for (int a = 0; a < 3; a++)
								hand.pos[a] = hand.prevPos[a] = poses[rgid - 1].pos[a];
							for (int a = 0; a < 4; a++)
								hand.quat[a] = poses[rgid - 1].quat[a];
						}
						held[rgid] = hand;
						break;
					}
					case 3: { // RELEASE: impart the throw velocity from the holder's recent hand motion
						std::map<uint32_t, HeldHand>::iterator it = held.find(rgid);
						worldOp.opcode = netphys::WORLD_THROW;
						if (it != held.end() && it->second.havePrev)
							for (int a = 0; a < 3; a++)
								worldOp.p[a] =
								    (it->second.pos[a] - it->second.prevPos[a]) / (netphys::TICK_PERIOD_US / 1e6);
						pendingOps.push_back(worldOp);
						held.erase(rgid);
						break;
					}
					default:
						break;
					}
				}
				uint8_t reply[netphys::WIRE_REPLY_BYTES];
				netphys::encodeReply((uint8_t)outcome, rgid, reply);
				fz_quic_send_datagram(p.quic, reply, sizeof reply);
				pumpPeer(p, t);
				if (outcome == netphys::OUT_COMMITTED && rawAction != 4) {
					FDBTransaction* t3 = freshTxn();
					FdbCTxn tx{ t3 };
					CTask<netphys::EntityPacket> snap = snapshotCube(tx, rzone, rgid);
					netphys::EntityPacket pkt = runToCompletion(loop, epollFd, snap, netphys::EntityPacket{});
					fdb_transaction_destroy(t3);
					broadcast(pkt, t);
					broadcasts++;
				}
			} else if (n >= (size_t)netphys::ENTITY_PACKET_BYTES) {
				// A hand-pose push upstream from the holder: STATE-authority-check it, then (if committed)
				// feed it to the resident sim as a velocity-limited HOLD op -- the sim, not the client,
				// produces the authoritative cube transform, so a held cube can still COLLIDE with others.
				netphys::EntityPacket push;
				if (!netphys::decodeEntityPacket(got, push))
					continue;
				uint32_t gid = push.gid;
				if (gid < 1 || gid > CUBE_COUNT)
					continue; // bounds-check the wire gid: a malformed push must never reach the sim
				uint32_t player = push.classOwner & 0xffffff;
				FDBTransaction* t2 = freshTxn();
				FdbCTxn tx{ t2 };
				CTask<int> op = netphys::rebacApply(tx, zone, gid, player, (int)netphys::ACTION_STATE);
				int outcome = runToCompletion(loop, epollFd, op, (int)netphys::OUT_ERR);
				fdb_transaction_destroy(t2);
				if (outcome == netphys::OUT_COMMITTED) {
					// Update this cube's STORED hand target (Godot-frame metres + quat). The sim tick re-emits
					// a HOLD op for every held cube EACH tick from this stored target, so the cube is held
					// authoritatively even when the client streams poses slower than 64 Hz -- and the guest's
					// velocity-limited tracker drives qpos to the drag position (no more snap-back on release).
					double targetPos[3];
					for (int a = 0; a < 3; a++)
						targetPos[a] = (double)push.posUm[a] / 1e6;
					double quat[4];
					netphys::decodeRotSwingTwist(push.rot, quat);
					std::map<uint32_t, HeldHand>::iterator it = held.find(gid);
					if (it == held.end())
						it = held.emplace(gid, HeldHand{ player, {}, {}, {}, false }).first;
					for (int a = 0; a < 3; a++) {
						it->second.prevPos[a] = it->second.pos[a];
						it->second.pos[a] = targetPos[a];
					}
					for (int a = 0; a < 4; a++)
						it->second.quat[a] = quat[a];
					it->second.havePrev = true;
				}
			}
		}
		// THE RESIDENT SIM TICK (64 Hz): hand the guest this tick's committed ops IN COMMIT ORDER, step the
		// whole world ONCE with contacts, then persist all cube poses to their transforms and push them on
		// the STATE feed. This is the authoritative shared sim -- both sessions see the same collision +
		// scatter. Authority (above) stays the sole gate on what becomes an input.
		//
		// PER-ISLAND cost scaling is the GUEST's job: asleep islands have their contacts disabled and are
		// pinned, so mj_step cost tracks the awake islands. netphysd just drives one step per tick and lets
		// that per-island mechanism bound the cost -- it deliberately does NOT add a world-level
		// all-islands-asleep shortcut. Only cubes AWAKE this tick had their pose change, so only their
		// transforms are written + broadcast (asleep cubes keep the transform written when they last moved);
		// that write/broadcast pruning is per-cube, the same island granularity.
		if (worldUp && t - lastSimTickUs >= netphys::TICK_PERIOD_US) {
			lastSimTickUs = t;
			// Re-emit a HOLD op for every currently-held cube from its stored target, so a grabbed cube is
			// driven to the drag position EVERY tick (not only on push ticks). These go FIRST; the committed
			// grab/throw/release/reset ops follow in commit order (a RELEASE already erased its cube from
			// `held`, so a throw is never overwritten by a stale hold).
			std::vector<netphys::WorldOp> tickOps;
			tickOps.reserve(held.size() + pendingOps.size());
			for (std::pair<const uint32_t, HeldHand>& entry : held) {
				netphys::WorldOp holdOp;
				holdOp.opcode = netphys::WORLD_HOLD;
				holdOp.gid = entry.first;
				for (int a = 0; a < 3; a++)
					holdOp.p[a] = entry.second.pos[a];
				for (int a = 0; a < 4; a++)
					holdOp.p[3 + a] = entry.second.quat[a];
				tickOps.push_back(holdOp);
			}
			for (netphys::WorldOp const& committed : pendingOps)
				tickOps.push_back(committed);
			uint64_t digest = 0;
			int awake = core.stepWorldTick(tickOps, poses, digest);
			pendingOps.clear();
			if (awake < 0) {
				std::fprintf(stderr, "netphysd: resident world FAULTED/exited -- stopping sim\n");
				worldUp = false;
			} else {
				simTicks++;
				FDBTransaction* t3 = freshTxn();
				for (netphys::CubePose const& pose : poses) {
					if ((pose.flags & 1u) && !forceBroadcast)
						continue; // asleep cube: its transform is unchanged, skip the write
					uint8_t tf[TF_LEN];
					encodeTransform(pose, tf);
					fdb_transaction_set(
					    t3, (const uint8_t*)netphys::detail::authKey(TF_TAG, zone, pose.gid).data(), 9, tf, TF_LEN);
				}
				fdb_transaction_set(t3,
				                    (const uint8_t*)netphys::detail::authKey(11, zone, 0).data(),
				                    9,
				                    (const uint8_t*)netphys::detail::valueU64(digest).data(),
				                    8);
				FdbCTxn tx{ t3 };
				CTask<netphys::Unit> c = tx.commit();
				runToCompletion(loop, epollFd, c, netphys::Unit{});
				fdb_transaction_destroy(t3);
				if (!peers.empty())
					for (netphys::CubePose const& pose : poses) {
						if ((pose.flags & 1u) && !forceBroadcast)
							continue; // asleep cube: nothing new to push this tick
						FDBTransaction* ts = freshTxn();
						FdbCTxn tx2{ ts };
						CTask<netphys::EntityPacket> snap = snapshotCube(tx2, zone, pose.gid);
						netphys::EntityPacket pkt = runToCompletion(loop, epollFd, snap, netphys::EntityPacket{});
						fdb_transaction_destroy(ts);
						broadcast(pkt, t);
						broadcasts++;
					}
				forceBroadcast = false; // a late joiner's full snapshot has now gone out
				// Prod log hygiene: near-silent when idle. Verbose per-tick only under NETPHYSD_DEBUG;
				// otherwise log a single line only when the awake-cube count CHANGES (world woke / settled).
				if (debugLog) {
					if ((simTicks % 64) == 0)
						std::fprintf(stderr,
						             "netphysd: sim tick %llu  awake=%d  digest=%016llx\n",
						             (unsigned long long)simTicks,
						             awake,
						             (unsigned long long)digest);
				} else if (awake != loggedAwake) {
					loggedAwake = awake;
					std::fprintf(stderr,
					             "netphysd: world %s  awake=%d  (tick %llu, digest %016llx)\n",
					             awake > 0 ? "active" : "settled",
					             awake,
					             (unsigned long long)simTicks,
					             (unsigned long long)digest);
				}
			}
		}
	}
	if (worldUp)
		core.stopResidentWorld();

	std::fprintf(stderr,
	             "netphysd: shutting down (served=%llu broadcasts=%llu peers=%zu)\n",
	             (unsigned long long)served,
	             (unsigned long long)broadcasts,
	             peers.size());
	for (auto& kv : peers)
		fz_quic_free(kv.second.quic);
	fz_ca_free(ca);
	if (hashFd >= 0)
		close(hashFd);
	fdb_database_destroy(database);
	close(epollFd);
	close(loop.completionEventFd);
	fdb_error_t stopError = fdb_stop_network();
	pthread_join(netThread, nullptr);
	return stopError == 0 ? 0 : 1;
}
