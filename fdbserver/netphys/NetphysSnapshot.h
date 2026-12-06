/*
 * NetphysSnapshot.h — a cube's STATE frame from the island's memory: the motion sample of its tick
 * (netphys_motion_sample.h: the pose, and the velocity codes a client dead-reckons with) and the authority
 * rows netphysd committed (the controls of its holder, tag 4, and its clock, tag 5). netphysd broadcasts a
 * tick and answers a request from these with no read of FDB. The transform row a tick stores (TF_TAG) is
 * the same sample, so a frame and the row never disagree on the pose.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
#define FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
#pragma once

#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/netphys_motion_sample.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace netphys {

// The transform row: a motion sample's 36 bytes.
inline constexpr uint8_t TF_TAG = 10;
inline constexpr int TF_LEN = NETPHYS_MOTION_SAMPLE_BYTES;

// A position in metres as the wire's micrometres, truncated toward zero.
inline int64_t positionMicrometres(double p_metres) {
	return (int64_t)(p_metres * 1e6);
}

// The motion sample of a cube at p_current, one tick after it was at p_previous.
inline NetphysMotionSample motionSample(CubePose const& p_previous, CubePose const& p_current) {
	NetphysMotionSample sample;
	encodeRotSwingTwist(p_current.quat, sample.rotationCodes);
	for (int axis = 0; axis < 3; axis++) {
		sample.positionMicrometres[axis] = positionMicrometres(p_current.pos[axis]);
		sample.velocityCodes[axis] = netphys_velocity_code_from_um_per_tick(sample.positionMicrometres[axis] -
		                                                                    positionMicrometres(p_previous.pos[axis]));
	}
	return sample;
}

// The transform row of a pose. Its velocity stays zero: a reader of the row takes the pose.
inline void encodeTransform(CubePose const& p_pose, uint8_t r_transform[TF_LEN]) {
	NetphysMotionSample sample = motionSample(p_pose, p_pose);
	netphys_motion_sample_write(r_transform, &sample);
}

// A prop's payload (contract-entity-packet PropPayload.lean): the angular velocity at byte 62, three Int16 about
// x, y and z of the canonical frame.
inline constexpr int PROP_ANGULAR_VELOCITY_OFFSET = 62;
inline constexpr double ANGULAR_VELOCITY_CODES_PER_RADIAN_PER_SECOND = 1024;

// The angular velocity codes of a cube that turned from p_previous to p_current over one tick: the turn's
// rotation vector times the tick rate. A quaternion and its negation are one orientation, so the turn is taken
// on the nearest side (Godot Quaternion::get_nearest_log), and the codes keep their sign past 360 and 720
// degrees. Rounded half away from zero and clamped to Int16, as net/entity-packet.mjs quantAngVel does.
inline void angularVelocityCodes(CubePose const& p_previous, CubePose const& p_current, int16_t r_codes[3]) {
	double const* from = p_previous.quat; // {w, x, y, z}
	double const* to = p_current.quat;
	// to * conjugate(from): the turn in the world frame.
	double turn[4] = {
		to[0] * from[0] + to[1] * from[1] + to[2] * from[2] + to[3] * from[3],
		-to[0] * from[1] + to[1] * from[0] - to[2] * from[3] + to[3] * from[2],
		-to[0] * from[2] + to[1] * from[3] + to[2] * from[0] - to[3] * from[1],
		-to[0] * from[3] - to[1] * from[2] + to[2] * from[1] + to[3] * from[0],
	};
	if (turn[0] < 0) {
		for (double& component : turn) {
			component = -component;
		}
	}
	double sine = std::sqrt(turn[1] * turn[1] + turn[2] * turn[2] + turn[3] * turn[3]);
	double angle = 2.0 * std::atan2(sine, turn[0]);
	double scale = sine > 0 ? angle / sine : 2.0; // the limit of angle / sine as the turn goes to zero
	for (int axis = 0; axis < 3; axis++) {
		double code =
		    std::round(turn[axis + 1] * scale * (double)TICK_HZ * ANGULAR_VELOCITY_CODES_PER_RADIAN_PER_SECOND);
		r_codes[axis] = (int16_t)(code > 32767 ? 32767 : (code < -32768 ? -32768 : code));
	}
}

// Cube p_gid's frame. The frame names its island in subIndex, because gids repeat across islands:
// (subIndex, gid) is the key a client dedupes on.
inline EntityPacket frameOfCube(uint32_t p_zone,
                                uint32_t p_gid,
                                NetphysMotionSample const& p_sample,
                                CubeAuthority const& p_authority) {
	EntityPacket packet;
	packet.gid = p_gid;
	packet.subIndex = p_zone;
	packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (p_authority.owner & 0xffffff);
	packet.hlc = p_authority.clock;
	for (int axis = 0; axis < 3; axis++) {
		packet.posUm[axis] = p_sample.positionMicrometres[axis];
		packet.vel[axis] = p_sample.velocityCodes[axis];
		packet.rot[axis] = p_sample.rotationCodes[axis];
	}
	return packet;
}

// Cube p_current's frame from p_sample, with its turn from p_previous over the tick as its angular velocity.
inline EntityPacket frameOfCubeMotion(uint32_t p_zone,
                                      NetphysMotionSample const& p_sample,
                                      CubePose const& p_previous,
                                      CubePose const& p_current,
                                      CubeAuthority const& p_authority) {
	EntityPacket packet = frameOfCube(p_zone, p_current.gid, p_sample, p_authority);
	int16_t codes[3];
	angularVelocityCodes(p_previous, p_current, codes);
	for (int axis = 0; axis < 3; axis++) {
		uint16_t code = (uint16_t)codes[axis];
		packet.payload[PROP_ANGULAR_VELOCITY_OFFSET - 62 + 2 * axis] = (uint8_t)code;
		packet.payload[PROP_ANGULAR_VELOCITY_OFFSET - 62 + 2 * axis + 1] = (uint8_t)(code >> 8);
	}
	return packet;
}

// The committed authority rows of cubes 1..p_cubeCount, indexed by gid - 1: what an island starts from when
// it comes up on a node.
template <class Txn>
typename Txn::template Result<std::vector<CubeAuthority>> readCubeAuthority(Txn& p_txn,
                                                                            uint32_t p_zone,
                                                                            uint32_t p_cubeCount) {
	std::vector<CubeAuthority> rows(p_cubeCount);
	for (uint32_t gid = 1; gid <= p_cubeCount; gid++) {
		std::optional<ByteString> owner = co_await p_txn.get(detail::authKey(4, p_zone, gid));
		std::optional<ByteString> clock = co_await p_txn.get(detail::authKey(5, p_zone, gid));
		rows[gid - 1].owner = owner.has_value() ? detail::bigEndianU32(*owner) : 0;
		rows[gid - 1].clock = clock.has_value() ? detail::bigEndianU64(*clock) : 0;
	}
	co_return rows;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
