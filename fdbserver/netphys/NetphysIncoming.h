/*
 * NetphysIncoming.h — the datagrams netphysd serves from one pass of its UDP drain.
 *
 * A page pushes the hand pose of a held cube on every frame, and netphysd serves each push with an
 * authority commit on its loop. So of the pushes one session sends for one cube between two of its
 * requests for that cube, only the newest is served, in its own arrival place. Requests are never dropped
 * and keep their order. A request for a cube closes the run of pushes for it, so a push sent before a
 * RELEASE is served before it. A RESET, or any request decodeRequest does not accept, closes every run of
 * its session.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSINCOMING_H
#define FDBSERVER_NETPHYS_NETPHYSINCOMING_H
#pragma once

#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysWire.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace netphys {

// p_arrivals, in arrival order, less each push a newer push of its run replaces.
inline std::vector<SessionDatagram> coalescePushes(std::vector<SessionDatagram> p_arrivals) {
	using CubeOfSession = std::tuple<SpaceSession const*, uint32_t, uint32_t>; // session, zone, gid
	std::map<CubeOfSession, size_t> newestPush; // the newest push of each run that is still open
	std::vector<bool> replaced(p_arrivals.size(), false);
	for (size_t index = 0; index < p_arrivals.size(); index++) {
		SessionDatagram const& arrival = p_arrivals[index];
		if (arrival.bytes.size() >= (size_t)ENTITY_PACKET_BYTES) {
			EntityPacket push;
			if (!decodeEntityPacket(arrival.bytes.data(), push)) {
				continue; // netphysd drops it
			}
			auto [run, opened] =
			    newestPush.try_emplace(CubeOfSession{ arrival.session, push.subIndex, push.gid }, index);
			if (!opened) {
				replaced[run->second] = true;
				run->second = index;
			}
		} else if (arrival.bytes.size() >= (size_t)WIRE_REQUEST_BYTES) {
			WireRequest request;
			if (decodeRequest(arrival.bytes.data(), request)) {
				newestPush.erase(CubeOfSession{ arrival.session, request.zone, request.gid });
			} else {
				std::erase_if(newestPush, [&arrival](std::pair<CubeOfSession const, size_t> const& p_run) {
					return std::get<0>(p_run.first) == arrival.session;
				});
			}
		}
	}
	std::vector<SessionDatagram> served;
	served.reserve(p_arrivals.size());
	for (size_t index = 0; index < p_arrivals.size(); index++) {
		if (!replaced[index]) {
			served.push_back(std::move(p_arrivals[index]));
		}
	}
	return served;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSINCOMING_H
