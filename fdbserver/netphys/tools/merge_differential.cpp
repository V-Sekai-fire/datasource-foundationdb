// merge_differential.cpp -- Stage D differential check: the merge DETERMINISM in
// domain/spec/Hidama/IslandLease.lean (#74 -- the oracle) reproduced in C++, and the production
// NetphysMerge.h broad-phase shown to carry the same order-independence invariant.
//
// Part 1 ports the Lean sim (integrate/couple/canon/stepW/mergeW/digestW/stepN -- fixed-point Int, so
// "bit-identical" is exact equality) and replays the Lean's own #guard scenarios: `merge_bit_identical`
// (stepping A u B is independent of merge direction because the owner canonicalizes first) and
// `failover_resume` over the merged world. Part 2 asserts NetphysMerge.h's canonicalDigest is likewise
// merge-direction-independent -- the property the production canonical (gid-sorted) step relies on.
#include "fdbserver/netphys/NetphysMerge.h"
#include <cstdint>
#include <cstdio>
#include <vector>

// ---- the ORACLE: IslandLease.lean's 1D integer sim, ported verbatim --------------------------------
struct KB {
	int id;
	long long pos, vel;
};
using KWorld = std::vector<KB>;
static const long long GRAVITY = -1;

static KB integrate(KB b) {
	long long v = b.vel + GRAVITY;
	long long p = b.pos + v;
	if (p < 0)
		return { b.id, 0, -v };
	return { b.id, p, v };
}
static bool close1(KB a, KB b) {
	long long d = a.pos - b.pos;
	return (d < 0 ? -d : d) <= 1;
}
// couple: a body in contact with its RIGHT neighbour adopts that neighbour's velocity (left-to-right).
static KWorld couple(KWorld w) {
	for (size_t i = 0; i + 1 < w.size(); i++) {
		if (close1(w[i], w[i + 1]))
			w[i].vel = w[i + 1].vel;
	}
	return w;
}
// canon: insertion sort by id (stable), duplicate id replaced -- the owner's deterministic order.
static KWorld canon(KWorld w) {
	KWorld out;
	for (KB kb : w) {
		size_t i = 0;
		bool replaced = false;
		for (; i < out.size(); i++) {
			if (kb.id < out[i].id)
				break;
			if (kb.id == out[i].id) {
				out[i] = kb;
				replaced = true;
				break;
			}
		}
		if (!replaced)
			out.insert(out.begin() + (long)i, kb);
	}
	return out;
}
static KWorld stepW(KWorld w) {
	KWorld c = canon(w);
	for (auto& kb : c)
		kb = integrate(kb);
	return couple(c);
}
static KWorld mergeW(KWorld const& a, KWorld const& b) {
	KWorld o = a;
	o.insert(o.end(), b.begin(), b.end());
	return o;
}
static KWorld stepN(int n, KWorld w) {
	for (int i = 0; i < n; i++)
		w = stepW(w);
	return w;
}
static long long digestW(KWorld w) {
	KWorld c = canon(w);
	long long h = 0;
	for (KB kb : c)
		h = h * 1000003 + kb.pos * 131 + kb.vel;
	return h;
}
static bool eqW(KWorld const& a, KWorld const& b) {
	KWorld ca = canon(a), cb = canon(b);
	if (ca.size() != cb.size())
		return false;
	for (size_t i = 0; i < ca.size(); i++)
		if (ca[i].id != cb[i].id || ca[i].pos != cb[i].pos || ca[i].vel != cb[i].vel)
			return false;
	return true;
}

static int g_fail = 0;
static void check(const char* what, bool ok) {
	std::printf("  %-54s %s\n", what, ok ? "OK" : "DIVERGED");
	if (!ok)
		g_fail++;
}

int main() {
	std::printf("merge_differential -- C++ vs IslandLease.lean merge_bit_identical / failover_resume (#guard)\n");
	KWorld A = { { 0, 5, 0 }, { 1, 3, 0 } };
	KWorld B = { { 2, 0, 0 }, { 3, 0, 0 } };

	// Lean #guard: stepW (mergeW A B) == stepW (mergeW B A)  (merge_bit_identical)
	check("merge_bit_identical: stepW(A u B) == stepW(B u A)", eqW(stepW(mergeW(A, B)), stepW(mergeW(B, A))));
	check("merge digest direction-independent", digestW(mergeW(A, B)) == digestW(mergeW(B, A)));
	// Lean #guard: stepN (12-7) (stepN 7 M) == stepN 12 M  (failover_resume over the merged world)
	check("failover_resume: stepN(5,stepN(7,M)) == stepN(12,M)",
	      eqW(stepN(12 - 7, stepN(7, mergeW(A, B))), stepN(12, mergeW(A, B))));
	check("failover digest identical", digestW(stepN(5, stepN(7, mergeW(A, B)))) == digestW(stepN(12, mergeW(A, B))));

	// Part 2: the PRODUCTION broad-phase (NetphysMerge.h) carries the same order-independence: a merged
	// body set's canonical digest does not depend on which island was transferred into which.
	std::vector<netphys::merge::Body> pa = { { 1, { 0, 0.5, 0 }, {} }, { 2, { 0.4, 0.5, 0 }, {} } };
	std::vector<netphys::merge::Body> pb = { { 7, { 3, 0.5, 0 }, {} }, { 9, { 3.4, 0.5, 0 }, {} } };
	auto ab = pa;
	ab.insert(ab.end(), pb.begin(), pb.end());
	auto ba = pb;
	ba.insert(ba.end(), pa.begin(), pa.end());
	check("NetphysMerge canonicalDigest(A u B) == (B u A)",
	      netphys::merge::canonicalDigest(ab) == netphys::merge::canonicalDigest(ba));

	std::printf("RESULT: %s\n",
	            g_fail == 0 ? "C++ merge MATCHES the Lean oracle; canonical merge order-independent"
	                        : "DIVERGENCES FOUND");
	return g_fail == 0 ? 0 : 1;
}
