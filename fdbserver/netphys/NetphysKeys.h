/*
 * NetphysKeys.h — the one encoding of the netphys authority keyspace.
 *
 * A single source of truth for the authority key layout (tag byte, big-endian zone, big-endian gid) and
 * its u32/u64 value codecs, which were copy-pasted into NetphysCore's detail:: helpers, the cube-world
 * seeder and the conflict probe. Header-only, no flow dependency. NetphysCore.h delegates its detail::
 * names here so the gate, netphysd and the bring-up tools all share this one definition.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSKEYS_H
#define FDBSERVER_NETPHYS_NETPHYSKEYS_H
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace netphys {
namespace keys {

// Authority tag bytes (the first key byte). The world-authority tags 2/4/5/9/10/11 live in
// HidamaWt / NetphysCore; Stage C adds the island-lease directory and its state-tick CAS counter:
//   LEASE_TAG       authKey(LEASE_TAG, zone, 0)       -> (owner, epoch, expiry_hlc)  -- lease + routing
//   LEASE_STATE_TAG authKey(LEASE_STATE_TAG, zone, 0) -> u64 committed tick          -- the no-double-apply CAS
inline constexpr uint8_t LEASE_TAG = 12;
inline constexpr uint8_t LEASE_STATE_TAG = 13;
// The gid -> Morton-code index for the positional keyspace (spike 5030): when positional keys are on,
// a positional row's gid alone does not give its key (the key carries the body's Morton code), so a
// point read by gid resolves the code through this small index row first. authKey(TF_PTR_TAG, zone,
// gid) -> valueU32(code). Written in the same transaction as the positional transform, so it always
// agrees with it (the Record-Layer secondary-index discipline). Unused when positional keys are off.
inline constexpr uint8_t TF_PTR_TAG = 14;
// Stage E (warm-standby hot ghost) adds the per-tick world-op log: the owner folds the exact WorldOp
// sequence it fed the sim this tick into the SAME fenced commit, keyed by the committed tick (gid slot).
//   GHOST_OPS_TAG   authKey(GHOST_OPS_TAG, zone, tick) -> serialized WorldOp[]       -- the lockstep feed
// A hot ghost on a neighbour owner replays this log tick-by-tick to shadow the island bit-identically
// without committing. It is written only when the owner opts in (the op-log is off in Stage C/D), so a
// non-ghosted deploy keeps the Stage C keyspace byte-for-byte. Tag 14 is the positional gid index.
inline constexpr uint8_t GHOST_OPS_TAG = 15;

// Stage F folds routing into this same authority keyspace -- there is NO separate router service. The
// lease above already names the island's OWNER node; these two directories resolve the rest of a route:
//   NODE_TAG     nodeKey(nodeId)            -> "host:udpPort:discoveryPort:certHash" -- owner endpoint + pin
//   CENTROID_TAG authKey(CENTROID_TAG,z,0)  -> u64 Morton code       -- island centroid -> placement code
// NODE_TAG lets discovery turn the lease's owner id into an endpoint; CENTROID_TAG is the Z-order
// placement key (NetphysMorton.h) a node reads to decide which islands belong to it.
// Tag 14 is the positional gid index; tag 15 is reserved for the Stage E ghost op-log.
inline constexpr uint8_t NODE_TAG = 16;
inline constexpr uint8_t CENTROID_TAG = 17;

// Authority key (spec/Hidama + netphys_gen.py; HidamaWt.cpp:44-76): tag byte, big-endian zone, big-endian
// gid. 9 bytes.
inline std::string authKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_gid) {
	std::string key(9, '\0');
	key[0] = (char)p_tag;
	for (int i = 0; i < 4; i++) {
		key[1 + i] = (char)(p_zone >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		key[5 + i] = (char)(p_gid >> (24 - 8 * i));
	}
	return key;
}
inline std::string valueU32(uint32_t p_value) {
	std::string value(4, '\0');
	for (int i = 0; i < 4; i++) {
		value[i] = (char)(p_value >> (24 - 8 * i));
	}
	return value;
}
inline std::string valueU64(uint64_t p_value) {
	std::string value(8, '\0');
	for (int i = 0; i < 8; i++) {
		value[i] = (char)(p_value >> (56 - 8 * i));
	}
	return value;
}

// Decode a big-endian u64 (the inverse of valueU64). Short/absent input decodes the bytes present.
inline uint64_t parseU64(std::string_view p_value) {
	uint64_t result = 0;
	for (int i = 0; i < 8 && i < (int)p_value.size(); i++) {
		result = (result << 8) | (uint8_t)p_value[i];
	}
	return result;
}

// ── the positional (Morton / Z-order) keyspace (spike 5030) ──────────────────────────────────────
// Byte-exact with domain/spec/Hidama/PositionalKey.lean (hidama-fdb), itself ported from
// V-Sekai-fire/contract-spatial-oracle (MIT, (c) K. S. Ernest (iFire) Lee). This is the ONE encode of
// position -> Morton code; the hidama-fdb spike-5030 positional_key.h and the Stage-F island->node
// placement router carry the identical arithmetic. It is pure integer (no float), so the quantization
// is bit-identical across runs, optimization levels and nodes -- the determinism the distributed sim
// needs. The input is the SAME int64 micrometre value encodeTransform stores, so code and stored pose
// never disagree.
namespace positional {

// Spread the low 10 bits of n so bit i lands at position 3i.
inline uint32_t part1by2(uint32_t p_n) {
	uint32_t n = p_n & 0x3ffu;
	n = (n | (n << 16)) & 0x030000FFu;
	n = (n | (n << 8)) & 0x0300F00Fu;
	n = (n | (n << 4)) & 0x030C30C3u;
	n = (n | (n << 2)) & 0x09249249u;
	return n;
}

// 30-bit 3D Morton code from three 10-bit coordinates (x leads each triple).
inline uint32_t morton3D(uint32_t p_x, uint32_t p_y, uint32_t p_z) {
	return (part1by2(p_x) << 2) | (part1by2(p_y) << 1) | part1by2(p_z);
}

// Normalize a scene-space micrometre coordinate to [0, 1023] (10 bits/axis): raw = (c - cMin) * 1024
// / max(extent, 1), then clamp. Lean Int division and C integer division both truncate toward zero.
inline uint32_t normalizeCoord(int64_t p_c, int64_t p_c_min, int64_t p_extent) {
	int64_t denom = p_extent > 1 ? p_extent : 1;
	int64_t raw = (p_c - p_c_min) * 1024 / denom;
	if (raw < 0) {
		return 0;
	}
	if (raw > 1023) {
		return 1023;
	}
	return (uint32_t)raw;
}

// The fixed world cube every node agrees on, in micrometres: a 2 km cube centred on the origin. A
// body outside it clamps to an edge cell (normalizeCoord). Fixed == deterministic across nodes; it is
// deliberately generous so real cube-sandbox positions map into the interior.
inline constexpr int64_t WORLD_MIN_UM = -1000000000; // -1000 m
inline constexpr int64_t WORLD_EXTENT_UM = 2000000000; // 2000 m

// The Morton code of a body at integer micrometre position (the values encodeTransform stores).
inline uint32_t codeOfPosUm(int64_t p_x, int64_t p_y, int64_t p_z) {
	return morton3D(normalizeCoord(p_x, WORLD_MIN_UM, WORLD_EXTENT_UM),
	                normalizeCoord(p_y, WORLD_MIN_UM, WORLD_EXTENT_UM),
	                normalizeCoord(p_z, WORLD_MIN_UM, WORLD_EXTENT_UM));
}

} // namespace positional

// The positional authority-row key: tag + be32(zone) + be32(code) + be32(gid) == 13 bytes. Ordered by
// (zone, code, gid), so within a zone the rows are physically Morton-sorted (shard-spread + AOI range
// reads). The gid tail keeps the row unique and point-addressable once its code is known. This is used
// for the transform/body rows ONLY; the authority DECISION rows (holds/owner/clock) keep the 9-byte
// authKey so two writers still contend on one key and serialize (spike 5014's zero-forks invariant).
inline std::string posAuthKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_code, uint32_t p_gid) {
	std::string key(13, '\0');
	key[0] = (char)p_tag;
	for (int i = 0; i < 4; i++) {
		key[1 + i] = (char)(p_zone >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		key[5 + i] = (char)(p_code >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		key[9 + i] = (char)(p_gid >> (24 - 8 * i));
	}
	return key;
}

// The island lease: (owner_node, epoch, expiry_hlc), three big-endian u64 == 24 bytes (IslandLease.lean
// `Lease` minus the island field, which is the key's zone). epoch is the monotonic split-brain fence;
// expiry_hlc is the TTL deadline (latency policy only, never correctness -- the fence is the epoch).
struct LeaseRecord {
	uint64_t owner = 0;
	uint64_t epoch = 0;
	uint64_t expiry = 0;
};
inline std::string leaseValue(uint64_t p_owner, uint64_t p_epoch, uint64_t p_expiry) {
	return valueU64(p_owner) + valueU64(p_epoch) + valueU64(p_expiry);
}
inline std::optional<LeaseRecord> parseLease(std::string_view p_value) {
	if (p_value.size() < 24) {
		return std::nullopt;
	}
	return LeaseRecord{ parseU64(p_value.substr(0, 8)),
		                parseU64(p_value.substr(8, 8)),
		                parseU64(p_value.substr(16, 8)) };
}

// The node-endpoint registry key. A node id is a u64, so its high and low halves fill the zone and gid
// slots of the 9-byte authority key -- the full id round-trips with no new layout. Each node publishes
// its own endpoint here on startup; discovery reads it to redirect a client to the island's owner.
inline std::string nodeKey(uint64_t p_nodeId) {
	return authKey(NODE_TAG, (uint32_t)(p_nodeId >> 32), (uint32_t)(p_nodeId & 0xffffffffu));
}

} // namespace keys
} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSKEYS_H
