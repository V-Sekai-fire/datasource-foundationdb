/*
 * NetphysMerge.h — Plan I Stage D: the predictive merge/split broad-phase (pure, sealed).
 *
 * A faithful C++ port of the PROVEN merge from hidama `spike/5025-island-lease/sim.py`
 * (`aabb` / `swept_aabb` / `predict_merge` / `min_separation` / `contact_islands`) whose merge
 * DETERMINISM is machine-checked in `domain/spec/Hidama/IslandLease.lean` (`merge_bit_identical`,
 * `merge_step_det`, PR #74 — the oracle; `tools/merge_differential.cpp` checks the C++ against it).
 *
 * These are PURE functions over plain body structs: no Txn, no Io, no flow — they compile straight
 * into libnetphys. They answer three questions the lease layer (NetphysLease.h) acts on:
 *   1. predictMerge  — will two islands' bodies interpenetrate within `lookahead` ticks? (the
 *      12-tick swept-AABB predictive broad-phase: MERGE BEFORE contact, so the imminent coupling is
 *      resolved by a single owner — the same predictive wake-graph idea as the guest's islanding).
 *   2. minSeparation — the current signed gap between two islands (>0 apart, <0 interpenetrating);
 *      the merge must fire while this is still > 0.
 *   3. contactComponents — the union-find AABB-overlap partition (min-index representative), the host
 *      mirror of the guest's `flags >> 8`; a component that splits into 2+ reps is a SPLIT candidate.
 * Merge itself is the union of two body sets stepped in canonical (gid-sorted) order, which is why it
 * is order-independent (`merge_bit_identical`); the production step is the guest's, run by the merged
 * owner, so here we only provide the canonical-order digest used to assert that determinism.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSMERGE_H
#define FDBSERVER_NETPHYS_NETPHYSMERGE_H
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace netphys {
namespace merge {

// A body for the broad-phase: world-frame centre + linear velocity (m, m/s). netphysd derives the
// velocity by finite-differencing a cube's pose across ticks; the guest sim itself needs none of this.
struct Body {
	uint32_t gid = 0;
	double pos[3] = { 0, 0, 0 };
	double vel[3] = { 0, 0, 0 };
};

// Axis-aligned box.
struct Aabb {
	double lo[3] = { 0, 0, 0 };
	double hi[3] = { 0, 0, 0 };
};

// The fixed cube half-extent and the tick period, matching the guest world (0.5 m cubes, 64 Hz).
inline constexpr double HALF_EXTENT = 0.5;
inline constexpr double TICK_DT = 1.0 / 64.0;
// The predictive-merge lookahead: 12 ticks (spike 5025), sized so two islands combine onto one owner
// a few ticks BEFORE their bodies could touch, never after.
inline constexpr int MERGE_LOOKAHEAD_TICKS = 12;

inline Aabb aabbOf(Body const& p_body, double p_half) {
	Aabb box;
	for (int a = 0; a < 3; a++) {
		box.lo[a] = p_body.pos[a] - p_half;
		box.hi[a] = p_body.pos[a] + p_half;
	}
	return box;
}

// Do two boxes overlap (optionally inflated by `margin`)? (sim.py `_overlap`.)
inline bool overlap(Aabb const& p_a, Aabb const& p_b, double p_margin = 0.0) {
	for (int a = 0; a < 3; a++) {
		if (!(p_a.lo[a] <= p_b.hi[a] + p_margin && p_b.lo[a] <= p_a.hi[a] + p_margin)) {
			return false;
		}
	}
	return true;
}

// The island's swept AABB: the union of each body's AABB and that AABB displaced by vel*dt*lookahead
// (sim.py `swept_aabb`). The displaced copy captures where the body will be in `lookahead` ticks.
inline Aabb sweptAabb(std::vector<Body> const& p_bodies, int p_lookaheadTicks, double p_dt, double p_half) {
	Aabb out{ { 1e18, 1e18, 1e18 }, { -1e18, -1e18, -1e18 } };
	for (Body const& body : p_bodies) {
		Aabb box = aabbOf(body, p_half);
		for (int a = 0; a < 3; a++) {
			double displaced = body.vel[a] * p_dt * (double)p_lookaheadTicks;
			out.lo[a] = std::min({ out.lo[a], box.lo[a], box.lo[a] + displaced });
			out.hi[a] = std::max({ out.hi[a], box.hi[a], box.hi[a] + displaced });
		}
	}
	return out;
}

// Predictive broad-phase (sim.py `predict_merge`): do two islands' swept AABBs overlap within
// `lookahead` ticks? When true, the two islands must merge onto one owner BEFORE their bodies touch.
inline bool predictMerge(std::vector<Body> const& p_islandA,
                         std::vector<Body> const& p_islandB,
                         int p_lookaheadTicks = MERGE_LOOKAHEAD_TICKS,
                         double p_dt = TICK_DT,
                         double p_half = HALF_EXTENT) {
	if (p_islandA.empty() || p_islandB.empty()) {
		return false;
	}
	return overlap(sweptAabb(p_islandA, p_lookaheadTicks, p_dt, p_half),
	               sweptAabb(p_islandB, p_lookaheadTicks, p_dt, p_half));
}

// Signed gap between two islands along the least-separating body pair (sim.py `min_separation`):
// > 0 means still apart (merge is in time), <= 0 means already interpenetrating (merge was late).
inline double minSeparation(std::vector<Body> const& p_islandA, std::vector<Body> const& p_islandB, double p_half) {
	double best = 1e18;
	for (Body const& ba : p_islandA) {
		Aabb a = aabbOf(ba, p_half);
		for (Body const& bb : p_islandB) {
			Aabb b = aabbOf(bb, p_half);
			double sep = -1e18;
			for (int ax = 0; ax < 3; ax++) {
				sep = std::max(sep, std::max(a.lo[ax] - b.hi[ax], b.lo[ax] - a.hi[ax]));
			}
			best = std::min(best, sep);
		}
	}
	return best;
}

// Union-find contact components over AABB overlap (sim.py `contact_islands`): the deterministic
// min-index-representative partition, the host mirror of the guest's flags>>8. Returns rep -> gids.
// A component that persists as 2+ reps after being one is a SPLIT; two that come to share a rep MERGED.
inline std::map<uint32_t, std::vector<uint32_t>> contactComponents(std::vector<Body> const& p_bodies,
                                                                   double p_margin = 0.02,
                                                                   double p_half = HALF_EXTENT) {
	size_t n = p_bodies.size();
	std::vector<size_t> parent(n);
	for (size_t i = 0; i < n; i++) {
		parent[i] = i;
	}
	std::function<size_t(size_t)> find = [&](size_t a) {
		while (parent[a] != a) {
			parent[a] = parent[parent[a]];
			a = parent[a];
		}
		return a;
	};
	std::vector<Aabb> boxes(n);
	for (size_t i = 0; i < n; i++) {
		boxes[i] = aabbOf(p_bodies[i], p_half);
	}
	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			if (overlap(boxes[i], boxes[j], p_margin)) {
				size_t ra = find(i);
				size_t rb = find(j);
				if (ra != rb) {
					parent[std::max(ra, rb)] = std::min(ra, rb); // min-index canonical representative
				}
			}
		}
	}
	std::map<uint32_t, std::vector<uint32_t>> components; // keyed by the representative's gid
	for (size_t i = 0; i < n; i++) {
		components[p_bodies[find(i)].gid].push_back(p_bodies[i].gid);
	}
	return components;
}

// A canonical, order-independent digest of a body set (gid-sorted), so that the merged step's
// bit-identity across merge direction (merge_bit_identical) can be asserted by equality of digests.
inline uint64_t canonicalDigest(std::vector<Body> p_bodies) {
	std::sort(p_bodies.begin(), p_bodies.end(), [](Body const& a, Body const& b) { return a.gid < b.gid; });
	uint64_t h = 1469598103934665603ull; // FNV-1a over the gid + quantized pose/vel bytes
	auto mix = [&](uint64_t v) {
		h ^= v;
		h *= 1099511628211ull;
	};
	for (Body const& body : p_bodies) {
		mix(body.gid);
		for (int a = 0; a < 3; a++) {
			mix((uint64_t)(int64_t)(body.pos[a] * 1e6));
			mix((uint64_t)(int64_t)(body.vel[a] * 1e6));
		}
	}
	return h;
}

} // namespace merge
} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSMERGE_H
