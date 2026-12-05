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
 * Full state when up (bug G): a client joins a node whose islands are all at rest, one, two or three of
 * them. netphysd owes a session every cube once it comes up, and the next tick of each island sends them
 * all; the client must get all 16 cubes of each island. The pacer holds back part of that burst, so a
 * session must keep what it has not sent yet rather than let the next datagram overwrite it.
 *
 * Islands settle: three islands wake for a second, every cube of each moving on every tick, then come to
 * rest. A node sends nothing for a cube at rest, so the last state it sent for each cube is what a page
 * shows from then on: the client must hold each cube's last state. Every island must beat throughout, with
 * no heartbeat lost.
 *
 * Session outbox: what a session owes its peer, on a link that takes fewer than half of the datagrams the
 * node puts in it, then on one that takes nothing for two seconds. Each state taken must be its entity's newest, the
 * outbox must hold at most one state per entity, and every entity's last state must go out. An entity whose state
 * changes in every step must still go out in its turn, which an outbox that sends the entity changed
 * longest ago first starves. Replies must go ahead of every state, in order, until they are
 * REPLY_LIFETIME_US old and not after. A planted FIFO with tail-drop, which holds superseded states and
 * drops the newest, must fail the same checks.
 *
 * Push runs (a standing queue on the page's 64 Hz pushes): netphysd serves each push with an authority
 * commit on its loop, so it serves only the newest push of a run. In one pass the client sends a GRAB, six
 * pushes, a RELEASE and six more pushes. netphysd must serve the GRAB, the last push before the RELEASE,
 * the RELEASE and the last push after it, in that order. A planted FIFO that serves every datagram must
 * fail the same check.
 *
 * Island heartbeat (contract-entity-packet command type 1): the codec first, against the contract's
 * heartbeat_golden.csv (the path is the argument). Then node A steps two islands at rest under a lease.
 * Each must beat to the client every ISLAND_HEARTBEAT_PERIOD_US, never sooner and at most a tick later,
 * with A's id, the lease's epoch and the committed tick. A planted sender that beats on every tick must
 * fail the same check. Every 100-byte datagram must be a cube frame or a heartbeat. A drops the second
 * island, as a fenced node does, and its heartbeat must stop. A takes the island back at a new epoch from
 * a tick another node committed. Its first tick must beat, at that epoch and from that tick, although the
 * node's own count of ticks starts again.
 */
#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysIncoming.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <malloc.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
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

// Full state when up: how long the client runs after it connects, and the most islands a node hosts here.
constexpr uint64_t FULL_STATE_END_US = START_US + 200 * MILLISECOND_US;
constexpr uint32_t MOST_ISLANDS = 3;

// Islands settle: when every cube wakes, for how many ticks, and when the client's view is read. A heartbeat
// lost makes a gap of two periods.
constexpr uint64_t SETTLE_WAKE_US = START_US + 500 * MILLISECOND_US;
constexpr int SETTLE_AWAKE_TICKS = 64;
constexpr uint64_t SETTLE_AWAKE_US = SECOND_US; // no longer than the 64 ticks take
constexpr uint64_t SETTLE_END_US = SETTLE_WAKE_US + 2 * SECOND_US;
constexpr uint64_t LOST_HEARTBEAT_GAP_US = 2 * netphys::ISLAND_HEARTBEAT_PERIOD_US;

// Session outbox: the entities (the cubes and heartbeat of three islands), how many get a newer state in
// each 1 ms step besides the hot one, and how many datagrams the link takes in a step: fewer than half as
// many until the stall, none during it, and enough to empty the outbox after it. Replies come every 50 ms before the
// stall, then at the times below, of which the first is REPLY_LIFETIME_US old before the link comes back.
constexpr uint32_t OUTBOX_ENTITIES = MOST_ISLANDS * (CUBES + 1);
constexpr uint32_t OUTBOX_PUTS_PER_STEP = 6;
constexpr uint32_t OUTBOX_TAKES_PER_STEP = OUTBOX_PUTS_PER_STEP / 2;
constexpr uint32_t OUTBOX_DRAIN_TAKES_PER_STEP = 10;
constexpr uint32_t OUTBOX_HOT_ENTITY = 1; // also changes in every step
// Every entity is pending while the link is short, so one goes out in each round of all of them.
constexpr uint64_t OUTBOX_ROUND_US = (OUTBOX_ENTITIES + OUTBOX_TAKES_PER_STEP - 1) / OUTBOX_TAKES_PER_STEP * STEP_US;
constexpr uint64_t OUTBOX_STALL_US = SECOND_US;
constexpr uint64_t OUTBOX_RESUME_US = OUTBOX_STALL_US + 2 * SECOND_US;
constexpr uint64_t OUTBOX_END_US = OUTBOX_RESUME_US + 200 * MILLISECOND_US;
constexpr uint64_t OUTBOX_REPLY_PERIOD_US = 50 * MILLISECOND_US;
constexpr uint64_t OUTBOX_STALL_REPLIES_US[] = { OUTBOX_STALL_US,
	                                             OUTBOX_STALL_US + 600 * MILLISECOND_US,
	                                             OUTBOX_STALL_US + 1400 * MILLISECOND_US,
	                                             OUTBOX_STALL_US + 1900 * MILLISECOND_US };
constexpr size_t OUTBOX_REPLY_BYTES = netphys::WIRE_REPLY_BYTES;
constexpr size_t PLANTED_FIFO_DEPTH = 32; // fz's outgoing queue in fork #65

// Push runs: six pushes on each side of the RELEASE.
constexpr int PUSHES_PER_RUN = 6;

// Island heartbeat: A's node id (all 64 bits used), the lease A holds, and when A drops the second island
// and takes it back from a tick another node committed meanwhile.
constexpr uint64_t NODE_A_ID = 0x0123456789abcdefULL;
constexpr uint64_t HEARTBEAT_EPOCH = 1;
constexpr uint64_t HEARTBEAT_FIRST_TICK = 1000;
constexpr uint64_t HEARTBEAT_DROP_US = START_US + SECOND_US;
constexpr uint64_t HEARTBEAT_TAKE_BACK_US = HEARTBEAT_DROP_US + 500 * MILLISECOND_US;
constexpr uint64_t HEARTBEAT_TAKE_BACK_EPOCH = 2;
constexpr uint64_t HEARTBEAT_TICKS_COMMITTED_ELSEWHERE = 5;
constexpr uint64_t HEARTBEAT_END_US = HEARTBEAT_TAKE_BACK_US + 500 * MILLISECOND_US;
// A heartbeat is due once its period has passed, and goes with the next island tick.
constexpr uint64_t HEARTBEAT_GAP_LIMIT_US = netphys::ISLAND_HEARTBEAT_PERIOD_US + ISLAND_TICK_US + MILLISECOND_US;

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

// p_clock is the tick the state is from, so a client can tell which state of a cube it holds.
netphys::EntityPacket cubeFrame(uint32_t p_zone, uint32_t p_gid, uint64_t p_clock = 0) {
	netphys::EntityPacket packet;
	packet.gid = p_gid;
	packet.classOwner = (uint32_t)netphys::CLASS_PROP << 24;
	packet.subIndex = p_zone;
	packet.hlc = p_clock;
	return packet;
}

struct Arrival {
	uint64_t atUs = 0;
	uint32_t zone = 0;
	uint32_t gid = 0;
	uint64_t clock = 0;
};

struct HeartbeatArrival {
	uint64_t atUs = 0;
	netphys::IslandHeartbeat heartbeat;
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
	std::vector<HeartbeatArrival> heartbeats; // every island heartbeat it took
	size_t unrouted = 0; // 100-byte datagrams that were neither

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
		size_t count = fz_quic_take_datagram(quic, bytes, sizeof bytes);
		if (count != (size_t)netphys::ENTITY_PACKET_BYTES) {
			return;
		}
		// Routed as the page routes: the class byte first, so a heartbeat is never taken for a cube.
		netphys::IslandHeartbeat heartbeat;
		netphys::EntityPacket packet;
		if (netphys::decodeIslandHeartbeat(bytes, count, heartbeat)) {
			heartbeats.push_back(HeartbeatArrival{ p_nowUs, heartbeat });
		} else if (netphys::decodeEntityPacket(bytes, packet) && (packet.classOwner >> 24) == netphys::CLASS_PROP) {
			arrivals.push_back(Arrival{ p_nowUs, packet.subIndex, packet.gid, packet.hlc });
		} else {
			unrouted++;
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
	bool leased = false; // stepped under a lease, whose epoch and committed tick the chain holds
	netphys::IslandTickChain chain;
	uint64_t simTicks = 0; // the ticks this node stepped since the island came up
	uint64_t heartbeatSentUs = 0; // netphysd's Island::heartbeatSentUs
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
	std::vector<HeartbeatArrival> built; // every tick's heartbeat, as a sender that beats on every tick sends
	std::map<std::pair<uint32_t, uint32_t>, uint64_t> lastSent; // each cube's last state, by zone and gid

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

	// The island ticks when one is due, and each tick commits: the island's heartbeat when one is due goes
	// first, as in netphysd, then each awake cube, or every cube when the full state is due, to every session
	// that is up.
	void streamIslands(uint64_t p_nowUs) {
		if (p_nowUs - lastTickUs < ISLAND_TICK_US) {
			return;
		}
		lastTickUs = p_nowUs;
		for (std::pair<const uint32_t, HostedIsland>& entry : islands) {
			HostedIsland& island = entry.second;
			island.simTicks++;
			if (island.leased) {
				island.chain.tick++;
			}
			netphys::IslandHeartbeat heartbeat = netphys::islandHeartbeat(
			    entry.first, NODE_A_ID, island.leased ? &island.chain : nullptr, island.simTicks);
			built.push_back(HeartbeatArrival{ p_nowUs + ONE_WAY_US, heartbeat });
			feed.beatIsland(heartbeat, island.heartbeatSentUs, p_nowUs);
			if (island.awakeTicksLeft > 0 || island.fullStateDue) {
				island.awakeTicksLeft = island.awakeTicksLeft > 0 ? island.awakeTicksLeft - 1 : 0;
				island.fullStateDue = false;
				for (uint32_t gid = 1; gid <= CUBES; gid++) {
					feed.publishPacket(cubeFrame(entry.first, gid, island.simTicks), p_nowUs);
					lastSent[{ entry.first, gid }] = island.simTicks;
				}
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

void proveFullStateWhenUp(netphys::SessionCredentials const& p_credentials,
                          netphys::SessionLeaves const& p_leaves,
                          uint32_t p_islands) {
	std::printf("space_feed_proof: full state when up: a client joins %u islands at rest\n", p_islands);
	Network network;
	Node node(network);
	for (uint32_t zone = FIRST_ZONE; zone < FIRST_ZONE + p_islands; zone++) {
		node.islands[zone] = HostedIsland{};
	}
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
	size_t cubes = 0;
	std::string perZone;
	for (uint32_t zone = FIRST_ZONE; zone < FIRST_ZONE + p_islands; zone++) {
		size_t zoneCubes = clients[0].cubesBetween(zone, START_US, FULL_STATE_END_US);
		cubes += zoneCubes;
		perZone += (perZone.empty() ? "" : ", ") + std::string("zone ") + std::to_string(zone) + " " +
		           std::to_string(zoneCubes);
	}
	char check[96];
	char detail[256];
	std::snprintf(check, sizeof check, "a session that comes up gets every cube of %u islands at rest", p_islands);
	std::snprintf(detail,
	              sizeof detail,
	              "up %llu ms after it connected; %zu of %u cubes (%s)",
	              clients[0].upUs == 0 ? 0ULL : (unsigned long long)((clients[0].upUs - START_US) / MILLISECOND_US),
	              cubes,
	              CUBES * p_islands,
	              perZone.c_str());
	report(clients[0].upUs != 0 && cubes == (size_t)CUBES * p_islands, check, detail);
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

// The bytes as lowercase hex.
std::string hexOf(const uint8_t* p_bytes, size_t p_count) {
	static const char digits[] = "0123456789abcdef";
	std::string text;
	for (size_t index = 0; index < p_count; index++) {
		text.push_back(digits[p_bytes[index] >> 4]);
		text.push_back(digits[p_bytes[index] & 15]);
	}
	return text;
}

// One row of heartbeat_golden.csv: the fields encode to the hex and the hex decodes to the fields, and the
// same bytes as a prop, as another command type or one byte short are refused.
bool heartbeatRowAgrees(std::string const& p_hex, netphys::IslandHeartbeat const& p_fields) {
	constexpr size_t CLASS_BYTE = 51; // the top byte of classOwner, a little-endian u32 at 48
	constexpr size_t TYPE_BYTE = 52; // the low byte of subIndex: the command type
	uint8_t wire[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeIslandHeartbeat(p_fields, wire);
	netphys::IslandHeartbeat decoded;
	if (hexOf(wire, sizeof wire) != p_hex || !netphys::decodeIslandHeartbeat(wire, sizeof wire, decoded) ||
	    decoded != p_fields || netphys::decodeIslandHeartbeat(wire, sizeof wire - 1, decoded)) {
		return false;
	}
	wire[CLASS_BYTE] = netphys::CLASS_PROP;
	bool propRefused = !netphys::decodeIslandHeartbeat(wire, sizeof wire, decoded);
	wire[CLASS_BYTE] = netphys::CLASS_COMMAND;
	wire[TYPE_BYTE] = netphys::COMMAND_ISLAND_HEARTBEAT + 1;
	bool otherTypeRefused = !netphys::decodeIslandHeartbeat(wire, sizeof wire, decoded);
	return propRefused && otherTypeRefused;
}

void proveHeartbeatCodec(const char* p_goldenPath) {
	std::printf("space_feed_proof: the island heartbeat codec against contract-entity-packet's vectors\n");
	std::ifstream vectors(p_goldenPath);
	std::string line;
	char detail[512];
	if (!std::getline(vectors, line) || line != "hex,zone,owner,epoch,tick,durable_tick") {
		std::snprintf(detail, sizeof detail, "%s is not the contract's heartbeat_golden.csv", p_goldenPath);
		report(false, "the heartbeat codec is the contract's", detail);
		return;
	}
	size_t rows = 0;
	size_t agreeing = 0;
	while (std::getline(vectors, line)) {
		rows++;
		char hex[2 * netphys::ENTITY_PACKET_BYTES + 1] = {};
		netphys::IslandHeartbeat fields;
		unsigned long long owner = 0;
		unsigned long long epoch = 0;
		unsigned long long tick = 0;
		unsigned long long durableTick = 0;
		if (std::sscanf(line.c_str(),
		                "%200[0-9a-f],%u,%llu,%llu,%llu,%llu",
		                hex,
		                &fields.zone,
		                &owner,
		                &epoch,
		                &tick,
		                &durableTick) != 6) {
			continue;
		}
		fields.owner = owner;
		fields.epoch = epoch;
		fields.tick = tick;
		fields.durableTick = durableTick;
		agreeing += heartbeatRowAgrees(hex, fields) ? 1 : 0;
	}
	std::snprintf(detail, sizeof detail, "%zu of %zu rows of %s agree", agreeing, rows, p_goldenPath);
	report(rows > 0 && agreeing == rows, "the heartbeat codec is the contract's", detail);
}

// The heartbeats of p_zone from p_fromUs through p_toUs, in arrival order.
std::vector<HeartbeatArrival> heartbeatsOf(std::vector<HeartbeatArrival> const& p_heartbeats,
                                           uint32_t p_zone,
                                           uint64_t p_fromUs,
                                           uint64_t p_toUs) {
	std::vector<HeartbeatArrival> found;
	for (HeartbeatArrival const& arrival : p_heartbeats) {
		if (arrival.heartbeat.zone == p_zone && arrival.atUs >= p_fromUs && arrival.atUs <= p_toUs) {
			found.push_back(arrival);
		}
	}
	return found;
}

// The narrowest and widest gaps between consecutive heartbeats; both 0 when there are fewer than two.
struct HeartbeatGaps {
	uint64_t narrowestUs = 0;
	uint64_t widestUs = 0;
};

HeartbeatGaps gapsOf(std::vector<HeartbeatArrival> const& p_heartbeats) {
	HeartbeatGaps gaps;
	for (size_t index = 1; index < p_heartbeats.size(); index++) {
		uint64_t gapUs = p_heartbeats[index].atUs - p_heartbeats[index - 1].atUs;
		gaps.narrowestUs = index == 1 ? gapUs : std::min(gaps.narrowestUs, gapUs);
		gaps.widestUs = std::max(gaps.widestUs, gapUs);
	}
	return gaps;
}

// "N, the first T after, gaps A to B ms" for a detail line.
std::string describeBeats(std::vector<HeartbeatArrival> const& p_heartbeats, uint64_t p_sinceUs) {
	char first[32];
	char text[128];
	HeartbeatGaps gaps = gapsOf(p_heartbeats);
	std::snprintf(text,
	              sizeof text,
	              "%zu, the first %s after, gaps %llu to %llu ms",
	              p_heartbeats.size(),
	              millisecondsAfter(p_heartbeats.empty() ? 0 : p_heartbeats.front().atUs, p_sinceUs, first),
	              (unsigned long long)(gaps.narrowestUs / MILLISECOND_US),
	              (unsigned long long)(gaps.widestUs / MILLISECOND_US));
	return text;
}

// The heartbeats that do not name A and p_epoch, whose tick is not their durable tick, or whose tick does
// not go up.
size_t misstatedHeartbeats(std::vector<HeartbeatArrival> const& p_heartbeats, uint64_t p_epoch) {
	size_t misstated = 0;
	uint64_t previousTick = 0;
	for (HeartbeatArrival const& arrival : p_heartbeats) {
		netphys::IslandHeartbeat const& heartbeat = arrival.heartbeat;
		bool stated = heartbeat.owner == NODE_A_ID && heartbeat.epoch == p_epoch &&
		              heartbeat.tick == heartbeat.durableTick && heartbeat.tick > previousTick;
		misstated += stated ? 0 : 1;
		previousTick = heartbeat.tick;
	}
	return misstated;
}

// Steady beats of one zone over a window: some, the first soon after p_sinceUs, and each gap a period or
// at most a tick more.
bool beatsSteadily(std::vector<HeartbeatArrival> const& p_heartbeats, uint64_t p_sinceUs, uint64_t p_firstLimitUs) {
	HeartbeatGaps gaps = gapsOf(p_heartbeats);
	return p_heartbeats.size() >= 2 && p_heartbeats.front().atUs - p_sinceUs <= p_firstLimitUs &&
	       gaps.narrowestUs >= netphys::ISLAND_HEARTBEAT_PERIOD_US && gaps.widestUs <= HEARTBEAT_GAP_LIMIT_US;
}

void proveIslandHeartbeat(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: island heartbeat: two islands at rest, one dropped and taken back\n");
	Network network;
	Node node(network);
	HostedIsland leased;
	leased.leased = true;
	leased.chain.epoch = HEARTBEAT_EPOCH;
	leased.chain.tick = HEARTBEAT_FIRST_TICK;
	node.islands[FIRST_ZONE] = leased;
	node.islands[SECOND_ZONE] = leased;
	std::vector<Client> clients(1);
	clients[0].localPort = 50051;
	if (!clients[0].connect(p_leaves, START_US)) {
		report(false, "clients connect", "an fz client could not connect");
		freeClients(clients);
		return;
	}
	uint64_t durableAtDrop = 0;
	for (uint64_t nowUs = START_US; nowUs <= HEARTBEAT_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		node.feed.reapClosed();
		node.armFullState();
		node.serve(nowUs);
		if (nowUs == HEARTBEAT_DROP_US) {
			durableAtDrop = node.islands[SECOND_ZONE].chain.tick;
			node.islands.erase(SECOND_ZONE); // fenced out: netphysd stops stepping the island and erases it
		}
		if (nowUs == HEARTBEAT_TAKE_BACK_US) {
			HostedIsland takenBack; // as islandSlot makes it: no heartbeat yet and no ticks of its own
			takenBack.leased = true;
			takenBack.chain.epoch = HEARTBEAT_TAKE_BACK_EPOCH;
			takenBack.chain.tick = durableAtDrop + HEARTBEAT_TICKS_COMMITTED_ELSEWHERE;
			node.islands[SECOND_ZONE] = takenBack;
		}
		node.streamIslands(nowUs);
		sendFromClients(network, clients, nowUs);
	}
	Client const& client = clients[0];
	uint64_t upUs = client.upUs;
	uint64_t droppedUs = HEARTBEAT_DROP_US + ONE_WAY_US + MILLISECOND_US; // none in flight from here
	std::vector<HeartbeatArrival> first = heartbeatsOf(client.heartbeats, FIRST_ZONE, upUs, HEARTBEAT_END_US);
	std::vector<HeartbeatArrival> secondBefore = heartbeatsOf(client.heartbeats, SECOND_ZONE, upUs, HEARTBEAT_DROP_US);
	std::vector<HeartbeatArrival> secondDropped =
	    heartbeatsOf(client.heartbeats, SECOND_ZONE, droppedUs, HEARTBEAT_TAKE_BACK_US);
	std::vector<HeartbeatArrival> secondBack =
	    heartbeatsOf(client.heartbeats, SECOND_ZONE, HEARTBEAT_TAKE_BACK_US, HEARTBEAT_END_US);
	char detail[512];
	char firstAfter[32];

	std::snprintf(detail,
	              sizeof detail,
	              "after the session came up, zone 1: %s; zone 2 before the drop: %s",
	              describeBeats(first, upUs).c_str(),
	              describeBeats(secondBefore, upUs).c_str());
	report(upUs != 0 && beatsSteadily(first, upUs, HEARTBEAT_GAP_LIMIT_US + ONE_WAY_US) &&
	           beatsSteadily(secondBefore, upUs, HEARTBEAT_GAP_LIMIT_US + ONE_WAY_US),
	       "each island at rest beats every 125 ms",
	       detail);
	std::vector<HeartbeatArrival> plantFirst = heartbeatsOf(node.built, FIRST_ZONE, upUs, HEARTBEAT_END_US);
	std::snprintf(detail, sizeof detail, "zone 1: %s", describeBeats(plantFirst, upUs).c_str());
	report(!beatsSteadily(plantFirst, upUs, HEARTBEAT_GAP_LIMIT_US + ONE_WAY_US),
	       "a planted sender that beats on every tick fails the rule",
	       detail);

	size_t misstated = misstatedHeartbeats(first, HEARTBEAT_EPOCH) +
	                   misstatedHeartbeats(secondBefore, HEARTBEAT_EPOCH) +
	                   misstatedHeartbeats(secondBack, HEARTBEAT_TAKE_BACK_EPOCH);
	size_t stated = first.size() + secondBefore.size() + secondBack.size();
	std::snprintf(detail, sizeof detail, "%zu of %zu heartbeats misstated", misstated, stated);
	report(
	    stated > 0 && misstated == 0, "a heartbeat names the node, the lease's epoch and the committed tick", detail);

	std::snprintf(detail,
	              sizeof detail,
	              "%zu cube frames, %zu heartbeats, %zu 100-byte datagrams that were neither",
	              client.arrivals.size(),
	              client.heartbeats.size(),
	              client.unrouted);
	report(!client.arrivals.empty() && !client.heartbeats.empty() && client.unrouted == 0,
	       "every 100-byte datagram is a cube frame or a heartbeat",
	       detail);

	std::snprintf(detail,
	              sizeof detail,
	              "%zu zone 2 heartbeats before the drop, %zu from %llu ms after it until it was taken back",
	              secondBefore.size(),
	              secondDropped.size(),
	              (unsigned long long)((droppedUs - HEARTBEAT_DROP_US) / MILLISECOND_US));
	report(!secondBefore.empty() && secondDropped.empty(), "an island the node stops stepping stops beating", detail);

	uint64_t takenBackTick = durableAtDrop + HEARTBEAT_TICKS_COMMITTED_ELSEWHERE;
	bool backAtOnce = !secondBack.empty() &&
	                  secondBack.front().atUs - HEARTBEAT_TAKE_BACK_US <= ISLAND_TICK_US + ONE_WAY_US + MILLISECOND_US;
	bool backFromLease = !secondBack.empty() && secondBack.front().heartbeat.epoch == HEARTBEAT_TAKE_BACK_EPOCH &&
	                     secondBack.front().heartbeat.tick == takenBackTick + 1;
	std::snprintf(
	    detail,
	    sizeof detail,
	    "first %s after it was taken back, epoch %llu, tick %llu (the lease's tick was %llu)",
	    millisecondsAfter(secondBack.empty() ? 0 : secondBack.front().atUs, HEARTBEAT_TAKE_BACK_US, firstAfter),
	    (unsigned long long)(secondBack.empty() ? 0 : secondBack.front().heartbeat.epoch),
	    (unsigned long long)(secondBack.empty() ? 0 : secondBack.front().heartbeat.tick),
	    (unsigned long long)takenBackTick);
	report(backAtOnce && backFromLease,
	       "an island the node takes back beats on its first tick, at the new epoch, from the lease's tick",
	       detail);
	freeClients(clients);
}

// The widest gap in p_heartbeats over the window from p_fromUs to p_toUs, its ends included.
uint64_t widestGapOver(std::vector<HeartbeatArrival> const& p_heartbeats, uint64_t p_fromUs, uint64_t p_toUs) {
	uint64_t previousUs = p_fromUs;
	uint64_t widestUs = 0;
	for (HeartbeatArrival const& arrival : p_heartbeats) {
		widestUs = std::max(widestUs, arrival.atUs - previousUs);
		previousUs = arrival.atUs;
	}
	return std::max(widestUs, p_toUs - previousUs);
}

void proveIslandsSettle(netphys::SessionCredentials const& p_credentials, netphys::SessionLeaves const& p_leaves) {
	std::printf("space_feed_proof: islands settle: three islands wake for a second, then come to rest\n");
	Network network;
	Node node(network);
	for (uint32_t zone = FIRST_ZONE; zone < FIRST_ZONE + MOST_ISLANDS; zone++) {
		node.islands[zone] = HostedIsland{};
	}
	std::vector<Client> clients(1);
	clients[0].localPort = 50061;
	if (!clients[0].connect(p_leaves, START_US)) {
		report(false, "clients connect", "an fz client could not connect");
		freeClients(clients);
		return;
	}
	size_t mostPending = 0;
	for (uint64_t nowUs = START_US; nowUs <= SETTLE_END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		deliver(network, node, clients, p_credentials, nowUs);
		node.feed.flush(nowUs);
		node.feed.reapClosed();
		node.armFullState();
		node.serve(nowUs);
		if (nowUs == SETTLE_WAKE_US) {
			for (std::pair<const uint32_t, HostedIsland>& entry : node.islands) {
				entry.second.awakeTicksLeft = SETTLE_AWAKE_TICKS;
			}
		}
		node.streamIslands(nowUs);
		for (std::pair<const uint64_t, netphys::SpaceSession>& entry : node.feed) {
			mostPending = std::max(mostPending, entry.second.outbox.pendingStates());
		}
		sendFromClients(network, clients, nowUs);
	}
	Client const& client = clients[0];
	std::map<std::pair<uint32_t, uint32_t>, uint64_t> held; // the state the client holds of each cube
	for (Arrival const& arrival : client.arrivals) {
		held[{ arrival.zone, arrival.gid }] = arrival.clock;
	}
	std::string stale;
	size_t holding = 0;
	for (std::pair<const std::pair<uint32_t, uint32_t>, uint64_t> const& sent : node.lastSent) {
		auto found = held.find(sent.first);
		if (found != held.end() && found->second == sent.second) {
			holding++;
		} else if (stale.size() < 160) {
			stale += " " + std::to_string(sent.first.first) + "/" + std::to_string(sent.first.second);
		}
	}
	char detail[512];
	std::snprintf(detail,
	              sizeof detail,
	              "%zu of %zu cubes hold the last state sent;%s%s",
	              holding,
	              node.lastSent.size(),
	              stale.empty() ? "" : " not (zone/gid):",
	              stale.c_str());
	report(client.upUs != 0 && node.lastSent.size() == (size_t)MOST_ISLANDS * CUBES && holding == node.lastSent.size(),
	       "each cube holds the state it came to rest in",
	       detail);

	std::string gaps;
	bool noneLost = client.upUs != 0;
	for (uint32_t zone = FIRST_ZONE; zone < FIRST_ZONE + MOST_ISLANDS; zone++) {
		uint64_t toUs = SETTLE_WAKE_US + SETTLE_AWAKE_US;
		std::vector<HeartbeatArrival> beats = heartbeatsOf(client.heartbeats, zone, SETTLE_WAKE_US, toUs);
		uint64_t widestUs = widestGapOver(beats, SETTLE_WAKE_US, toUs);
		noneLost = noneLost && widestUs < LOST_HEARTBEAT_GAP_US;
		gaps += (gaps.empty() ? "" : "; ") + std::string("zone ") + std::to_string(zone) + " " +
		        std::to_string(beats.size()) + ", widest gap " + std::to_string(widestUs / MILLISECOND_US) + " ms";
	}
	std::snprintf(detail, sizeof detail, "heartbeats in the awake second: %s", gaps.c_str());
	report(noneLost, "no island loses a heartbeat while three islands are awake", detail);

	std::snprintf(detail, sizeof detail, "at most %zu pending, for %u entities", mostPending, OUTBOX_ENTITIES);
	report(mostPending <= OUTBOX_ENTITIES, "a session's outbox holds at most one state per entity", detail);
	freeClients(clients);
}

uint64_t littleEndian(const uint8_t* p_bytes, size_t p_count) {
	uint64_t value = 0;
	for (size_t index = 0; index < p_count; index++) {
		value |= (uint64_t)p_bytes[index] << (8 * index);
	}
	return value;
}

void putLittleEndian(uint64_t p_value, size_t p_count, uint8_t* r_bytes) {
	for (size_t index = 0; index < p_count; index++) {
		r_bytes[index] = (uint8_t)(p_value >> (8 * index));
	}
}

// Entity p_index of the outbox run: the heartbeat, then the cubes, of each island in turn.
netphys::SessionOutbox::Entity outboxEntity(uint32_t p_index) {
	uint32_t zone = FIRST_ZONE + p_index / (CUBES + 1);
	uint32_t member = p_index % (CUBES + 1);
	return member == 0 ? netphys::SessionOutbox::Entity{ netphys::CLASS_COMMAND, zone, 0 }
	                   : netphys::SessionOutbox::Entity{ netphys::CLASS_PROP, zone, member };
}

// The planted defect: one FIFO for states and replies that drops the newest datagram when it is full.
class PlantedFifo {
public:
	void putState(netphys::SessionOutbox::Entity const& /*p_entity*/, const uint8_t* p_bytes, size_t p_count) {
		put(p_bytes, p_count);
	}
	void putReply(const uint8_t* p_bytes, size_t p_count, uint64_t /*p_nowUs*/) { put(p_bytes, p_count); }
	size_t take(uint8_t* r_out, size_t p_capacity, uint64_t /*p_nowUs*/) {
		if (queue.empty() || queue.front().size() > p_capacity) {
			return 0;
		}
		size_t count = queue.front().size();
		std::copy(queue.front().begin(), queue.front().end(), r_out);
		queue.pop_front();
		return count;
	}
	size_t pendingStates() const { return queue.size(); }

private:
	void put(const uint8_t* p_bytes, size_t p_count) {
		if (queue.size() < PLANTED_FIFO_DEPTH) {
			queue.emplace_back(p_bytes, p_bytes + p_count);
		}
	}
	std::deque<std::vector<uint8_t>> queue;
};

struct OutboxReply {
	uint64_t putUs = 0;
	uint64_t firstChanceUs = 0; // the first step after its put in which the link takes
	bool taken = false;
};

struct OutboxTally {
	size_t statesTaken = 0;
	size_t staleStates = 0; // taken when a newer state of the entity had been put
	size_t mostPending = 0;
	size_t lastStatesOut = 0; // entities whose last state went out
	uint64_t hotWidestGapUs = 0; // the hot entity's longest wait to go out while the link is short
	size_t repliesOutOfTurn = 0; // taken after their first chance, or out of order
	size_t repliesTooOld = 0; // taken REPLY_LIFETIME_US old or older
	size_t repliesLost = 0; // younger than REPLY_LIFETIME_US at their first chance, and never taken
	std::vector<OutboxReply> replies;
};

// How many datagrams the link takes in the step at p_nowUs.
uint32_t outboxTakesAt(uint64_t p_nowUs) {
	if (p_nowUs < OUTBOX_STALL_US) {
		return OUTBOX_TAKES_PER_STEP;
	}
	return p_nowUs < OUTBOX_RESUME_US ? 0 : OUTBOX_DRAIN_TAKES_PER_STEP;
}

bool outboxReplyDue(uint64_t p_nowUs) {
	if (p_nowUs < OUTBOX_STALL_US) {
		return p_nowUs % OUTBOX_REPLY_PERIOD_US == 0;
	}
	return std::find(std::begin(OUTBOX_STALL_REPLIES_US), std::end(OUTBOX_STALL_REPLIES_US), p_nowUs) !=
	       std::end(OUTBOX_STALL_REPLIES_US);
}

// The outbox run. In each step the node puts its states, then a reply when one is due, and then the link
// takes what it takes in that step.
template <class Outbox>
OutboxTally runOutbox(Outbox& r_outbox) {
	OutboxTally tally;
	std::vector<uint64_t> newest(OUTBOX_ENTITIES, 0); // the version of each entity's newest state put
	std::vector<uint64_t> lastTaken(OUTBOX_ENTITIES, 0);
	uint64_t version = 0;
	uint32_t nextEntity = 0;
	size_t nextReply = 0; // in order, the next reply that may be taken
	uint64_t hotTakenUs = 0;
	for (uint64_t nowUs = 0; nowUs <= OUTBOX_END_US; nowUs += STEP_US) {
		if (nowUs < OUTBOX_RESUME_US) {
			for (uint32_t put = 0; put < OUTBOX_PUTS_PER_STEP; put++) {
				uint8_t state[netphys::ENTITY_PACKET_BYTES] = {};
				putLittleEndian(nextEntity, 4, state);
				putLittleEndian(++version, 8, state + 4);
				newest[nextEntity] = version;
				r_outbox.putState(outboxEntity(nextEntity), state, sizeof state);
				nextEntity = (nextEntity + 1) % OUTBOX_ENTITIES;
			}
			uint8_t hot[netphys::ENTITY_PACKET_BYTES] = {};
			putLittleEndian(OUTBOX_HOT_ENTITY, 4, hot);
			putLittleEndian(++version, 8, hot + 4);
			newest[OUTBOX_HOT_ENTITY] = version;
			r_outbox.putState(outboxEntity(OUTBOX_HOT_ENTITY), hot, sizeof hot);
			if (outboxReplyDue(nowUs)) {
				uint8_t reply[OUTBOX_REPLY_BYTES] = {};
				putLittleEndian(tally.replies.size(), OUTBOX_REPLY_BYTES, reply);
				r_outbox.putReply(reply, sizeof reply, nowUs);
				tally.replies.push_back(
				    OutboxReply{ nowUs, nowUs < OUTBOX_STALL_US ? nowUs : OUTBOX_RESUME_US, false });
			}
		}
		tally.mostPending = std::max(tally.mostPending, r_outbox.pendingStates());
		for (uint32_t take = 0; take < outboxTakesAt(nowUs); take++) {
			uint8_t datagram[FZ_WT_DATAGRAM_MAX];
			size_t count = r_outbox.take(datagram, sizeof datagram, nowUs);
			if (count == OUTBOX_REPLY_BYTES) {
				size_t sequence = littleEndian(datagram, OUTBOX_REPLY_BYTES);
				OutboxReply& reply = tally.replies[sequence];
				reply.taken = true;
				tally.repliesOutOfTurn += nowUs != reply.firstChanceUs || sequence < nextReply ? 1 : 0;
				tally.repliesTooOld += nowUs - reply.putUs >= netphys::REPLY_LIFETIME_US ? 1 : 0;
				nextReply = sequence + 1;
			} else if (count == netphys::ENTITY_PACKET_BYTES) {
				uint32_t entity = (uint32_t)littleEndian(datagram, 4);
				uint64_t taken = littleEndian(datagram + 4, 8);
				tally.statesTaken++;
				tally.staleStates += taken != newest[entity] ? 1 : 0;
				lastTaken[entity] = taken;
				if (entity == OUTBOX_HOT_ENTITY && nowUs < OUTBOX_STALL_US) {
					tally.hotWidestGapUs = std::max(tally.hotWidestGapUs, nowUs - hotTakenUs);
					hotTakenUs = nowUs;
				}
			} else {
				break;
			}
		}
	}
	for (uint32_t entity = 0; entity < OUTBOX_ENTITIES; entity++) {
		tally.lastStatesOut += lastTaken[entity] == newest[entity] ? 1 : 0;
	}
	tally.hotWidestGapUs = std::max(tally.hotWidestGapUs, OUTBOX_STALL_US - hotTakenUs);
	for (OutboxReply const& reply : tally.replies) {
		bool young = reply.firstChanceUs - reply.putUs < netphys::REPLY_LIFETIME_US;
		tally.repliesLost += young && !reply.taken ? 1 : 0;
	}
	return tally;
}

std::string describeOutbox(OutboxTally const& p_tally) {
	char text[448];
	std::snprintf(text,
	              sizeof text,
	              "%zu of %zu states taken stale; at most %zu pending for %u entities; %zu of %u entities' last "
	              "states out; the hot entity waited at most %llu ms (a round is %llu ms); of %zu replies, %zu out "
	              "of turn, %zu taken too old, %zu young ones lost",
	              p_tally.staleStates,
	              p_tally.statesTaken,
	              p_tally.mostPending,
	              OUTBOX_ENTITIES,
	              p_tally.lastStatesOut,
	              OUTBOX_ENTITIES,
	              (unsigned long long)(p_tally.hotWidestGapUs / MILLISECOND_US),
	              (unsigned long long)(OUTBOX_ROUND_US / MILLISECOND_US),
	              p_tally.replies.size(),
	              p_tally.repliesOutOfTurn,
	              p_tally.repliesTooOld,
	              p_tally.repliesLost);
	return text;
}

void proveSessionOutbox() {
	std::printf("space_feed_proof: session outbox: a link that takes fewer than half the states put, then stalls\n");
	netphys::SessionOutbox outbox;
	OutboxTally tally = runOutbox(outbox);
	std::string detail = describeOutbox(tally);
	report(tally.statesTaken > 0 && tally.staleStates == 0, "each state taken is its entity's newest", detail.c_str());
	report(tally.mostPending <= OUTBOX_ENTITIES, "the outbox holds at most one state per entity", detail.c_str());
	report(tally.lastStatesOut == OUTBOX_ENTITIES, "every entity's last state goes out", detail.c_str());
	report(tally.hotWidestGapUs <= 2 * OUTBOX_ROUND_US,
	       "an entity that changes in every step still goes out in its turn",
	       detail.c_str());
	report(!tally.replies.empty() && tally.repliesOutOfTurn == 0,
	       "a reply goes ahead of every state, in order",
	       detail.c_str());
	report(tally.repliesTooOld == 0 && tally.repliesLost == 0,
	       "a reply goes until it is REPLY_LIFETIME_US old, and not after",
	       detail.c_str());
	PlantedFifo planted;
	OutboxTally plantedTally = runOutbox(planted);
	detail = describeOutbox(plantedTally);
	report(plantedTally.staleStates > 0 && plantedTally.lastStatesOut < OUTBOX_ENTITIES,
	       "a planted FIFO with tail-drop sends superseded states and loses last ones",
	       detail.c_str());
}

} // namespace

int main(int argc, char** argv) {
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

	proveHeartbeatCodec(argc > 1 ? argv[1] : "fdbserver/netphys/tools/heartbeat_golden.csv");
	proveLabCrash(credentials, leaves);
	for (uint32_t islands = 1; islands <= MOST_ISLANDS; islands++) {
		proveFullStateWhenUp(credentials, leaves, islands);
	}
	proveIslandsSettle(credentials, leaves);
	proveSessionOutbox();
	proveDatagramsTogether(credentials, leaves);
	provePushRuns(credentials, leaves);
	proveIslandHeartbeat(credentials, leaves);

	fz_ca_free(ca);
	std::printf("space_feed_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	return g_failures == 0 ? 0 : 1;
}
