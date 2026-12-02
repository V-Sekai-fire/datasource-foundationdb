/*
 * FlowQuicUdp.cpp — RFD66606-5018 increment 1: drive the sans-io fz_quic core over a REAL Net2/Sim2
 * `IUDPSocket`, instead of HidamaWt's in-process datagram shuffle. This is the transport foundation the
 * HTTP/3 request path (static-file GET + WebTransport datagrams) sits on: fz_quic is sans-io, so the same
 * engine that HidamaWt proved under Sim2 now pumps a real socket. Because `IUDPSocket` is an INetwork
 * abstraction, this one driver runs deterministically under BUGGIFY (Sim2 provides the socket) and on a
 * real UDP socket under Net2 — the seam the edge-transport design calls for.
 *
 * Increment 1 scope: stand up a QUIC+mTLS connection and a WebTransport session between two endpoints
 * over loopback IUDPSockets, round-trip one datagram, and assert the session came up. Crypto is the
 * deterministic HidamaWt setup (fixed logical clock + sim-RNG entropy) so the path is BUGGIFY-provable;
 * a Net2 production edge swaps in real time/entropy, the driver is unchanged.
 */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "flow/IUDPSocket.h"
#include "flow/Trace.h"
extern "C" {
#include "fz_ca.h"
#include "fz_quic.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

namespace {
const uint32_t LOOPBACK_IP = 0x7f000001;
struct Pem {
	char root[4096], sCert[4096], sKey[4096], cCert[4096], cKey[4096];
};
} // namespace

struct FlowQuicUdpWorkload : TestWorkload {
	static constexpr auto NAME = "FlowQuicUdp";
	bool verified = false;
	bool sessionUp = false;
	bool echoed = false;

	FlowQuicUdpWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {}

	Future<Void> start(Database const& cx) override { return clientId == 0 ? _run(this) : Void(); }
	Future<bool> check(Database const& cx) override {
		(void)cx;
		return clientId != 0 || verified;
	}
	void getMetrics(std::vector<PerfMetric>&) override {}

	static void feedEntropy() {
		while (fz_entropy_pool_left() < 4096) {
			uint32_t v = deterministicRandom()->randomUInt32();
			if (fz_entropy_feed((const unsigned char*)&v, 4) != 0)
				break;
		}
	}

	// Drain fz_quic's outgoing datagrams for one engine and send them to the peer over the socket.
	static Future<Void> drainOutgoing(fz_quic* q, Reference<IUDPSocket> sock, NetworkAddress peer, uint64_t t) {
		uint8_t dg[1600];
		size_t count = 0;
		uint32_t toip;
		uint16_t toport;
		for (int k = 0; k < 32; k++) {
			fz_quic_prepare(q, t, dg, sizeof dg, &count, &toip, &toport);
			if (!count)
				break;
			co_await sock->sendTo(dg, dg + count, peer); // real datagram out (Net2) / sim datagram (Sim2)
		}
		co_return;
	}

	// Receive-and-feed loop: every datagram the socket delivers is pushed into the sans-io engine. Runs
	// until cancelled. fromip/toip are the fz_quic routing coordinates (loopback here).
	static Future<Void> receiveLoop(FlowQuicUdpWorkload* self,
	                                Reference<IUDPSocket> sock,
	                                fz_quic* engine,
	                                uint16_t selfPort,
	                                uint16_t peerPort) {
		std::vector<uint8_t> buf(IUDPSocket::MAX_PACKET_SIZE);
		while (true) {
			NetworkAddress sender;
			int n = co_await sock->receiveFrom(&buf[0], &buf[0] + buf.size(), &sender);
			if (n <= 0)
				continue;
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			fz_quic_incoming(engine, &buf[0], (size_t)n, LOOPBACK_IP, peerPort, LOOPBACK_IP, selfPort, t);
		}
	}

	static Future<Void> _run(FlowQuicUdpWorkload* self) {
		const int64_t SIM_TIME = 1700000000;
		fz_set_fixed_time(SIM_TIME);
		fz_entropy_force_host(1);
		feedEntropy();
		ASSERT(fz_crypto_init() == 0);

		fz_ca* ca = fz_ca_new(SIM_TIME - 3600, 86400);
		ASSERT(ca != nullptr);
		std::unique_ptr<Pem> b = std::make_unique<Pem>();
		ASSERT(fz_ca_root_pem(ca, b->root, sizeof b->root) >= 0);
		{
			char csr[4096];
			fz_key* sk = fz_key_new();
			ASSERT(sk != nullptr);
			ASSERT(fz_key_csr_pem(sk, "server.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(sk, b->sKey, sizeof b->sKey) >= 0);
			ASSERT(
			    fz_ca_issue(
			        ca, csr, "server.zone.fabric.internal", SIM_TIME - 60, FZ_MAX_SECONDS, b->sCert, sizeof b->sCert) >=
			    0);
			fz_key_free(sk);
			fz_key* ck = fz_key_new();
			ASSERT(ck != nullptr);
			ASSERT(fz_key_csr_pem(ck, "client.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(ck, b->cKey, sizeof b->cKey) >= 0);
			ASSERT(
			    fz_ca_issue(
			        ca, csr, "client.zone.fabric.internal", SIM_TIME - 60, FZ_MAX_SECONDS, b->cCert, sizeof b->cCert) >=
			    0);
			fz_key_free(ck);
		}

		// Two bound loopback sockets: the server listens, the client speaks to it. Ports from the sim's
		// deterministic RNG so concurrent test machines don't collide.
		uint16_t serverPort = (uint16_t)deterministicRandom()->randomInt(5000, 6000);
		uint16_t clientPort = (uint16_t)(serverPort + 1);
		NetworkAddress serverAddr(g_network->getLocalAddress().ip, serverPort, true, false);
		NetworkAddress clientAddr(g_network->getLocalAddress().ip, clientPort, true, false);
		Reference<IUDPSocket> serverSock = co_await INetworkConnections::net()->createUDPSocket(serverAddr.isV6());
		serverSock->bind(serverAddr);
		Reference<IUDPSocket> clientSock = co_await INetworkConnections::net()->createUDPSocket(clientAddr.isV6());
		clientSock->bind(clientAddr);

		uint64_t t0 = (uint64_t)(g_network->now() * 1e6);
		fz_quic* server = fz_quic_new(1, b->sCert, b->sKey, b->root, t0);
		fz_quic* client = fz_quic_new(0, b->cCert, b->cKey, b->root, t0);
		ASSERT(server && client);
		fz_quic_connect(client, LOOPBACK_IP, serverPort, "server.zone.fabric.internal", t0);

		// Receive loops run concurrently with the drive loop; we cancel them when done.
		Future<Void> rx = receiveLoop(self, serverSock, server, serverPort, clientPort) &&
		                  receiveLoop(self, clientSock, client, clientPort, serverPort);

		// Drive: feed entropy, drain both engines to their sockets, let sim/real time pass, check session.
		int round = 0;
		for (; round < 2000; round++) {
			feedEntropy();
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			co_await drainOutgoing(client, clientSock, serverAddr, t);
			co_await drainOutgoing(server, serverSock, clientAddr, t);
			if (fz_quic_session(client) == FZ_WT_UP && fz_quic_session(server) == FZ_WT_UP)
				break;
			co_await delay(0.001); // advance sim time (Sim2) / yield (Net2) between pump rounds
		}
		self->sessionUp = (fz_quic_session(client) == FZ_WT_UP && fz_quic_session(server) == FZ_WT_UP);
		ASSERT(self->sessionUp);
		TraceEvent("FlowQuicUdpSessionUp").detail("Rounds", round);

		// Round-trip one WebTransport datagram client -> server.
		const uint8_t ping[4] = { 0xBE, 0xEF, 0x00, 0x01 };
		fz_quic_send_datagram(client, ping, sizeof ping);
		uint8_t got[1600];
		for (int r = 0; r < 2000 && !self->echoed; r++) {
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			co_await drainOutgoing(client, clientSock, serverAddr, t);
			co_await drainOutgoing(server, serverSock, clientAddr, t);
			size_t n = fz_quic_take_datagram(server, got, sizeof got);
			if (n == sizeof ping && got[0] == 0xBE && got[1] == 0xEF)
				self->echoed = true;
			if (!self->echoed)
				co_await delay(0.001);
		}
		TraceEvent("FlowQuicUdpResult").detail("SessionUp", self->sessionUp).detail("Echoed", self->echoed);
		ASSERT(self->echoed);

		rx.cancel();
		fz_quic_free(client);
		fz_quic_free(server);
		fz_ca_free(ca);
		serverSock->close();
		clientSock->close();
		self->verified = true;
		co_return;
	}
};

WorkloadFactory<FlowQuicUdpWorkload> FlowQuicUdpWorkloadFactory(UntrustedMode::False);
