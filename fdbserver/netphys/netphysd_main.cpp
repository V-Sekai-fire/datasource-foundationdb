/*
 * netphysd_main.cpp — Plan I Stage 1: the sealed sidecar binary's own `main` (skeleton).
 *
 * netphysd links ONLY libnetphys + libfdb_c + fz -- nothing from fdbserver internals, no flow, no
 * Net2. It terminates WebTransport for browsers (fz_quic over a plain POSIX UDP socket on :7443),
 * runs the MuJoCo world at a fixed 64 Hz, and routes authority through libfdb_c serializable
 * transactions to a co-located FDB cluster over loopback TCP. This file holds the two PROD adapters
 * (seam A over libfdb_c, seam B over POSIX UDP) and the single-threaded epoll loop.
 *
 * STATUS: SKELETON. `main` is a stub so the target links a binary once the box frees; the adapter
 * bodies + the loop fill in mechanically against the seam contracts. Not compiled yet (Stage 1).
 *
 * Event loop (Plan I Stage 1): single-threaded epoll over
 *   { the UDP fd (per-peer (ip,port)->fz_quic* demux),
 *     the libfdb_c completion eventfd (fdb_future_set_callback -> resume the commit coroutine),
 *     timers = min(fz_quic next_wake across peers, the 64 Hz tick) }.
 */

// #include "foundationdb/fdb_c.h"              // the ONLY FDB surface: the client lib
#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
// #include "fdbserver/netphys/NetphysCore.h"   // instantiated NetphysCore<FdbCTxn, PosixUdpDriver>

#include <cstdint>
#include <cstdio>

namespace {

// ---- seam B (prod): POSIX UDP + monotonic clock + getrandom entropy ----------------------------
// class PosixUdpDriver final : public netphys::IIoDriver {
//   int fd = -1;                       // socket(AF_INET, SOCK_DGRAM) bound to :7443, non-blocking
//   uint64_t now_us() override;        // clock_gettime(CLOCK_MONOTONIC) -> us
//   void entropy_feed(const uint8_t*, size_t) override; // bytes from getrandom(), topped to pool
//   size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override; // recvfrom, MSG_DONTWAIT
//   void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override; // sendto
// };

// ---- seam A (prod): a libfdb_c transaction satisfying the NetphysTxn concept --------------------
// Each get()/getRange()/commit()/onError() returns a small coroutine awaitable that suspends on an
// FDBFuture* and resumes from fdb_future_set_callback (posted to the loop's eventfd). A failed future
// throws netphys::TxnError{ fdb_future_get_error(f) } so the guarded-commit contract can branch 1020.
// class FdbCTxn {
//   FDBTransaction* tr = nullptr;
//   /* awaitable<std::optional<netphys::ByteString>> */ get(netphys::ByteView key);        // snapshot=0
//   /* awaitable<netphys::RangeResult> */ getRange(netphys::ByteView b, netphys::ByteView e, int lim);
//   void set(netphys::ByteView, netphys::ByteView);
//   void clear(netphys::ByteView);
//   /* awaitable<void> */ commit();
//   /* awaitable<void> */ onError(int code);  // fdb_transaction_on_error; caller keeps 1020 away
//   void reset();                             // fdb_transaction_reset
// };

} // namespace

int main(int argc, char** argv) {
	(void)argc;
	(void)argv;
	// TODO Stage 5: fdb_select_api_version(800); fdb_setup_network(); start fdb_run_network() thread;
	//               bind UDP :7443; build NetphysCore<FdbCTxn, PosixUdpDriver>; run the epoll loop.
	std::fprintf(stderr, "netphysd: Stage 1 skeleton (not yet implemented)\n");
	return 0;
}
