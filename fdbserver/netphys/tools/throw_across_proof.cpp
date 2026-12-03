// throw_across_proof.cpp -- Stage D gate at the logic level (host-only, pure NetphysMerge.h).
//
// Island A (one cube) is thrown toward island B (one cube). We advance the kinematic trajectory tick
// by tick and show the 12-tick swept-AABB predictMerge fires with lead time, while the islands are
// still separated (minSeparation > 0) -- MERGE BEFORE INTERPENETRATION. We then assert the merged body
// set's canonical digest is merge-direction-independent (deterministic merged re-step), and finally pull
// them apart and show contactComponents splits 1 -> 2 (the split trigger).
#include "fdbserver/netphys/NetphysMerge.h"
#include <cstdio>
#include <vector>

using netphys::merge::Body;

int main() {
	const double DT = netphys::merge::TICK_DT;
	const double H = netphys::merge::HALF_EXTENT;
	const int LA = netphys::merge::MERGE_LOOKAHEAD_TICKS;
	int fail = 0;

	// Island A: cube gid 1 at x=0 thrown toward +x at 4 m/s. Island B: cube gid 7 resting at x=4.
	// Faces meet when centre gap == 2H == 1.0 m, i.e. when A reaches x = 4 - 1.0 = 3.0 m.
	double ax = 0.0;
	const double avx = 4.0;
	const double bx = 4.0;
	int predictTick = -1, contactTick = -1;
	for (int tick = 0; tick < 200; tick++) {
		std::vector<Body> A = { { 1, { ax, H, 0 }, { avx, 0, 0 } } };
		std::vector<Body> B = { { 7, { bx, H, 0 }, { 0, 0, 0 } } };
		bool predicted = netphys::merge::predictMerge(A, B, LA, DT, H);
		double sep = netphys::merge::minSeparation(A, B, H);
		if (predicted && predictTick < 0)
			predictTick = tick;
		if (sep <= 0.0 && contactTick < 0) {
			contactTick = tick;
			break;
		}
		ax += avx * DT;
	}
	int lead = contactTick - predictTick;
	std::printf("throw_across -- A(gid1) thrown +x at %.1f m/s toward B(gid7) at x=%.1f\n", avx, bx);
	std::printf("  predictMerge(12-tick swept-AABB) fired at tick %d; faces would touch at tick %d; lead = %d ticks\n",
	            predictTick,
	            contactTick,
	            lead);
	bool before = predictTick >= 0 && contactTick > predictTick;
	std::printf("  MERGE BEFORE INTERPENETRATION: %s\n", before ? "yes" : "NO");
	fail += before ? 0 : 1;

	// deterministic merged re-step: the merged body set's canonical digest is independent of direction.
	std::vector<Body> A = { { 1, { 3.0, H, 0 }, { avx, 0, 0 } } };
	std::vector<Body> B = { { 7, { bx, H, 0 }, { 0, 0, 0 } } };
	auto ab = A;
	ab.insert(ab.end(), B.begin(), B.end());
	auto ba = B;
	ba.insert(ba.end(), A.begin(), A.end());
	bool det = netphys::merge::canonicalDigest(ab) == netphys::merge::canonicalDigest(ba);
	std::printf("  merged re-step deterministic (canonicalDigest A u B == B u A): %s\n", det ? "yes" : "NO");
	fail += det ? 0 : 1;

	// at the merge moment the two cubes are ONE contact component; pulled apart they are TWO (the split).
	std::vector<Body> together = { { 1, { 3.4, H, 0 }, {} }, { 7, { 4.0, H, 0 }, {} } }; // overlapping AABBs
	std::vector<Body> apart = { { 1, { 1.0, H, 0 }, {} }, { 7, { 4.0, H, 0 }, {} } }; // separated
	size_t compTogether = netphys::merge::contactComponents(together).size();
	size_t compApart = netphys::merge::contactComponents(apart).size();
	std::printf("  components when together = %zu, when apart = %zu (1 -> 2 == SPLIT)\n", compTogether, compApart);
	bool split = compTogether == 1 && compApart == 2;
	fail += split ? 0 : 1;

	std::printf("RESULT: %s\n", fail == 0 ? "MERGE BEFORE CONTACT, DETERMINISTIC, SPLIT ON SEPARATION" : "FAIL");
	return fail == 0 ? 0 : 1;
}
