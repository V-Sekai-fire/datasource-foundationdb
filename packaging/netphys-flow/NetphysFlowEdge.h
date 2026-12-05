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
#include <memory>

namespace netphys_flow {

inline uint64_t nowUs() {
	return (uint64_t)(now() * 1e6);
}

// The space's UDP edge. Net2 gives asio the caller's buffer and asio writes or reads it later, so the edge owns
// both: the receive buffer, and the one outgoing packet, until its send completes. The socket closes before the
// edge is freed, after which asio touches neither.
//
// No queue sits between the feed and the socket. One send is in flight at a time, and the next packet is sealed
// only when it completes, from what the sessions' outboxes hold then: a cube's newest state (latest-wins by zone
// and gid), replies first, and no reply older than the client's reply timeout (REPLY_LIFETIME_US).
struct UdpEdge : ReferenceCounted<UdpEdge> {
	Reference<IUDPSocket> socket;
	std::array<uint8_t, 2048> receiveBuffer{};
	std::array<uint8_t, 2048> sendBuffer{};
	AsyncTrigger sendWanted;
};

// The space's SpaceFeed, in pull mode: the edge's send loop takes its packets.
inline std::unique_ptr<netphys::SpaceFeed> openSpaceFeed(Reference<UdpEdge> p_edge,
                                                         uint32_t p_localIp,
                                                         uint16_t p_localPort) {
	return std::make_unique<netphys::SpaceFeed>(
	    p_localIp, p_localPort, netphys::DatagramsReady([p_edge]() { p_edge->sendWanted.trigger(); }));
}

inline Future<Void> sendLoop(Reference<UdpEdge> p_edge, netphys::SpaceFeed* p_feed) {
	for (;;) {
		uint32_t toIp = 0;
		uint16_t toPort = 0;
		size_t count = p_feed->prepare(nowUs(), p_edge->sendBuffer.data(), p_edge->sendBuffer.size(), &toIp, &toPort);
		if (count == 0) {
			co_await p_edge->sendWanted.onTrigger();
			continue;
		}
		try {
			// A full kernel send buffer drops the packet; QUIC sends its frames again.
			co_await p_edge->socket->sendTo(
			    p_edge->sendBuffer.data(), p_edge->sendBuffer.data() + count, NetworkAddress(toIp, toPort));
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
		}
	}
}

} // namespace netphys_flow
