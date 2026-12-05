/*
 * NetphysFlowEdge.h — the space's UDP edge on Net2: the socket, the send actor, and the SpaceFeed that fills it.
 * netphysd_flow and its edge gate (NetphysFlowEdgeProof.cpp) share it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "flow/IUDPSocket.h"
#include "flow/flow.h"
#include "flow/genericactors.h"

#include "fdbserver/netphys/NetphysFeed.h"

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>

namespace netphys_flow {

inline uint64_t nowUs() {
	return (uint64_t)(now() * 1e6);
}

// The space's UDP edge. Net2 gives asio the caller's buffer and asio writes or reads it later, so the edge owns
// both kinds: the receive buffer for the socket's life, and each outgoing datagram until its send completes.
// The socket closes before the edge is freed, after which asio touches neither.
struct UdpEdge : ReferenceCounted<UdpEdge> {
	// A full kernel send buffer drops a datagram, and so does a full lane; QUIC sends it again.
	static constexpr size_t SEND_LANE_LIMIT = 256;

	Reference<IUDPSocket> socket;
	std::array<uint8_t, 2048> receiveBuffer{};
	std::deque<std::pair<Standalone<StringRef>, NetworkAddress>> sendLane;
	AsyncTrigger sendQueued;
	uint64_t droppedSends = 0;

	void queue(uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		if (sendLane.size() >= SEND_LANE_LIMIT) {
			droppedSends++;
			return;
		}
		sendLane.emplace_back(Standalone<StringRef>(StringRef(p_bytes, (int)p_count)),
		                      NetworkAddress(p_toIp, p_toPort));
		sendQueued.trigger();
	}
};

// The space's SpaceFeed, sending through p_edge.
inline std::unique_ptr<netphys::SpaceFeed> openSpaceFeed(Reference<UdpEdge> p_edge,
                                                         uint32_t p_localIp,
                                                         uint16_t p_localPort) {
	return std::make_unique<netphys::SpaceFeed>(
	    p_localIp, p_localPort, [p_edge](uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		    p_edge->queue(p_toIp, p_toPort, p_bytes, p_count);
	    });
}

inline Future<Void> sendLoop(Reference<UdpEdge> p_edge, netphys::SpaceFeed* /*p_feed*/) {
	for (;;) {
		while (!p_edge->sendLane.empty()) {
			std::pair<Standalone<StringRef>, NetworkAddress> const& datagram = p_edge->sendLane.front();
			try {
				co_await p_edge->socket->sendTo(datagram.first.begin(), datagram.first.end(), datagram.second);
			} catch (Error& error) {
				if (error.code() == error_code_actor_cancelled) {
					throw;
				}
			}
			p_edge->sendLane.pop_front();
		}
		co_await p_edge->sendQueued.onTrigger();
	}
}

} // namespace netphys_flow
