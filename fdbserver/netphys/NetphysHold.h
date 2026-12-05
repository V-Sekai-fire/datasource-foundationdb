/*
 * NetphysHold.h — the cubes a player holds on one island, and the hold ops netphysd feeds the guest.
 *
 * A committed GRAB or TAKE starts a hold at the cube's pose, and the guest's hand starts there. Each accepted
 * hand-pose push moves the hand and sets its velocity, and the guest takes it as the sample of its tick. The
 * guest dead-reckons the hand between samples (netphys_hand_track.h), as the page's model of it does, so a page
 * pushes only when that model would miss. A committed RELEASE throws the cube at the velocity of the hand's last
 * push. A push moves only a hand that holds its cube, so a push that arrives after the RELEASE leaves the cube
 * free. A hold with no accepted push and no GRAB for HOLD_LEASE_TICKS lapses: the node clears it in FDB and lets
 * the cube drop, so a client that goes silent does not hold a cube forever. Plain functions over the island's
 * held map, with no I/O, so a tool drives them against the real guest, and one transaction that clears a lapsed
 * hold.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSHOLD_H
#define FDBSERVER_NETPHYS_NETPHYSHOLD_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysSnapshot.h"
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/netphys_hand_track.h"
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
	int16_t velocityCodes[3] = { 0, 0, 0 }; // the last accepted push's: the guest's hand track carries them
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

// An accepted hand-pose push from p_player for cube p_gid: it moves the hand, sets its velocity codes and
// renews the hold. The push passed the controls check, so p_player also names the holder of a hold a
// promote rebuilt without one.
inline void moveHand(HeldHands& r_held,
                     uint32_t p_gid,
                     uint32_t p_player,
                     double const (&p_pos)[3],
                     double const (&p_quat)[4],
                     int16_t const (&p_velocityCodes)[3]) {
	auto found = r_held.find(p_gid);
	if (found == r_held.end()) {
		return;
	}
	HeldHand& hand = found->second;
	hand.player = p_player;
	for (int axis = 0; axis < 3; axis++) {
		hand.pos[axis] = p_pos[axis];
		hand.velocityCodes[axis] = p_velocityCodes[axis];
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
	for (int axis = 0; axis < 3; axis++) {
		pos[axis] = (double)p_push.posUm[axis] / 1e6;
	}
	double quat[4];
	decodeRotSwingTwist(p_push.rot, quat);
	moveHand(r_held, p_push.gid, p_push.classOwner & 0xffffff, pos, quat, p_push.vel);
}

// A committed RELEASE: the cube leaves the hand at the velocity of the hand's last push, in metres per second.
inline WorldOp releaseHold(HeldHands& r_held, uint32_t p_gid) {
	WorldOp throwOp;
	throwOp.opcode = WORLD_THROW;
	throwOp.gid = p_gid;
	auto found = r_held.find(p_gid);
	if (found != r_held.end()) {
		for (int axis = 0; axis < 3; axis++) {
			throwOp.p[axis] =
			    netphys_velocity_um_per_tick_from_code(found->second.velocityCodes[axis]) * (double)TICK_HZ / 1e6;
		}
	}
	r_held.erase(p_gid);
	return throwOp;
}

// The motion sample of the STATE frame of cube p_current, one tick after it was at p_previous: its pose,
// and the velocity codes a client dead-reckons it with. A held cube carries its hand's velocity codes, which
// the guest's hand track carries between pushes. Its motion over the tick jumps when a push corrects the
// hand, and a client would extrapolate the jump. A free cube carries its motion over the tick.
inline NetphysMotionSample frameSampleOfCube(HeldHands const& p_held,
                                             CubePose const& p_previous,
                                             CubePose const& p_current) {
	NetphysMotionSample sample = motionSample(p_previous, p_current);
	auto found = p_held.find(p_current.gid);
	if (found != p_held.end()) {
		for (int axis = 0; axis < 3; axis++) {
			sample.velocityCodes[axis] = found->second.velocityCodes[axis];
		}
	}
	return sample;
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

// The hold-sample op that hands the guest a grab's pose or a push.
inline WorldOp holdSampleOp(uint32_t p_gid, uint32_t p_kind, NetphysMotionSample const& p_sample) {
	WorldOp op;
	op.opcode = WORLD_HOLD_SAMPLE;
	op.gid = p_gid;
	op.sample = p_sample;
	op.sampleKind = p_kind;
	return op;
}

// A committed GRAB or TAKE of cube p_gid at its pose: the guest's hand starts there, at rest.
inline void appendGrabOps(uint32_t p_gid,
                          double const (&p_pos)[3],
                          double const (&p_quat)[4],
                          std::vector<WorldOp>& r_ops) {
	NetphysMotionSample pose = {};
	for (int axis = 0; axis < 3; axis++) {
		pose.positionMicrometres[axis] = positionMicrometres(p_pos[axis]);
	}
	encodeRotSwingTwist(p_quat, pose.rotationCodes);
	r_ops.push_back(holdSampleOp(p_gid, NETPHYS_HOLD_SAMPLE_GRAB, pose));
}

// An accepted push: the guest takes it as the sample of this tick, codes as they came. A push for a cube no
// longer held feeds nothing, so it cannot move a released cube.
inline void appendPushOps(HeldHands const& p_held, EntityPacket const& p_push, std::vector<WorldOp>& r_ops) {
	if (!p_held.contains(p_push.gid)) {
		return;
	}
	NetphysMotionSample sample;
	for (int axis = 0; axis < 3; axis++) {
		sample.positionMicrometres[axis] = p_push.posUm[axis];
		sample.velocityCodes[axis] = p_push.vel[axis];
		sample.rotationCodes[axis] = p_push.rot[axis];
	}
	r_ops.push_back(holdSampleOp(p_push.gid, NETPHYS_HOLD_SAMPLE_PUSH, sample));
}

// The ops an island tick feeds the guest: the committed ops, in commit order. The guest dead-reckons each held
// hand between its samples, so a hold needs no op of its own. Each hold ages one tick.
inline std::vector<WorldOp> islandTickOps(HeldHands& r_held, std::vector<WorldOp> const& p_committed) {
	for (std::pair<const uint32_t, HeldHand>& entry : r_held) {
		entry.second.ticksSinceRenewed++;
	}
	return p_committed;
}

// One tick of the op log, replayed by a hot ghost: the holds it starts, moves and ends, kept as the owner keeps
// them, so a promote keeps each held cube held. The log names no player, so a rebuilt hold has player 0 until
// its next push. Each hold ages one tick, as on the owner.
inline void replayHoldOps(HeldHands& r_held, std::vector<WorldOp> const& p_ops) {
	for (WorldOp const& op : p_ops) {
		switch (op.opcode) {
		case WORLD_HOLD_SAMPLE: {
			EntityPacket push;
			push.gid = op.gid;
			for (int axis = 0; axis < 3; axis++) {
				push.posUm[axis] = op.sample.positionMicrometres[axis];
				push.vel[axis] = op.sample.velocityCodes[axis];
				push.rot[axis] = op.sample.rotationCodes[axis];
			}
			if (op.sampleKind == NETPHYS_HOLD_SAMPLE_GRAB || !r_held.contains(op.gid)) {
				double pos[3];
				double quat[4];
				for (int axis = 0; axis < 3; axis++) {
					pos[axis] = (double)push.posUm[axis] / 1e6;
				}
				decodeRotSwingTwist(push.rot, quat);
				beginHold(r_held, op.gid, 0, pos, quat);
			}
			if (op.sampleKind == NETPHYS_HOLD_SAMPLE_PUSH) {
				moveHandToPush(r_held, push);
			}
			break;
		}
		case WORLD_HOLD: // an owner that feeds a HOLD op every tick renews the hold with it
			beginHold(r_held, op.gid, 0, { op.p[0], op.p[1], op.p[2] }, { op.p[3], op.p[4], op.p[5], op.p[6] });
			break;
		case WORLD_THROW:
			r_held.erase(op.gid);
			break;
		case WORLD_RESET:
			r_held.clear();
			break;
		default:
			break;
		}
	}
	for (std::pair<const uint32_t, HeldHand>& entry : r_held) {
		entry.second.ticksSinceRenewed++;
	}
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSHOLD_H
