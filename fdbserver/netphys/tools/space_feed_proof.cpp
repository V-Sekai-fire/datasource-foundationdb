/*
 * space_feed_proof.cpp — netphysd's session table (NetphysFeed.h) over real fz engines, with no FDB and
 * no sockets: an in-memory network with 10 ms one way, and a virtual clock that steps 1 ms. A node turn
 * runs in netphysd's order: receive, flush, reap, then the island tick that streams awake cubes.
 *
 * The lab crash (exit 139 after a RESET, two live sessions plus stale ones): node A serves one island to
 * two live clients, which push a hand pose every 100 ms as a window holding a cube does, and to one stale
 * client. The stale client leaves, and its connection idles out, so picoquic deletes it. Then a world
 * reset wakes every cube for ten ticks, and A streams each awake cube to every session that reports up. A session whose
 * connection is gone must report closed from its own record, refuse datagrams without touching the deleted connection,
 * and be freed in the turn it closed; the live sessions must get every cube of the reset. Freed memory is filled with a
 * fixed byte, so a read of a deleted connection faults here every time instead of by chance.
 */
#include "fdbserver/netphys/NetphysFeed.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <malloc.h>

#include <cstdint>
#include <cstdio>
#include <deque>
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
constexpr uint32_t ZONE = 1;
constexpr uint32_t CUBES = 16;

// The stale client leaves here. picoquic's default idle timeout (30 s) then closes A's end of it.
constexpr uint64_t STALE_LEAVES_US = START_US + 500 * MILLISECOND_US;
constexpr uint64_t STALE_CLOSED_LIMIT_US = 31 * SECOND_US;
constexpr uint64_t HAND_POSE_PERIOD_US = 100 * MILLISECOND_US;
// The reset comes once the stale connection is gone, and wakes every cube for about ten ticks.
constexpr uint64_t RESET_US = STALE_LEAVES_US + STALE_CLOSED_LIMIT_US;
constexpr int RESET_AWAKE_TICKS = 10;
constexpr uint64_t END_US = RESET_US + SECOND_US;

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

netphys::EntityPacket cubeFrame(uint32_t p_gid) {
	netphys::EntityPacket packet;
	packet.gid = p_gid;
	packet.classOwner = (uint32_t)netphys::CLASS_PROP << 24;
	packet.subIndex = ZONE;
	return packet;
}

// A browser-like client session. It keeps fz's defaults, so only the node can bound its lifetime.
struct Client {
	uint16_t localPort = 0;
	bool stale = false; // leaves at STALE_LEAVES_US
	fz_quic* quic = nullptr;
	uint64_t upUs = 0;
	uint64_t lastHandPoseUs = 0;
	std::set<uint32_t> cubesAfterReset;

	bool running(uint64_t p_nowUs) const { return !stale || p_nowUs < STALE_LEAVES_US; }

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
		    netphys::decodeEntityPacket(bytes, packet) && packet.subIndex == ZONE && p_nowUs >= RESET_US) {
			cubesAfterReset.insert(packet.gid);
		}
	}

	void send(Network& p_network, uint64_t p_nowUs) {
		if (!stale && upUs != 0 && p_nowUs - lastHandPoseUs >= HAND_POSE_PERIOD_US) {
			uint8_t handPose[netphys::ENTITY_PACKET_BYTES];
			netphys::encodeEntityPacket(cubeFrame(5), handPose);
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
};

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

	Network network;
	netphys::SpaceFeed nodeA(
	    NODE_IP, NODE_A_PORT, [&network](uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		    network.post(NODE_IP, NODE_A_PORT, p_toIp, p_toPort, p_bytes, p_count);
	    });
	std::vector<Client> clients(3);
	std::vector<NodeSessionWatch> watches(clients.size());
	for (size_t index = 0; index < clients.size(); index++) {
		Client& client = clients[index];
		client.localPort = (uint16_t)(50001 + index);
		client.stale = index == 2;
		client.quic = fz_quic_new(0, leaves.clientCertificate, leaves.clientKey, leaves.root, START_US);
		if (client.quic == nullptr ||
		    fz_quic_connect(client.quic, NODE_IP, NODE_A_PORT, netphys::SESSION_SERVER_NAME, START_US) != 0) {
			std::printf("space_feed_proof: FAIL  client %zu could not connect\n", index);
			return 1;
		}
		watches[index].clientPort = client.localPort;
	}

	uint64_t lastTickUs = START_US;
	int awakeTicksLeft = 0;
	for (uint64_t nowUs = START_US; nowUs <= END_US; nowUs += STEP_US) {
		network.nowUs = nowUs;
		feedEntropy();
		while (!network.inFlight.empty() && network.inFlight.front().deliverUs <= nowUs) {
			Datagram datagram = std::move(network.inFlight.front());
			network.inFlight.pop_front();
			if (datagram.toIp == NODE_IP && datagram.toPort == NODE_A_PORT) {
				nodeA.receive(datagram.bytes.data(),
				              datagram.bytes.size(),
				              datagram.fromIp,
				              datagram.fromPort,
				              credentials,
				              nowUs);
				continue;
			}
			for (Client& client : clients) {
				if (datagram.toPort == client.localPort && client.running(nowUs)) {
					client.receive(datagram, nowUs);
				}
			}
		}
		nodeA.flush(nowUs);
		observeBeforeReap(nodeA, watches, nowUs);
		nodeA.reapClosed();
		observeAfterReap(nodeA, watches, nowUs);
		if (nowUs == STALE_LEAVES_US) {
			std::printf("space_feed_proof: the stale client leaves at %llu ms\n",
			            (unsigned long long)((nowUs - START_US) / MILLISECOND_US));
		}
		if (nowUs == RESET_US) {
			std::printf("space_feed_proof: world reset at %llu ms: every cube streams to the %zu sessions that report "
			            "up\n",
			            (unsigned long long)((nowUs - START_US) / MILLISECOND_US),
			            sessionsReportingUp(nodeA));
			std::fflush(stdout);
			awakeTicksLeft = RESET_AWAKE_TICKS;
		}
		if (nowUs - lastTickUs >= ISLAND_TICK_US) {
			lastTickUs = nowUs;
			if (awakeTicksLeft > 0) {
				awakeTicksLeft--;
				for (uint32_t gid = 1; gid <= CUBES; gid++) {
					nodeA.publishPacket(cubeFrame(gid), nowUs);
				}
			}
		}
		for (Client& client : clients) {
			if (client.running(nowUs)) {
				client.send(network, nowUs);
			}
		}
	}

	char detail[256];
	char when[32];
	bool allUp = true;
	for (size_t index = 0; index < clients.size(); index++) {
		allUp = allUp && clients[index].upUs != 0 && watches[index].upUs != 0;
	}
	report(allUp, "sessions come up", "three clients, each up on both ends");
	bool liveKept = true;
	bool resetDelivered = true;
	for (size_t index = 0; index < clients.size(); index++) {
		if (!clients[index].stale) {
			liveKept =
			    liveKept && watches[index].upUs != 0 && watches[index].closedUs == 0 && watches[index].freedUs == 0;
			resetDelivered = resetDelivered && clients[index].cubesAfterReset.size() == CUBES;
		}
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
	std::snprintf(detail,
	              sizeof detail,
	              "%zu and %zu of %u cubes",
	              clients[0].cubesAfterReset.size(),
	              clients[1].cubesAfterReset.size(),
	              CUBES);
	report(resetDelivered, "reset reaches every live session", detail);

	for (Client& client : clients) {
		fz_quic_free(client.quic);
	}
	fz_ca_free(ca);
	std::printf("space_feed_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	return g_failures == 0 ? 0 : 1;
}
