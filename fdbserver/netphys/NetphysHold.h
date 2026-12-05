/*
 * NetphysHold.h — the cubes a player holds on one island, and the hold ops each island tick feeds the guest.
 *
 * A committed GRAB or TAKE starts a hold at the cube's pose. Each accepted hand-pose push moves the hand
 * and sets its velocity, and every island tick drives each held cube toward its hand with a HOLD op. A
 * committed RELEASE throws the cube at the velocity of the hand's last push. A push moves only a hand that
 * holds its cube, so a push that arrives after the RELEASE leaves the cube free. A hold with no accepted push and no
 * GRAB for HOLD_LEASE_TICKS lapses: the node clears it in FDB and lets the cube drop, so a client that goes silent does
 * not hold a cube forever. Plain functions over the island's held map, with no I/O, so a tool drives them against the
 * real guest, and one transaction that clears a lapsed hold.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSHOLD_H
#define FDBSERVER_NETPHYS_NETPHYSHOLD_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/netphys_motion_sample.h"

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
	double velocity[3] = { 0, 0, 0 }; // metres per second, from the last accepted push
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
	}
	for (int component = 0; component < 4; component++) {
		hand.quat[component] = p_quat[component];
	}
	r_held[p_gid] = hand;
}

// An accepted hand-pose push from p_player for cube p_gid: it moves the hand, sets its velocity in metres
// per second and renews the hold. The push passed the controls check, so p_player also names the holder of
// a hold a promote rebuilt without one.
inline void moveHand(HeldHands& r_held,
                     uint32_t p_gid,
                     uint32_t p_player,
                     double const (&p_pos)[3],
                     double const (&p_quat)[4],
                     double const (&p_velocity)[3]) {
	auto found = r_held.find(p_gid);
	if (found == r_held.end()) {
		return;
	}
	HeldHand& hand = found->second;
	hand.player = p_player;
	for (int axis = 0; axis < 3; axis++) {
		hand.pos[axis] = p_pos[axis];
		hand.velocity[axis] = p_velocity[axis];
	}
	for (int component = 0; component < 4; component++) {
		hand.quat[component] = p_quat[component];
	}
	hand.ticksSinceRenewed = 0;
}

// An accepted hand-pose push: the hand of the push's player moves to the push's pose and takes its velocity.
// A push carries its pose in micrometres and swing-twist codes, as the STATE feed does, and the hand's
// velocity in velocity codes.
inline void moveHandToPush(HeldHands& r_held, EntityPacket const& p_push) {
	double pos[3];
	double velocity[3];
	for (int axis = 0; axis < 3; axis++) {
		pos[axis] = (double)p_push.posUm[axis] / 1e6;
		velocity[axis] = netphys_velocity_um_per_tick_from_code(p_push.vel[axis]) * (double)TICK_HZ / 1e6;
	}
	double quat[4];
	decodeRotSwingTwist(p_push.rot, quat);
	moveHand(r_held, p_push.gid, p_push.classOwner & 0xffffff, pos, quat, velocity);
}

// A committed RELEASE: the cube leaves the hand at the velocity of the hand's last push.
inline WorldOp releaseHold(HeldHands& r_held, uint32_t p_gid) {
	WorldOp throwOp;
	throwOp.opcode = WORLD_THROW;
	throwOp.gid = p_gid;
	auto found = r_held.find(p_gid);
	if (found != r_held.end()) {
		for (int axis = 0; axis < 3; axis++) {
			throwOp.p[axis] = found->second.velocity[axis];
		}
	}
	r_held.erase(p_gid);
	return throwOp;
}

// The cubes whose hold has lapsed.
inline std::vector<uint32_t> lapsedHolds(HeldHands const& p_held) {
	std::vector<uint32_t> lapsed;
	for (std::pair<const uint32_t, HeldHand> const& entry : p_held) {
		if (entry.second.ticksSinceRenewed >= HOLD_LEASE_TICKS) {
			lapsed.push_back(entry.first);
		}
	}
	return lapsed;
}

// Clear the lapsed hold of p_player on cube p_gid in one transaction: its hold (tag 9) and controls (tag 4)
// go, and its clock (tag 5) advances as on every authority write. DENIED when the hold row no longer names
// p_player; player 0, a hold a promote rebuilt before any push named its holder, matches any holder. A commit
// reports the controls and clock it wrote through r_committed, as rebacApply does.
template <class Txn>
typename Txn::template Result<int> releaseLapsedHold(Txn& p_txn,
                                                     uint32_t p_zone,
                                                     uint32_t p_gid,
                                                     uint32_t p_player,
                                                     CubeAuthority* r_committed = nullptr) {
	try {
		std::optional<ByteString> holds = co_await p_txn.get(detail::authKey(9, p_zone, p_gid));
		std::optional<ByteString> clock = co_await p_txn.get(detail::authKey(5, p_zone, p_gid));
		if (!holds.has_value() || (p_player != 0 && detail::bigEndianU32(*holds) != p_player)) {
			co_return OUT_DENIED;
		}
		uint64_t clockValue = clock.has_value() ? detail::bigEndianU64(*clock) : 0;
		p_txn.clear(detail::authKey(9, p_zone, p_gid));
		p_txn.clear(detail::authKey(4, p_zone, p_gid));
		p_txn.set(detail::authKey(5, p_zone, p_gid), detail::valueU64(clockValue + 1));
		co_await p_txn.commit();
		if (r_committed != nullptr) {
			*r_committed = CubeAuthority{ 0, clockValue + 1 };
		}
		co_return OUT_COMMITTED;
	} catch (TxnError& error) {
		if (error.code == TXN_OPERATION_CANCELLED) {
			throw;
		}
		if (error.code == TXN_NOT_COMMITTED) {
			co_return OUT_CONFLICT;
		}
		co_return OUT_ERR;
	}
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

// A committed GRAB or TAKE of cube p_gid at its pose: the hold begins there, and the island tick's HOLD op
// drives the cube, so the guest needs no op of its own.
inline void appendGrabOps([[maybe_unused]] uint32_t p_gid,
                          [[maybe_unused]] double const (&p_pos)[3],
                          [[maybe_unused]] double const (&p_quat)[4],
                          [[maybe_unused]] std::vector<WorldOp>& r_ops) {}

// An accepted push: it moved the hand, and the island tick's HOLD op drives the cube toward it, so the guest
// needs no op of its own.
inline void appendPushOps([[maybe_unused]] HeldHands const& p_held,
                          [[maybe_unused]] EntityPacket const& p_push,
                          [[maybe_unused]] std::vector<WorldOp>& r_ops) {}

// The ops an island tick feeds the guest: a HOLD op toward each hand, then the committed ops in commit order.
// Each hold ages one tick.
inline std::vector<WorldOp> islandTickOps(HeldHands& r_held, std::vector<WorldOp> const& p_committed) {
	std::vector<WorldOp> ops;
	ops.reserve(r_held.size() + p_committed.size());
	appendHoldOps(r_held, ops);
	ops.insert(ops.end(), p_committed.begin(), p_committed.end());
	return ops;
}

// One tick of the op log, replayed by a hot ghost: its HOLD ops name each held cube and its hand, so a promote
// keeps each held cube held. The log names no player, so a rebuilt hold has player 0 until its next push.
inline void replayHoldOps(HeldHands& r_held, std::vector<WorldOp> const& p_ops) {
	r_held.clear();
	for (WorldOp const& op : p_ops) {
		if (op.opcode == WORLD_HOLD) {
			beginHold(r_held, op.gid, 0, { op.p[0], op.p[1], op.p[2] }, { op.p[3], op.p[4], op.p[5], op.p[6] });
		}
	}
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSHOLD_H
