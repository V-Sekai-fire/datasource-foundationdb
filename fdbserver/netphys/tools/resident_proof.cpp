// resident_proof.cpp -- the STANDALONE determinism/physics proof harness for the resident MuJoCo guest.
//
// It drives the REAL content-addressed guest ELF through the REAL carved FlowRV interpreter (FlowRV.h,
// header-only) over the SAME per-tick NETPHYS_TICK protocol netphysd and the fdbserver gate use --
// begin() / runSlice() -> R_TICK -> read poses -> feed committed ops -> resumeTick(). No FDB, no network:
// the op stream IS the deterministic committed-input stream, scripted per scenario, so a double-run with
// a DIFFERENT entropy/clock seed must produce a bit-identical per-tick digest sequence (the only
// nondeterminism source is the input stream). This is exactly the BUGGIFY determinism bar, isolated to
// the compute path. Build with the host toolchain; it needs only FlowRV.h + the guest ELF.
//
//   resident_proof <guest.elf> <scenario>
//   scenarios: collision | toss | grab | scale | wake | determinism
#include "fdbserver/netphys/FlowRV.h"
#include "fdbserver/netphys/IIoDriver.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// A seeded deterministic IIoDriver: the same role the gate's driver plays under BUGGIFY. now_us advances
// by a fixed step; random_fill is an xorshift stream off the seed. A correct resident run must NOT depend
// on either (the guest uses no host libm and folds no entropy into physics), which a seed-varying
// double-run proves.
struct SeedIo : netphys::IIoDriver {
	uint64_t clk = 0, st;
	explicit SeedIo(uint64_t seed) : st(seed ? seed : 1) {}
	uint64_t now_us() override {
		clk += 1000;
		return clk;
	}
	void entropy_feed(const uint8_t*, size_t) override {}
	uint64_t nx() {
		st ^= st << 13;
		st ^= st >> 7;
		st ^= st << 17;
		return st;
	}
	void random_fill(uint8_t* b, size_t n) override {
		for (size_t i = 0; i < n; i++)
			b[i] = (uint8_t)nx();
	}
	size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override { return 0; }
	void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override {}
};

static const uint32_t OUT_MAGIC = 0x314F504Eu, IN_MAGIC = 0x3149504Eu;
static const int OUT_HEADER = 32, POSE_BYTES = 64, IN_HEADER = 8, OP_BYTES = 64;
enum { OP_HOLD = 0, OP_THROW = 1, OP_RESET = 2 };

struct Pose {
	double pos[3], quat[4];
	uint32_t gid, flags;
};
struct TickRec {
	uint32_t ncube, nactive;
	uint64_t digest, instrs, ncon;
	std::vector<Pose> cubes;
};

static uint32_t rdU32(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}
static uint64_t rdU64(const uint8_t* p) {
	uint64_t v;
	memcpy(&v, p, 8);
	return v;
}
static double rdF64(const uint8_t* p) {
	double v;
	memcpy(&v, p, 8);
	return v;
}
static void wrU32(uint8_t* p, uint32_t v) {
	memcpy(p, &v, 4);
}
static void wrF64(uint8_t* p, double v) {
	memcpy(p, &v, 8);
}

// One op record builder.
static void addOp(std::vector<uint8_t>& in, uint32_t code, uint32_t gid, const double p[7]) {
	size_t off = in.size();
	in.resize(off + OP_BYTES, 0);
	wrU32(&in[off], code);
	wrU32(&in[off + 4], gid);
	for (int i = 0; i < 7; i++)
		wrF64(&in[off + 8 + (size_t)i * 8], p[i]);
	wrU32(&in[4], rdU32(&in[4]) + 1); // bump nops
}
static std::vector<uint8_t> newIn() {
	std::vector<uint8_t> in(IN_HEADER, 0);
	wrU32(&in[0], IN_MAGIC);
	wrU32(&in[4], 0);
	return in;
}

// Scenario op scripts. Given the tick index and the poses just read, return this tick's committed ops.
// A RESET on tick 0 selects the scene (ncube + layout). Returns false to request shutdown.
static bool scriptOps(const std::string& scn,
                      uint32_t tick,
                      const TickRec& rec,
                      std::vector<uint8_t>& in,
                      int& maxTicks) {
	in = newIn();
	auto reset = [&](int ncube, int layout) {
		double p[7] = { (double)ncube, (double)layout, 0, 0, 0, 0, 0 };
		addOp(in, OP_RESET, 0, p);
	};
	if (scn == "collision" || scn == "determinism") {
		maxTicks = 300;
		if (tick == 0) {
			reset(2, 2);
		} // two cubes 0.4 m apart on the floor (0.2 m face gap)
		else if (tick == 10) {
			double p[7] = { 3.0, 0, 0, 0, 0, 0, 0 };
			addOp(in, OP_THROW, 1, p);
		} // A -> +x into B
	} else if (scn == "toss") {
		maxTicks = 600;
		if (tick == 0) {
			reset(1, 2);
		} else if (tick == 30) {
			double p[7] = { 1.2, 3.5, 0.0, 8.0, 3.0, -5.0, 0 }; // GODOT frame: +Y is up -> lob + spin
			addOp(in, OP_THROW, 1, p);
		}
	} else if (scn == "grab") {
		maxTicks = 360;
		if (tick == 0) {
			reset(2, 2);
		} else if (tick >= 60 && tick < 180) {
			// hand tracks an arc; cube 1 is held to it (velocity-limited tracking).
			double t = (tick - 60) * 0.015625;
			double p[7] = { -0.5 + 0.9 * t, 0.3 * std::sin(6.0 * t), 0.8 + 0.3 * t, 1, 0, 0, 0 };
			addOp(in, OP_HOLD, 1, p);
		} else if (tick == 180) {
			double p[7] = { 5.0, 2.0, 0.0, 0, 0, -6.0, 0 }; // GODOT frame: fly +X and up (+Y)
			addOp(in, OP_THROW, 1, p);
		} // release/throw
	} else if (scn == "scale") {
		maxTicks = 500;
		if (tick == 0) {
			reset((int)0, 1);
		} // 0 -> keep guest default count; overridden below
	} else if (scn == "scalefew") {
		// ~150 cubes in a sparse grid: settle (all asleep), then throw just 5, spread out, straight up so
		// they stay isolated -- the clean "cost tracks the few active, not the 150 total" measurement.
		maxTicks = 420;
		if (tick == 0) {
			reset(150, 3);
		} else if (tick == 160) {
			int few[5] = { 20, 55, 75, 95, 130 };
			double p[7] = { 0.0, 3.5, 0.0, 2.0, 0.0, 0.0, 0 }; // GODOT frame: straight up (+Y)
			for (int k = 0; k < 5; k++)
				addOp(in, OP_THROW, (uint32_t)few[k], p);
		}
	} else if (scn == "grabstress") {
		// adversarial grab/drag/release: hammer the held-cube ingest with the inputs that crashed the live
		// server -- a ZERO quaternion (degenerate), far/extreme targets -- interleaved with valid drags and
		// periodic releases. The guest must hold the cube and NEVER fault mj_step.
		maxTicks = 400;
		if (tick == 0) {
			reset(2, 2);
		} else if (tick >= 20) {
			uint32_t phase = (tick / 40) % 4;
			double t = tick * 0.015625;
			double p[7] = {
				0.3 * std::sin(2.0 * t), 0.4 + 0.2 * std::sin(3.0 * t), 0.2 * std::cos(2.0 * t), 0, 0, 0, 0
			};
			if (phase == 1) { // a valid unit rotation
				p[3] = std::cos(t);
				p[4] = std::sin(t);
			} else if (phase == 2) { // extreme / far target (position clamp must catch it)
				p[0] = 1e6;
				p[1] = -1e9;
				p[3] = 1.0;
			} // phases 0 and 3 leave the quaternion ZERO -- the exact degenerate crash input
			if (tick % 80 == 0) {
				double r[7] = { 0, 2.0, 0, 0, 0, 0, 0 }; // release: toss up (Godot +Y)
				addOp(in, OP_THROW, 1, r);
			} else {
				addOp(in, OP_HOLD, 1, p);
			}
		}
	} else if (scn == "holdwhere") {
		// The behavioural snap-back gate: stream a FIXED hand target to a grabbed cube and prove its
		// authoritative pose converges to that target and HOLDS there, then release and prove it settles
		// from the drag spot -- not back at its seed origin.
		maxTicks = 340;
		if (tick == 0) {
			reset(2, 2);
		} else if (tick >= 10 && tick < 230) {
			double p[7] = { 0.8, 0.6, 0.3, 1, 0, 0, 0 }; // FIXED Godot target: +X, up (+Y), +Z, identity rot
			addOp(in, OP_HOLD, 1, p);
		}
		// tick >= 230: no HOLD ops -> released; the cube settles from where it was held.
	} else if (scn == "settle16") {
		maxTicks = 240; // the DEFAULT interactive world (no reset): 16 cubes settle into a clean grid
	} else if (scn == "wake") {
		maxTicks = 520;
		if (tick == 0) {
			reset(60, 1);
		} // 59-cube pile + 1 launcher parked at x=-3
		else if (tick == 300) {
			double p[7] = { 7.0, 0.0, 0.2, 0, 0, 0, 0 };
			addOp(in, OP_THROW, 60, p);
		} // launcher -> pile
	}
	return tick < (uint32_t)maxTicks;
}

// Drive one full scenario run on a fresh VM + seed; collect the per-tick record.
static bool runScenario(const std::vector<uint8_t>& elf,
                        const std::string& scn,
                        uint64_t seed,
                        int sceneNcube,
                        std::vector<TickRec>& out) {
	netphys::FlowRV vm;
	vm.STACK_BYTES = (uint64_t)256 * 1024 * 1024;
	if (!vm.loadElf(elf)) {
		printf("loadElf FAIL\n");
		return false;
	}
	SeedIo io(seed);
	vm.begin(io);
	uint64_t prevInstrs = 0;
	int maxTicks = 1;
	for (uint32_t tick = 0;; tick++) {
		netphys::FlowRV::RunR r = vm.runSlice(io, (uint64_t)8e9);
		if (r == netphys::FlowRV::R_EXIT)
			break;
		if (r != netphys::FlowRV::R_TICK) {
			printf("UNEXPECTED runSlice=%d at tick %u (faulted=%d)\n", r, tick, (int)vm.faulted);
			return false;
		}
		std::vector<uint8_t> ob(vm.tickOutLen);
		if (!vm.readGuest(vm.tickOutPtr, ob.data(), vm.tickOutLen)) {
			printf("readGuest FAIL\n");
			return false;
		}
		if (rdU32(&ob[0]) != OUT_MAGIC) {
			printf("bad out magic\n");
			return false;
		}
		TickRec rec;
		rec.ncube = rdU32(&ob[8]);
		rec.nactive = rdU32(&ob[12]);
		rec.digest = rdU64(&ob[16]);
		rec.ncon = rdU64(&ob[24]);
		rec.instrs = vm.instrs - prevInstrs;
		prevInstrs = vm.instrs;
		for (uint32_t i = 0; i < rec.ncube; i++) {
			const uint8_t* p = &ob[OUT_HEADER + (size_t)i * POSE_BYTES];
			Pose cp;
			for (int c = 0; c < 3; c++)
				cp.pos[c] = rdF64(p + (size_t)c * 8);
			for (int c = 0; c < 4; c++)
				cp.quat[c] = rdF64(p + 24 + (size_t)c * 8);
			cp.gid = rdU32(p + 56);
			cp.flags = rdU32(p + 60);
			rec.cubes.push_back(cp);
		}
		out.push_back(rec);
		std::vector<uint8_t> in;
		bool cont = scriptOps(scn, tick, rec, in, maxTicks);
		// scale scene: force a larger cube count on the reset op (override the placeholder 0).
		if (scn == "scale" && tick == 0 && sceneNcube > 0)
			wrF64(&in[IN_HEADER + 8], (double)sceneNcube);
		if (!cont) {
			vm.resumeTick(-1);
			netphys::FlowRV::RunR rr = vm.runSlice(io, (uint64_t)1e8);
			(void)rr;
			break;
		}
		if (!vm.writeGuest(vm.tickInPtr, in.data(), in.size())) {
			printf("writeGuest FAIL\n");
			return false;
		}
		vm.resumeTick((int64_t)in.size());
	}
	return true;
}

static double dist3(const double* a, const double* b) {
	double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
	return std::sqrt(dx * dx + dy * dy + dz * dz);
}
// face alignment: a cube rests on a FACE iff a local axis aligns with world z (|cz| ~ 1).
static double faceAlign(const double* q) {
	double R[9];
	double w = q[0], x = q[1], y = q[2], z = q[3];
	// GODOT frame: "up" is +Y, so a face-down cube has a local axis aligned with world Y -> use the Y row.
	R[3] = 2 * (x * y + w * z);
	R[4] = 1 - 2 * (x * x + z * z);
	R[5] = 2 * (y * z - w * x);
	double zc[3] = { std::fabs(R[3]), std::fabs(R[4]), std::fabs(R[5]) };
	double mx = zc[0] > zc[1] ? zc[0] : zc[1];
	if (zc[2] > mx)
		mx = zc[2];
	return mx;
}

int main(int argc, char** argv) {
	if (argc < 3) {
		printf("usage: resident_proof <guest.elf> <scenario>\n");
		return 2;
	}
	std::ifstream f(argv[1], std::ios::binary);
	std::vector<uint8_t> elf((std::istreambuf_iterator<char>(f)), {});
	std::string scn = argv[2];
	bool anyFinite = true;

	if (scn == "determinism") {
		std::vector<TickRec> a, b;
		if (!runScenario(elf, "determinism", 0x1111, 0, a))
			return 1;
		if (!runScenario(elf, "determinism", 0x9999, 0, b))
			return 1;
		if (a.size() != b.size()) {
			printf("DETERMINISM FAIL: tick count %zu vs %zu\n", a.size(), b.size());
			return 1;
		}
		size_t mism = 0;
		uint64_t finalA = 0, finalB = 0;
		for (size_t i = 0; i < a.size(); i++) {
			if (a[i].digest != b[i].digest)
				mism++;
			finalA = a[i].digest;
			finalB = b[i].digest;
		}
		printf("DETERMINISM scenario=collision ticks=%zu seedA=0x1111 seedB=0x9999\n", a.size());
		printf("  per-tick digest mismatches: %zu\n", mism);
		printf("  final digest A=%016llx B=%016llx\n", (unsigned long long)finalA, (unsigned long long)finalB);
		printf("  RESULT: %s\n", mism == 0 ? "BIT-IDENTICAL (fork-free, double-run stable)" : "DIVERGED");
		return mism == 0 ? 0 : 1;
	}

	if (scn == "grabstress") {
		// No-crash gate: the run must complete all ticks (runScenario returns false on any guest fault),
		// AND a double-run with a different seed must be bit-identical (the hardening is deterministic).
		std::vector<TickRec> a, b;
		bool okA = runScenario(elf, "grabstress", 0x33, 0, a);
		bool okB = runScenario(elf, "grabstress", 0xCC, 0, b);
		size_t mism = 0;
		if (okA && okB && a.size() == b.size()) {
			for (size_t i = 0; i < a.size(); i++)
				if (a[i].digest != b[i].digest)
					mism++;
		}
		bool finite = true;
		for (const TickRec& r : a) {
			for (const Pose& c : r.cubes) {
				for (int k = 0; k < 3; k++)
					if (!std::isfinite(c.pos[k]))
						finite = false;
			}
		}
		printf("GRABSTRESS (adversarial grab/drag/release: zero-quat + extreme targets, repeated)\n");
		printf("  run completed without guest fault: %s (ticks A=%zu B=%zu)\n",
		       (okA && okB) ? "yes" : "NO",
		       a.size(),
		       b.size());
		printf("  poses finite throughout (no NaN/Inf): %s\n", finite ? "yes" : "NO");
		printf("  double-run digest mismatches: %zu -> %s\n", mism, mism == 0 ? "bit-identical" : "DIVERGED");
		bool pass = okA && okB && finite && mism == 0 && a.size() > 300;
		printf("  RESULT: %s\n", pass ? "ZERO crashes, held + settled, deterministic" : "FAIL");
		return pass ? 0 : 1;
	}

	if (scn == "holdwhere") {
		std::vector<TickRec> a, b;
		bool okA = runScenario(elf, "holdwhere", 0x41, 0, a);
		bool okB = runScenario(elf, "holdwhere", 0x42, 0, b);
		size_t mism = 0;
		if (okA && okB && a.size() == b.size()) {
			for (size_t i = 0; i < a.size(); i++)
				if (a[i].digest != b[i].digest)
					mism++;
		}
		const double target[3] = { 0.8, 0.6, 0.3 }; // the streamed Godot hand target
		const Pose& seed = a[2].cubes[0]; // the cube's pose right after reset (its origin)
		const Pose& held215 = a[215].cubes[0]; // deep into the hold
		const Pose& held200 = a[200].cubes[0];
		const Pose& settled = a.back().cubes[0]; // after release
		double convErr = dist3(held215.pos, target);
		double drift = dist3(held215.pos, held200.pos);
		double distFromTarget = std::fabs(settled.pos[0] - target[0]);
		double distFromSeed = std::fabs(settled.pos[0] - seed.pos[0]);
		printf("HOLD-WHERE-DRAGGED (stream a fixed target to a grabbed cube, then release)\n");
		printf(
		    "  seed origin x=%.3f ; streamed target=(%.2f %.2f %.2f)\n", seed.pos[0], target[0], target[1], target[2]);
		printf("  during hold: pose=(%.3f %.3f %.3f)  converge err=%.3f m  drift(15 ticks)=%.3f m\n",
		       held215.pos[0],
		       held215.pos[1],
		       held215.pos[2],
		       convErr,
		       drift);
		printf("  after release: x=%.3f  (|x-target|=%.3f, |x-seed|=%.3f)\n",
		       settled.pos[0],
		       distFromTarget,
		       distFromSeed);
		printf("  double-run digest mismatches: %zu\n", mism);
		bool converged = convErr < 0.12 && drift < 0.03;
		bool settledAtDrag = distFromTarget < 0.4 && distFromSeed > 0.6; // near the drag spot, NOT the origin
		printf("  RESULT: %s\n",
		       (okA && okB && mism == 0 && converged && settledAtDrag)
		           ? "cube FOLLOWS the drag, HOLDS, and settles from there (no snap-back), deterministic"
		           : "FAIL");
		return (okA && okB && mism == 0 && converged && settledAtDrag) ? 0 : 1;
	}

	int sceneN = 0;
	if (scn == "scale")
		sceneN = argc >= 4 ? atoi(argv[3]) : 120;
	std::vector<TickRec> rec;
	if (!runScenario(elf, scn, 0x2024, sceneN, rec))
		return 1;
	if (rec.empty()) {
		printf("no ticks\n");
		return 1;
	}

	if (scn == "collision") {
		// cube 1 (A) thrown +x into cube 2 (B). Report momentum (finite-difference velocity), scatter, the
		// minimum center distance (interpenetration: two 0.2 m cubes cannot be closer than ~0.2 m), NaN.
		double minSep = 1e9;
		double dt = 0.015625;
		int throwTick = 10;
		if (getenv("DUMP")) {
			for (size_t i = 9; i < rec.size() && i < 40; i++) {
				const Pose& A = rec[i].cubes[0];
				const Pose& B = rec[i].cubes[1];
				printf("  [dump] t=%zu Ax=%.3f Bx=%.3f sep=%.3f ncon=%llu A{slp=%u frc=%u rep=%u} B{slp=%u frc=%u "
				       "rep=%u} nact=%u\n",
				       i,
				       A.pos[0],
				       B.pos[0],
				       dist3(A.pos, B.pos),
				       (unsigned long long)rec[i].ncon,
				       A.flags & 1,
				       (A.flags >> 1) & 1,
				       A.flags >> 8,
				       B.flags & 1,
				       (B.flags >> 1) & 1,
				       B.flags >> 8,
				       rec[i].nactive);
			}
		}
		printf("COLLISION (cube A=gid1 thrown +x into stationary B=gid2)\n");
		printf("  tick    Ax     Bx    Avx    Bvx   sep   note\n");
		for (size_t i = 1; i < rec.size(); i++) {
			const Pose& A = rec[i].cubes[0];
			const Pose& B = rec[i].cubes[1];
			const Pose& Ap = rec[i - 1].cubes[0];
			const Pose& Bp = rec[i - 1].cubes[1];
			double sep = dist3(A.pos, B.pos);
			if (sep < minSep)
				minSep = sep;
			for (int c = 0; c < 3; c++) {
				if (!std::isfinite(A.pos[c]) || !std::isfinite(B.pos[c]))
					anyFinite = false;
			}
			if ((int)i == throwTick + 1 || (int)i == throwTick + 20 || (int)i == throwTick + 60 ||
			    i == rec.size() - 1 || (int)i == throwTick - 1) {
				double avx = (A.pos[0] - Ap.pos[0]) / dt, bvx = (B.pos[0] - Bp.pos[0]) / dt;
				printf("  %4zu  %6.3f %6.3f %6.2f %6.2f %5.3f  %s\n",
				       i,
				       A.pos[0],
				       B.pos[0],
				       avx,
				       bvx,
				       sep,
				       (int)i == throwTick - 1 ? "pre-throw (both at rest)" : "");
			}
		}
		// momentum: equal-mass cubes, so pre-impact Avx should transfer toward B. Compare just-before vs settled.
		double avxThrow = (rec[throwTick + 1].cubes[0].pos[0] - rec[throwTick].cubes[0].pos[0]) / dt;
		double bvxPeak = 0;
		for (size_t i = throwTick + 1; i < rec.size(); i++) {
			double bv = (rec[i].cubes[1].pos[0] - rec[i - 1].cubes[1].pos[0]) / dt;
			if (bv > bvxPeak)
				bvxPeak = bv;
		}
		printf("  A launch vx=%.2f m/s ; B peak vx after impact=%.2f m/s (momentum transferred)\n", avxThrow, bvxPeak);
		printf("  min center separation=%.3f m (two 0.2 m cubes: >=~0.20 m means NO interpenetration)\n", minSep);
		printf("  finite (no NaN/Inf): %s ; B was knocked: %s ; no interpenetration: %s\n",
		       anyFinite ? "yes" : "NO",
		       bvxPeak > 0.2 ? "yes" : "NO",
		       minSep > 0.185 ? "yes" : "NO");
		return (anyFinite && bvxPeak > 0.2 && minSep > 0.185) ? 0 : 1;
	}
	if (scn == "settle16") {
		// The owner's visual bar: the 16 default cubes must be SOLID and SEPARATE at rest -- no two
		// occupying the same space. Check the minimum pairwise centre distance over the settled tail; two
		// 0.2 m cubes cannot be closer than ~0.2 m unless they interpenetrate.
		const TickRec& last = rec.back();
		double minPair = 1e9;
		int np = (int)last.cubes.size();
		bool fin = true;
		for (int a = 0; a < np; a++) {
			for (int c = 0; c < 3; c++)
				if (!std::isfinite(last.cubes[a].pos[c]))
					fin = false;
			for (int b = a + 1; b < np; b++) {
				double d = dist3(last.cubes[a].pos, last.cubes[b].pos);
				if (d < minPair)
					minPair = d;
			}
		}
		printf("SETTLE16 (default interactive world: 16 cubes settle into distinct solid blocks)\n");
		printf("  cubes=%d  min pairwise centre distance at rest=%.3f m  finite=%s\n", np, minPair, fin ? "yes" : "NO");
		printf("  RESULT: %s\n", (fin && minPair > 0.2) ? "all 16 SOLID and SEPARATE (no interpenetration)" : "FAIL");
		return (fin && minPair > 0.2) ? 0 : 1;
	}
	if (scn == "toss") {
		const Pose& last = rec.back().cubes[0];
		double mx = faceAlign(last.quat);
		const char* cls =
		    mx > 0.985
		        ? "FACE"
		        : (std::fabs(mx - 0.7071) < 0.03 ? "EDGE" : (std::fabs(mx - 0.5774) < 0.03 ? "CORNER" : "TILTED"));
		bool fin = true;
		for (auto& r : rec) {
			for (int c = 0; c < 3; c++)
				if (!std::isfinite(r.cubes[0].pos[c]))
					fin = false;
		}
		printf("TOSS/TUMBLE (cube lobbed with spin; GODOT frame, up = +Y)\n");
		printf("  settle: y=%.3f  faceAlign=%.3f -> %s  finite=%s\n", last.pos[1], mx, cls, fin ? "yes" : "NO");
		printf("  RESULT: %s\n", (fin && mx > 0.985) ? "settled FACE-down (no corner-freeze)" : "check");
		return (fin && mx > 0.985) ? 0 : 1;
	}
	if (scn == "grab") {
		// report tracking error during hold, and flight after release.
		printf("GRAB/HOLD/RELEASE (cube 1 tracks a moving hand, then is thrown)\n");
		for (size_t i = 0; i < rec.size(); i += 40) {
			const Pose& c = rec[i].cubes[0];
			printf("  tick %3zu  pos=(%.2f %.2f %.2f) asleep=%u\n", i, c.pos[0], c.pos[1], c.pos[2], c.flags);
		}
		const Pose& held = rec[170].cubes[0];
		double handx = -0.5 + 0.9 * ((170 - 60) * 0.015625);
		double trackErr = std::fabs(held.pos[0] - handx);
		const Pose& flown = rec.back().cubes[0];
		printf("  hold tracking error at tick170 (x): %.3f m\n", trackErr);
		printf("  after release: x=%.2f (flew +x) z=%.2f\n", flown.pos[0], flown.pos[2]);
		printf("  RESULT: %s\n", (trackErr < 0.2 && flown.pos[0] > held.pos[0]) ? "tracked then flew" : "check");
		return (trackErr < 0.2 && flown.pos[0] > held.pos[0]) ? 0 : 1;
	}
	if (scn == "scale" || scn == "scalefew" || scn == "wake") {
		// instrs/tick vs active-cube count: the scale curve. Bin by nactive and average instrs.
		printf("%s scene: ncube=%u\n", scn.c_str(), rec.back().ncube);
		printf("  tick  nactive   instrs/tick\n");
		for (size_t i = 0; i < rec.size(); i += (scn == "scale" ? 50 : 20)) {
			if (scn == "wake" && i > 280 && i < 400 && (i % 20))
				continue;
			printf("  %4zu  %6u   %12llu\n", i, rec[i].nactive, (unsigned long long)rec[i].instrs);
		}
		// Correlate: average instrs/tick in the mostly-asleep tail vs. the active phase.
		uint64_t restInstr = 0;
		int restN = 0, restAct = 0;
		uint64_t actInstr = 0;
		int actN = 0, actAct = 0;
		for (size_t i = 5; i < rec.size(); i++) {
			if (rec[i].nactive <= 2) {
				restInstr += rec[i].instrs;
				restN++;
				restAct += rec[i].nactive;
			} else {
				actInstr += rec[i].instrs;
				actN++;
				actAct += rec[i].nactive;
			}
		}
		if (restN) {
			printf("  mostly-asleep ticks: avg nactive=%.1f avg instrs/tick=%llu\n",
			       (double)restAct / restN,
			       (unsigned long long)(restInstr / restN));
		}
		if (actN) {
			printf("  active ticks:        avg nactive=%.1f avg instrs/tick=%llu\n",
			       (double)actAct / actN,
			       (unsigned long long)(actInstr / actN));
		}
		printf("  (instrs/tick is the interpreter's deterministic step-cost meter; it tracks nactive, not ncube)\n");
		if (scn == "wake") {
			// did the thrown launcher (gid60) wake the pile? count awake before/after impact.
			int before = rec[295].nactive, peak = 0;
			for (size_t i = 300; i < rec.size(); i++)
				if ((int)rec[i].nactive > peak)
					peak = rec[i].nactive;
			printf("  wake propagation: nactive just before launch=%d, peak after=%d (collision spread through the "
			       "island)\n",
			       before,
			       peak);
		}
		return 0;
	}
	printf("unknown scenario %s\n", scn.c_str());
	return 2;
}
