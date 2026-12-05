/*
 * space_feed_proof.cpp — netphysd's session table (NetphysFeed.h) over real fz engines, with no FDB and
 * no sockets: an in-memory network with 10 ms one way, and a virtual clock that steps 1 ms. A node turn
 * runs in netphysd's order: receive, flush, reap, the full-state pass, then the 64 Hz island ticks that
 * stream through the feed.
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
 * A burst: node A hosts two islands of 16 cubes, and both wake for one tick, so A streams 32 frames to
 * a session that is up within one turn. picoquic paces the packets after the first few, so a datagram can
 * wait in fz for a later packet; the session must still get all 32 frames.
 *
 * The full state at rest (a page opened on a world at rest showed no cube until one moved): no cube ever
 * moves. A session that comes up island ticks after its first datagram must still get every cube of the
 * island, and so must a session that is up when the node claims a second island or when an island's
 * epoch changes. A late joiner gets every cube of both islands, and the session that already has them
 * gets nothing more.
 *
 * In the burst and in each full state, an island tick asks for the frames of its cubes once: netphysd reads
 * one transaction for each ask, so a tick that asks once per cube reads 16 transactions in a row.
 */
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysFeed.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <malloc.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <set>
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

// A burst. Its frames go out on the next island tick and arrive one way later, except the packets
// beyond the congestion window, which wait one round trip for acknowledgements.
constexpr uint64_t BURST_US = START_US + SECOND_US;
constexpr uint64_t BURST_LIMIT_US = ISLAND_TICK_US + ONE_WAY_US + 2 * ONE_WAY_US;
constexpr uint64_t BURST_END_US = BURST_US + SECOND_US;

// The full state at rest. A full state goes out on the island tick after the full-state pass that sees
// it owed, and the event can come just after a turn's pass: two island ticks, then the delivery of a
// burst.
constexpr uint64_t CLAIM_US = START_US + SECOND_US;
constexpr uint64_t EPOCH_CHANGE_US = CLAIM_US + SECOND_US;
constexpr uint64_t LATE_JOIN_US = EPOCH_CHANGE_US + SECOND_US;
constexpr uint64_t AT_REST_END_US = LATE_JOIN_US + SECOND_US;
constexpr uint64_t FULL_STATE_LIMIT_US = 2 * ISLAND_TICK_US + ONE_WAY_US + 2 * ONE_WAY_US;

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

	size_t framesBetween(uint64_t p_fromUs, uint64_t p_toUs) const {
		size_t frames = 0;
		for (Arrival const& arrival : arrivals) {
			frames += arrival.atUs >= p_fromUs && arrival.atUs <= p_toUs ? 1 : 0;
		}
		return frames;
	}
};

// One island as netphysd hosts it.
struct HostedIsland {
	uint64_t epoch = 1;
	int awakeTicksLeft = 0; // every cube is awake for this many ticks
	bool fullState = false; // Island::forceBroadcast: the next tick writes every cube's state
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
	uint64_t ticks = 0;
	size_t islandTicksThatAsked = 0;
	size_t mostAsksInAnIslandTick = 0;

	// The full-state pass, then the island ticks when one is due.
	void streamIslands(uint64_t p_nowUs) {
		for (std::pair<const uint32_t, HostedIsland>& entry : islands) {
			if (feed.fullStateOwed(entry.first, entry.second.epoch)) {
				entry.second.fullState = true;
			}
		}
		if (p_nowUs - lastTickUs < ISLAND_TICK_US) {
			return;
		}
		lastTickUs = p_nowUs;
		ticks++;
		for (std::pair<const uint32_t, HostedIsland>& entry : islands) {
			uint32_t zone = entry.first;
			HostedIsland& island = entry.second;
			std::vector<netphys::CubePose> poses(CUBES);
			for (uint32_t index = 0; index < CUBES; index++) {
				poses[index].gid = index + 1;
				poses[index].flags = island.awakeTicksLeft > 0 ? 0u : 1u; // bit 0: at rest
			}
			size_t asks = 0;
			feed.streamIslandTick(
			    zone,
			    poses,
			    island.fullState,
			    [zone, &asks](std::vector<uint32_t> const& p_gids) {
				    asks++;
				    std::vector<netphys::EntityPacket> frames;
				    for (uint32_t gid : p_gids) {
					    frames.push_back(cubeFrame(zone, gid));
				    }
				    return frames;
			    },
			    p_nowUs);
			if (asks > 0) {
				islandTicksThatAsked++;
				mostAsksInAnIslandTick = std::max(mostAsksInAnIslandTick, asks);
			}
			island.fullState = false;
			island.awakeTicksLeft = island.awakeTicksLeft > 0 ? island.awakeTicksLeft - 1 : 0;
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
	uint64_t madeUs = 0;
	uint64_t madeAtTick = 0;
	uint64_t upUs = 0;
	uint64_t upAtTick = 0;
	uint64_t closedUs = 0;
	bool closedStateReported = false;
	bool closedSendRefused = false;
	uint64_t freedUs = 0;
};

// After the flush and before the reap, where netphysd serves its sessions.
void observeBeforeReap(Node& p_node, std::vector<NodeSessionWatch>& r_watches, uint64_t p_nowUs) {
	for (std::pair<const uint64_t, netphys::SpaceSession>& entry : p_node.feed) {
		for (NodeSessionWatch& watch : r_watches) {
			if (watch.clientPort != entry.second.port || watch.freedUs != 0) {
				continue;
			}
			fz_quic* session = entry.second.quic;
			bool up = fz_quic_session(session) == FZ_WT_UP;
			if (watch.madeUs == 0) {
				watch.madeUs = p_nowUs;
				watch.madeAtTick = p_node.ticks;
			}
			if (watch.upUs == 0) {
				watch.upUs = up ? p_nowUs : 0;
				watch.upAtTick = p_node.ticks;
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
		observeBeforeReap(node, watches, nowUs);
		node.feed.reapClosed();
		observeAfterReap(node.feed, watches, nowUs);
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

void proveBurst(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: a burst: two islands wake for one tick\n");
	Network network;
	Node node(network);
	node.islands[FIRST_ZONE] = HostedIsland{};
	node.islands[SECOND_ZONE] = HostedIsland{};
	std::vector<Client> clients(1);
	clients[0].localPort = 50021;
	if (!clients[0].connect(p_leaves, START_US)) {
		report(false, "clients connect", "an fz client could not connect");
		freeClients(clients);
		return;
	}

	for (uint64_t nowUs = START_US; nowUs <= BURST_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		node.feed.reapClosed();
		if (nowUs == BURST_US) {
			node.islands[FIRST_ZONE].awakeTicksLeft = 1;
			node.islands[SECOND_ZONE].awakeTicksLeft = 1;
		}
		node.streamIslands(nowUs);
		sendFromClients(network, clients, nowUs);
	}

	char detail[256];
	size_t burstCubes[2] = { clients[0].cubesBetween(FIRST_ZONE, BURST_US, BURST_US + BURST_LIMIT_US),
		                     clients[0].cubesBetween(SECOND_ZONE, BURST_US, BURST_US + BURST_LIMIT_US) };
	std::snprintf(detail,
	              sizeof detail,
	              "%zu and %zu of %u cubes of the two islands within %llu ms",
	              burstCubes[0],
	              burstCubes[1],
	              CUBES,
	              (unsigned long long)(BURST_LIMIT_US / MILLISECOND_US));
	report(clients[0].upUs != 0 && burstCubes[0] == CUBES && burstCubes[1] == CUBES,
	       "a burst of two islands reaches a session that is up",
	       detail);
	std::snprintf(detail,
	              sizeof detail,
	              "at most %zu asks in one of the %zu island ticks that sent frames",
	              node.mostAsksInAnIslandTick,
	              node.islandTicksThatAsked);
	report(node.islandTicksThatAsked > 0 && node.mostAsksInAnIslandTick == 1,
	       "an island tick asks once for the frames of its awake cubes",
	       detail);
	freeClients(clients);
}

void proveFullStateAtRest(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: the full state at rest: joins, a claim and an epoch change while no cube moves\n");
	Network network;
	Node node(network);
	node.islands[FIRST_ZONE] = HostedIsland{};
	std::vector<Client> clients(2); // the first session, then a late joiner
	std::vector<NodeSessionWatch> watches(clients.size());
	for (size_t index = 0; index < clients.size(); index++) {
		clients[index].localPort = (uint16_t)(50011 + index);
		watches[index].clientPort = clients[index].localPort;
	}
	Client& first = clients[0];
	Client& late = clients[1];
	if (!first.connect(p_leaves, START_US)) {
		report(false, "clients connect", "an fz client could not connect");
		freeClients(clients);
		return;
	}

	for (uint64_t nowUs = START_US; nowUs <= AT_REST_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		if (nowUs == LATE_JOIN_US && !late.connect(p_leaves, nowUs)) {
			report(false, "clients connect", "an fz client could not connect");
			freeClients(clients);
			return;
		}
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		observeBeforeReap(node, watches, nowUs);
		node.feed.reapClosed();
		observeAfterReap(node.feed, watches, nowUs);
		if (nowUs == CLAIM_US) {
			node.islands[SECOND_ZONE] = HostedIsland{};
		}
		if (nowUs == EPOCH_CHANGE_US) {
			node.islands[FIRST_ZONE].epoch = 2;
		}
		node.streamIslands(nowUs);
		sendFromClients(network, clients, nowUs);
	}

	char detail[256];
	char when[32];
	NodeSessionWatch const& firstOnNode = watches[0];
	size_t joinCubes = first.cubesBetween(FIRST_ZONE, firstOnNode.upUs, firstOnNode.upUs + FULL_STATE_LIMIT_US);
	std::snprintf(detail,
	              sizeof detail,
	              "up on the node %s after its first datagram, %llu island ticks later; %zu of %u cubes within %llu ms",
	              millisecondsAfter(firstOnNode.upUs, firstOnNode.madeUs, when),
	              (unsigned long long)(firstOnNode.upAtTick - firstOnNode.madeAtTick),
	              joinCubes,
	              CUBES,
	              (unsigned long long)(FULL_STATE_LIMIT_US / MILLISECOND_US));
	report(firstOnNode.upUs != 0 && firstOnNode.upAtTick > firstOnNode.madeAtTick && joinCubes == CUBES,
	       "a session that comes up after a quiet tick gets every cube",
	       detail);
	size_t claimCubes = first.cubesBetween(SECOND_ZONE, CLAIM_US, CLAIM_US + FULL_STATE_LIMIT_US);
	std::snprintf(detail, sizeof detail, "%zu of %u cubes of the claimed island", claimCubes, CUBES);
	report(claimCubes == CUBES, "a claim sends the island's full state", detail);
	size_t epochCubes = first.cubesBetween(FIRST_ZONE, EPOCH_CHANGE_US, EPOCH_CHANGE_US + FULL_STATE_LIMIT_US);
	std::snprintf(detail, sizeof detail, "%zu of %u cubes after epoch 1 -> 2", epochCubes, CUBES);
	report(epochCubes == CUBES, "an epoch change sends the island's full state", detail);
	NodeSessionWatch const& lateOnNode = watches[1];
	size_t lateCubes[2] = { late.cubesBetween(FIRST_ZONE, lateOnNode.upUs, lateOnNode.upUs + FULL_STATE_LIMIT_US),
		                    late.cubesBetween(SECOND_ZONE, lateOnNode.upUs, lateOnNode.upUs + FULL_STATE_LIMIT_US) };
	std::snprintf(
	    detail, sizeof detail, "%zu and %zu of %u cubes of the two islands", lateCubes[0], lateCubes[1], CUBES);
	report(lateOnNode.upUs != 0 && lateCubes[0] == CUBES && lateCubes[1] == CUBES,
	       "a late joiner gets every cube of both islands",
	       detail);
	size_t repeatedFrames = first.framesBetween(LATE_JOIN_US, AT_REST_END_US);
	std::snprintf(detail, sizeof detail, "%zu frames to the first session after the late join", repeatedFrames);
	report(repeatedFrames == 0, "a join sends nothing to a session that has the full state", detail);
	std::snprintf(detail,
	              sizeof detail,
	              "at most %zu asks in one of the %zu island ticks that sent frames",
	              node.mostAsksInAnIslandTick,
	              node.islandTicksThatAsked);
	report(node.islandTicksThatAsked > 0 && node.mostAsksInAnIslandTick == 1,
	       "an island tick asks once for the frames of its full state",
	       detail);
	freeClients(clients);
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
	proveBurst(credentials, leaves);
	proveFullStateAtRest(credentials, leaves);

	fz_ca_free(ca);
	std::printf("space_feed_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	return g_failures == 0 ? 0 : 1;
}
