/*
 * NetphysSnapshot.h — a cube's STATE frame as FDB holds it: the controls of its holder (tag 4), its
 * authority clock (tag 5) and the transform its last tick or STATE push stored (TF_TAG). netphysd sends
 * the frames on the STATE feed and in a reply, and the merge broad-phase reads the transforms.
 * Header-only and generic over the seam-A Txn, so a tool checks it over MemTxn.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
#define FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
#pragma once

#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysWire.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace netphys {

// The transform row: posUm[3] i64 LE, vel[3] i16 LE at 24, rot[3] i16 LE at 30.
inline constexpr uint8_t TF_TAG = 10;
inline constexpr int TF_LEN = 36;

inline int64_t getI64LE(const uint8_t* p_bytes) {
	uint64_t value = 0;
	for (int index = 0; index < 8; index++) {
		value |= ((uint64_t)p_bytes[index]) << (8 * index);
	}
	return (int64_t)value;
}

inline int16_t getI16LE(const uint8_t* p_bytes) {
	return (int16_t)((uint16_t)p_bytes[0] | ((uint16_t)p_bytes[1] << 8));
}

// Cube p_gid's frame from its rows; a missing row leaves its fields zero. The frame names its island in
// subIndex, because gids repeat across islands: (subIndex, gid) is the key a client dedupes on.
inline EntityPacket frameFromRows(uint32_t p_zone,
                                  uint32_t p_gid,
                                  std::optional<ByteString> const& p_owner,
                                  std::optional<ByteString> const& p_clock,
                                  std::optional<ByteString> const& p_transform) {
	EntityPacket packet;
	packet.gid = p_gid;
	packet.subIndex = p_zone;
	uint32_t owner = p_owner.has_value() ? detail::bigEndianU32(*p_owner) : 0;
	packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (owner & 0xffffff);
	packet.hlc = p_clock.has_value() ? detail::bigEndianU64(*p_clock) : 0;
	if (p_transform.has_value() && p_transform->size() >= (size_t)TF_LEN) {
		const uint8_t* bytes = (const uint8_t*)p_transform->data();
		for (int axis = 0; axis < 3; axis++) {
			packet.posUm[axis] = getI64LE(bytes + (size_t)axis * 8);
			packet.vel[axis] = getI16LE(bytes + 24 + (size_t)axis * 2);
			packet.rot[axis] = getI16LE(bytes + 30 + (size_t)axis * 2);
		}
	}
	return packet;
}

// Cube p_gid's transform row. With positional keys the row sits under the cube's Morton code, which its
// code-pointer row (TF_PTR_TAG) names.
template <class Txn>
typename Txn::template Result<std::optional<ByteString>> readTransform(Txn& p_txn,
                                                                       uint32_t p_zone,
                                                                       uint32_t p_gid,
                                                                       bool p_positionalKeys) {
	if (!p_positionalKeys) {
		co_return co_await p_txn.get(detail::authKey(TF_TAG, p_zone, p_gid));
	}
	std::optional<ByteString> codePointer = co_await p_txn.get(detail::authKey(keys::TF_PTR_TAG, p_zone, p_gid));
	if (!codePointer.has_value()) {
		co_return std::nullopt;
	}
	uint32_t code = detail::bigEndianU32(*codePointer);
	co_return co_await p_txn.get(keys::posAuthKey(TF_TAG, p_zone, code, p_gid));
}

// One cube's frame, its rows read one after another.
template <class Txn>
typename Txn::template Result<EntityPacket> snapshotCube(Txn& p_txn,
                                                         uint32_t p_zone,
                                                         uint32_t p_gid,
                                                         bool p_positionalKeys) {
	std::optional<ByteString> owner = co_await p_txn.get(detail::authKey(4, p_zone, p_gid));
	std::optional<ByteString> clock = co_await p_txn.get(detail::authKey(5, p_zone, p_gid));
	std::optional<ByteString> transform = co_await readTransform(p_txn, p_zone, p_gid, p_positionalKeys);
	co_return frameFromRows(p_zone, p_gid, owner, clock, transform);
}

// The frames of cubes p_gids, in order, from one transaction.
template <class Txn>
typename Txn::template Result<std::vector<EntityPacket>> snapshotCubes(Txn& p_txn,
                                                                       uint32_t p_zone,
                                                                       std::vector<uint32_t> p_gids,
                                                                       bool p_positionalKeys) {
	std::vector<EntityPacket> packets;
	packets.reserve(p_gids.size());
	for (uint32_t gid : p_gids) {
		packets.push_back(co_await snapshotCube(p_txn, p_zone, gid, p_positionalKeys));
	}
	co_return packets;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSSNAPSHOT_H
