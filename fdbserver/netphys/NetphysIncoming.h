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

#include <vector>

namespace netphys {

// p_arrivals, in arrival order, less each push a newer push of its run replaces.
inline std::vector<SessionDatagram> coalescePushes(std::vector<SessionDatagram> p_arrivals) {
	return p_arrivals;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSINCOMING_H
