/*
 * space_feed_proof.cpp — netphysd's session table (NetphysFeed.h) over real fz engines, with no FDB and
 * no sockets: an in-memory network with 10 ms one way, and a virtual clock that steps 1 ms. A node turn
 * runs in netphysd's order: receive, flush, reap, serve the datagrams the sessions took, then the 64 Hz
 * island ticks that stream the awake cubes.
 *
 * The lab crash (exit 139 after a RESET, two live sessions plus stale ones): node A serves one island to
 * two live clients, which push a hand pose every 100 ms as a window holding a cube does, and to one stale
 * client. The stale client leaves, and its connection idles out, so picoquic deletes it. Then a world
 * reset wakes every cube for ten ticks, and A streams each awake cube to every session that reports up.
 * A session whose connection is gone must report closed from its own record, refuse datagrams without
 * touching the deleted connection, and be freed in the turn it closed; the live sessions must get every
 * cube of the reset. Freed memory is filled with a fixed byte, so a read of a deleted connection faults
 * here every time instead of by chance.
 *
 * Datagrams that arrive together (lost grabs on the page): a page sends a hand-pose push in every frame
 * right after a GRAB, so a GRAB and its first pushes reach the node in one pass of its UDP drain. fz's
 * client puts one datagram in each packet, so the client here sends the GRAB and two pushes as three
 * packets in one turn, which the node drains together as it drains frames bundled in one packet. All three
 * must reach netphysd, in order.
 *
 * Full state when up (bug G): a client joins a node whose island is at rest. netphysd owes a session every
 * cube once it comes up, and the next island tick sends them all; the client must get all 16 cubes.
 *
 * Push runs (a standing queue on the page's 64 Hz pushes): netphysd serves each push with an authority
 * commit on its loop, so it serves only the newest push of a run. In one pass the client sends a GRAB, six
 * pushes, a RELEASE and six more pushes. netphysd must serve the GRAB, the last push before the RELEASE,
 * the RELEASE and the last push after it, in that order. A planted FIFO that serves every datagram must
 * fail the same check.
 */
#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysIncoming.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <malloc.h>

#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

extern "C" void fz_set_fixed_time(int64_t p_when); // fz_simtime.cpp: the x509 clock, fixed for a gate

namespace {

constexpr int64_t GATE_WALL_SECONDS = 1700000000;
constexpr uint64_t MILLISECOND_US = 1000;
constexpr uint64_t SECOND_US = 1000 * MILLISECOND_US;
constexpr uint64_t STEP_US = MILLISECOND_US;
constexpr uint64_t ONE_WAY_US = 10 * MILLISECOND_US;
constexpr uint64_t START_US = SECOND_US;
constexpr uint64_t ISLAND_TICK_US = SECOND_US / 64; // netphysd's 64 Hz island tick

constexpr uint32_t NODE_IP = 0x7f000001;
constexpr uint16_t NODE_A_PORT = 7443;
constexpr uint32_t CLIENT_IP = 0x7f000002;
constexpr uint32_t FIRST_ZONE = 1;
constexpr uint32_t SECOND_ZONE = 2;
constexpr uint32_t CUBES = 16;

// The lab crash. The stale client leaves here, and picoquic's default idle timeout (30 s) then closes A's
// end of it.
constexpr uint64_t STALE_LEAVES_US = START_US + 500 * MILLISECOND_US;
constexpr uint64_t STALE_CLOSED_LIMIT_US = 31 * SECOND_US;
constexpr uint64_t HAND_POSE_PERIOD_US = 100 * MILLISECOND_US;
// The reset comes once the stale connection is gone, and wakes every cube for about ten ticks.
constexpr uint64_t RESET_US = STALE_LEAVES_US + STALE_CLOSED_LIMIT_US;
constexpr int RESET_AWAKE_TICKS = 10;
constexpr uint64_t LAB_CRASH_END_US = RESET_US + SECOND_US;

// Datagrams together: the client sends them once its session has been up for a while.
constexpr uint64_t TOGETHER_US = START_US + SECOND_US;
constexpr uint64_t TOGETHER_END_US = TOGETHER_US + 100 * MILLISECOND_US;
constexpr uint32_t GRABBING_PLAYER = 7;
constexpr uint32_t GRABBED_GID = 5;

// Full state when up: how long the client runs after it connects.
constexpr uint64_t FULL_STATE_END_US = START_US + 200 * MILLISECOND_US;

// Push runs: six pushes on each side of the RELEASE.
constexpr int PUSHES_PER_RUN = 6;

uint64_t g_entropyState = 0x5eedf00dULL;

// splitmix64: a fixed byte stream for fz's host entropy and the CA seed, so every run makes the same keys.
uint64_t nextEntropyWord() {
	g_entropyState += 0x9e3779b97f4a7c15ULL;
	uint64_t mixed = g_entropyState;
	mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
	mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
	return mixed ^ (mixed >> 31);
}

void feedEntropy() {
	while (fz_entropy_pool_left() < 4096) {
		uint64_t word = nextEntropyWord();
		if (fz_entropy_feed(reinterpret_cast<const unsigned char*>(&word), sizeof word) != 0) {
			break;
		}
	}
}

int g_failures = 0;

void report(bool p_passed, const char* p_check, const char* p_detail) {
	std::printf("space_feed_proof: %s  %s: %s\n", p_passed ? "PASS" : "FAIL", p_check, p_detail);
	if (!p_passed) {
		g_failures++;
	}
}

// "<n> ms" after p_originUs, or "never" for an event that did not happen (time 0).
const char* millisecondsAfter(uint64_t p_timeUs, uint64_t p_originUs, char (&r_text)[32]) {
	if (p_timeUs == 0 || p_timeUs < p_originUs) {
		std::snprintf(r_text, sizeof r_text, "never");
	} else {
		std::snprintf(r_text, sizeof r_text, "%llu ms", (unsigned long long)((p_timeUs - p_originUs) / MILLISECOND_US));
	}
	return r_text;
}

struct Datagram {
	uint64_t deliverUs = 0;
	uint32_t fromIp = 0;
	uint16_t fromPort = 0;
	uint32_t toIp = 0;
	uint16_t toPort = 0;
	std::vector<uint8_t> bytes;
};

// Every datagram takes ONE_WAY_US, so the queue stays in delivery order.
struct Network {
	uint64_t nowUs = START_US;
	std::deque<Datagram> inFlight;

	void post(uint32_t p_fromIp,
	          uint16_t p_fromPort,
	          uint32_t p_toIp,
	          uint16_t p_toPort,
	          const uint8_t* p_bytes,
	          size_t p_count) {
		Datagram datagram;
		datagram.deliverUs = nowUs + ONE_WAY_US;
		datagram.fromIp = p_fromIp;
		datagram.fromPort = p_fromPort;
		datagram.toIp = p_toIp;
		datagram.toPort = p_toPort;
		datagram.bytes.assign(p_bytes, p_bytes + p_count);
		inFlight.push_back(std::move(datagram));
	}
};

netphys::EntityPacket cubeFrame(uint32_t p_zone, uint32_t p_gid) {
	netphys::EntityPacket packet;
	packet.gid = p_gid;
	packet.classOwner = (uint32_t)netphys::CLASS_PROP << 24;
	packet.subIndex = p_zone;
	return packet;
}

struct Arrival {
	uint64_t atUs = 0;
	uint32_t zone = 0;
	uint32_t gid = 0;
};

// A browser-like client session. It keeps fz's defaults, so only the node can bound its lifetime.
struct Client {
	uint16_t localPort = 0;
	uint64_t leavesUs = 0; // 0: stays to the end
	bool pushesHandPose = false;
	fz_quic* quic = nullptr;
	uint64_t upUs = 0;
	uint64_t lastHandPoseUs = 0;
	std::vector<Arrival> arrivals; // every cube frame it took

	bool connect(netphys::SessionLeaves const& p_leaves, uint64_t p_nowUs) {
		quic = fz_quic_new(0, p_leaves.clientCertificate, p_leaves.clientKey, p_leaves.root, p_nowUs);
		return quic != nullptr &&
		       fz_quic_connect(quic, NODE_IP, NODE_A_PORT, netphys::SESSION_SERVER_NAME, p_nowUs) == 0;
	}

	bool running(uint64_t p_nowUs) const { return quic != nullptr && (leavesUs == 0 || p_nowUs < leavesUs); }

	// Send p_bytes at once: fz holds one outgoing datagram, so it leaves in its own packet.
	void sendNow(Network& p_network, std::vector<uint8_t> const& p_bytes, uint64_t p_nowUs) {
		fz_quic_send_datagram(quic, p_bytes.data(), p_bytes.size());
		flush(p_network, p_nowUs);
	}

	void flush(Network& p_network, uint64_t p_nowUs) {
		uint8_t buffer[2048];
		for (int round = 0; round < 64; round++) {
			size_t count = 0;
			uint32_t toIp = 0;
			uint16_t toPort = 0;
			fz_quic_prepare(quic, p_nowUs, buffer, sizeof buffer, &count, &toIp, &toPort);
			if (count == 0) {
				break;
			}
			p_network.post(CLIENT_IP, localPort, toIp, toPort, buffer, count);
		}
	}

	void receive(Datagram const& p_datagram, uint64_t p_nowUs) {
		fz_quic_incoming(quic,
		                 p_datagram.bytes.data(),
		                 p_datagram.bytes.size(),
		                 p_datagram.fromIp,
		                 p_datagram.fromPort,
		                 CLIENT_IP,
		                 localPort,
		                 p_nowUs);
		uint8_t bytes[FZ_WT_DATAGRAM_MAX];
		netphys::EntityPacket packet;
		if (fz_quic_take_datagram(quic, bytes, sizeof bytes) == netphys::ENTITY_PACKET_BYTES &&
		    netphys::decodeEntityPacket(bytes, packet) && (packet.classOwner >> 24) == netphys::CLASS_PROP) {
			arrivals.push_back(Arrival{ p_nowUs, packet.subIndex, packet.gid });
		}
	}

	void send(Network& p_network, uint64_t p_nowUs) {
		if (pushesHandPose && upUs != 0 && p_nowUs - lastHandPoseUs >= HAND_POSE_PERIOD_US) {
			uint8_t handPose[netphys::ENTITY_PACKET_BYTES];
			netphys::encodeEntityPacket(cubeFrame(FIRST_ZONE, 5), handPose);
			fz_quic_send_datagram(quic, handPose, sizeof handPose);
			lastHandPoseUs = p_nowUs;
		}
		flush(p_network, p_nowUs);
		if (upUs == 0 && fz_quic_session(quic) == FZ_WT_UP) {
			upUs = p_nowUs;
		}
	}

	// The cubes of p_zone that arrived from p_fromUs through p_toUs, each counted once.
	size_t cubesBetween(uint32_t p_zone, uint64_t p_fromUs, uint64_t p_toUs) const {
		std::set<uint32_t> gids;
		for (Arrival const& arrival : arrivals) {
			if (arrival.zone == p_zone && arrival.atUs >= p_fromUs && arrival.atUs <= p_toUs) {
				gids.insert(arrival.gid);
			}
		}
		return gids.size();
	}
};

// A datagram that reached netphysd, and the client port of the session that took it.
struct Served {
	uint64_t atUs = 0;
	uint16_t clientPort = 0;
	std::vector<uint8_t> bytes;
};

// One island as netphysd hosts it.
struct HostedIsland {
	int awakeTicksLeft = 0; // every cube is awake for this many ticks
	bool fullStateDue = false; // the next tick sends every cube, at rest or not (netphysd's forceBroadcast)
};

// Node A: its feed and islands, and the part of netphysd's loop turn after the UDP drain.
struct Node {
	explicit Node(Network& p_network)
	  : feed(NODE_IP,
	         NODE_A_PORT,
	         [&p_network](uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		         p_network.post(NODE_IP, NODE_A_PORT, p_toIp, p_toPort, p_bytes, p_count);
	         }) {}

	netphys::SpaceFeed feed;
	std::map<uint32_t, HostedIsland> islands; // keyed by zone
	uint64_t lastTickUs = START_US;
	std::vector<Served> arrived; // every datagram the sessions took, as a FIFO that serves them all would
	std::vector<Served> served; // the datagrams netphysd serves

	// The datagrams the sessions took since the last turn, and those netphysd serves of them.
	void serve(uint64_t p_nowUs) {
		std::vector<netphys::SessionDatagram> arrivals = feed.takeDatagrams();
		for (netphys::SessionDatagram const& datagram : arrivals) {
			arrived.push_back(Served{ p_nowUs, datagram.session->port, datagram.bytes });
		}
		for (netphys::SessionDatagram& datagram : netphys::coalescePushes(std::move(arrivals))) {
			served.push_back(Served{ p_nowUs, datagram.session->port, std::move(datagram.bytes) });
		}
	}

	// A session that came up is owed every cube, so the next tick of each island sends them all.
	void armFullState() {
		if (feed.takeSessionsUp() == 0) {
			return;
		}
		for (std::pair<const uint32_t, HostedIsland>& entry : islands) {
			entry.second.fullStateDue = true;
		}
	}

	// The island ticks when one is due: each awake cube, or every cube when the full state is due, goes to
	// every session that is up.
	void streamIslands(uint64_t p_nowUs) {
		if (p_nowUs - lastTickUs < ISLAND_TICK_US) {
			return;
		}
		lastTickUs = p_nowUs;
		for (std::pair<const uint32_t, HostedIsland>& entry : islands) {
			HostedIsland& island = entry.second;
			if (island.awakeTicksLeft == 0 && !island.fullStateDue) {
				continue;
			}
			island.awakeTicksLeft = island.awakeTicksLeft > 0 ? island.awakeTicksLeft - 1 : 0;
			island.fullStateDue = false;
			for (uint32_t gid = 1; gid <= CUBES; gid++) {
				feed.publishPacket(cubeFrame(entry.first, gid), p_nowUs);
			}
		}
	}
};

void deliver(Network& r_network,
             Node& r_node,
             std::vector<Client>& r_clients,
             netphys::SessionCredentials const& p_credentials,
             uint64_t p_nowUs) {
	while (!r_network.inFlight.empty() && r_network.inFlight.front().deliverUs <= p_nowUs) {
		Datagram datagram = std::move(r_network.inFlight.front());
		r_network.inFlight.pop_front();
		if (datagram.toIp == NODE_IP && datagram.toPort == NODE_A_PORT) {
			r_node.feed.receive(datagram.bytes.data(),
			                    datagram.bytes.size(),
			                    datagram.fromIp,
			                    datagram.fromPort,
			                    p_credentials,
			                    p_nowUs);
			continue;
		}
		for (Client& client : r_clients) {
			if (datagram.toPort == client.localPort && client.running(p_nowUs)) {
				client.receive(datagram, p_nowUs);
			}
		}
	}
}

void sendFromClients(Network& r_network, std::vector<Client>& r_clients, uint64_t p_nowUs) {
	for (Client& client : r_clients) {
		if (client.running(p_nowUs)) {
			client.send(r_network, p_nowUs);
		}
	}
}

void freeClients(std::vector<Client>& r_clients) {
	for (Client& client : r_clients) {
		if (client.quic != nullptr) {
			fz_quic_free(client.quic);
		}
	}
}

// What the gate sees of node A's session for one client.
struct NodeSessionWatch {
	uint16_t clientPort = 0;
	uint64_t upUs = 0;
	uint64_t closedUs = 0;
	bool closedStateReported = false;
	bool closedSendRefused = false;
	uint64_t freedUs = 0;
};

// After the flush and before the reap, where netphysd serves its sessions.
void observeBeforeReap(netphys::SpaceFeed& p_feed, std::vector<NodeSessionWatch>& r_watches, uint64_t p_nowUs) {
	for (std::pair<const uint64_t, netphys::SpaceSession>& entry : p_feed) {
		for (NodeSessionWatch& watch : r_watches) {
			if (watch.clientPort != entry.second.port || watch.freedUs != 0) {
				continue;
			}
			fz_quic* session = entry.second.quic;
			bool up = fz_quic_session(session) == FZ_WT_UP;
			if (watch.upUs == 0) {
				watch.upUs = up ? p_nowUs : 0;
				continue;
			}
			if (up || watch.closedUs != 0) {
				continue;
			}
			watch.closedUs = p_nowUs;
			// Only a session that says it is closed is probed: on one that still says it is up, these would
			// reach the connection picoquic deleted.
			watch.closedStateReported = fz_quic_state(session) == FZ_QUIC_CLOSED;
			uint8_t probe = 0;
			watch.closedSendRefused = fz_quic_send_datagram(session, &probe, sizeof probe) != 0;
		}
	}
}

void observeAfterReap(netphys::SpaceFeed& p_feed, std::vector<NodeSessionWatch>& r_watches, uint64_t p_nowUs) {
	for (NodeSessionWatch& watch : r_watches) {
		if (watch.upUs == 0 || watch.freedUs != 0) {
			continue;
		}
		bool held = false;
		for (std::pair<const uint64_t, netphys::SpaceSession>& entry : p_feed) {
			held = held || entry.second.port == watch.clientPort;
		}
		if (!held) {
			watch.freedUs = p_nowUs;
		}
	}
}

size_t sessionsReportingUp(netphys::SpaceFeed& p_feed) {
	size_t up = 0;
	for (std::pair<const uint64_t, netphys::SpaceSession>& entry : p_feed) {
		up += fz_quic_session(entry.second.quic) == FZ_WT_UP ? 1 : 0;
	}
	return up;
}

void proveLabCrash(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: the lab crash: a world reset after a stale session idles out\n");
	Network network;
	Node node(network);
	node.islands[FIRST_ZONE] = HostedIsland{};
	std::vector<Client> clients(3);
	std::vector<NodeSessionWatch> watches(clients.size());
	for (size_t index = 0; index < clients.size(); index++) {
		Client& client = clients[index];
		client.localPort = (uint16_t)(50001 + index);
		client.leavesUs = index == 2 ? STALE_LEAVES_US : 0;
		client.pushesHandPose = index != 2;
		watches[index].clientPort = client.localPort;
		if (!client.connect(p_leaves, START_US)) {
			report(false, "clients connect", "an fz client could not connect");
			freeClients(clients);
			return;
		}
	}

	for (uint64_t nowUs = START_US; nowUs <= LAB_CRASH_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		observeBeforeReap(node.feed, watches, nowUs);
		node.feed.reapClosed();
		observeAfterReap(node.feed, watches, nowUs);
		node.armFullState();
		node.serve(nowUs);
		if (nowUs == STALE_LEAVES_US) {
			std::printf("space_feed_proof: the stale client leaves at %llu ms\n",
			            (unsigned long long)((nowUs - START_US) / MILLISECOND_US));
		}
		if (nowUs == RESET_US) {
			std::printf("space_feed_proof: world reset at %llu ms: every cube streams to the %zu sessions that report "
			            "up\n",
			            (unsigned long long)((nowUs - START_US) / MILLISECOND_US),
			            sessionsReportingUp(node.feed));
			std::fflush(stdout);
			node.islands[FIRST_ZONE].awakeTicksLeft = RESET_AWAKE_TICKS;
		}
		node.streamIslands(nowUs);
		sendFromClients(network, clients, nowUs);
	}

	char detail[256];
	char when[32];
	bool allUp = true;
	for (size_t index = 0; index < clients.size(); index++) {
		allUp = allUp && clients[index].upUs != 0 && watches[index].upUs != 0;
	}
	report(allUp, "sessions come up", "three clients, each up on both ends");
	bool liveKept = true;
	size_t resetCubes[2] = { 0, 0 };
	for (size_t index = 0; index < 2; index++) {
		liveKept = liveKept && watches[index].upUs != 0 && watches[index].closedUs == 0 && watches[index].freedUs == 0;
		resetCubes[index] = clients[index].cubesBetween(FIRST_ZONE, RESET_US, LAB_CRASH_END_US);
	}
	report(liveKept, "live sessions kept", "both live sessions stay up on the node to the end");
	NodeSessionWatch const& stale = watches[2];
	std::snprintf(detail,
	              sizeof detail,
	              "closed %s after the client left (limit %llu ms)",
	              millisecondsAfter(stale.closedUs, STALE_LEAVES_US, when),
	              (unsigned long long)(STALE_CLOSED_LIMIT_US / MILLISECOND_US));
	report(stale.closedUs != 0 && stale.closedUs - STALE_LEAVES_US <= STALE_CLOSED_LIMIT_US,
	       "stale session reports closed",
	       detail);
	std::snprintf(detail,
	              sizeof detail,
	              "state %s, datagram %s",
	              stale.closedStateReported ? "closed" : "not checked or not closed",
	              stale.closedSendRefused ? "refused" : "not checked or accepted");
	report(stale.closedStateReported && stale.closedSendRefused, "closed session touches no connection", detail);
	std::snprintf(detail,
	              sizeof detail,
	              "freed %s after the client left, %s the turn it closed",
	              millisecondsAfter(stale.freedUs, STALE_LEAVES_US, when),
	              stale.freedUs != 0 && stale.freedUs == stale.closedUs ? "in" : "not in");
	report(stale.freedUs != 0 && stale.freedUs == stale.closedUs, "closed session freed", detail);
	std::snprintf(detail, sizeof detail, "%zu and %zu of %u cubes", resetCubes[0], resetCubes[1], CUBES);
	report(resetCubes[0] == CUBES && resetCubes[1] == CUBES, "reset reaches every live session", detail);
	freeClients(clients);
}

// A request from the grabbing player for the grabbed cube, as the page sends it.
std::vector<uint8_t> requestDatagram(uint8_t p_action) {
	netphys::WireRequest request;
	request.action = p_action;
	request.zone = FIRST_ZONE;
	request.gid = GRABBED_GID;
	request.player = GRABBING_PLAYER;
	std::vector<uint8_t> datagram(netphys::WIRE_REQUEST_BYTES);
	netphys::encodeRequest(request, datagram.data());
	return datagram;
}

// A hand-pose push that drags the grabbed cube to p_heightUm.
std::vector<uint8_t> pushDatagram(int64_t p_heightUm) {
	netphys::EntityPacket push = cubeFrame(FIRST_ZONE, GRABBED_GID);
	push.classOwner |= GRABBING_PLAYER;
	push.posUm[1] = p_heightUm;
	std::vector<uint8_t> datagram(netphys::ENTITY_PACKET_BYTES);
	netphys::encodeEntityPacket(push, datagram.data());
	return datagram;
}

// The datagrams of p_port, of those that reached netphysd or that it served.
std::vector<Served> fromPort(std::vector<Served> const& p_datagrams, uint16_t p_port) {
	std::vector<Served> datagrams;
	for (Served const& datagram : p_datagrams) {
		if (datagram.clientPort == p_port) {
			datagrams.push_back(datagram);
		}
	}
	return datagrams;
}

bool sameBytes(std::vector<Served> const& p_datagrams, std::vector<std::vector<uint8_t>> const& p_expected) {
	if (p_datagrams.size() != p_expected.size()) {
		return false;
	}
	for (size_t index = 0; index < p_expected.size(); index++) {
		if (p_datagrams[index].bytes != p_expected[index]) {
			return false;
		}
	}
	return true;
}

// Run one client against r_node, which hosts the first island, and send p_sent in one turn once the
// session has been up for a while. Returns false when the client cannot connect.
bool runSentTogether(netphys::SessionCredentials const& p_credentials,
                     netphys::SessionLeaves const& p_leaves,
                     std::vector<std::vector<uint8_t>> const& p_sent,
                     Network& r_network,
                     Node& r_node,
                     Client& r_client) {
	std::vector<Client> clients(1);
	clients[0].localPort = 50031;
	if (!clients[0].connect(p_leaves, START_US)) {
		freeClients(clients);
		return false;
	}
	r_node.islands[FIRST_ZONE] = HostedIsland{};
	for (uint64_t nowUs = START_US; nowUs <= TOGETHER_END_US; nowUs += STEP_US) {
		r_network.nowUs = nowUs;
		feedEntropy();
		deliver(r_network, r_node, clients, p_credentials, nowUs);
		r_node.feed.flush(nowUs);
		r_node.feed.reapClosed();
		r_node.armFullState();
		r_node.serve(nowUs);
		r_node.streamIslands(nowUs);
		if (nowUs == TOGETHER_US) {
			for (std::vector<uint8_t> const& datagram : p_sent) {
				clients[0].sendNow(r_network, datagram, nowUs);
			}
		}
		sendFromClients(r_network, clients, nowUs);
	}
	r_client.localPort = clients[0].localPort;
	r_client.upUs = clients[0].upUs;
	freeClients(clients);
	return true;
}

void proveFullStateWhenUp(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: full state when up: a client joins an island at rest\n");
	Network network;
	Node node(network);
	node.islands[FIRST_ZONE] = HostedIsland{};
	std::vector<Client> clients(1);
	clients[0].localPort = 50041;
	if (!clients[0].connect(p_leaves, START_US)) {
		report(false, "clients connect", "an fz client could not connect");
		freeClients(clients);
		return;
	}
	for (uint64_t nowUs = START_US; nowUs <= FULL_STATE_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		node.feed.reapClosed();
		node.armFullState();
		node.serve(nowUs);
		node.streamIslands(nowUs);
		sendFromClients(network, clients, nowUs);
	}
	size_t cubes = clients[0].cubesBetween(FIRST_ZONE, START_US, FULL_STATE_END_US);
	char detail[256];
	std::snprintf(detail,
	              sizeof detail,
	              "up %llu ms after it connected; %zu of %u cubes",
	              clients[0].upUs == 0 ? 0ULL : (unsigned long long)((clients[0].upUs - START_US) / MILLISECOND_US),
	              cubes,
	              CUBES);
	report(clients[0].upUs != 0 && cubes == CUBES, "a session that comes up gets every cube at rest", detail);
	freeClients(clients);
}

void proveDatagramsTogether(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: datagrams together: a GRAB and two hand-pose pushes in one pass\n");
	std::vector<std::vector<uint8_t>> sent = { requestDatagram(netphys::OP_GRAB),
		                                       pushDatagram(500000),
		                                       pushDatagram(600000) };
	Network network;
	Node node(network);
	Client client;
	if (!runSentTogether(p_credentials, p_leaves, sent, network, node, client)) {
		report(false, "clients connect", "an fz client could not connect");
		return;
	}
	std::vector<Served> arrived = fromPort(node.arrived, client.localPort);
	size_t inOrder = 0;
	for (size_t index = 0; index < arrived.size() && index < sent.size(); index++) {
		inOrder += arrived[index].bytes == sent[index] ? 1 : 0;
	}
	char detail[256];
	std::snprintf(detail,
	              sizeof detail,
	              "%zu datagrams reached netphysd for %zu sent, %zu of them in the order sent",
	              arrived.size(),
	              sent.size(),
	              inOrder);
	report(client.upUs != 0 && arrived.size() == sent.size() && inOrder == sent.size(),
	       "a GRAB and the pushes after it in one pass all reach netphysd",
	       detail);
}

// How a list of served datagrams handles the push runs: the pushes on each side of the RELEASE, and
// whether the last push of each run is the last one sent in it.
std::string describeRuns(std::vector<Served> const& p_served, std::vector<std::vector<uint8_t>> const& p_sent) {
	size_t pushesBefore = 0;
	size_t pushesAfter = 0;
	bool grab = false;
	bool release = false;
	std::vector<uint8_t> const* lastBefore = nullptr;
	std::vector<uint8_t> const* lastAfter = nullptr;
	for (Served const& datagram : p_served) {
		if (datagram.bytes == p_sent.front()) {
			grab = true;
		} else if (datagram.bytes == p_sent[PUSHES_PER_RUN + 1]) {
			release = true;
		} else if (!release) {
			pushesBefore++;
			lastBefore = &datagram.bytes;
		} else {
			pushesAfter++;
			lastAfter = &datagram.bytes;
		}
	}
	char text[256];
	std::snprintf(text,
	              sizeof text,
	              "GRAB %s, %zu of %d pushes before the RELEASE (last sent %s), RELEASE %s, %zu of %d after it (last "
	              "sent %s)",
	              grab ? "served" : "LOST",
	              pushesBefore,
	              PUSHES_PER_RUN,
	              lastBefore != nullptr && *lastBefore == p_sent[PUSHES_PER_RUN] ? "kept" : "NOT KEPT",
	              release ? "served" : "LOST",
	              pushesAfter,
	              PUSHES_PER_RUN,
	              lastAfter != nullptr && *lastAfter == p_sent.back() ? "kept" : "NOT KEPT");
	return text;
}

void provePushRuns(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: push runs: a GRAB, %d pushes, a RELEASE and %d pushes in one pass\n",
	            PUSHES_PER_RUN,
	            PUSHES_PER_RUN);
	std::vector<std::vector<uint8_t>> sent;
	sent.push_back(requestDatagram(netphys::OP_GRAB));
	for (int push = 1; push <= PUSHES_PER_RUN; push++) {
		sent.push_back(pushDatagram(500000 + push * 10000));
	}
	sent.push_back(requestDatagram(netphys::OP_RELEASE));
	for (int push = 1; push <= PUSHES_PER_RUN; push++) {
		sent.push_back(pushDatagram(300000 - push * 10000));
	}
	// The rule: requests all, in order, and of each run of pushes only the last one sent.
	std::vector<std::vector<uint8_t>> rule = {
		sent.front(), sent[PUSHES_PER_RUN], sent[PUSHES_PER_RUN + 1], sent.back()
	};

	Network network;
	Node node(network);
	Client client;
	if (!runSentTogether(p_credentials, p_leaves, sent, network, node, client)) {
		report(false, "clients connect", "an fz client could not connect");
		return;
	}
	std::vector<Served> arrived = fromPort(node.arrived, client.localPort);
	bool onePass = arrived.size() == sent.size() && arrived.front().atUs == arrived.back().atUs;
	char detail[384];
	std::snprintf(detail,
	              sizeof detail,
	              "%zu of %zu datagrams, %s",
	              arrived.size(),
	              sent.size(),
	              onePass ? "in one pass" : "NOT in one pass");
	report(onePass && sameBytes(arrived, sent), "the datagrams of the pass all reach netphysd", detail);

	std::vector<Served> served = fromPort(node.served, client.localPort);
	std::snprintf(detail, sizeof detail, "%s", describeRuns(served, sent).c_str());
	report(sameBytes(served, rule), "netphysd serves the requests and the last push of each run", detail);
	bool fifoMeetsRule = sameBytes(arrived, rule);
	std::snprintf(detail, sizeof detail, "%s", describeRuns(arrived, sent).c_str());
	report(!fifoMeetsRule, "a planted FIFO that serves every datagram fails the rule", detail);
}

} // namespace

int main() {
	mallopt(M_PERTURB, 0xa5);
	fz_set_fixed_time(GATE_WALL_SECONDS);
	fz_entropy_force_host(1);
	feedEntropy();
	if (fz_crypto_init() != 0) {
		std::printf("space_feed_proof: FAIL  fz_crypto_init\n");
		return 1;
	}
	// netphysd's CA: seeded, so it issues the .fdb.fabric.internal leaves the sessions present.
	unsigned char caSeed[FZ_SEED_BYTES];
	for (unsigned char& seedByte : caSeed) {
		seedByte = (unsigned char)nextEntropyWord();
	}
	fz_ca* ca = fz_ca_new_seeded(caSeed, sizeof caSeed, GATE_WALL_SECONDS - 3600, 86400);
	netphys::SessionLeaves leaves;
	if (ca == nullptr || !netphys::issueSessionLeaves(ca, GATE_WALL_SECONDS, 3600, leaves)) {
		std::printf("space_feed_proof: FAIL  could not issue the session leaves\n");
		return 1;
	}
	netphys::SessionCredentials credentials;
	credentials.certificatePem = leaves.serverCertificate;
	credentials.keyPem = leaves.serverKey;
	credentials.rootPem = leaves.root;
	credentials.requireClientCertificate = false; // the browser posture

	proveLabCrash(credentials, leaves);
	proveFullStateWhenUp(credentials, leaves);
	proveDatagramsTogether(credentials, leaves);
	provePushRuns(credentials, leaves);

	fz_ca_free(ca);
	std::printf("space_feed_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	return g_failures == 0 ? 0 : 1;
}
