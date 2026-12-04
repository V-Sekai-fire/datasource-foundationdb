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
#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysNodeId.h"
#include "fdbserver/netphys/NetphysHold.h"
#include "fdbserver/netphys/NetphysIncoming.h"
#include "fdbserver/netphys/NetphysMerge.h" // Stage D: the predictive merge/split broad-phase (pure)
#include "fdbserver/netphys/NetphysMorton.h" // Stage F: the Z-order island placement key
#include "fdbserver/netphys/NetphysRoute.h" // Stage F: node-endpoint + placement directory reads
#include "fdbserver/netphys/NetphysSnapshot.h"
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/Sha256.h"
extern "C" {
#include "fz_ca.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

#include <algorithm>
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
	// p_bindIp is the host-order IPv4 to bind (0 == INADDR_ANY). Behind a UDP proxy that drops replies from
	// any source but its own service address, netphysd must bind that address, so inbound UDP is received
	// there AND replies egress with that source. Default 0 keeps run_local.sh unchanged.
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
		address.sin_addr.s_addr = htonl(p_bindIp); // 0 == INADDR_ANY; a specific IP for a host's UDP proxy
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

// ---- the authority keyspace, read side (over the prod CTask seam) ---------------------------------------
// The transform a tick stored (TF_TAG, NetphysSnapshot.h). A STATE frame is built from the island's memory
// (NetphysSnapshot.h frameOfCube), never read back.
using netphys::TF_LEN;
using netphys::TF_TAG;
// Stage F: a netphysd-level reply outcome ABOVE the carved OUT_ space (OUT_COMMITTED..OUT_ERR = 0..3).
// A node that is not the island's owner answers a request with this so the client re-resolves the
// owner endpoint from discovery and reconnects there -- the forward half of direct-or-forward.
constexpr uint8_t OUT_REDIRECT = 5;

// Spike 5030 wire-up: with NETPHYS_POSITIONAL_KEYS=1, transform/body rows are keyed positionally
// (tag + zone + Morton code + gid, netphys::keys::posAuthKey) so single-row commits spread across FDB
// storage teams and an area-of-interest query is a range read; a gid->code index row (TF_PTR_TAG)
// resolves point reads. The authority DECISION rows (holds/owner/clock) are untouched, so two writers
// still serialize on one key (spike 5014's zero-forks invariant). Off by default == the plain-zone
// keyspace is byte-identical, so the cube-sandbox sim and its per-tick digests are unchanged.
bool g_positionalKeys = false;

CTask<std::optional<netphys::ByteString>> readTransform(FdbCTxn& txn, uint32_t zone, uint32_t gid) {
	if (!g_positionalKeys) {
		std::optional<netphys::ByteString> transform = co_await txn.get(netphys::detail::authKey(TF_TAG, zone, gid));
		co_return transform;
	}
	std::optional<netphys::ByteString> codePtr =
	    co_await txn.get(netphys::detail::authKey(netphys::keys::TF_PTR_TAG, zone, gid));
	if (!codePtr.has_value()) {
		co_return std::nullopt;
	}
	uint32_t code = netphys::detail::bigEndianU32(*codePtr);
	std::optional<netphys::ByteString> transform = co_await txn.get(netphys::keys::posAuthKey(TF_TAG, zone, code, gid));
	co_return transform;
}

// Stage D: read a neighbour island's cube positions (committed transforms, TF_TAG) from FDB for the
// merge broad-phase. Velocity is left 0 (the transform's vel field is unpopulated); the approaching
// side supplies its finite-differenced velocity, which is what drives the swept-AABB prediction.
CTask<std::vector<netphys::merge::Body>> readIslandBodies(FdbCTxn& txn, uint32_t zone, uint32_t cubeCount) {
	std::vector<netphys::merge::Body> bodies;
	for (uint32_t gid = 1; gid <= cubeCount; gid++) {
		std::optional<netphys::ByteString> transform = co_await readTransform(txn, zone, gid);
		if (transform.has_value() && transform->size() >= TF_LEN) {
			NetphysMotionSample sample;
			netphys_motion_sample_read((const uint8_t*)transform->data(), &sample);
			netphys::merge::Body body;
			body.gid = gid;
			for (int a = 0; a < 3; a++) {
				body.pos[a] = (double)sample.positionMicrometres[a] / 1e6;
			}
			bodies.push_back(body);
		}
	}
	co_return bodies;
}

// Stage D: read an island's durable committed tick (authKey(LEASE_STATE_TAG, zone, 0)), so a node that
// absorbs an island by a merge-transfer resumes the tick CAS in step (no double-apply).
CTask<uint64_t> readStateTick(FdbCTxn& txn, uint32_t zone) {
	std::optional<netphys::ByteString> raw =
	    co_await txn.get(netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, zone, 0));
	co_return raw.has_value() ? netphys::keys::parseU64(*raw) : 0;
}

// ---- Stage E: the hot ghost's read side (heartbeat + the per-tick world-op log) --------------------
// The owner proves liveness by progress: every fenced per-tick commit advances the durable tick (the
// seq the ghost watches) and renews the lease carrying the monotonic epoch. A ghost reads both in one
// txn: the lease (owner + epoch -- who holds the island and at what fence) and the durable tick (the
// heartbeat). A stalled durable tick on the ghost's OWN monotonic clock is the missed-beat death signal.
struct Heartbeat {
	bool present = false;
	uint64_t owner = 0;
	uint64_t epoch = 0;
	uint64_t durableTick = 0;
};
CTask<Heartbeat> readHeartbeat(FdbCTxn& txn, uint32_t zone) {
	Heartbeat hb;
	std::optional<netphys::ByteString> lraw =
	    co_await txn.get(netphys::keys::authKey(netphys::keys::LEASE_TAG, zone, 0));
	std::optional<netphys::ByteString> sraw =
	    co_await txn.get(netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, zone, 0));
	if (lraw.has_value()) {
		std::optional<netphys::keys::LeaseRecord> lr = netphys::keys::parseLease(*lraw);
		if (lr.has_value()) {
			hb.present = true;
			hb.owner = lr->owner;
			hb.epoch = lr->epoch;
		}
	}
	hb.durableTick = sraw.has_value() ? netphys::keys::parseU64(*sraw) : 0;
	co_return hb;
}
// Read the WorldOp log the owner folded into the commit of tick `tick` -> tick+1 (nullopt == not present,
// so the ghost steps that tick with no ops, matching an owner that fed an empty op set).
CTask<std::optional<netphys::ByteString>> readOpLog(FdbCTxn& txn, uint32_t zone, uint64_t tick) {
	co_return co_await txn.get(netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, zone, (uint32_t)tick));
}

// ---- base64url for the serverCertificateHashes pin (SHA-256 is the shared netphys::Sha256) --------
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
	netphys::Sha256 s;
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
	netphys::SessionLeaves leaves;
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
	if (!netphys::issueSessionLeaves(ca, now, seconds, out.leaves))
		return false;
	writeFile(certDir + "/root.pem", out.leaves.root);
	writeFile(certDir + "/server-cert.pem", out.leaves.serverCertificate);
	writeFile(certDir + "/server-key.pem", out.leaves.serverKey);
	writeFile(certDir + "/client-cert.pem", out.leaves.clientCertificate);
	writeFile(certDir + "/client-key.pem", out.leaves.clientKey);
	out.hash = certHashB64Url(out.leaves.serverCertificate);
	out.mintedAt = now;
	writeFile(certDir + "/server-cert-hash.b64url", out.hash.c_str());
	return true;
}

// ---- one authoritative island: a resident MuJoCo world on its own zone -----------------------------
// Stage B generalizes netphysd from a single world to N independent islands on one node. Each Island
// bundles its own NetphysCore (one guest VM, one 64 Hz sim) with the resident per-tick state that used
// to live as loop locals. Islands are keyed by zone: a distinct zone is a distinct keyspace partition
// (authKey(tag, zone, gid)), a distinct world, and -- Stage C -- a distinct lease. One libfdb_c
// connection and one epoll loop serve every island; the sim-tick loop body steps each island in turn.
using netphys::HeldHand;

struct Island {
	Island(netphys::IIoDriver& p_io, uint32_t p_zone, uint32_t p_cubeCount)
	  : core(p_io), zone(p_zone), cubeCount(p_cubeCount) {}

	netphys::NetphysCore<FdbCTxn> core;
	uint32_t zone = 0;
	uint32_t cubeCount = 16;

	// Resident per-tick state, lifted verbatim from the single-world loop locals. Committed authority
	// inputs accumulate in pendingOps between ticks (in commit order); held tracks each grabbed cube's
	// latest hand pose (for throw-velocity estimation); poses is the last read-back pose set.
	std::vector<netphys::WorldOp> pendingOps;
	std::map<uint32_t, HeldHand> held; // gid -> the holder's latest hand pose
	std::vector<netphys::CubePose> poses;
	uint64_t lastSimTickUs = 0;
	uint64_t simTicks = 0;
	bool forceBroadcast = false; // a late joiner needs one FULL STATE snapshot (all cubes, asleep included)
	uint64_t heartbeatSentUs = 0; // when the island's last heartbeat went; 0: none since it came up
	int loggedAwake = -1; // last awake count we logged (prod logs only on CHANGE, never per tick)
	bool worldUp = false;

	// Stage B: the per-tick decode of the guest's union-find island membership. CubePose.flags packs
	// asleep(bit0) | forcedDbg(bit1) | (representative << 8), so flags >> 8 is the deterministic
	// connected-component representative (min body index). This map (rep -> the gids in that component)
	// is rebuilt each tick from the wire; it is a documented contract (NetphysCore.h), not a diagnostic,
	// and drives which bodies belong to which sub-island -- the input Stage C/D lease + merge logic reads.
	std::map<uint32_t, std::vector<uint32_t>> repMembers;

	// Stage C lease state (only meaningful when lease mode is on): the epoch this node holds for the
	// island, the durable committed tick it commits from (persisted at authKey(LEASE_STATE_TAG, zone, 0),
	// inherited on a takeover so a survivor resumes the trajectory bit-identically), and the attempt the
	// world staged for that tick. NetphysLease.h's IslandTickChain decides when the world steps.
	netphys::IslandTickChain chain;

	// Stage D: the previous tick's poses, so the merge broad-phase can finite-difference each cube's
	// velocity for its 12-tick swept AABB (the guest emits pose, not velocity). A frame's velocity codes
	// come from the same difference.
	std::vector<netphys::CubePose> prevPoses;

	// Each cube's committed authority rows (gid - 1): its holder's controls (tag 4) and its clock (tag 5).
	// Loaded when the island comes up and kept from every commit after, so a frame never reads them back.
	std::vector<netphys::CubeAuthority> authority;
};

// Stage E: a hot GHOST -- a warm shadow of a NEIGHBOUR island, hosted on a node that owns a different
// island (anti-affinity: owner and ghost are distinct node ids == distinct machines). It steps the
// island's deterministic sim in lockstep with the live owner by replaying the owner's committed WorldOp
// log tick by tick, staying bit-identical, but COMMITS NOTHING while the owner holds the lease. It
// watches the owner's heartbeat on its OWN monotonic clock; on a missed-beat threshold it does a fenced
// claim (epoch bump) and adopts its own current shadow state in ONE checkpoint -- no gap-tick replay,
// because the shadow is already at the real-time-current tick. This is the PROVEN spike/5027 ghost.py,
// ported to the production per-tick-input sim: the one adaptation is that the shadow stays AT the
// owner's durable tick during normal operation (it never speculates on unseen player inputs) and runs
// ahead only AFTER detection, where the owner is by definition silent so no new input can exist -- which
// keeps the gap-stepping bit-identical to what the owner would have produced.
struct Ghost {
	Ghost(netphys::IIoDriver& p_io, uint32_t p_zone, uint32_t p_cubeCount)
	  : core(p_io), zone(p_zone), cubeCount(p_cubeCount) {}

	netphys::NetphysCore<FdbCTxn> core; // the shadow world (its own guest VM)
	uint32_t zone = 0;
	uint32_t cubeCount = 16;
	bool worldUp = false;

	uint64_t shadowTick = 0; // the absolute tick the shadow has stepped to (so digests line up with the owner)
	netphys::HeldHands held; // the holds of the replayed log, kept as the owner keeps them
	std::vector<netphys::CubePose> poses; // the last read-back shadow pose set
	uint64_t lastDigest = 0; // the shadow digest at shadowTick (the gate matches this to the owner's)

	// Heartbeat watch, measured on the ghost's OWN monotonic clock (so owner clock skew cannot fool it).
	// Armed only after one live beat is seen, else it would race the owner's own startup claim.
	bool seen = false;
	uint64_t lastSeq = 0; // the durable tick last seen to advance (the heartbeat seq)
	uint64_t lastEpoch = 0;
	uint64_t tLastChangeUs = 0; // monotonic us of the last observed heartbeat advance
};

} // namespace

int main(int argc, char** argv) {
	(void)argc;
	(void)argv;
	std::string clusterFile = envOr("NETPHYSD_CLUSTER_FILE", "");
	uint16_t port = (uint16_t)atoi(envOr("NETPHYSD_PORT", "7443").c_str());
	uint32_t zone = (uint32_t)strtoul(envOr("NETPHYSD_ZONE", "7777").c_str(), nullptr, 10);
	// Stage B: the set of islands this node hosts, one zone each. NETPHYSD_ZONES is a comma-separated list
	// (e.g. "7777,7778"); unset falls back to the single NETPHYSD_ZONE, so a one-island world is byte-for-
	// byte the prior behavior. Duplicate/zero entries are dropped; order does not matter (islands step
	// independently). NETPHYSD_CUBE_COUNT is the per-island cube count (one value applied to every island).
	std::vector<uint32_t> zones;
	{
		std::string list = envOr("NETPHYSD_ZONES", "");
		for (size_t pos = 0; pos < list.size();) {
			size_t comma = list.find(',', pos);
			std::string token = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
			uint32_t parsed = (uint32_t)strtoul(token.c_str(), nullptr, 10);
			bool seen = false;
			for (uint32_t existing : zones)
				seen = seen || existing == parsed;
			if (parsed != 0 && !seen)
				zones.push_back(parsed);
			pos = comma == std::string::npos ? list.size() : comma + 1;
		}
		if (zones.empty())
			zones.push_back(zone);
	}
	const uint32_t cubeCount = (uint32_t)strtoul(envOr("NETPHYSD_CUBE_COUNT", "16").c_str(), nullptr, 10);
	// Stage C: the island-lease. With NETPHYSD_LEASE=0 (default) the node eagerly owns every zone in the
	// list with no lease -- byte-for-byte the Stage B behavior. With NETPHYSD_LEASE=1 the zone list is the
	// CANDIDATE set: the node claims only idle/expired islands (fencing out dead owners by epoch), steps
	// only those it holds, renews on NETPHYSD_LEASE_RENEW_MS (independent of the 64 Hz tick), and drops an
	// island the moment it is fenced out. NETPHYSD_NODE_ID is this node's owner id (required, must be > 0).
	const bool leaseMode = atoi(envOr("NETPHYSD_LEASE", "0").c_str()) != 0;
	// Spike 5030: gate the positional (Morton) transform/body keyspace. Off keeps the plain keyspace
	// byte-identical; the authority decision rows are unaffected either way.
	g_positionalKeys = atoi(envOr("NETPHYS_POSITIONAL_KEYS", "0").c_str()) != 0;
	// The owner id is the island-lease owner AND the anti-affinity key: one netphysd == one machine, so a
	// distinct node id is a distinct machine. NETPHYSD_NODE_ID is authoritative; when it is unset we hash
	// NETPHYSD_MACHINE_ID (FNV-1a) into a stable per-machine id so a deploy never needs to assign one by
	// hand and two machines never collide -- this is the owner-and-ghost-on-different-machines guarantee.
	const netphys::ResolvedNodeId resolvedNodeId =
	    netphys::resolveNodeId(envOr("NETPHYSD_NODE_ID", ""), envOr("NETPHYSD_MACHINE_ID", ""));
	const uint64_t nodeId = resolvedNodeId.nodeId;
	switch (resolvedNodeId.source) {
	case netphys::NodeIdSource::NodeIdVariable:
		std::fprintf(stderr, "netphysd: node id %llu from NETPHYSD_NODE_ID\n", (unsigned long long)nodeId);
		break;
	case netphys::NodeIdSource::MachineIdVariable:
		std::fprintf(stderr, "netphysd: node id %llu from NETPHYSD_MACHINE_ID\n", (unsigned long long)nodeId);
		break;
	case netphys::NodeIdSource::None:
		break;
	}
	const uint64_t leaseTtlMs = strtoull(envOr("NETPHYSD_LEASE_TTL_MS", "3000").c_str(), nullptr, 10);
	uint64_t leaseRenewMs = strtoull(envOr("NETPHYSD_LEASE_RENEW_MS", "0").c_str(), nullptr, 10);
	if (leaseRenewMs == 0)
		leaseRenewMs = leaseTtlMs / 3 > 0 ? leaseTtlMs / 3 : 1; // renew well before expiry
	if (leaseMode && nodeId == 0) {
		std::fprintf(stderr,
		             "netphysd: lease mode (NETPHYSD_LEASE=1) needs a node id. Set NETPHYSD_NODE_ID to a number "
		             "above 0, or set NETPHYSD_MACHINE_ID to an id that is stable for this machine and different "
		             "from every other machine's.\n");
		return 1;
	}
	// Stage D: predictive merge/split (requires lease mode). When two leased islands' bodies are within
	// the 12-tick swept-AABB, the lower node id absorbs the neighbour's lease via one epoch-bumping
	// leaseTransfer (merge BEFORE contact); when a merged-in island separates for NETPHYSD_SPLIT_TICKS
	// lease passes it is released back for its node to re-claim (split). Default off -> Stage C behavior.
	const bool mergeMode = leaseMode && atoi(envOr("NETPHYSD_MERGE", "0").c_str()) != 0;
	const int splitHysteresis = atoi(envOr("NETPHYSD_SPLIT_TICKS", "6").c_str()); // separation passes before release

	// Stage E: the warm-standby hot ghost. NETPHYS_GHOST is the comma-separated set of NEIGHBOUR zones
	// this node shadows (empty == no ghost, so Stage C/D behaviour is byte-for-byte unchanged). The ghost
	// needs the owner to fold its per-tick WorldOp log into the fenced commit: NETPHYS_GHOST_OPLOG=1 turns
	// that on for the islands THIS node owns (so a neighbour's ghost can replay them). Anti-affinity is the
	// distinct node id (one netphysd == one machine); when NETPHYSD_NODE_ID is unset, NETPHYSD_MACHINE_ID
	// is hashed into the node id so two machines never collide. NETPHYS_GHOST_MISS_MS is the
	// missed-beat death threshold on the ghost's own clock; NETPHYS_GHOST_OP_WINDOW bounds the op-log.
	std::vector<uint32_t> ghostZones;
	{
		std::string list = envOr("NETPHYS_GHOST", "");
		for (size_t pos = 0; pos < list.size();) {
			size_t comma = list.find(',', pos);
			std::string token = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
			uint32_t parsed = (uint32_t)strtoul(token.c_str(), nullptr, 10);
			bool seen = false;
			for (uint32_t existing : ghostZones)
				seen = seen || existing == parsed;
			if (parsed != 0 && !seen)
				ghostZones.push_back(parsed);
			pos = comma == std::string::npos ? list.size() : comma + 1;
		}
	}
	const bool ghostOpLog = atoi(envOr("NETPHYS_GHOST_OPLOG", "0").c_str()) != 0;
	const uint64_t ghostMissMs = strtoull(envOr("NETPHYS_GHOST_MISS_MS", "24").c_str(), nullptr, 10);
	const uint64_t ghostOpWindow = strtoull(envOr("NETPHYS_GHOST_OP_WINDOW", "512").c_str(), nullptr, 10);

	// Stage F: Morton (Z-order) placement. NODE_INDEX of NODE_COUNT cuts the 30-bit placement-code space
	// into contiguous ranges (NetphysMorton.h); a candidate zone is claimed only when its seeded centroid
	// code lands in THIS node's range, so spatially-adjacent islands co-locate on one node. With
	// NODE_COUNT <= 1 every candidate passes the filter, so a single-node deploy is unchanged.
	const uint32_t nodeIndex = (uint32_t)strtoul(envOr("NETPHYSD_NODE_INDEX", "0").c_str(), nullptr, 10);
	const uint32_t nodeCount = (uint32_t)strtoul(envOr("NETPHYSD_NODE_COUNT", "1").c_str(), nullptr, 10);
	// The reachable endpoint a redirected client dials. A hosted deploy can map external ports to a shared
	// internal listener, so the advertised ports may differ from the ports this process binds.
	const std::string advertiseHost = envOr("NETPHYSD_ADVERTISE_HOST", "127.0.0.1");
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
	const uint16_t advertisePort =
	    (uint16_t)atoi(envOr("NETPHYSD_ADVERTISE_PORT", std::to_string((unsigned)port).c_str()).c_str());
	const uint16_t advertiseHashPort =
	    (uint16_t)atoi(envOr("NETPHYSD_ADVERTISE_HASH_PORT", std::to_string((unsigned)hashPort).c_str()).c_str());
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
	if (!tlsDomain.empty()) {
		std::fprintf(stderr,
		             "netphysd: NETPHYSD_TLS_DOMAIN=%s set -> OPT-IN public-CA/ACME path is a seam, not built "
		             "this pass; falling back to the self-signed + discovery default\n",
		             tlsDomain.c_str());
	}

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
	//    (dotted IPv4) binds a specific local address. A deploy whose UDP proxy drops replies from any other
	//    source sets it to the proxy's service address, so inbound UDP arrives there and replies egress with
	//    that source. Empty / unset == INADDR_ANY, so run_local.sh is unchanged.
	std::string bindAddr = envOr("NETPHYSD_BIND", "");
	uint32_t bindIp = 0;
	if (!bindAddr.empty()) {
		struct in_addr parsed;
		if (inet_aton(bindAddr.c_str(), &parsed) != 0) {
			bindIp = ntohl(parsed.s_addr);
			std::fprintf(stderr, "netphysd: binding UDP to %s (NETPHYSD_BIND)\n", bindAddr.c_str());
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

	// Stage F nearest-FDB locality: this node commits through the cluster its NETPHYSD_CLUSTER_FILE names,
	// which the deploy points at the node's CO-LOCATED coordinator (same host/region). A read or write for
	// an island this node owns therefore takes the nearest GRV/commit-proxy path, never a remote replica;
	// in the local gate both nodes name the one loopback cluster, so locality holds trivially.
	std::fprintf(stderr,
	             "netphysd: node %llu (index %u of %u) commits through nearest FDB via cluster file %s\n",
	             (unsigned long long)nodeId,
	             nodeIndex,
	             nodeCount,
	             clusterFile.empty() ? "(default)" : clusterFile.c_str());

	// 5. load the content-addressed MuJoCo guest ELF out of FDB and START the RESIDENT world on the carved
	//    FlowRV interpreter: the guest holds mjModel+mjData across ticks and is driven per tick by the
	//    committed authority inputs (step 6). This REPLACES the old one-shot batch step -- the world is now
	//    real interactive physics (thrown cubes COLLIDE), not an authority-transform overwrite.
	// Stage B: one resident MuJoCo world per island (keyed by zone), each on its own NetphysCore. They
	// share the single libfdb_c connection and the one epoll loop; each loads the SAME content-addressed
	// guest ELF from the SAME deterministic initial state, so a fresh island is bit-identical to any
	// other until the clients' committed authority inputs diverge them. A single-zone list builds exactly
	// one island, reproducing the prior single-world bring-up.
	std::map<uint32_t, Island> islands;
	std::map<uint32_t, Ghost> ghosts; // Stage E: the neighbour islands this node shadows (empty unless NETPHYS_GHOST)

	// An island this node lost to a fence, kept with its world. If this node re-claims it before any other
	// node commits it, the island continues this world instead of restarting from the seed.
	struct ParkedWorld {
		std::unique_ptr<netphys::FlowRV> world;
		netphys::IslandTickChain chain;
		std::vector<netphys::WorldOp> pendingOps;
		std::map<uint32_t, HeldHand> held;
		std::vector<netphys::CubePose> poses;
		uint64_t simTicks = 0;
	};
	std::map<uint32_t, ParkedWorld> parkedWorlds;

	// Wall-clock ms for lease expiry/renew (CLOCK_REALTIME: two netphysd on one host share it; across
	// hosts the TTL absorbs skew, and the fence is the epoch, never the clock).
	auto nowMs = []() -> uint64_t {
		struct timespec realtime;
		clock_gettime(CLOCK_REALTIME, &realtime);
		return (uint64_t)realtime.tv_sec * 1000ull + (uint64_t)realtime.tv_nsec / 1000000ull;
	};

	// Construct + start one island's resident world. Shared by the Stage B eager path and the Stage C
	// claim path; epoch/tick are the lease state the island inherits (0/0 when lease is off). Every island
	// loads the SAME content-addressed guest ELF from the SAME deterministic initial state, so a fresh or
	// taken-over island reproduces the trajectory bit-identically given the same committed inputs.
	// Every bring-up of zone z goes through here. Once z runs on this node again, a world parked from an
	// earlier fence is stale, so it is dropped.
	auto islandSlot = [&](uint32_t z) -> Island& {
		parkedWorlds.erase(z);
		Island& island = islands.try_emplace(z, ioDriver, z, cubeCount).first->second;
		island.heartbeatSentUs = 0; // a node that starts hosting an island beats on its first tick
		island.core.setWorldZone(z);
		island.core.setGuest(netphys::ByteView("mujoco-guest"),
		                     netphys::ByteView(guestSha.data(), guestSha.size()),
		                     (uint64_t)256 * 1024 * 1024,
		                     (uint64_t)8e9);
		FDBTransaction* t = freshTxn();
		FdbCTxn txn{ t };
		CTask<std::vector<netphys::CubeAuthority>> rows = netphys::readCubeAuthority(txn, z, island.cubeCount);
		island.authority = runToCompletion(loop, epollFd, rows, std::vector<netphys::CubeAuthority>(island.cubeCount));
		fdb_transaction_destroy(t);
		return island;
	};
	// The STATE frame of the island's cube at p_index: its pose, its velocity (a held cube's hand's, or its
	// motion over the last tick, none when the island has no previous pose for it) and the authority rows
	// netphysd committed.
	auto cubeFrame = [](Island const& p_island, size_t p_index) {
		netphys::CubePose const& pose = p_island.poses[p_index];
		bool stepped = p_island.prevPoses.size() == p_island.poses.size();
		netphys::CubePose const& previous = stepped ? p_island.prevPoses[p_index] : pose;
		netphys::CubeAuthority authority;
		if (pose.gid >= 1 && pose.gid <= p_island.authority.size()) {
			authority = p_island.authority[pose.gid - 1];
		}
		return netphys::frameOfCube(
		    p_island.zone, pose.gid, netphys::frameSampleOfCube(p_island.held, previous, pose), authority);
	};
	auto bringUpIsland = [&](uint32_t z, uint64_t epoch, uint64_t tick) {
		Island& island = islandSlot(z);
		FDBTransaction* t = freshTxn();
		FdbCTxn txn{ t };
		CTask<bool> begin = island.core.beginResidentWorld(txn);
		island.worldUp = runToCompletion(loop, epollFd, begin, false);
		fdb_transaction_destroy(t);
		island.chain = netphys::IslandTickChain{ epoch, tick, std::nullopt };
		island.lastSimTickUs = ioDriver.now_us() - netphys::TICK_PERIOD_US; // fire the first sim tick promptly
		std::fprintf(stderr,
		             "netphysd: island zone=%u resident MuJoCo world %s (cubes=%u epoch=%llu tick=%llu sha %.12s)\n",
		             z,
		             island.worldUp ? "UP -- stepping per committed-op tick" : "FAILED to load",
		             island.cubeCount,
		             (unsigned long long)epoch,
		             (unsigned long long)tick,
		             guestSha.c_str());
	};

	// Stage C: claim every candidate zone we do not already hold. leaseClaim takes only idle/expired
	// islands (a live owner's lease blocks us), bumping the epoch to fence the old owner and inheriting
	// the durable tick; a claimed island is then brought up at that epoch/tick.
	// Stage F: is candidate zone `z` placed on THIS node? Read its Z-order centroid code from the
	// placement directory and compare the contiguous-range owner to our index. With one node every zone
	// is ours; a zone with no seeded centroid defaults to code 0 (placed on node 0), so it is never
	// silently dropped by all nodes.
	auto placedHere = [&](uint32_t z) -> bool {
		if (nodeCount <= 1) {
			return true;
		}
		FDBTransaction* t = freshTxn();
		FdbCTxn txn{ t };
		CTask<std::optional<uint64_t>> read = netphys::centroidCodeRead(txn, z);
		std::optional<uint64_t> code = runToCompletion(loop, epollFd, read, std::optional<uint64_t>{});
		fdb_transaction_destroy(t);
		uint32_t placed = netphys::morton::placementNodeIndex((uint32_t)code.value_or(0), nodeCount);
		return placed == nodeIndex;
	};

	auto parkIsland = [&](Island& p_island) {
		ParkedWorld parked;
		parked.world = p_island.core.detachWorld();
		parked.chain = p_island.chain;
		parked.pendingOps = std::move(p_island.pendingOps);
		parked.held = std::move(p_island.held);
		parked.poses = std::move(p_island.poses);
		parked.simTicks = p_island.simTicks;
		p_island.worldUp = false;
		parkedWorlds.insert_or_assign(p_island.zone, std::move(parked));
	};
	// Continue a parked world under this node's re-claim (IslandTickChain::resumes). A parked world whose
	// durable tick another node has advanced is stale, and the island restarts from the seed.
	auto resumeParked = [&](uint32_t z, netphys::ClaimResult const& p_claim) -> bool {
		auto parkedAt = parkedWorlds.find(z);
		if (parkedAt == parkedWorlds.end()) {
			return false;
		}
		ParkedWorld parked = std::move(parkedAt->second);
		parkedWorlds.erase(parkedAt);
		if (!parked.chain.resumes(p_claim)) {
			std::fprintf(stderr,
			             "netphysd: island zone=%u parked world is stale (its tick %llu, durable %llu)\n",
			             z,
			             (unsigned long long)parked.chain.tick,
			             (unsigned long long)p_claim.tick);
			return false;
		}
		Island& island = islandSlot(z);
		island.core.attachWorld(std::move(parked.world));
		island.worldUp = true;
		island.chain = std::move(parked.chain);
		island.pendingOps = std::move(parked.pendingOps);
		island.held = std::move(parked.held);
		island.poses = std::move(parked.poses);
		island.simTicks = parked.simTicks;
		island.lastSimTickUs = ioDriver.now_us() - netphys::TICK_PERIOD_US;
		island.forceBroadcast = true;
		std::fprintf(stderr,
		             "netphysd: island zone=%u RESUMED its own world at durable tick %llu (epoch=%llu)\n",
		             z,
		             (unsigned long long)island.chain.tick,
		             (unsigned long long)island.chain.epoch);
		return true;
	};

	auto leaseClaimPass = [&]() {
		for (uint32_t z : zones) {
			if (islands.contains(z)) {
				continue;
			}
			if (!placedHere(z)) {
				continue; // Morton places this island on another node; it is not ours to claim
			}
			FDBTransaction* t = freshTxn();
			FdbCTxn txn{ t };
			CTask<netphys::ClaimResult> claim = netphys::leaseClaim(txn, z, nodeId, nowMs(), leaseTtlMs);
			netphys::ClaimResult result = runToCompletion(loop, epollFd, claim, netphys::ClaimResult{});
			fdb_transaction_destroy(t);
			if (result.claimed) {
				std::fprintf(stderr,
				             "netphysd: node %llu CLAIMED island zone=%u (epoch=%llu, durable tick=%llu)\n",
				             (unsigned long long)nodeId,
				             z,
				             (unsigned long long)result.epoch,
				             (unsigned long long)result.tick);
				if (!resumeParked(z, result)) {
					bringUpIsland(z, result.epoch, result.tick);
				}
			}
		}
	};

	// Stage C: renew every held island's lease on a cadence INDEPENDENT of the 64 Hz tick. A renew that is
	// fenced out means another node claimed the island (bumping the epoch past ours): stop its world and
	// drop it from the leased set. A conflict or a timeout is no fence: the next pass renews again.
	auto leaseRenewPass = [&]() {
		std::vector<uint32_t> lost;
		for (std::pair<const uint32_t, Island>& entry : islands) {
			FDBTransaction* t = freshTxn();
			FdbCTxn txn{ t };
			CTask<int> renew =
			    netphys::leaseRenew(txn, entry.second.zone, nodeId, entry.second.chain.epoch, nowMs(), leaseTtlMs);
			int outcome = runToCompletion(loop, epollFd, renew, (int)netphys::LEASE_CONFLICT);
			fdb_transaction_destroy(t);
			if (outcome == netphys::LEASE_FENCED) {
				lost.push_back(entry.second.zone);
			}
		}
		for (uint32_t z : lost) {
			auto it = islands.find(z);
			if (it == islands.end()) {
				continue;
			}
			std::fprintf(stderr,
			             "netphysd: node %llu LOST island zone=%u (fenced out) -- parking its world\n",
			             (unsigned long long)nodeId,
			             z);
			if (it->second.worldUp) {
				parkIsland(it->second);
			}
			islands.erase(it);
		}
	};

	// Stage C: the FENCED per-tick commit of an island's staged attempt. The state writes land in ONE
	// serializable txn only if we still hold the lease at our epoch AND the durable tick == the chain's tick
	// (which it then advances). A superseded owner is CAS-rejected having written NOTHING -- this IS
	// IslandLease.lean at_most_one_writer. A stall (runToCompletion timeout) is NOT a fence: it defaults to
	// CONFLICT, so a still-owned island is never dropped on a timeout. A fence rejection means we lost the
	// island: its world is parked here and the caller drops it.
	auto commitStagedTick = [&](Island& p_island) -> int {
		FDBTransaction* t3 = freshTxn();
		FdbCTxn tx{ t3 };
		CTask<int> commit = netphys::leaseCommitStaged(tx, p_island.zone, nodeId, p_island.chain, nowMs(), leaseTtlMs);
		int outcome = runToCompletion(loop, epollFd, commit, (int)netphys::LEASE_CONFLICT);
		fdb_transaction_destroy(t3);
		p_island.chain.resolve(outcome);
		if (outcome == netphys::LEASE_FENCED) {
			FDBTransaction* tr = freshTxn();
			FdbCTxn rtx{ tr };
			CTask<std::optional<netphys::keys::LeaseRecord>> rd = netphys::leaseRead(rtx, p_island.zone);
			std::optional<netphys::keys::LeaseRecord> lr =
			    runToCompletion(loop, epollFd, rd, std::optional<netphys::keys::LeaseRecord>{});
			fdb_transaction_destroy(tr);
			std::fprintf(stderr,
			             "netphysd: node %llu FENCED OUT of island zone=%u mid-tick -- parking its world "
			             "(mine epoch=%llu tick=%llu; lease owner=%llu epoch=%llu)\n",
			             (unsigned long long)nodeId,
			             p_island.zone,
			             (unsigned long long)p_island.chain.epoch,
			             (unsigned long long)p_island.chain.tick,
			             (unsigned long long)(lr ? lr->owner : 0),
			             (unsigned long long)(lr ? lr->epoch : 0));
			parkIsland(p_island);
		}
		return outcome;
	};

	// Stage D: the merge/split driver. mergedInSepCount tracks, per zone this node absorbed by a merge,
	// how many consecutive passes it has been separated from the rest (the split hysteresis).
	std::map<uint32_t, int> mergedInSepCount;
	auto islandBodies = [](Island& p_island) {
		std::vector<netphys::merge::Body> out;
		bool havePrev = p_island.prevPoses.size() == p_island.poses.size();
		for (size_t i = 0; i < p_island.poses.size(); i++) {
			netphys::merge::Body body;
			body.gid = p_island.poses[i].gid;
			for (int a = 0; a < 3; a++) {
				body.pos[a] = p_island.poses[i].pos[a];
				body.vel[a] = havePrev
				                  ? (p_island.poses[i].pos[a] - p_island.prevPoses[i].pos[a]) / netphys::merge::TICK_DT
				                  : 0.0;
			}
			out.push_back(body);
		}
		return out;
	};
	auto mergeSplitPass = [&]() {
		// MERGE: absorb a neighbour island whose bodies are within the 12-tick swept AABB of one of ours.
		// The lower node id is the merger (deterministic, no ping-pong). The combine is ONE epoch-bumping
		// serializable leaseTransfer (IslandLease.lean `transfer`), fencing the old owner; we then bring the
		// island up at the new epoch and inherited durable tick -- stepping both islands on this one node.
		for (uint32_t z : zones) {
			if (islands.contains(z)) {
				continue;
			}
			FDBTransaction* tr = freshTxn();
			FdbCTxn rtx{ tr };
			CTask<std::optional<netphys::keys::LeaseRecord>> rd = netphys::leaseRead(rtx, z);
			std::optional<netphys::keys::LeaseRecord> lr =
			    runToCompletion(loop, epollFd, rd, std::optional<netphys::keys::LeaseRecord>{});
			fdb_transaction_destroy(tr);
			if (!lr.has_value() || lr->owner == 0 || lr->owner == nodeId || lr->expiry <= nowMs()) {
				continue; // free / ours / expired: the ordinary claim pass handles it
			}
			if (nodeId > lr->owner) {
				continue; // only the lower node id initiates the merge; the higher yields its island
			}
			FDBTransaction* tb = freshTxn();
			FdbCTxn btx{ tb };
			CTask<std::vector<netphys::merge::Body>> rb = readIslandBodies(btx, z, cubeCount);
			std::vector<netphys::merge::Body> neighbour =
			    runToCompletion(loop, epollFd, rb, std::vector<netphys::merge::Body>{});
			fdb_transaction_destroy(tb);
			bool predicted = false;
			for (std::pair<const uint32_t, Island>& entry : islands) {
				if (netphys::merge::predictMerge(islandBodies(entry.second), neighbour)) {
					predicted = true;
					break;
				}
			}
			if (!predicted) {
				continue;
			}
			FDBTransaction* tt = freshTxn();
			FdbCTxn ttx{ tt };
			CTask<bool> xfer = netphys::leaseTransfer(ttx, z, lr->owner, lr->epoch, nodeId, nowMs(), leaseTtlMs);
			bool ok = runToCompletion(loop, epollFd, xfer, false);
			fdb_transaction_destroy(tt);
			if (!ok) {
				continue;
			}
			FDBTransaction* ts = freshTxn();
			FdbCTxn stx{ ts };
			CTask<uint64_t> rtk = readStateTick(stx, z);
			uint64_t durableTick = runToCompletion(loop, epollFd, rtk, (uint64_t)0);
			fdb_transaction_destroy(ts);
			uint64_t mergedEpoch = lr->epoch + 1; // the transfer bumped the epoch, fencing the old owner
			bringUpIsland(z, mergedEpoch, durableTick);
			mergedInSepCount[z] = 0;
			std::fprintf(
			    stderr,
			    "netphysd: node %llu MERGED island zone=%u (12-tick swept-AABB) via lease transfer, epoch=%llu\n",
			    (unsigned long long)nodeId,
			    z,
			    (unsigned long long)mergedEpoch);
		}
		// SPLIT: a merged-in island that has separated from the rest for splitHysteresis passes is released
		// (leaseRelease) so its node re-claims it -- the inverse of the merge.
		std::vector<uint32_t> toRelease;
		for (std::pair<const uint32_t, int>& entry : mergedInSepCount) {
			auto it = islands.find(entry.first);
			if (it == islands.end()) {
				continue;
			}
			std::vector<netphys::merge::Body> mine = islandBodies(it->second);
			std::vector<netphys::merge::Body> rest;
			for (std::pair<const uint32_t, Island>& other : islands) {
				if (other.first == entry.first) {
					continue;
				}
				std::vector<netphys::merge::Body> ob = islandBodies(other.second);
				rest.insert(rest.end(), ob.begin(), ob.end());
			}
			bool separated = !rest.empty() && !netphys::merge::predictMerge(mine, rest) &&
			                 netphys::merge::minSeparation(mine, rest, netphys::merge::HALF_EXTENT) > 0.5;
			entry.second = separated ? entry.second + 1 : 0;
			if (entry.second >= splitHysteresis) {
				toRelease.push_back(entry.first);
			}
		}
		for (uint32_t z : toRelease) {
			auto it = islands.find(z);
			if (it != islands.end()) {
				FDBTransaction* tr = freshTxn();
				FdbCTxn rtx{ tr };
				CTask<bool> rel = netphys::leaseRelease(rtx, z, nodeId, it->second.chain.epoch);
				runToCompletion(loop, epollFd, rel, false);
				fdb_transaction_destroy(tr);
				if (it->second.worldUp) {
					it->second.core.stopResidentWorld();
				}
				islands.erase(it);
				std::fprintf(stderr,
				             "netphysd: node %llu SPLIT: released island zone=%u for re-claim (separated)\n",
				             (unsigned long long)nodeId,
				             z);
			}
			mergedInSepCount.erase(z);
		}
	};

	bool endpointPublishPending = false;
	auto publishNodeEndpoint = [&]() {
		std::string endpoint = advertiseHost + ":" + std::to_string((unsigned)advertisePort) + ":" +
		                       std::to_string((unsigned)advertiseHashPort) + ":" + cert.hash;
		FDBTransaction* pub = freshTxn();
		FdbCTxn pubTxn{ pub };
		CTask<bool> publish = netphys::nodeEndpointPublish(pubTxn, nodeId, netphys::ByteView(endpoint));
		bool ok = runToCompletion(loop, epollFd, publish, false);
		fdb_transaction_destroy(pub);
		if (ok) {
			std::fprintf(stderr,
			             "netphysd: published routing endpoint node %llu -> %s\n",
			             (unsigned long long)nodeId,
			             endpoint.c_str());
		}
		return ok;
	};

	if (leaseMode) {
		std::fprintf(stderr,
		             "netphysd: LEASE MODE node=%llu ttl=%llums renew=%llums candidate zones=%zu%s\n",
		             (unsigned long long)nodeId,
		             (unsigned long long)leaseTtlMs,
		             (unsigned long long)leaseRenewMs,
		             zones.size(),
		             mergeMode ? " MERGE=on" : "");
		// Stage F: advertise this node's reachable endpoint so discovery can redirect a client to it. The
		// entry is "host:udpPort:discoveryPort:certHash". The central discovery listener returns the
		// owner's leaf pin, allowing clients to connect directly even when only node0 exposes HTTPS.
		// Self-owned, so it is a plain commit, not a fenced write.
		if (publishNodeEndpoint()) {
			leaseClaimPass();
		} else {
			std::fprintf(stderr, "netphysd: initial routing endpoint publish failed; refusing island claims\n");
			g_stop = 1;
		}
	} else {
		for (uint32_t z : zones) {
			bringUpIsland(z, 0, 0);
		}
	}
	uint64_t lastLeasePassMs = nowMs();

	// 6. the server epoll loop. `peers` holds the sessions of the space (NetphysFeed.h): one fz_quic server
	//    engine per peer address.
	netphys::SpaceFeed peers(
	    SERVER_IP, port, [&](uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		    ioDriver.udp_send(p_toIp, p_toPort, p_bytes, p_count);
	    });

	// Stage F direct-or-forward: a request reached this node for an island it does NOT host. If the lease
	// names another owner, answer with an OUT_REDIRECT reply so the client re-resolves that owner's
	// endpoint from discovery and reconnects there -- this node never serves an island it lacks the lease
	// for. Returns true when a redirect was sent (an unleased zone is dropped silently, as before).
	auto sendRedirect = [&](netphys::SpaceSession& p, uint32_t zone, uint32_t gid, uint64_t t) -> bool {
		if (!leaseMode) {
			return false;
		}
		FDBTransaction* lt = freshTxn();
		FdbCTxn ltx{ lt };
		CTask<std::optional<netphys::keys::LeaseRecord>> lr = netphys::leaseRead(ltx, zone);
		std::optional<netphys::keys::LeaseRecord> lease =
		    runToCompletion(loop, epollFd, lr, std::optional<netphys::keys::LeaseRecord>{});
		fdb_transaction_destroy(lt);
		if (!lease.has_value() || lease->owner == 0 || lease->owner == nodeId) {
			return false;
		}
		uint8_t reply[netphys::WIRE_REPLY_BYTES];
		netphys::encodeReply(OUT_REDIRECT, gid, reply);
		peers.sendTo(p, reply, sizeof reply, t);
		std::fprintf(stderr,
		             "netphysd: node %llu REDIRECT zone=%u -> owner node %llu (not hosted here)\n",
		             (unsigned long long)nodeId,
		             zone,
		             (unsigned long long)lease->owner);
		return true;
	};

	// ---- resident-world per-tick state -------------------------------------------------------------
	// Per-island now (see the Island struct): committed authority inputs accumulate in island.pendingOps
	// between sim ticks (in the order they commit); each 64 Hz tick they are handed to that island's guest
	// IN FDB COMMIT ORDER, the guest steps its world once with contacts, and the resulting poses are
	// written back to the transforms + broadcast on the STATE feed. The authority (rebacApply, below) is
	// UNCHANGED -- a grab/throw/release only turns into a world op AFTER it commits, so the single-writer
	// authority still gates every input -- and it is already zone-parameterized, so it routes per island
	// by the datagram's zone with no change. netphys::encodeTransform is shared (pure, island-independent).

	// Stage E: construct + start one hot ghost's shadow world at genesis (the same content-addressed guest
	// as the owner, so a fresh shadow is bit-identical until the op-log diverges them). ghostPass then
	// replays the owner's op-log to catch the shadow up to the owner's current durable tick and hold it.
	auto bringUpGhost = [&](uint32_t z) {
		std::pair<std::map<uint32_t, Ghost>::iterator, bool> entry = ghosts.try_emplace(z, ioDriver, z, cubeCount);
		Ghost& ghost = entry.first->second;
		ghost.core.setWorldZone(z);
		ghost.core.setGuest(netphys::ByteView("mujoco-guest"),
		                    netphys::ByteView(guestSha.data(), guestSha.size()),
		                    (uint64_t)256 * 1024 * 1024,
		                    (uint64_t)8e9);
		FDBTransaction* t = freshTxn();
		FdbCTxn txn{ t };
		CTask<bool> begin = ghost.core.beginResidentWorld(txn);
		ghost.worldUp = runToCompletion(loop, epollFd, begin, false);
		fdb_transaction_destroy(t);
		ghost.shadowTick = 0;
		ghost.tLastChangeUs = ioDriver.now_us();
		std::fprintf(stderr,
		             "netphysd: node %llu GHOST shadowing neighbour island zone=%u %s (miss=%llums)\n",
		             (unsigned long long)nodeId,
		             z,
		             ghost.worldUp ? "UP -- lockstep replay of the owner op-log" : "FAILED to load",
		             (unsigned long long)ghostMissMs);
	};

	// Stage E: one pass over every hot ghost. Read the owner heartbeat (lease owner/epoch + durable tick),
	// replay the op-log up to that durable tick to hold lockstep, and watch for a missed beat on our OWN
	// monotonic clock. On a miss: a fenced claim (the epoch bump that CAS-rejects the old owner), step the
	// shadow over the detect gap with the standing holds, then adopt the shadow state in ONE fenced
	// checkpoint -- a sub-tick durable handoff with zero gap replay -- and promote the warm world to an
	// owned island. A false-positive miss costs only a correct, bit-identical handoff (the fence makes it
	// safe), so the threshold can be as tight as the infra allows.
	auto ghostPass = [&]() {
		std::vector<uint32_t> promoted;
		for (std::pair<const uint32_t, Ghost>& entry : ghosts) {
			Ghost& ghost = entry.second;
			if (!ghost.worldUp) {
				continue;
			}
			FDBTransaction* ht = freshTxn();
			FdbCTxn htx{ ht };
			CTask<Heartbeat> hbTask = readHeartbeat(htx, ghost.zone);
			Heartbeat hb = runToCompletion(loop, epollFd, hbTask, Heartbeat{});
			fdb_transaction_destroy(ht);
			uint64_t nowUs = ioDriver.now_us();
			// Arm / refresh the death-watch. No owner yet, or a seq (durable tick) advance, resets the timer.
			if (!hb.present || hb.owner == 0) {
				ghost.seen = false;
				ghost.tLastChangeUs = nowUs;
			} else if (!ghost.seen || hb.durableTick != ghost.lastSeq || hb.epoch != ghost.lastEpoch) {
				ghost.seen = true;
				ghost.lastSeq = hb.durableTick;
				ghost.lastEpoch = hb.epoch;
				ghost.tLastChangeUs = nowUs;
			}
			// Lockstep: replay the op-log up to (never past) the owner's committed durable tick. Staying AT
			// the durable tick is the production adaptation of ghost.py's real-time stepping -- the shadow
			// never speculates on inputs the owner has not yet committed, so it cannot diverge.
			bool faulted = false;
			while (ghost.shadowTick < hb.durableTick) {
				FDBTransaction* ot = freshTxn();
				FdbCTxn otx{ ot };
				CTask<std::optional<netphys::ByteString>> opTask = readOpLog(otx, ghost.zone, ghost.shadowTick);
				std::optional<netphys::ByteString> opraw =
				    runToCompletion(loop, epollFd, opTask, std::optional<netphys::ByteString>{});
				fdb_transaction_destroy(ot);
				std::vector<netphys::WorldOp> ops =
				    opraw.has_value() ? netphys::deserializeWorldOps(*opraw) : std::vector<netphys::WorldOp>{};
				uint64_t digest = 0;
				int awake = ghost.core.stepWorldTick(ops, ghost.poses, digest);
				if (awake < 0) {
					std::fprintf(
					    stderr, "netphysd: GHOST zone=%u shadow FAULTED during replay -- dropping\n", ghost.zone);
					ghost.worldUp = false;
					faulted = true;
					break;
				}
				ghost.shadowTick++;
				ghost.lastDigest = digest;
				netphys::replayHoldOps(ghost.held, ops);
			}
			if (faulted) {
				continue;
			}
			// Detection: an established owner whose seq has not advanced past the miss threshold is declared
			// dead. Only claim a zone a DIFFERENT node owns (the anti-affinity) and only once caught up.
			bool missed = ghost.seen && ghost.shadowTick >= hb.durableTick &&
			              (nowUs - ghost.tLastChangeUs) > ghostMissMs * 1000ull && hb.owner != nodeId;
			if (!missed) {
				continue;
			}
			uint64_t durableBefore = hb.durableTick;
			uint64_t tDetectUs = nowUs;
			FDBTransaction* ct = freshTxn();
			FdbCTxn ctx{ ct };
			CTask<netphys::ClaimResult> claimTask = netphys::leaseClaim(ctx, ghost.zone, nodeId, nowMs(), leaseTtlMs);
			netphys::ClaimResult claim = runToCompletion(loop, epollFd, claimTask, netphys::ClaimResult{});
			fdb_transaction_destroy(ct);
			uint64_t tClaimUs = ioDriver.now_us();
			if (!claim.claimed) {
				// The owner is still live (expiry not passed) or another standby won the claim race: no
				// takeover. Reset the watch and keep shadowing; the fence guarantees we never double-write.
				ghost.tLastChangeUs = ioDriver.now_us();
				continue;
			}
			// Step the shadow to the real-time-current tick over the detection gap, as the owner steps a tick
			// with no input: its holds age, and the guest dead-reckons each held hand. The owner is silent, so
			// no unseen input can exist -- this is bit-identical to the trajectory the owner would itself have
			// produced, which is why the one-shot adopt below is sound.
			uint64_t sinceBeatUs = tClaimUs > ghost.tLastChangeUs ? tClaimUs - ghost.tLastChangeUs : 0;
			uint64_t wantTick = durableBefore + sinceBeatUs / netphys::TICK_PERIOD_US;
			while (ghost.shadowTick < wantTick) {
				uint64_t digest = 0;
				int awake = ghost.core.stepWorldTick(netphys::islandTickOps(ghost.held, {}), ghost.poses, digest);
				if (awake < 0) {
					break;
				}
				ghost.shadowTick++;
				ghost.lastDigest = digest;
			}
			// Adopt in ONE fenced checkpoint: the shadow's cube transforms + digest, jumping the durable tick
			// straight to the shadow tick. Sole-writer-safe (the fence) + deterministic (the sim) == the
			// state at this tick equals the owner's per-tick commit chain would have produced.
			std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> stateWrites;
			for (netphys::CubePose const& pose : ghost.poses) {
				uint8_t tf[TF_LEN];
				netphys::encodeTransform(pose, tf);
				stateWrites.emplace_back(netphys::detail::authKey(TF_TAG, ghost.zone, pose.gid),
				                         netphys::ByteString((const char*)tf, TF_LEN));
			}
			stateWrites.emplace_back(netphys::detail::authKey(11, ghost.zone, 0),
			                         netphys::detail::valueU64(ghost.lastDigest));
			FDBTransaction* at = freshTxn();
			FdbCTxn atx{ at };
			CTask<int> adoptTask = netphys::leaseAdoptCheckpoint(
			    atx, ghost.zone, nodeId, claim.epoch, ghost.shadowTick, nowMs(), leaseTtlMs, stateWrites);
			int adopt = runToCompletion(loop, epollFd, adoptTask, (int)netphys::LEASE_CONFLICT);
			fdb_transaction_destroy(at);
			uint64_t tAdoptUs = ioDriver.now_us();
			if (adopt != netphys::LEASE_COMMITTED) {
				std::fprintf(stderr,
				             "netphysd: GHOST zone=%u adopt_checkpoint %s after claim -- dropping\n",
				             ghost.zone,
				             adopt == netphys::LEASE_FENCED ? "FENCED" : "CONFLICT");
				ghost.core.stopResidentWorld();
				ghost.worldUp = false;
				promoted.push_back(ghost.zone);
				continue;
			}
			// Promote: hand the warm world to a new owned island (no genesis replay). The sim loop steps and
			// renews it from here exactly as any claimed island, with the holds the shadow replayed, so a
			// grabbed cube stays held after the failover.
			Island& island = islandSlot(ghost.zone);
			island.core.attachWorld(ghost.core.detachWorld());
			island.worldUp = true;
			island.chain = netphys::IslandTickChain{ claim.epoch, ghost.shadowTick, std::nullopt };
			island.poses = ghost.poses;
			island.lastSimTickUs = ioDriver.now_us() - netphys::TICK_PERIOD_US;
			island.forceBroadcast = true;
			island.held = std::move(ghost.held);
			std::fprintf(stderr,
			             "netphysd: node %llu FAILOVER island zone=%u: owner missed beat; claimed epoch=%llu, "
			             "adopted shadow tick=%llu (durable was %llu, gap=%llu ticks, cold-replay avoided); "
			             "detect=%.2fms claim+adopt(handoff)=%.2fms freeze=0 ticks digest=%016llx\n",
			             (unsigned long long)nodeId,
			             ghost.zone,
			             (unsigned long long)claim.epoch,
			             (unsigned long long)ghost.shadowTick,
			             (unsigned long long)durableBefore,
			             (unsigned long long)(ghost.shadowTick - durableBefore),
			             (double)(tDetectUs - ghost.tLastChangeUs) / 1000.0,
			             (double)(tAdoptUs - tDetectUs) / 1000.0,
			             (unsigned long long)ghost.lastDigest);
			promoted.push_back(ghost.zone);
		}
		for (uint32_t z : promoted) {
			ghosts.erase(z);
		}
	};

	// Stage E: bring up the configured hot ghosts (neighbour islands). The ghost needs the lease fence to
	// claim, so it is meaningful only in lease mode; a ghost of a zone this node itself owns is skipped.
	if (leaseMode && !ghostZones.empty()) {
		for (uint32_t z : ghostZones) {
			if (islands.contains(z)) {
				std::fprintf(
				    stderr, "netphysd: NETPHYS_GHOST zone=%u is owned locally -- not ghosting own island\n", z);
				continue;
			}
			bringUpGhost(z);
		}
	} else if (!ghostZones.empty()) {
		std::fprintf(stderr,
		             "netphysd: NETPHYS_GHOST set but NETPHYSD_LEASE=0 -- ghosts need the lease fence; ignored\n");
	}

	std::fprintf(stderr,
	             "netphysd: serving WebTransport on udp 127.0.0.1:%u  islands=%zu  (fd %d)\n",
	             (unsigned)port,
	             islands.size(),
	             ioDriver.fd());
	int64_t deadline = runSeconds > 0 ? now + runSeconds : 0;
	uint8_t packet[2048];
	uint64_t served = 0, broadcasts = 0;
	while (!g_stop && (deadline == 0 || (int64_t)time(nullptr) < deadline)) {
		struct epoll_event events[8];
		// Stage C: renew held leases and pick up newly-idle/expired candidates on a wall-clock cadence,
		// independent of the 64 Hz tick. renew first (drop anything we were fenced out of), then claim (a
		// survivor takes over a dead peer's expired islands here).
		if (leaseMode && nowMs() - lastLeasePassMs >= leaseRenewMs) {
			leaseRenewPass();
			leaseClaimPass();
			if (mergeMode) {
				mergeSplitPass(); // Stage D: absorb predicted-colliding neighbours; release separated ones
			}
			lastLeasePassMs = nowMs();
		}
		// Stage E: step every hot ghost each loop turn (not on the slower lease cadence), so the shadow holds
		// lockstep with the owner's op-log and a missed beat is detected promptly.
		if (!ghosts.empty()) {
			ghostPass();
		}
		// Event-driven sleep: block until the next real event -- the next 64 Hz sim tick, or a peer's
		// fz_quic timer -- instead of spinning on a fixed poll. With idle sessions the loop sleeps until
		// the next tick (~0% CPU) rather than busy-waiting. PROD ONLY: the sim gate drives its own loop off
		// the injected clock, so determinism is untouched.
		uint64_t nowUs = ioDriver.now_us();
		// The loop wakes for the EARLIEST island's next tick (min over islands of lastSimTickUs + period),
		// capped at one period so an idle node still wakes each tick to service rotation/signals.
		uint64_t waitUs = netphys::TICK_PERIOD_US;
		for (std::pair<const uint32_t, Island>& entry : islands) {
			if (!entry.second.worldUp)
				continue;
			uint64_t nextTickUs = entry.second.lastSimTickUs + netphys::TICK_PERIOD_US;
			uint64_t islandWait = nextTickUs > nowUs ? nextTickUs - nowUs : 0;
			if (islandWait < waitUs)
				waitUs = islandWait;
		}
		waitUs = peers.untilNextWakeUs(nowUs, waitUs);
		int timeoutMs = (int)((waitUs + 999) / 1000); // round up; 0 only when a tick is due right now
		if (timeoutMs > 1000)
			timeoutMs = 1000; // cap so SIGHUP / cert rotation still gets serviced when fully idle
		if (leaseMode && timeoutMs > (int)leaseRenewMs)
			timeoutMs = (int)leaseRenewMs; // never sleep past the next renew, or a held lease could expire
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
			if (mintLeaves(ca, wall, CERT_SECONDS, certDir, cert)) {
				std::fprintf(stderr,
				             "netphysd: ROTATED leaf  %s -> %s  (live sessions=%zu kept, new peers use new leaf)\n",
				             oldHash.c_str(),
				             cert.hash.c_str(),
				             peers.size());
				if (leaseMode && !publishNodeEndpoint()) {
					endpointPublishPending = true;
					std::fprintf(stderr, "netphysd: routing endpoint refresh failed; will retry\n");
				}
			} else {
				std::fprintf(stderr, "netphysd: leaf rotation failed (keeping current)\n");
			}
		}
		if (leaseMode && endpointPublishPending && publishNodeEndpoint()) {
			endpointPublishPending = false;
		}
		// discovery endpoint: answer any pending GET with the CURRENT server-leaf hash. Behind a hosted HTTPS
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
				// read the request headers (blocking up to the timeout) so the peer's write completes. Stage F
				// gives the responder two routes: the default /cert-hash pin, and /owner?zone=N, which reads
				// the lease (the routing directory) and returns the OWNER node's endpoint so a client's first
				// connect -- or a reconnect after a redirect -- goes straight to the island's owner.
				char req[2048];
				ssize_t rd = recv(conn, req, sizeof req - 1, 0);
				std::string request(req, rd > 0 ? (size_t)rd : 0);
				std::string body;
				size_t ownerAt = request.find("/owner");
				size_t zoneAt = request.find("zone=");
				if (ownerAt != std::string::npos && zoneAt != std::string::npos) {
					uint32_t qzone = (uint32_t)strtoul(request.c_str() + zoneAt + 5, nullptr, 10);
					uint64_t owner = 0;
					uint64_t ownerEpoch = 0;
					std::string endpoint;
					if (leaseMode) {
						FDBTransaction* lt = freshTxn();
						FdbCTxn ltx{ lt };
						CTask<std::optional<netphys::keys::LeaseRecord>> lr = netphys::leaseRead(ltx, qzone);
						std::optional<netphys::keys::LeaseRecord> lease =
						    runToCompletion(loop, epollFd, lr, std::optional<netphys::keys::LeaseRecord>{});
						fdb_transaction_destroy(lt);
						if (lease.has_value() && lease->owner != 0) {
							owner = lease->owner;
							ownerEpoch = lease->epoch;
							FDBTransaction* et = freshTxn();
							FdbCTxn etx{ et };
							CTask<std::optional<netphys::ByteString>> er = netphys::nodeEndpointRead(etx, owner);
							std::optional<netphys::ByteString> ep =
							    runToCompletion(loop, epollFd, er, std::optional<netphys::ByteString>{});
							fdb_transaction_destroy(et);
							if (ep.has_value()) {
								endpoint = *ep;
							}
						}
					}
					char ob[256];
					int ol = snprintf(ob,
					                  sizeof ob,
					                  "{\"zone\":%u,\"owner\":%llu,\"epoch\":%llu,\"endpoint\":\"%s\"}",
					                  qzone,
					                  (unsigned long long)owner,
					                  (unsigned long long)ownerEpoch,
					                  endpoint.c_str());
					body = std::string(ob, (size_t)ol);
				} else {
					body = "{\"serverCertificateHashes\":[{\"algorithm\":\"sha-256\",\"value\":\"" + cert.hash +
					       "\"}],\"hash\":\"" + cert.hash + "\"}";
				}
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
		// drain inbound UDP: demux to the session for the sending address (create one on first contact).
		netphys::SessionCredentials credentials;
		credentials.certificatePem = cert.leaves.serverCertificate;
		credentials.keyPem = cert.leaves.serverKey;
		credentials.rootPem = cert.leaves.root;
		credentials.requireClientCertificate = requireClientCert != 0; // false => browsers (no client cert) OK
		for (int round = 0; round < 256; round++) {
			uint32_t fromIp = 0;
			uint16_t fromPort = 0;
			size_t n = ioDriver.udp_poll(&fromIp, &fromPort, packet, sizeof packet);
			if (n == 0)
				break;
			if (peers.receive(packet, n, fromIp, fromPort, credentials, t)) {
				std::fprintf(stderr,
				             "netphysd: new peer %u.%u.%u.%u:%u\n",
				             (fromIp >> 24) & 255,
				             (fromIp >> 16) & 255,
				             (fromIp >> 8) & 255,
				             fromIp & 255,
				             fromPort);
			}
		}
		// pump every session and free the closed ones, then serve any authority request / transform push
		// sitting on a session.
		peers.flush(t);
		size_t freedSessions = peers.reapClosed();
		if (freedSessions > 0)
			std::fprintf(stderr, "netphysd: freed %zu closed sessions (%zu live)\n", freedSessions, peers.size());
		if (peers.takeSessionsUp() > 0) {
			for (std::pair<const uint32_t, Island>& island : islands)
				island.second.forceBroadcast = true; // a session that came up gets every cube, at rest or not
		}
		for (netphys::SessionDatagram& datagram : netphys::coalescePushes(peers.takeDatagrams())) {
			netphys::SpaceSession& p = *datagram.session;
			const uint8_t* got = datagram.bytes.data();
			size_t n = datagram.bytes.size();
			if (n >= (size_t)netphys::WIRE_REQUEST_BYTES && n < (size_t)netphys::ENTITY_PACKET_BYTES) {
				uint8_t rawAction = got[0];
				uint32_t rzone = ((uint32_t)got[1] << 24) | ((uint32_t)got[2] << 16) | ((uint32_t)got[3] << 8) | got[4];
				uint32_t rgid = ((uint32_t)got[5] << 24) | ((uint32_t)got[6] << 16) | ((uint32_t)got[7] << 8) | got[8];
				uint32_t rplayer =
				    ((uint32_t)got[9] << 24) | ((uint32_t)got[10] << 16) | ((uint32_t)got[11] << 8) | got[12];
				// The datagram's zone selects the island. Stage F: a request for a zone this node does not
				// host is FORWARDED -- sendRedirect reads the lease and, if another node owns it, replies
				// OUT_REDIRECT so the client reconnects to that owner. rebacApply is zone-parameterized, so
				// an accepted request writes the right keyspace partition; the sim-side bookkeeping lives on
				// the island and is routed by this lookup.
				auto islandIt = islands.find(rzone);
				if (islandIt == islands.end()) {
					sendRedirect(p, rzone, rgid, t);
					continue;
				}
				Island& island = islandIt->second;
				int outcome;
				if (rawAction == 4) {
					// RESET (a netphysd-level opcode above the carved wire): clear holds/owner/clock + the
					// pushed transform on every cube, so both sessions see the world re-init.
					FDBTransaction* t2 = freshTxn();
					for (uint32_t g = 1; g <= island.cubeCount; g++) {
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(9, rzone, g).data(), 9);
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(4, rzone, g).data(), 9);
						fdb_transaction_clear(t2, (const uint8_t*)netphys::detail::authKey(5, rzone, g).data(), 9);
					}
					FdbCTxn tx{ t2 };
					CTask<netphys::Unit> c = tx.commit();
					runToCompletion(loop, epollFd, c, netphys::Unit{});
					fdb_transaction_destroy(t2);
					outcome = netphys::OUT_COMMITTED;
					island.authority.assign(island.authority.size(), netphys::CubeAuthority{});
					std::fprintf(stderr, "netphysd: RESET by player %u -> world re-init\n", rplayer);
				} else {
					FDBTransaction* t2 = freshTxn();
					FdbCTxn tx{ t2 };
					netphys::CubeAuthority committed;
					CTask<int> op = netphys::rebacApply(tx, rzone, rgid, rplayer, (int)rawAction, &committed);
					outcome = runToCompletion(loop, epollFd, op, (int)netphys::OUT_ERR);
					fdb_transaction_destroy(t2);
					if (outcome == netphys::OUT_COMMITTED && rgid >= 1 && rgid <= island.authority.size()) {
						island.authority[rgid - 1] = committed;
					}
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
						worldOp.p[0] = island.cubeCount;
						worldOp.p[1] = 0;
						island.held.clear();
						island.pendingOps.push_back(worldOp);
						break;
					case 0: // GRAB
					case 1: { // TAKE: begin velocity-limited hand tracking from the cube's current pose
						netphys::CubePose pose;
						if (rgid >= 1 && rgid <= island.poses.size()) {
							pose = island.poses[rgid - 1];
						}
						netphys::beginHold(island.held, rgid, rplayer, pose.pos, pose.quat);
						netphys::appendGrabOps(rgid, pose.pos, pose.quat, island.pendingOps);
						break;
					}
					case 3: // RELEASE: impart the throw velocity from the holder's recent hand motion
						island.pendingOps.push_back(netphys::releaseHold(island.held, rgid));
						break;
					default:
						break;
					}
				}
				uint8_t reply[netphys::WIRE_REPLY_BYTES];
				netphys::encodeReply((uint8_t)outcome, rgid, reply);
				peers.sendTo(p, reply, sizeof reply, t);
				if (outcome == netphys::OUT_COMMITTED && rawAction != 4 && rgid >= 1 && rgid <= island.poses.size()) {
					peers.publishPacket(cubeFrame(island, rgid - 1), t);
					broadcasts++;
				}
			} else if (n >= (size_t)netphys::ENTITY_PACKET_BYTES) {
				// A hand-pose push upstream from the holder: STATE-authority-check it, then (if committed)
				// feed it to the resident sim as a velocity-limited HOLD op -- the sim, not the client,
				// produces the authoritative cube transform, so a held cube can still COLLIDE with others.
				netphys::EntityPacket push;
				if (!netphys::decodeEntityPacket(got, push))
					continue;
				// The client echoes the island zone back in subIndex (we stamped it on the STATE feed). A
				// single-island node also accepts subIndex 0 (a client that never saw the field) by falling
				// back to its one island, so a one-world deploy is unchanged.
				auto islandIt = islands.find(push.subIndex);
				if (islandIt == islands.end()) {
					if (islands.size() == 1)
						islandIt = islands.begin();
					else {
						sendRedirect(p, push.subIndex, push.gid, t); // Stage F: forward a push for an island we lack
						continue;
					}
				}
				Island& island = islandIt->second;
				uint32_t gid = push.gid;
				if (gid < 1 || gid > island.cubeCount)
					continue; // bounds-check the wire gid: a malformed push must never reach the sim
				uint32_t player = push.classOwner & 0xffffff;
				FDBTransaction* t2 = freshTxn();
				FdbCTxn tx{ t2 };
				netphys::CubeAuthority committed;
				CTask<int> op =
				    netphys::rebacApply(tx, island.zone, gid, player, (int)netphys::ACTION_STATE, &committed);
				int outcome = runToCompletion(loop, epollFd, op, (int)netphys::OUT_ERR);
				fdb_transaction_destroy(t2);
				if (outcome == netphys::OUT_COMMITTED && gid <= island.authority.size()) {
					island.authority[gid - 1] = committed;
				}
				if (outcome == netphys::OUT_COMMITTED) {
					// The hand takes the push, and the guest takes it as the sample of the next tick. Between
					// samples the guest dead-reckons the hand as the page's model of it does, so the cube is held
					// authoritatively along the hand's path while the page pushes only when that model misses.
					netphys::moveHandToPush(island.held, push);
					netphys::appendPushOps(island.held, push, island.pendingOps);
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
		// THE RESIDENT SIM TICK (64 Hz), now PER ISLAND: step every island whose tick is due this loop turn.
		// Each island is an independent world (its own guest VM + its own keyspace partition by zone), so a
		// tick on one neither blocks nor perturbs another -- that is the Stage-B parallelism on one node.
		// Each island's step is deterministic, so a double-run of the same island yields a bit-identical
		// per-tick digest sequence (the determinism bar). The STATE feed carries every island's cubes to
		// every peer (the consistent union), each packet stamped with its island zone in subIndex.
		std::vector<uint32_t> fencedOut; // Stage C: zones fenced out this tick, erased after the loop
		for (std::pair<const uint32_t, Island>& islandEntry : islands) {
			Island& island = islandEntry.second;
			if (!(island.worldUp && t - island.lastSimTickUs >= netphys::TICK_PERIOD_US))
				continue;
			island.lastSimTickUs = t;
			// An attempt the chain still holds goes again before the world steps.
			if (leaseMode && !island.chain.stepsWorld()) {
				int outcome = commitStagedTick(island);
				if (outcome == netphys::LEASE_FENCED) {
					fencedOut.push_back(island.zone);
				}
				if (outcome != netphys::LEASE_COMMITTED) {
					continue;
				}
			}
			// The tick feeds the guest the committed grab, push, throw, release and reset ops in commit order; the
			// guest dead-reckons each held hand between its samples, so a hold needs no op of its own.
			// A hold with no accepted push and no GRAB for HOLD_LEASE_TICKS lapses: the node clears it and drops
			// the cube. After a conflict or an error the hold stays, and the next tick tries again.
			for (uint32_t gid : netphys::lapsedHolds(island.held)) {
				FDBTransaction* lapseTransaction = freshTxn();
				FdbCTxn lapseTxn{ lapseTransaction };
				netphys::CubeAuthority committed;
				CTask<int> release =
				    netphys::releaseLapsedHold(lapseTxn, island.zone, gid, island.held.at(gid).player, &committed);
				int outcome = runToCompletion(loop, epollFd, release, (int)netphys::OUT_ERR);
				fdb_transaction_destroy(lapseTransaction);
				switch (outcome) {
				case netphys::OUT_COMMITTED:
					if (gid >= 1 && gid <= island.authority.size()) {
						island.authority[gid - 1] = committed;
					}
					island.pendingOps.push_back(netphys::dropHold(island.held, gid));
					break;
				case netphys::OUT_DENIED: // the hold row has moved on, so there is nothing to clear
					island.pendingOps.push_back(netphys::dropHold(island.held, gid));
					break;
				default:
					break;
				}
			}
			std::vector<netphys::WorldOp> tickOps = netphys::islandTickOps(island.held, island.pendingOps);
			uint64_t digest = 0;
			island.prevPoses = island.poses; // Stage D: keep last tick's poses for the merge velocity finite-diff
			int awake = island.core.stepWorldTick(tickOps, island.poses, digest);
			bool reset = std::any_of(tickOps.begin(), tickOps.end(), [](netphys::WorldOp const& p_op) {
				return p_op.opcode == netphys::WORLD_RESET;
			});
			if (reset) {
				island.prevPoses = island.poses; // a RESET puts every cube down at rest, so no motion over this tick
			}
			island.pendingOps.clear();
			if (awake < 0) {
				std::fprintf(
				    stderr, "netphysd: island zone=%u resident world FAULTED/exited -- stopping\n", island.zone);
				island.worldUp = false;
			} else {
				island.simTicks++;
				// Stage B: decode the guest's union-find island membership from the wire every tick. The guest
				// packs its deterministic representative (min body index) into CubePose.flags >> 8, so group
				// the gids by that key. This rep -> [gids] map is the documented wire contract (NetphysCore.h)
				// the Stage C lease + Stage D merge logic reads; here it drives the per-component view.
				island.repMembers.clear();
				for (netphys::CubePose const& pose : island.poses)
					island.repMembers[pose.flags >> 8].push_back(pose.gid);
				// This tick's state writes: each awake cube's transform plus the world digest. Asleep cubes
				// keep their last transform, so they are skipped unless a late joiner forced a full snapshot.
				std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> stateWrites;
				for (netphys::CubePose const& pose : island.poses) {
					if ((pose.flags & 1u) && !island.forceBroadcast)
						continue; // asleep cube: its transform is unchanged, skip the write
					uint8_t tf[TF_LEN];
					netphys::encodeTransform(pose, tf);
					if (g_positionalKeys) {
						// The Morton code from the SAME int64 micrometre value encodeTransform stores, so the
						// code and the stored pose never disagree (and it is deterministic across nodes).
						int64_t um[3];
						for (int a = 0; a < 3; a++) {
							um[a] = netphys::positionMicrometres(pose.pos[a]);
						}
						uint32_t code = netphys::keys::positional::codeOfPosUm(um[0], um[1], um[2]);
						stateWrites.emplace_back(netphys::keys::posAuthKey(TF_TAG, island.zone, code, pose.gid),
						                         netphys::ByteString((const char*)tf, TF_LEN));
						stateWrites.emplace_back(
						    netphys::detail::authKey(netphys::keys::TF_PTR_TAG, island.zone, pose.gid),
						    netphys::detail::valueU32(code));
					} else {
						stateWrites.emplace_back(netphys::detail::authKey(TF_TAG, island.zone, pose.gid),
						                         netphys::ByteString((const char*)tf, TF_LEN));
					}
				}
				stateWrites.emplace_back(netphys::detail::authKey(11, island.zone, 0),
				                         netphys::detail::valueU64(digest));

				// Stage E: fold this tick's exact WorldOp sequence into the SAME fenced commit, keyed by the
				// tick it advances FROM (chain.tick -> chain.tick+1). A hot ghost replays it to shadow the
				// island bit-identically. Bounded: clear the entry one window behind, so the log never grows
				// past the ghost's worst-case lag. Off unless NETPHYS_GHOST_OPLOG=1, so Stage C/D is unchanged.
				if (leaseMode && ghostOpLog) {
					stateWrites.emplace_back(netphys::detail::authKey(netphys::keys::GHOST_OPS_TAG,
					                                                  island.zone,
					                                                  (uint32_t)island.chain.tick),
					                         netphys::serializeWorldOps(tickOps));
					if (island.chain.tick >= ghostOpWindow) {
						stateWrites.emplace_back(
						    netphys::detail::authKey(netphys::keys::GHOST_OPS_TAG,
						                             island.zone,
						                             (uint32_t)(island.chain.tick - ghostOpWindow)),
						    std::nullopt);
					}
				}

				if (leaseMode) {
					island.chain.stage(std::move(stateWrites));
					int outcome = commitStagedTick(island);
					if (outcome == netphys::LEASE_FENCED) {
						fencedOut.push_back(island.zone);
					}
					if (outcome != netphys::LEASE_COMMITTED) {
						continue; // broadcast only a committed tick; a LEASE_CONFLICT sends this attempt again
					}
				} else {
					FDBTransaction* t3 = freshTxn();
					for (std::pair<netphys::ByteString, std::optional<netphys::ByteString>> const& write :
					     stateWrites) {
						if (write.second.has_value()) {
							fdb_transaction_set(t3,
							                    (const uint8_t*)write.first.data(),
							                    (int)write.first.size(),
							                    (const uint8_t*)write.second->data(),
							                    (int)write.second->size());
						}
					}
					FdbCTxn tx{ t3 };
					CTask<netphys::Unit> c = tx.commit();
					runToCompletion(loop, epollFd, c, netphys::Unit{});
					fdb_transaction_destroy(t3);
				}
				if (!peers.empty()) {
					for (size_t index = 0; index < island.poses.size(); index++) {
						if ((island.poses[index].flags & 1u) && !island.forceBroadcast)
							continue; // asleep cube: nothing new to push this tick
						peers.publishPacket(cubeFrame(island, index), t);
						broadcasts++;
					}
				}
				island.forceBroadcast = false; // a late joiner's full snapshot has now gone out
				peers.beatIsland(
				    netphys::islandHeartbeat(island.zone, nodeId, leaseMode ? &island.chain : nullptr, island.simTicks),
				    island.heartbeatSentUs,
				    t);
				// Prod log hygiene: near-silent when idle. Verbose per-tick only under NETPHYSD_DEBUG;
				// otherwise log a single line only when the awake-cube count CHANGES (world woke / settled).
				if (debugLog) {
					if ((island.simTicks % 64) == 0) {
						std::fprintf(
						    stderr,
						    "netphysd: island zone=%u sim tick %llu  awake=%d  components=%zu  digest=%016llx\n",
						    island.zone,
						    (unsigned long long)island.simTicks,
						    awake,
						    island.repMembers.size(),
						    (unsigned long long)digest);
					}
				} else if (awake != island.loggedAwake) {
					island.loggedAwake = awake;
					std::fprintf(stderr,
					             "netphysd: island zone=%u %s  awake=%d  (tick %llu, digest %016llx)\n",
					             island.zone,
					             awake > 0 ? "active" : "settled",
					             awake,
					             (unsigned long long)island.simTicks,
					             (unsigned long long)digest);
				}
			}
		}
		// Stage C: erase islands fenced out mid-tick (deferred: the loop above must not erase from
		// `islands` while iterating it). Their worlds were already stopped at the fence rejection.
		for (uint32_t fencedZone : fencedOut)
			islands.erase(fencedZone);
	}
	for (std::pair<const uint32_t, Island>& islandEntry : islands)
		if (islandEntry.second.worldUp)
			islandEntry.second.core.stopResidentWorld();
	for (std::pair<const uint32_t, Ghost>& ghostEntry : ghosts)
		if (ghostEntry.second.worldUp)
			ghostEntry.second.core.stopResidentWorld();

	std::fprintf(stderr,
	             "netphysd: shutting down (served=%llu broadcasts=%llu peers=%zu)\n",
	             (unsigned long long)served,
	             (unsigned long long)broadcasts,
	             peers.size());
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
