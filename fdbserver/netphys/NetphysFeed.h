/*
 * NetphysFeed.h — the WebTransport sessions of the space on one node.
 *
 * netphysd holds one fz server engine per peer address and streams every island it hosts to every
 * session that is up: the cubes awake each tick, and the cubes at rest to a session that is owed the
 * island's full state. The table is sans-io like fz: the host passes datagrams and time in, and a sender
 * puts outgoing datagrams on its wire (a UDP socket in netphysd, an in-memory network in the gate).
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSFEED_H
#define FDBSERVER_NETPHYS_NETPHYSFEED_H
#pragma once

#include "fdbserver/netphys/NetphysWire.h"

#include "fz_ca.h"
#include "fz_quic.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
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
	uint64_t upSequence = 0; // 1 for the first session the feed saw come up; 0 while not up
};

using DatagramSender = std::function<void(uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count)>;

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

	// To every session that is up.
	void publish(const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs);
	void publishPacket(EntityPacket const& p_packet, uint64_t p_nowUs);
	void sendTo(SpaceSession& p_session, const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs);
	// Put every datagram the sessions have ready on the wire, timers included.
	void flush(uint64_t p_nowUs);

	// Microseconds until the earliest session timer, at most p_capUs.
	uint64_t untilNextWakeUs(uint64_t p_nowUs, uint64_t p_capUs);

	// True while a session is owed island p_zone's full state: a session that came up after the island's
	// last full state, or every session once this node starts hosting the island or its epoch changes (a
	// claim, a merge and a promote each bump it). Call it once per loop turn for every island this node
	// hosts, before the ticks. On true, the island's next tick writes every cube's state, so the full state
	// reads each cube, and passes p_fullState to streamIslandTick.
	bool fullStateOwed(uint32_t p_zone, uint64_t p_epoch);

	// An island's tick on the feed: every session that is up gets the cubes awake this tick, and with
	// p_fullState the sessions owed the island's full state also get the cubes at rest. p_framesOf(gids)
	// returns the frames of the cubes that go out, in the order of the gids.
	template <class Poses, class FramesOf>
	void streamIslandTick(uint32_t p_zone,
	                      Poses const& p_poses,
	                      bool p_fullState,
	                      FramesOf&& p_framesOf,
	                      uint64_t p_nowUs) {
		auto found = islandStreams.find(p_zone);
		IslandStream* stream = found == islandStreams.end() ? nullptr : &found->second;
		bool restingOwed = p_fullState && stream != nullptr && anySessionOwed(*stream);
		if (!sessions.empty()) {
			for (auto const& pose : p_poses) {
				if ((pose.flags & 1u) == 0) {
					for (EntityPacket const& frame : p_framesOf(std::vector<uint32_t>{ pose.gid })) {
						publishPacket(frame, p_nowUs);
					}
				} else if (restingOwed) {
					for (EntityPacket const& frame : p_framesOf(std::vector<uint32_t>{ pose.gid })) {
						sendToOwed(*stream, frame, p_nowUs);
					}
				}
			}
		}
		if (p_fullState && stream != nullptr) {
			stream->everyoneOwed = false;
			stream->fullStateThrough = sessionsCameUp;
		}
	}

	size_t size() const { return sessions.size(); }
	bool empty() const { return sessions.empty(); }
	std::map<uint64_t, SpaceSession>::iterator begin() { return sessions.begin(); }
	std::map<uint64_t, SpaceSession>::iterator end() { return sessions.end(); }

private:
	struct IslandStream {
		uint64_t epoch = 0;
		uint64_t fullStateThrough = 0; // the sessions that came up through this count have the full state
		bool everyoneOwed = false;
	};

	void flushSession(SpaceSession& p_session, uint64_t p_nowUs);
	bool owes(IslandStream const& p_stream, SpaceSession const& p_session) const;
	bool anySessionOwed(IslandStream const& p_stream) const;
	void sendToOwed(IslandStream const& p_stream, EntityPacket const& p_packet, uint64_t p_nowUs);

	uint32_t localIp = 0;
	uint16_t localPort = 0;
	DatagramSender send;
	std::map<uint64_t, SpaceSession> sessions; // keyed by the peer's ip:port
	std::map<uint32_t, IslandStream> islandStreams; // keyed by zone
	uint64_t sessionsCameUp = 0;
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSFEED_H
