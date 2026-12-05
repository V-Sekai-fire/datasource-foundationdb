/*
 * NetphysFlowEdgeProof.cpp — the gate for netphysd_flow's UDP edge (NetphysFlowEdge.h): no bufferbloat.
 *
 * A cube's state is latest-wins, so a state that waits behind a full socket must be replaced by the newer one,
 * not queued after it. The edge runs on Net2 over a socket whose sends this program holds. One send is held in
 * flight, then a burst of BURST states for one cube is published. When the socket drains, the client must get at
 * most one state of that cube, and it must be the newest. A reply held longer than the client's reply timeout
 * (REPLY_LIFETIME_US) must not go at all. A FIFO between the feed and the socket fails both.
 *
 * The client is a real fz session, because only a session that is up gets states and only the client can read
 * them. It needs no cluster and no network: the held socket carries the server's packets to it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "flow/Platform.h"
#include "flow/flow.h"

#include "NetphysFlowEdge.h"
#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysWire.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

extern "C" void fz_set_fixed_time(int64_t when);

namespace {

using netphys_flow::nowUs;
using netphys_flow::UdpEdge;

constexpr uint32_t SERVER_IP = 0x7f000001;
constexpr uint16_t SERVER_PORT = 7443;
constexpr uint32_t CLIENT_IP = 0x7f000002;
constexpr uint16_t CLIENT_PORT = 50001;
constexpr uint32_t ZONE = 1;
constexpr uint32_t BURST_GID = 7;
constexpr uint32_t HELD_GID = 99;
constexpr uint64_t BURST = 8;
constexpr size_t REPLY_BYTES = 40;

// A UDP socket whose sends this program completes. While it is held, the first send waits in flight and the
// edge may not start another; a send that is not held completes at once. Every completed send is on the wire.
struct HeldSocket final : IUDPSocket, ReferenceCounted<HeldSocket> {
	struct Packet {
		std::vector<uint8_t> bytes;
	};
	bool held = false;
	bool sendInFlight = false;
	int sendsStartedWhileInFlight = 0;
	std::vector<uint8_t> inFlightBytes;
	Promise<int> inFlight;
	std::vector<Packet> wire;

	void addref() override { ReferenceCounted<HeldSocket>::addref(); }
	void delref() override { ReferenceCounted<HeldSocket>::delref(); }
	void close() override {}
	Future<int> send(uint8_t const* p_begin, uint8_t const* p_end) override { return sendTo(p_begin, p_end, {}); }
	Future<int> sendTo(uint8_t const* p_begin, uint8_t const* p_end, NetworkAddress const&) override {
		if (sendInFlight) {
			sendsStartedWhileInFlight++;
		}
		if (!held) {
			wire.push_back(Packet{ std::vector<uint8_t>(p_begin, p_end) });
			return (int)(p_end - p_begin);
		}
		sendInFlight = true;
		inFlightBytes.assign(p_begin, p_end);
		inFlight = Promise<int>();
		return inFlight.getFuture();
	}
	void release() {
		held = false;
		if (sendInFlight) {
			sendInFlight = false;
			wire.push_back(Packet{ inFlightBytes });
			inFlight.send((int)inFlightBytes.size());
		}
	}
	Future<int> receive(uint8_t*, uint8_t*) override { return Never(); }
	Future<int> receiveFrom(uint8_t*, uint8_t*, NetworkAddress*) override { return Never(); }
	void bind(NetworkAddress const&) override {}
	UID getDebugID() const override { return UID(); }
	NetworkAddress localAddress() const override { return NetworkAddress(SERVER_IP, SERVER_PORT); }
	boost::asio::ip::udp::socket::native_handle_type native_handle() override { return -1; }
};

struct ClientView {
	std::vector<uint64_t> burstClocks; // the clock of every state of BURST_GID it took, in order
	size_t replies = 0;
};

void collect(void* p_view, const uint8_t* p_bytes, size_t p_count) {
	ClientView* view = static_cast<ClientView*>(p_view);
	if (p_count == REPLY_BYTES) {
		view->replies++;
		return;
	}
	netphys::EntityPacket packet;
	if (p_count == (size_t)netphys::ENTITY_PACKET_BYTES && netphys::decodeEntityPacket(p_bytes, packet) &&
	    packet.gid == BURST_GID) {
		view->burstClocks.push_back(packet.hlc);
	}
}

netphys::EntityPacket cubeState(uint32_t p_gid, uint64_t p_clock) {
	netphys::EntityPacket packet;
	packet.gid = p_gid;
	packet.classOwner = (uint32_t)netphys::CLASS_PROP << 24;
	packet.subIndex = ZONE;
	packet.hlc = p_clock;
	return packet;
}

// What reached the wire goes to the client; what the client sends back goes to the feed, which is served as
// netphysd_flow serves it after a datagram.
void exchange(HeldSocket& r_socket,
              fz_quic* p_client,
              netphys::SpaceFeed& r_feed,
              netphys::SessionCredentials const& p_credentials) {
	std::vector<HeldSocket::Packet> wire;
	wire.swap(r_socket.wire);
	for (HeldSocket::Packet const& packet : wire) {
		fz_quic_incoming(p_client,
		                 packet.bytes.data(),
		                 packet.bytes.size(),
		                 SERVER_IP,
		                 SERVER_PORT,
		                 CLIENT_IP,
		                 CLIENT_PORT,
		                 nowUs());
	}
	uint8_t buffer[2048];
	for (int round = 0; round < 64; round++) {
		size_t count = 0;
		uint32_t toIp = 0;
		uint16_t toPort = 0;
		fz_quic_prepare(p_client, nowUs(), buffer, sizeof buffer, &count, &toIp, &toPort);
		if (count == 0) {
			break;
		}
		r_feed.receive(buffer, count, CLIENT_IP, CLIENT_PORT, p_credentials, nowUs());
	}
	r_feed.flush(nowUs());
	r_feed.reapClosed();
	r_feed.takeDatagrams();
}

// Turns of the edge and the client until the wire has been quiet for a while.
Future<Void> settle(Reference<HeldSocket> p_socket,
                    fz_quic* p_client,
                    netphys::SpaceFeed* p_feed,
                    netphys::SessionCredentials p_credentials) {
	int quiet = 0;
	for (int turn = 0; turn < 2000 && quiet < 20; turn++) {
		co_await delay(0.002);
		quiet = p_socket->wire.empty() ? quiet + 1 : 0;
		exchange(*p_socket, p_client, *p_feed, p_credentials);
	}
}

int g_failures = 0;

void report(bool p_passed, const char* p_check, std::string const& p_detail) {
	std::printf("netphys_flow_edge_proof: %s  %s: %s\n", p_passed ? "OK  " : "FAIL", p_check, p_detail.c_str());
	if (!p_passed) {
		g_failures++;
	}
}

Future<Void> prove(netphys::SessionLeaves const* p_leaves) {
	netphys::SessionCredentials credentials{ p_leaves->serverCertificate, p_leaves->serverKey, p_leaves->root, false };
	Reference<HeldSocket> socket = makeReference<HeldSocket>();
	Reference<UdpEdge> edge = makeReference<UdpEdge>();
	edge->socket = socket;
	std::unique_ptr<netphys::SpaceFeed> feed = netphys_flow::openSpaceFeed(edge, SERVER_IP, SERVER_PORT);
	Future<Void> sending = netphys_flow::sendLoop(edge, feed.get());

	ClientView view;
	fz_quic* client = fz_quic_new(0, p_leaves->clientCertificate, p_leaves->clientKey, p_leaves->root, nowUs());
	bool up = client != nullptr &&
	          fz_quic_connect(client, SERVER_IP, SERVER_PORT, netphys::SESSION_SERVER_NAME, nowUs()) == 0;
	if (up) {
		fz_quic_set_datagram_receiver(client, &collect, &view);
		for (int turn = 0; turn < 2000 && (feed->takeSessionsUp() == 0 || fz_quic_session(client) != FZ_WT_UP);
		     turn++) {
			exchange(*socket, client, *feed, credentials);
			co_await delay(0.002);
		}
		up = fz_quic_session(client) == FZ_WT_UP && feed->size() == 1 &&
		     fz_quic_session(feed->begin()->second.quic) == FZ_WT_UP;
	}
	report(up, "the session comes up over the edge", up ? "client and feed both up" : "it did not");
	if (up) {
		co_await settle(socket, client, feed.get(), credentials);

		// A burst of states for one cube while the socket holds another cube's state in flight.
		socket->held = true;
		feed->publishPacket(cubeState(HELD_GID, 1), nowUs());
		co_await delay(0.002);
		bool holding = socket->sendInFlight;
		for (uint64_t clock = 1; clock <= BURST; clock++) {
			feed->publishPacket(cubeState(BURST_GID, clock), nowUs());
			co_await delay(0.002);
		}
		socket->release();
		co_await settle(socket, client, feed.get(), credentials);
		std::string clocks;
		for (uint64_t clock : view.burstClocks) {
			clocks += (clocks.empty() ? "" : ",") + std::to_string(clock);
		}
		report(holding, "a send is held in flight", holding ? "held" : "the edge sent nothing to hold");
		report(view.burstClocks.size() <= 1,
		       "a burst for one cube leaves as at most one state",
		       std::to_string(view.burstClocks.size()) + " of " + std::to_string(BURST) + " states went (clocks " +
		           clocks + ")");
		report(!view.burstClocks.empty() && view.burstClocks.back() == BURST,
		       "the state that goes is the newest",
		       view.burstClocks.empty() ? "none went" : "clock " + std::to_string(view.burstClocks.back()));

		// A reply that waits past the client's reply timeout behind a held send is dropped.
		socket->held = true;
		feed->publishPacket(cubeState(HELD_GID, 2), nowUs());
		co_await delay(0.002);
		uint8_t reply[REPLY_BYTES] = {};
		feed->sendTo(feed->begin()->second, reply, sizeof reply, nowUs());
		co_await delay((double)netphys::REPLY_LIFETIME_US / 1e6 + 0.1);
		socket->release();
		co_await settle(socket, client, feed.get(), credentials);
		report(view.replies == 0,
		       "a reply older than REPLY_LIFETIME_US does not go",
		       std::to_string(view.replies) + " went");
		report(socket->sendsStartedWhileInFlight == 0,
		       "one send in flight at a time",
		       std::to_string(socket->sendsStartedWhileInFlight) + " started over a held send");
	}
	sending.cancel();
	if (client != nullptr) {
		fz_quic_free(client);
	}
	feed.reset();
	g_network->stop();
}

} // namespace

int main() {
	platformInit();
	setupNetwork();
	int64_t wallNow = (int64_t)std::time(nullptr);
	fz_set_fixed_time(wallNow);
	fz_entropy_force_host(0);
	unsigned char seed[FZ_SEED_BYTES];
	fz_ca* certificateAuthority = nullptr;
	if (fz_crypto_init() == 0 && fz_entropy_probe(seed) == FZ_ENTROPY_OS) {
		certificateAuthority = fz_ca_new_seeded(seed, sizeof seed, wallNow - 60, 3600);
	}
	netphys::SessionLeaves leaves;
	if (certificateAuthority == nullptr || !netphys::issueSessionLeaves(certificateAuthority, wallNow, 3600, leaves)) {
		std::printf("netphys_flow_edge_proof: FAIL  could not issue the session leaves\n");
		return 1;
	}
	Future<Void> proof = prove(&leaves);
	runNetwork();
	fz_ca_free(certificateAuthority);
	std::printf("netphys_flow_edge_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	flushAndExit(g_failures == 0 ? 0 : 1);
}
