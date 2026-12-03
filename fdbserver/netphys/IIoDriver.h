/*
 * IIoDriver.h — Plan I Stage 1 seam B: the async-IO / time / entropy driver libnetphys runs behind.
 *
 * The browser edge of netphysd is a sans-io QUIC/WebTransport core (`fz_quic` = picoquic + picotls on
 * mbedTLS: "no sockets, no threads, no clock of its own"). libnetphys drives it, but must name no
 * socket, clock, thread or RNG of its own -- all of that is this interface. Unlike the transaction
 * seam, every method here is SYNCHRONOUS and POD-typed (no awaitable, no Flow type), so IIoDriver is a
 * plain pure-virtual class: one small vtable, provably flow-free by its signatures alone.
 *
 * The four methods map 1:1 onto how libnetphys pumps `fz_quic`'s six sans-io calls
 * (contrib/fz/src/transport/fz_quic.h). Signatures mirror the fz_quic C ABI so the adapters are thin:
 *
 *   IIoDriver                         drives fz_quic                              args line up as
 *   ---------                         --------------                              --------------------
 *   now_us()                   ->     the p_now_us arg of fz_quic_incoming /      a monotonic clock in
 *                                     _prepare / _next_wake / _new / _connect     microseconds
 *   entropy_feed(bytes,n)      ->     fz_entropy_feed (TLS CSPRNG seed; see        the force-host +
 *                                     the fz_entropy_force_host/_pool_left init)  pool top-up dance
 *   udp_poll(&ip,&port,buf,cap)->     SOURCE for fz_quic_incoming(buf,n,          non-blocking; returns
 *                                       from_ip,from_port, to_*, now_us)          0 when no packet
 *   udp_send(ip,port,buf,n)    ->     SINK for fz_quic_prepare(now_us,out,cap,    one prepared datagram
 *                                       &n,&to_ip,&to_port) -> send it            to a peer
 *
 * The remaining three fz_quic calls are pure app-layer (no IO) and stay inside libnetphys:
 *   fz_quic_session (WT up?), fz_quic_send_datagram (STATE out), fz_quic_take_datagram (req in),
 *   plus fz_quic_next_wake(now_us) -> the timer the OUTER loop blocks on.
 *
 * LOOP OWNERSHIP. IIoDriver provides primitives; the OUTER event loop lives in each DRIVER, not in
 * libnetphys. libnetphys exposes a sans-io step the driver pumps (see NetphysCore::stepEdge):
 *   recvfrom-equiv (udp_poll) -> fz_quic_incoming -> take_datagram -> app/authority -> send_datagram
 *   -> fz_quic_prepare -> udp_send, then next_wake -> the deadline the loop sleeps until.
 * Two drivers implement IIoDriver + own their loop:
 *   - gate (Sim2):  wraps a Flow `IUDPSocket` (reuse FlowQuicUdp.cpp sendTo/receiveFrom), now_us from
 *                   the sim logical clock, entropy from `deterministicRandom()`. Bit-identical under
 *                   BUGGIFY. The loop is the workload's co_await pump (drain-into-queue per round).
 *   - prod (POSIX): socket/bind/recvfrom/sendto on :7443, now_us from clock_gettime(CLOCK_MONOTONIC),
 *                   entropy from getrandom. The loop is the single-threaded epoll in netphysd_main.cpp.
 */
#ifndef FDBSERVER_NETPHYS_IIODRIVER_H
#define FDBSERVER_NETPHYS_IIODRIVER_H
#pragma once

#include <cstddef>
#include <cstdint>

namespace netphys {

class IIoDriver {
public:
	virtual ~IIoDriver() = default;

	// Monotonic microseconds. The ONLY clock libnetphys sees; feeds every fz_quic now_us arg. Gate:
	// sim logical-us (reproducible per seed). Prod: clock_gettime(CLOCK_MONOTONIC) scaled to us.
	virtual uint64_t now_us() = 0;

	// Seed the fz TLS entropy pool. Called at init until fz_entropy_pool_left() is topped up, matching
	// HidamaWt::feedEntropy. Gate: bytes from deterministicRandom(). Prod: bytes from getrandom().
	virtual void entropy_feed(const uint8_t* p_bytes, size_t p_count) = 0;

	// The entropy SOURCE for the guest's getrandom() syscall (the carved FlowRV Linux bridge, FlowRV.h).
	// Fills p_count bytes. Distinct from entropy_feed (which PUSHES seed into fz's TLS pool); this PULLS
	// bytes for the guest. Gate: a seeded deterministicRandom() stream, so the physics run is fork-free
	// and double-run bit-identical per seed. Prod: getrandom(). The guest's clock comes from now_us().
	virtual void random_fill(uint8_t* r_buf, size_t p_count) = 0;

	// Non-blocking receive of one inbound UDP datagram. Returns byte count written to r_buf (<= p_cap)
	// and fills *r_from_ip / *r_from_port (host order, IPv4). Returns 0 when nothing is ready. Its
	// output feeds fz_quic_incoming for the peer that (ip,port) demuxes to.
	virtual size_t udp_poll(uint32_t* r_from_ip, uint16_t* r_from_port, uint8_t* r_buf, size_t p_cap) = 0;

	// Send one outbound UDP datagram (the bytes fz_quic_prepare produced) to (p_ip,p_port), host order.
	virtual void udp_send(uint32_t p_ip, uint16_t p_port, const uint8_t* p_bytes, size_t p_count) = 0;
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_IIODRIVER_H
