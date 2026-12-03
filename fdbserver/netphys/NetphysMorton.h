/*
 * NetphysMorton.h — Plan I Stage F: the Morton (Z-order) island placement key.
 *
 * A faithful C++ port of the canonical spatial key, domain/spec/Hidama/PositionalKey.lean (itself
 * ported from V-Sekai-fire/contract-spatial-oracle, MIT, © K. S. Ernest (iFire) Lee). The Lean pins
 * the keyspace used for entity AOI range reads: (zone, morton3D(normalize(pos))). Stage F reuses the
 * SAME Z-order encoder at a coarser granularity -- over an ISLAND'S CENTROID -- as the island->node
 * placement key, so spatially-adjacent islands map to adjacent codes -> co-located / neighbour nodes
 * -> cheap LOCAL merges and AOI locality. This is NOT a parallel partition: it is the one PositionalKey
 * encoder, applied to centroids for placement rather than to entity positions for the keyspace. The
 * `part1by2` / `morton3D` / `normalizeCoord` definitions are byte-for-byte the Lean's, so the placement
 * code a node computes equals the one the Lean would.
 *
 * Header-only, no flow / fdbclient dependency, so it links into netphysd, the seeder and the pure gate.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSMORTON_H
#define FDBSERVER_NETPHYS_NETPHYSMORTON_H
#pragma once

#include <cstdint>

namespace netphys {
namespace morton {

// Spread the low 10 bits of `p_value` so bit i lands at 3i (PositionalKey.lean `part1by2`).
inline uint32_t part1by2(uint32_t p_value) {
	uint32_t n = p_value & 0x3ffu;
	n = (n | (n << 16)) & 0x030000ffu;
	n = (n | (n << 8)) & 0x0300f00fu;
	n = (n | (n << 4)) & 0x030c30c3u;
	n = (n | (n << 2)) & 0x09249249u;
	return n;
}

// 30-bit 3D Morton code from three 10-bit coordinates, x leading each triple (PositionalKey.lean
// `morton3D`). The order is the contract: it is what makes a prefix a contiguous code interval.
inline uint32_t morton3D(uint32_t p_x, uint32_t p_y, uint32_t p_z) {
	return (part1by2(p_x) << 2) | (part1by2(p_y) << 1) | part1by2(p_z);
}

// Normalize a scene-space micrometre coordinate to [0, 1023] (10 bits per axis), the Lean
// `normalizeCoord`. `p_extent` <= 0 is clamped to 1 so the divide is total, exactly as the Lean does.
inline uint32_t normalizeCoord(int64_t p_coord, int64_t p_min, int64_t p_extent) {
	int64_t extent = p_extent > 1 ? p_extent : 1;
	int64_t raw = (p_coord - p_min) * 1024 / extent;
	if (raw < 0) {
		return 0;
	}
	return raw > 1023 ? 1023u : (uint32_t)raw;
}

// The placement world box shared by the seeder (which writes each island's placement code) and
// netphysd (which reads it): a 2048 m cube centred on the origin, in micrometres. Both sides MUST use
// these bounds or the normalized centroid -- and therefore the Morton code -- would disagree, so they
// live here as the one definition (DRY). A centroid outside the box simply clamps to an edge cell.
inline constexpr int64_t WORLD_MIN_UM = -1024LL * 1000000LL;
inline constexpr int64_t WORLD_EXTENT_UM = 2048LL * 1000000LL;

// The 30-bit Z-order placement code of an island whose centroid is (p_xUm, p_yUm, p_zUm) micrometres,
// in the shared placement world box. This is the island->node placement key.
inline uint32_t centroidCode(int64_t p_xUm, int64_t p_yUm, int64_t p_zUm) {
	return morton3D(normalizeCoord(p_xUm, WORLD_MIN_UM, WORLD_EXTENT_UM),
	                normalizeCoord(p_yUm, WORLD_MIN_UM, WORLD_EXTENT_UM),
	                normalizeCoord(p_zUm, WORLD_MIN_UM, WORLD_EXTENT_UM));
}

// Map a placement code to one of `p_nodeCount` nodes by cutting the 30-bit code space into that many
// CONTIGUOUS ranges. Because the code is Z-order, spatially-adjacent islands fall in the same or an
// adjacent range -> the same or a neighbour node, which is the whole point: a merge between adjacent
// islands is then a LOCAL (same-node) operation and AOI stays co-located. A code at the top edge
// (== 2^30) still maps inside [0, nodeCount). nodeCount <= 0 degenerates to node 0.
inline uint32_t placementNodeIndex(uint32_t p_code, uint32_t p_nodeCount) {
	if (p_nodeCount <= 1) {
		return 0;
	}
	uint64_t index = (uint64_t)p_code * p_nodeCount >> 30;
	return index >= p_nodeCount ? p_nodeCount - 1 : (uint32_t)index;
}

} // namespace morton
} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSMORTON_H
