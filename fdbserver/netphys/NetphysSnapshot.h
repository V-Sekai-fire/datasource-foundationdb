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

// Cube p_gid's frame at island tick p_tick, the tick whose committed state the pose is (NetphysLease.h
// islandTick). The frame names its island in subIndex, because gids repeat across islands: (subIndex, gid)
// is the key a client dedupes on.
inline EntityPacket frameOfCube(uint32_t p_zone,
                                uint32_t p_gid,
                                NetphysMotionSample const& p_sample,
                                CubeAuthority const& p_authority,
                                uint64_t p_tick) {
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
	PropPayload payload;
	payload.tick = p_tick; // the angular velocity stays 0: nothing sends it yet
	writePropPayload(payload, packet);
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
