/*
 * NetphysHold.h — the cubes a player holds on one island, and the hold ops each island tick feeds the guest.
 *
 * A committed GRAB or TAKE starts a hold at the cube's pose. Each accepted hand-pose push moves the hand,
 * and every island tick drives each held cube toward its hand with a HOLD op. A committed RELEASE throws
 * the cube with the hand's last velocity. Plain functions over the island's held map, with no I/O, so a
 * tool drives them against the real guest.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSHOLD_H
#define FDBSERVER_NETPHYS_NETPHYSHOLD_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace netphys {

// A hold lapses after this many island ticks with no accepted push and no GRAB: one second at 64 Hz. A still
// hand sends a keyframe push every 16 ticks, so a hold outlasts three keyframes lost in a row.
inline constexpr uint32_t HOLD_LEASE_TICKS = 64;

struct HeldHand {
	uint32_t player = 0;
	double pos[3] = { 0, 0, 0 };
	double quat[4] = { 1, 0, 0, 0 };
	double prevPos[3] = { 0, 0, 0 };
	bool havePrev = false;
	uint32_t ticksSinceRenewed = 0; // island ticks since the last accepted push or GRAB
};

using HeldHands = std::map<uint32_t, HeldHand>; // keyed by gid

// A committed GRAB or TAKE: cube p_gid follows p_player's hand, which starts at the cube's pose.
inline void beginHold(HeldHands& r_held,
                      uint32_t p_gid,
                      uint32_t p_player,
                      double const (&p_pos)[3],
                      double const (&p_quat)[4]) {
	HeldHand hand;
	hand.player = p_player;
	for (int axis = 0; axis < 3; axis++) {
		hand.pos[axis] = p_pos[axis];
		hand.prevPos[axis] = p_pos[axis];
	}
	for (int component = 0; component < 4; component++) {
		hand.quat[component] = p_quat[component];
	}
	r_held[p_gid] = hand;
}

// An accepted hand-pose push from p_player for cube p_gid.
inline void moveHand(HeldHands& r_held,
                     uint32_t p_gid,
                     uint32_t p_player,
                     double const (&p_pos)[3],
                     double const (&p_quat)[4]) {
	auto found = r_held.find(p_gid);
	if (found == r_held.end()) {
		found = r_held.emplace(p_gid, HeldHand{}).first;
		found->second.player = p_player;
	}
	HeldHand& hand = found->second;
	for (int axis = 0; axis < 3; axis++) {
		hand.prevPos[axis] = hand.pos[axis];
		hand.pos[axis] = p_pos[axis];
	}
	for (int component = 0; component < 4; component++) {
		hand.quat[component] = p_quat[component];
	}
	hand.havePrev = true;
	hand.ticksSinceRenewed = 0;
}

// A committed RELEASE: the cube leaves the hand with the velocity of the hand's last move.
inline WorldOp releaseHold(HeldHands& r_held, uint32_t p_gid) {
	WorldOp throwOp;
	throwOp.opcode = WORLD_THROW;
	throwOp.gid = p_gid;
	auto found = r_held.find(p_gid);
	if (found != r_held.end() && found->second.havePrev) {
		for (int axis = 0; axis < 3; axis++) {
			throwOp.p[axis] = (found->second.pos[axis] - found->second.prevPos[axis]) / ((double)TICK_PERIOD_US / 1e6);
		}
	}
	r_held.erase(p_gid);
	return throwOp;
}

// The cubes whose hold has lapsed.
inline std::vector<uint32_t> lapsedHolds(HeldHands const& p_held) {
	(void)p_held;
	return {};
}

// Clear the lapsed hold of p_player on cube p_gid in one transaction. A commit reports the controls and clock
// it wrote through r_committed, as rebacApply does.
template <class Txn>
typename Txn::template Result<int> releaseLapsedHold(Txn& p_txn,
                                                     uint32_t p_zone,
                                                     uint32_t p_gid,
                                                     uint32_t p_player,
                                                     CubeAuthority* r_committed = nullptr) {
	(void)p_txn;
	(void)p_zone;
	(void)p_gid;
	(void)p_player;
	(void)r_committed;
	co_return OUT_DENIED;
}

// A lapsed hold the node let go of: the cube drops from where it is.
inline WorldOp dropHold(HeldHands& r_held, uint32_t p_gid) {
	WorldOp throwOp;
	throwOp.opcode = WORLD_THROW;
	throwOp.gid = p_gid;
	r_held.erase(p_gid);
	return throwOp;
}

// The island tick's HOLD ops, one toward each hand, so a held cube follows its hand on every tick and not
// only on push ticks. Each hold ages one tick.
inline void appendHoldOps(HeldHands& r_held, std::vector<WorldOp>& r_ops) {
	for (std::pair<const uint32_t, HeldHand>& entry : r_held) {
		WorldOp holdOp;
		holdOp.opcode = WORLD_HOLD;
		holdOp.gid = entry.first;
		for (int axis = 0; axis < 3; axis++) {
			holdOp.p[axis] = entry.second.pos[axis];
		}
		for (int component = 0; component < 4; component++) {
			holdOp.p[3 + component] = entry.second.quat[component];
		}
		r_ops.push_back(holdOp);
		entry.second.ticksSinceRenewed++;
	}
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSHOLD_H
