/*
 * NetphysFeed.h — the WebTransport sessions of the space on one node.
 *
 * netphysd holds one fz server engine per peer address and streams every island it hosts to every
 * session that is up, with each island's heartbeat. The table is sans-io like fz: the host passes
 * datagrams and time in, and a sender puts outgoing datagrams on its wire (a UDP socket in netphysd, an
 * in-memory network in the gate).
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSFEED_H
#define FDBSERVER_NETPHYS_NETPHYSFEED_H
#pragma once

#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/NetphysWire.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace netphys {

inline constexpr const char* SESSION_SERVER_NAME = "server.fdb.fabric.internal";
inline constexpr const char* SESSION_CLIENT_NAME = "client.fdb.fabric.internal";

// A server leaf and a client leaf from the session CA, as PEM text.
struct SessionLeaves {
	char root[8192] = {};
	char serverCertificate[8192] = {};
	char serverKey[8192] = {};
	char clientCertificate[8192] = {};
	char clientKey[8192] = {};
};

// Issue both leaves from p_ca, valid from a minute before p_now for p_seconds.
bool issueSessionLeaves(fz_ca* p_ca, int64_t p_now, int64_t p_seconds, SessionLeaves& r_leaves);

// The leaf a new session presents. A rotated leaf applies to the sessions made after the rotation.
struct SessionCredentials {
	const char* certificatePem = nullptr;
	const char* keyPem = nullptr;
	const char* rootPem = nullptr;
	bool requireClientCertificate = true;
};

struct SpaceSession {
	fz_quic* quic = nullptr;
	uint32_t ip = 0;
	uint16_t port = 0;
};

// A datagram a session that is up received, for the host to serve.
struct SessionDatagram {
	SpaceSession* session = nullptr;
	std::vector<uint8_t> bytes;
};

using DatagramSender = std::function<void(uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count)>;

// How often a node tells every session that it still steps an island. A client that hears none for a
// zone in three periods treats the island's authority as gone.
inline constexpr uint64_t ISLAND_HEARTBEAT_PERIOD_US = 125000;

// What a node says of an island it steps. Under a lease (p_lease) that is the lease's epoch and the
// chain's committed tick, which carries on across a takeover; without one, epoch 0 and the node's own
// count of ticks. Frames go out only after their tick commits, so the tick is also the durable tick.
inline IslandHeartbeat islandHeartbeat(uint32_t p_zone,
                                       uint64_t p_node,
                                       IslandTickChain const* p_lease,
                                       uint64_t p_simTicks) {
	IslandHeartbeat heartbeat;
	heartbeat.zone = p_zone;
	heartbeat.owner = p_node;
	heartbeat.tick = p_simTicks;
	if (p_lease != nullptr) {
		heartbeat.epoch = p_lease->epoch;
		heartbeat.tick = p_lease->tick;
	}
	heartbeat.durableTick = heartbeat.tick;
	return heartbeat;
}

class SpaceFeed {
public:
	SpaceFeed(uint32_t p_localIp, uint16_t p_localPort, DatagramSender p_send);
	~SpaceFeed();
	SpaceFeed(const SpaceFeed&) = delete;
	SpaceFeed& operator=(const SpaceFeed&) = delete;

	// Hand one inbound datagram to its peer's session. True when the datagram made a new session.
	bool receive(const uint8_t* p_bytes,
	             size_t p_count,
	             uint32_t p_fromIp,
	             uint16_t p_fromPort,
	             SessionCredentials const& p_credentials,
	             uint64_t p_nowUs);

	// Free the sessions whose connection has closed, and return how many. Call once per loop turn,
	// outside every loop over the sessions: nothing else frees a session.
	size_t reapClosed();

	// How many sessions came up since the last call. Call after reapClosed.
	size_t takeSessionsUp();

	// The datagrams the sessions that are up received since the last call, in the order they arrived. Call
	// after reapClosed: each names a session that is held.
	std::vector<SessionDatagram> takeDatagrams();

	// To every session that is up.
	void publish(const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs);
	void publishPacket(EntityPacket const& p_packet, uint64_t p_nowUs);
	void sendTo(SpaceSession& p_session, const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs);
	// An island's heartbeat, to every session that is up, when one is due: none since the island came up
	// (r_sentUs 0) or the last ISLAND_HEARTBEAT_PERIOD_US ago. Call it after the frames of each tick the
	// island commits, so a node that stops stepping it stops beating. True when the heartbeat went.
	bool beatIsland(IslandHeartbeat const& p_heartbeat, uint64_t& r_sentUs, uint64_t p_nowUs);
	// Put every datagram the sessions have ready on the wire, timers included.
	void flush(uint64_t p_nowUs);

	// Microseconds until the earliest session timer, at most p_capUs.
	uint64_t untilNextWakeUs(uint64_t p_nowUs, uint64_t p_capUs);

	size_t size() const { return sessions.size(); }
	bool empty() const { return sessions.empty(); }
	std::map<uint64_t, SpaceSession>::iterator begin() { return sessions.begin(); }
	std::map<uint64_t, SpaceSession>::iterator end() { return sessions.end(); }

private:
	struct Arrival {
		uint64_t sessionKey = 0;
		std::vector<uint8_t> bytes;
	};

	// fz's receiver: every datagram the session in receive() takes, appended in arrival order.
	static void collectDatagram(void* p_feed, const uint8_t* p_bytes, size_t p_count);
	void flushSession(SpaceSession& p_session, uint64_t p_nowUs);

	uint32_t localIp = 0;
	uint16_t localPort = 0;
	DatagramSender send;
	std::map<uint64_t, SpaceSession> sessions; // keyed by the peer's ip:port
	std::vector<Arrival> arrivals;
	std::set<uint64_t> sessionsUp; // the sessions takeSessionsUp has counted
	uint64_t receivingKey = 0; // the session fz_quic_incoming is feeding
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSFEED_H
