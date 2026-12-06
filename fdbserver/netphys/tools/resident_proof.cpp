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
//   scenarios: collision | toss | grab | scale | wake | determinism | broadcast | holdlease | release | throw |
//              holdsample | holdfeed | heldframes | spin | holdinsolver
#include "fdbserver/netphys/FlowRV.h"
#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/NetphysHold.h"
#include "fdbserver/netphys/NetphysSnapshot.h"
#include "fdbserver/netphys/netphys_hand_track.h"
#include "fdbserver/netphys/netphys_motion_sample.h"
#include "fdbserver/netphys/netphys_rotation_codes.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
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

// Append netphysd's op as NetphysCore::stepWorldTick lays it out for the guest.
static void addWorldOp(std::vector<uint8_t>& in, netphys::WorldOp const& op) {
	size_t offset = in.size();
	in.resize(offset + OP_BYTES, 0);
	netphys::world_wire::putWorldOp(&in[offset], op);
	wrU32(&in[4], rdU32(&in[4]) + 1);
}

// The hold lease, with netphysd's hold bookkeeping (NetphysHold.h) between the requests and the guest.
// Cube 1 is grabbed, held up by a push every 6 ticks as a 10 Hz client does, released, and then pushed
// again, as when a RELEASE crosses the client's last pushes. Cube 2 is grabbed and held the same way, and
// then its client goes silent. A hold that only a still hand's keyframes renew must outlast three of them
// lost in a row, and lapse when four are lost.
namespace hold_lease {

constexpr uint32_t GRAB_TICK = 20;
constexpr uint32_t PUSH_PERIOD_TICKS = 6;
constexpr uint32_t RELEASE_TICK = 100;
constexpr uint32_t LATE_PUSHES_END_TICK = 160;
constexpr uint32_t SILENT_TICK = 100; // cube 2's client pushes before this tick only
constexpr int END_TICK = 340;
constexpr uint32_t RELEASED_GID = 1;
constexpr uint32_t SILENT_GID = 2;
constexpr double RELEASED_HAND[3] = { -0.6, 1.0, 0.0 };
constexpr double SILENT_HAND[3] = { 0.6, 1.0, 0.0 };
constexpr double IDENTITY[4] = { 1, 0, 0, 0 };
constexpr int16_t STILL[3] = { 0, 0, 0 }; // the hands do not move: their velocity codes
constexpr uint32_t KEYFRAME_PERIOD_TICKS = 16; // a still hand's keyframe push, as a send-on-divergence client

struct Script {
	netphys::HeldHands held;
	uint32_t lastSilentPushTick = 0;
	uint32_t silentLapseTick = 0; // 0: never lapsed
	bool releasedHeldAgain = false; // cube 1 held on a tick after its RELEASE
};
Script g_script;

uint32_t playerOf(uint32_t p_gid) {
	return 7 + p_gid;
}

// A still hand's push at p_hand, accepted as netphysd accepts it: the hand moves there and the guest takes it.
void pushStillHand(netphys::HeldHands& r_held,
                   uint32_t p_gid,
                   double const (&p_hand)[3],
                   std::vector<netphys::WorldOp>& r_ops) {
	netphys::EntityPacket push;
	push.gid = p_gid;
	push.classOwner = ((uint32_t)netphys::CLASS_PROP << 24) | playerOf(p_gid);
	for (int axis = 0; axis < 3; axis++) {
		push.posUm[axis] = std::llround(p_hand[axis] * 1e6);
	}
	netphys::moveHandToPush(r_held, push);
	netphys::appendPushOps(r_held, push, r_ops);
}

// This tick's requests, then netphysd's sim tick: the lapsed holds, then the tick's ops (NetphysHold.h).
void addTickOps(uint32_t p_tick, TickRec const& p_record, std::vector<uint8_t>& r_in) {
	Script& script = g_script;
	if (p_tick == 0) {
		script = Script{};
		double layout[7] = { 2, 2, 0, 0, 0, 0, 0 }; // two cubes on the floor, 0.4 m apart
		addOp(r_in, OP_RESET, 0, layout);
		return;
	}
	std::vector<netphys::WorldOp> committed;
	if (p_tick == GRAB_TICK) {
		for (uint32_t gid : { RELEASED_GID, SILENT_GID }) {
			Pose const& pose = p_record.cubes[gid - 1];
			netphys::beginHold(script.held, gid, playerOf(gid), pose.pos, pose.quat);
			netphys::appendGrabOps(gid, pose.pos, pose.quat, committed);
		}
	}
	bool pushTick = p_tick > GRAB_TICK && (p_tick - GRAB_TICK) % PUSH_PERIOD_TICKS == 0;
	if (pushTick && p_tick < LATE_PUSHES_END_TICK) {
		pushStillHand(script.held, RELEASED_GID, RELEASED_HAND, committed);
	}
	if (pushTick && p_tick < SILENT_TICK) {
		pushStillHand(script.held, SILENT_GID, SILENT_HAND, committed);
		script.lastSilentPushTick = p_tick;
	}
	if (p_tick == RELEASE_TICK) {
		committed.push_back(netphys::releaseHold(script.held, RELEASED_GID));
	}
	for (uint32_t gid : netphys::lapsedHolds(script.held)) {
		committed.push_back(netphys::dropHold(script.held, gid));
		script.silentLapseTick = gid == SILENT_GID ? p_tick : script.silentLapseTick;
	}
	if (p_tick > RELEASE_TICK && script.held.contains(RELEASED_GID)) {
		script.releasedHeldAgain = true;
	}
	for (netphys::WorldOp const& op : netphys::islandTickOps(script.held, committed)) {
		addWorldOp(r_in, op);
	}
}

// The lapse's transaction over MemTxn: it clears the hold and the controls only while the hold row names
// the holder, or any holder for player 0, advances the clock, and reports the rows it wrote. Returns the
// cases that went wrong.
int lapseTransactionFaults() {
	const uint32_t zone = 3;
	const uint32_t gid = 5;
	const uint32_t holder = 8;
	const uint32_t other = 9;
	struct Case {
		uint32_t holdsPlayer; // 0: no hold row
		uint32_t releasingPlayer;
		int outcome;
	};
	const Case cases[] = {
		{ holder, holder, netphys::OUT_COMMITTED },
		{ other, holder, netphys::OUT_DENIED },
		{ other, 0, netphys::OUT_COMMITTED },
		{ 0, holder, netphys::OUT_DENIED },
	};
	int faults = 0;
	for (Case const& lapse : cases) {
		std::map<std::string, std::string> store;
		if (lapse.holdsPlayer != 0) {
			store[netphys::detail::authKey(9, zone, gid)] = netphys::detail::valueU32(lapse.holdsPlayer);
		}
		store[netphys::detail::authKey(4, zone, gid)] = netphys::detail::valueU32(other);
		store[netphys::detail::authKey(5, zone, gid)] = netphys::detail::valueU64(3);
		std::map<std::string, std::string> before = store;
		MemTxn txn(&store);
		netphys::CubeAuthority committed;
		int outcome = valueOr(netphys::releaseLapsedHold(txn, zone, gid, lapse.releasingPlayer, &committed),
		                      (int)netphys::OUT_ERR);
		bool cleared = !store.contains(netphys::detail::authKey(9, zone, gid)) &&
		               !store.contains(netphys::detail::authKey(4, zone, gid)) &&
		               store[netphys::detail::authKey(5, zone, gid)] == netphys::detail::valueU64(4);
		bool reported = committed.owner == 0 && committed.clock == 4;
		bool right =
		    outcome == lapse.outcome && (outcome == netphys::OUT_COMMITTED ? cleared && reported : store == before);
		faults += right ? 0 : 1;
	}
	return faults;
}

// Whether a hold, renewed by a GRAB on tick 0 and then only by a still hand's keyframes, outlasts the first
// p_lost keyframes lost in a row. Each tick runs as netphysd runs it: the push, the lapse check, the tick.
bool holdOutlastsLostKeyframes(uint32_t p_lost) {
	netphys::HeldHands held;
	netphys::beginHold(held, SILENT_GID, playerOf(SILENT_GID), SILENT_HAND, IDENTITY);
	for (uint32_t tick = 0; tick <= (p_lost + 1) * KEYFRAME_PERIOD_TICKS; tick++) {
		bool keyframe = tick > 0 && tick % KEYFRAME_PERIOD_TICKS == 0;
		if (keyframe && tick / KEYFRAME_PERIOD_TICKS > p_lost) {
			netphys::moveHand(held, SILENT_GID, playerOf(SILENT_GID), SILENT_HAND, IDENTITY, STILL);
		}
		if (!netphys::lapsedHolds(held).empty()) {
			return false;
		}
		netphys::islandTickOps(held, {});
	}
	return true;
}

} // namespace hold_lease

// The spin scene: one cube thrown up and spun, Godot frame: linear velocity, then angular velocity in rad/s.
namespace spin_frames {
constexpr uint32_t THROW_TICK = 30;
constexpr double THROW[7] = { 0.0, 6.0, 0.0, 2.0, 19.0, -3.0, 0 };
} // namespace spin_frames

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
	} else if (scn == "spin") {
		maxTicks = 160;
		if (tick == 0) {
			reset(1, 2);
		} else if (tick == spin_frames::THROW_TICK) {
			addOp(in, OP_THROW, 1, spin_frames::THROW);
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
	} else if (scn == "holdlease") {
		maxTicks = hold_lease::END_TICK;
		hold_lease::addTickOps(tick, rec, in);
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

// The committed ops of one tick, given the tick and the poses just read. Returns false to request shutdown.
using OpScript = std::function<bool(uint32_t, const TickRec&, std::vector<uint8_t>&)>;

// Drive one full run on a fresh VM + seed; collect the per-tick record.
static bool runScript(const std::vector<uint8_t>& elf,
                      uint64_t seed,
                      const OpScript& script,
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
		bool cont = script(tick, rec, in);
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

// Drive one scripted scenario (scriptOps) on a fresh VM + seed.
static bool runScenario(const std::vector<uint8_t>& elf,
                        const std::string& scn,
                        uint64_t seed,
                        int sceneNcube,
                        std::vector<TickRec>& out) {
	int maxTicks = 1;
	OpScript script = [&](uint32_t tick, const TickRec& rec, std::vector<uint8_t>& in) {
		bool cont = scriptOps(scn, tick, rec, in, maxTicks);
		// scale scene: force a larger cube count on the reset op (override the placeholder 0).
		if (scn == "scale" && tick == 0 && sceneNcube > 0)
			wrF64(&in[IN_HEADER + 8], (double)sceneNcube);
		return cont;
	};
	return runScript(elf, seed, script, out);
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

// The frames netphysd broadcasts come from the island's memory, and a client that dead-reckons them lands on
// the island's own path. The real guest lobs a cube (the toss scene); a GRAB comes first and the lob is its
// RELEASE. Each tick a builder makes the
// cube's frame, with a MemTxn store holding what the tick committed standing in for FDB. Three checks, each with a
// planted builder that must fail it:
//   - each frame carries its tick's pose, rotation codes byte for byte, and the rows rebacApply committed
//     by then (a planted frame with the rotation of the tick before fails);
//   - making the frames reads nothing from the store (a planted readback of the rows reads);
//   - fed the last three frames as net/reconcile.mjs is, the integer position predictor of
//     netphys_motion_sample.h lands on the cube's own position N ticks later, N = 1..LONGEST_LAG_TICKS,
//     while the cube flies (a planted frame with velocity zero, the transform row's, misses).
// A miss is bounded by one velocity code a tick plus 2 um of truncation; on the up axis also by gravity's
// g dt^2 N(N+1)/2, which a predictor of velocity samples does not carry.
namespace broadcast_frames {

constexpr uint32_t ZONE = 3;
constexpr uint32_t GID = 1; // the toss scene's one cube
constexpr uint32_t PLAYER = 7;
constexpr uint32_t GRAB_TICK = 10;
constexpr uint32_t LOB_TICK = 30; // the toss scene's THROW
constexpr int64_t LONGEST_LAG_TICKS = 4;
constexpr int UP_AXIS = 1; // Godot frame
constexpr double GRAVITY = 9.81; // metres per second squared, the guest's

using Builder = netphys::EntityPacket (*)(MemTxn&,
                                          std::vector<TickRec> const&,
                                          uint32_t,
                                          netphys::CubeAuthority const&);

netphys::CubePose cubePose(Pose const& p_pose) {
	netphys::CubePose pose;
	std::copy(p_pose.pos, p_pose.pos + 3, pose.pos);
	std::copy(p_pose.quat, p_pose.quat + 4, pose.quat);
	pose.gid = p_pose.gid;
	pose.flags = p_pose.flags;
	return pose;
}

// The frame netphysd builds: the tick's pose, its motion and turn over the tick and the rows netphysd committed.
netphys::EntityPacket memoryFrame(MemTxn& /*p_store*/,
                                  std::vector<TickRec> const& p_record,
                                  uint32_t p_tick,
                                  netphys::CubeAuthority const& p_authority) {
	netphys::CubePose pose = cubePose(p_record[p_tick].cubes[0]);
	netphys::CubePose previous = p_tick > 0 ? cubePose(p_record[p_tick - 1].cubes[0]) : pose;
	return netphys::frameOfCubeMotion(ZONE, netphys::motionSample(previous, pose), previous, pose, p_authority);
}

// Planted: the frame read back from the rows the tick committed, as netphysd built it before.
netphys::EntityPacket readBackFrame(MemTxn& p_store,
                                    std::vector<TickRec> const& /*p_record*/,
                                    uint32_t /*p_tick*/,
                                    netphys::CubeAuthority const& /*p_authority*/) {
	using Row = std::optional<netphys::ByteString>;
	Row owner = valueOr(p_store.get(netphys::detail::authKey(4, ZONE, GID)), Row{});
	Row clock = valueOr(p_store.get(netphys::detail::authKey(5, ZONE, GID)), Row{});
	Row transform = valueOr(p_store.get(netphys::detail::authKey(netphys::TF_TAG, ZONE, GID)), Row{});
	netphys::EntityPacket frame;
	frame.gid = GID;
	frame.subIndex = ZONE;
	frame.classOwner = ((uint32_t)netphys::CLASS_PROP << 24) |
	                   ((owner.has_value() ? netphys::detail::bigEndianU32(*owner) : 0) & 0xffffff);
	frame.hlc = clock.has_value() ? netphys::detail::bigEndianU64(*clock) : 0;
	if (transform.has_value() && transform->size() >= (size_t)netphys::TF_LEN) {
		NetphysMotionSample sample;
		netphys_motion_sample_read((const uint8_t*)transform->data(), &sample);
		for (int axis = 0; axis < 3; axis++) {
			frame.posUm[axis] = sample.positionMicrometres[axis];
			frame.vel[axis] = sample.velocityCodes[axis];
			frame.rot[axis] = sample.rotationCodes[axis];
		}
	}
	return frame;
}

// Planted: the frame with the rotation codes of the tick before.
netphys::EntityPacket lateFrame(MemTxn& p_store,
                                std::vector<TickRec> const& p_record,
                                uint32_t p_tick,
                                netphys::CubeAuthority const& p_authority) {
	netphys::EntityPacket frame = memoryFrame(p_store, p_record, p_tick, p_authority);
	if (p_tick > 0) {
		netphys::encodeRotSwingTwist(p_record[p_tick - 1].cubes[0].quat, frame.rot);
	}
	return frame;
}

// Planted: the tick's raw pose with velocity zero, the transform row's.
netphys::EntityPacket stillFrame(MemTxn& /*p_store*/,
                                 std::vector<TickRec> const& p_record,
                                 uint32_t p_tick,
                                 netphys::CubeAuthority const& p_authority) {
	netphys::CubePose pose = cubePose(p_record[p_tick].cubes[0]);
	return netphys::frameOfCube(ZONE, GID, netphys::motionSample(pose, pose), p_authority);
}

struct Broadcast {
	std::vector<netphys::EntityPacket> frames;
	std::vector<netphys::CubeAuthority> committed; // the rows in the store once each tick's requests are in
	size_t reads = 0; // the store reads made while making the frames
};

// A request served as netphysd serves it: rebacApply over the store, keeping the rows a commit reports.
int serveRequest(std::map<std::string, std::string>& r_store, int p_action, netphys::CubeAuthority& r_authority) {
	MemTxn transaction(&r_store);
	netphys::CubeAuthority committed;
	int outcome =
	    valueOr(netphys::rebacApply(transaction, ZONE, GID, PLAYER, p_action, &committed), (int)netphys::OUT_ERR);
	if (outcome == netphys::OUT_COMMITTED) {
		r_authority = committed;
	}
	return outcome;
}

Broadcast broadcast(std::vector<TickRec> const& p_record, Builder p_builder) {
	Broadcast result;
	std::map<std::string, std::string> store;
	netphys::CubeAuthority authority;
	for (uint32_t tick = 0; tick < p_record.size(); tick++) {
		switch (tick) {
		case GRAB_TICK:
			serveRequest(store, netphys::ACTION_GRAB, authority);
			break;
		case LOB_TICK:
			serveRequest(store, netphys::ACTION_RELEASE, authority);
			break;
		default:
			break;
		}
		uint8_t transform[netphys::TF_LEN];
		netphys::encodeTransform(cubePose(p_record[tick].cubes[0]), transform);
		store[netphys::detail::authKey(netphys::TF_TAG, ZONE, GID)] =
		    std::string((const char*)transform, netphys::TF_LEN);
		MemTxn view(&store);
		result.frames.push_back(p_builder(view, p_record, tick, authority));
		result.reads += view.reads.size();
		MemTxn audit(&store);
		std::vector<netphys::CubeAuthority> rows =
		    valueOr(netphys::readCubeAuthority(audit, ZONE, GID), std::vector<netphys::CubeAuthority>(GID));
		result.committed.push_back(rows[GID - 1]);
	}
	return result;
}

// The frames that do not carry their tick's pose and the rows committed by then.
size_t framesOffTheirTick(Broadcast const& p_broadcast, std::vector<TickRec> const& p_record) {
	size_t off = 0;
	for (size_t tick = 0; tick < p_record.size(); tick++) {
		netphys::CubePose pose = cubePose(p_record[tick].cubes[0]);
		int16_t rotation[3];
		netphys::encodeRotSwingTwist(pose.quat, rotation);
		netphys::EntityPacket const& frame = p_broadcast.frames[tick];
		netphys::CubeAuthority const& committed = p_broadcast.committed[tick];
		bool matches = frame.gid == GID && frame.subIndex == ZONE && (frame.classOwner & 0xffffff) == committed.owner &&
		               frame.hlc == committed.clock;
		for (int axis = 0; axis < 3; axis++) {
			matches = matches && frame.posUm[axis] == netphys::positionMicrometres(pose.pos[axis]) &&
			          frame.rot[axis] == rotation[axis];
		}
		off += matches ? 0 : 1;
	}
	return off;
}

// The bound on a miss of an axis p_lag ticks ahead, in micrometres.
double boundUm(int p_axis, int64_t p_lag) {
	double bound =
	    (double)NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK / NETPHYS_VELOCITY_CODE_FULL_SCALE * (double)p_lag + 2;
	if (p_axis == UP_AXIS) {
		double tickSeconds = 1.0 / (double)netphys::TICK_HZ;
		bound += GRAVITY * tickSeconds * tickSeconds * 1e6 * (double)(p_lag * (p_lag + 1)) / 2;
	}
	return bound;
}

struct Prediction {
	size_t made = 0;
	size_t missed = 0;
	double worstShareOfBound = 0;

	void score(int64_t p_miss, double p_bound) {
		double share = (double)p_miss / p_bound;
		made++;
		missed += share > 1 ? 1 : 0;
		worstShareOfBound = std::max(worstShareOfBound, share);
	}
};

// A client's predictions from the frames through p_tick, as net/reconcile.mjs makes them: the last frame's
// position plus the displacement over the last three frames' velocity codes, the newest as the target.
Prediction closure(Broadcast const& p_broadcast, std::vector<TickRec> const& p_record) {
	Prediction result;
	for (uint32_t tick = LOB_TICK + 3; tick + LONGEST_LAG_TICKS < p_record.size(); tick++) {
		bool flying = true;
		for (uint32_t step = tick - 3; step <= tick + LONGEST_LAG_TICKS; step++) {
			// the poses the history and the lags span: awake (bit 0 of flags is asleep) and touching nothing
			flying = flying && p_record[step].ncon == 0 && (p_record[step].cubes[0].flags & 1u) == 0;
		}
		if (!flying) {
			continue;
		}
		netphys::EntityPacket const& last = p_broadcast.frames[tick];
		for (int64_t lag = 1; lag <= LONGEST_LAG_TICKS; lag++) {
			for (int axis = 0; axis < 3; axis++) {
				int64_t predicted =
				    last.posUm[axis] + netphys_predict_displacement_um(p_broadcast.frames[tick - 2].vel[axis],
				                                                       p_broadcast.frames[tick - 1].vel[axis],
				                                                       last.vel[axis],
				                                                       last.vel[axis],
				                                                       lag);
				int64_t actual = netphys::positionMicrometres(p_record[tick + lag].cubes[0].pos[axis]);
				result.score(std::abs(predicted - actual), boundUm(axis, lag));
			}
		}
	}
	return result;
}

int run(std::vector<uint8_t> const& p_elf) {
	std::vector<TickRec> record;
	if (!runScenario(p_elf, "toss", 0x5eed, 0, record)) {
		return 1;
	}
	Broadcast memory = broadcast(record, memoryFrame);
	Broadcast readBack = broadcast(record, readBackFrame);
	Broadcast still = broadcast(record, stillFrame);
	Broadcast late = broadcast(record, lateFrame);
	size_t off = framesOffTheirTick(memory, record);
	size_t lateOff = framesOffTheirTick(late, record);
	Prediction memoryClosure = closure(memory, record);
	Prediction stillClosure = closure(still, record);
	bool framesOnTheirTick = off == 0;
	bool lateCaught = lateOff > 0;
	bool noReads = memory.reads == 0;
	bool readBackCaught = readBack.reads > 0;
	bool lands = memoryClosure.made > 0 && memoryClosure.missed == 0;
	bool stillCaught = stillClosure.missed > 0;
	printf("BROADCAST (a lobbed cube's frames, made each tick from the island's memory)\n");
	printf("  frames on their tick: %zu of %zu carry the tick's pose and the committed rows -> %s\n",
	       record.size() - off,
	       record.size(),
	       framesOnTheirTick ? "yes" : "NO");
	printf("  a planted frame with the rotation of the tick before: %zu frames off their tick -> %s\n",
	       lateOff,
	       lateCaught ? "caught" : "NOT CAUGHT");
	printf("  store reads while making the frames: %zu -> %s; a planted readback of the rows: %zu -> %s\n",
	       memory.reads,
	       noReads ? "none" : "READS",
	       readBack.reads,
	       readBackCaught ? "caught" : "NOT CAUGHT");
	printf("  closure: %zu of %zu position predictions within the bound, worst %.3f of it -> %s\n",
	       memoryClosure.made - memoryClosure.missed,
	       memoryClosure.made,
	       memoryClosure.worstShareOfBound,
	       lands ? "lands" : "MISSES");
	printf("  a planted frame with velocity zero: %zu of %zu predictions missed -> %s\n",
	       stillClosure.missed,
	       stillClosure.made,
	       stillCaught ? "caught" : "NOT CAUGHT");
	bool pass = framesOnTheirTick && lateCaught && noReads && readBackCaught && lands && stillCaught;
	printf("  RESULT: %s\n", pass ? "a tick's frames come from memory and dead-reckon onto the island's path" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace broadcast_frames

// A prop's frame carries its angular velocity (contract-entity-packet PropPayload.lean: three Int16 at byte 62,
// 1024 codes per rad/s about x, y and z). The real guest throws a cube up spinning at about 19 rad/s, so in
// flight it turns through far more than 720 degrees at one steady rate. Each frame in flight must carry that
// rate within two codes, with no jump between frames where the turn passes 360 or 720 degrees.
namespace spin_frames {

constexpr int ANGULAR_VELOCITY_OFFSET = 62;
constexpr double CODES_PER_RADIAN_PER_SECOND = 1024;
constexpr int TOLERANCE_CODES = 2;

int16_t angularVelocityCode(uint8_t const* p_packet, int p_axis) {
	return (int16_t)(uint16_t)(p_packet[ANGULAR_VELOCITY_OFFSET + 2 * p_axis] |
	                           (p_packet[ANGULAR_VELOCITY_OFFSET + 2 * p_axis + 1] << 8));
}

int run(std::vector<uint8_t> const& p_elf) {
	std::vector<TickRec> record;
	if (!runScenario(p_elf, "spin", 0x5eed, 0, record)) {
		return 1;
	}
	int16_t expected[3];
	for (int axis = 0; axis < 3; axis++) {
		expected[axis] = (int16_t)std::lround(THROW[3 + axis] * CODES_PER_RADIAN_PER_SECOND);
	}
	size_t inFlight = 0, off = 0, jumps = 0;
	int worstMissCodes = 0;
	double turnedRadians = 0;
	int16_t previousCodes[3] = { 0, 0, 0 };
	bool havePrevious = false;
	for (uint32_t tick = THROW_TICK + 2; tick < record.size(); tick++) {
		if (record[tick].ncon != 0 || record[tick - 1].ncon != 0) {
			if (inFlight > 0) {
				break; // it landed: the flight is over
			}
			continue; // still leaving the floor
		}
		netphys::CubeAuthority authority;
		std::map<std::string, std::string> store;
		MemTxn unused(&store);
		netphys::EntityPacket frame = broadcast_frames::memoryFrame(unused, record, tick, authority);
		uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
		netphys::encodeEntityPacket(frame, bytes);
		inFlight++;
		turnedRadians +=
		    std::sqrt(THROW[3] * THROW[3] + THROW[4] * THROW[4] + THROW[5] * THROW[5]) / (double)netphys::TICK_HZ;
		bool onRate = true;
		for (int axis = 0; axis < 3; axis++) {
			int16_t code = angularVelocityCode(bytes, axis);
			int miss = std::abs((int)code - (int)expected[axis]);
			worstMissCodes = std::max(worstMissCodes, miss);
			onRate = onRate && miss <= TOLERANCE_CODES;
			if (havePrevious && std::abs((int)code - (int)previousCodes[axis]) > 2 * TOLERANCE_CODES) {
				jumps++;
			}
			previousCodes[axis] = code;
		}
		havePrevious = true;
		off += onRate ? 0 : 1;
	}
	double turnedDegrees = turnedRadians * 180.0 / NETPHYS_PI;
	bool longFlight = turnedDegrees > 720.0;
	bool pass = longFlight && inFlight > 0 && off == 0 && jumps == 0;
	printf("SPIN (a cube thrown up at 6 m/s spinning at %d,%d,%d codes)\n", expected[0], expected[1], expected[2]);
	printf("  frames in flight: %zu, turning through %.0f degrees -> %s\n",
	       inFlight,
	       turnedDegrees,
	       longFlight ? "past 720" : "TOO SHORT");
	printf("  frames off the rate by more than %d codes: %zu (worst %d codes) -> %s\n",
	       TOLERANCE_CODES,
	       off,
	       worstMissCodes,
	       off == 0 ? "none" : "OFF");
	printf("  jumps between consecutive frames: %zu -> %s\n", jumps, jumps == 0 ? "none" : "JUMPS");
	printf("  RESULT: %s\n", pass ? "each frame carries the cube's angular velocity" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace spin_frames

// A RELEASE hands back the controls with the hold. A player grabs a cube, pushes its hand pose and releases
// it, each served as netphysd serves it. The frame every watcher gets next must name no owner, the store must
// hold no controls, and a push after the RELEASE must be denied, so it cannot move the cube.
namespace release_controls {

using broadcast_frames::GID;
using broadcast_frames::PLAYER;
using broadcast_frames::ZONE;
const char* const OUTCOME_NAMES[] = { "COMMITTED", "DENIED", "CONFLICT", "ERR" };

const char* outcomeName(int p_outcome) {
	return OUTCOME_NAMES[p_outcome & 3];
}

int run() {
	std::map<std::string, std::string> store;
	netphys::CubeAuthority authority;
	int grab = broadcast_frames::serveRequest(store, netphys::ACTION_GRAB, authority);
	int push = broadcast_frames::serveRequest(store, netphys::ACTION_STATE, authority);
	int release = broadcast_frames::serveRequest(store, netphys::ACTION_RELEASE, authority);
	netphys::CubePose pose;
	netphys::EntityPacket frame = netphys::frameOfCube(ZONE, GID, netphys::motionSample(pose, pose), authority);
	uint32_t frameOwner = frame.classOwner & 0xffffff;
	MemTxn audit(&store);
	uint32_t storedOwner =
	    valueOr(netphys::readCubeAuthority(audit, ZONE, GID), std::vector<netphys::CubeAuthority>(GID))[GID - 1].owner;
	int pushAfterRelease = broadcast_frames::serveRequest(store, netphys::ACTION_STATE, authority);
	bool committed =
	    grab == netphys::OUT_COMMITTED && push == netphys::OUT_COMMITTED && release == netphys::OUT_COMMITTED;
	bool noOwner = frameOwner == 0 && storedOwner == 0;
	bool denied = pushAfterRelease == netphys::OUT_DENIED;
	printf("RELEASE-CONTROLS (player %u grabs cube %u, pushes, releases it, then pushes again)\n", PLAYER, GID);
	printf("  GRAB -> %s, push -> %s, RELEASE -> %s\n", outcomeName(grab), outcomeName(push), outcomeName(release));
	printf("  the next frame names owner %u, the store's controls name %u -> %s\n",
	       frameOwner,
	       storedOwner,
	       noOwner ? "no owner" : "STILL OWNED");
	printf("  a push after the RELEASE -> %s -> %s\n", outcomeName(pushAfterRelease), denied ? "denied" : "NOT DENIED");
	bool pass = committed && noOwner && denied;
	printf("  RESULT: %s\n", pass ? "a RELEASE hands back the controls with the hold" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace release_controls

// A throw leaves the hand at the velocity its pushes carry. A page drags a cube at THROW_VELOCITY and sends
// a hand-pose push at PUSH_HZ, as a page at 10 fps does, then releases the cube. Each push carries the
// page's velocity codes, crosses the wire codec and reaches the hand through the function netphysd's push
// branch calls. The THROW op netphysd feeds the guest, whose OP_THROW sets the cube's velocity to it, must
// carry THROW_VELOCITY within one velocity code.
namespace throw_velocity {

using broadcast_frames::GID;
using broadcast_frames::PLAYER;
using broadcast_frames::ZONE;
constexpr uint32_t PUSH_HZ = 10;
constexpr uint32_t RELEASE_TICK = 40;
constexpr double START[3] = { 0.0, 1.0, 0.0 };
constexpr double THROW_VELOCITY[3] = { 1.0, 3.0, 0.0 }; // metres per second
constexpr double IDENTITY[4] = { 1, 0, 0, 0 };

// The page's velocity code: metres per second to the push's Int16 code, rounded as Math.round does.
int16_t pageVelocityCode(double p_metresPerSecond) {
	double micrometresPerTick = p_metresPerSecond * 1e6 / (double)netphys::TICK_HZ;
	double code = std::floor(
	    micrometresPerTick * NETPHYS_VELOCITY_CODE_FULL_SCALE / NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK + 0.5);
	return (int16_t)std::clamp(code, -32768.0, 32767.0);
}

// The push the page sends p_seconds into the drag, as netphysd decodes it off the wire.
netphys::EntityPacket pagePush(double p_seconds) {
	netphys::EntityPacket push;
	push.gid = GID;
	push.subIndex = ZONE;
	push.classOwner = ((uint32_t)netphys::CLASS_PROP << 24) | PLAYER;
	for (int axis = 0; axis < 3; axis++) {
		push.posUm[axis] = (int64_t)std::llround((START[axis] + THROW_VELOCITY[axis] * p_seconds) * 1e6);
		push.vel[axis] = pageVelocityCode(THROW_VELOCITY[axis]);
	}
	uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(push, bytes);
	netphys::EntityPacket received;
	netphys::decodeEntityPacket(bytes, received);
	return received;
}

// The THROW op of the RELEASE, after a GRAB on tick 0 and the pushes of the ticks before RELEASE_TICK. A push
// leaves on the first tick at or after its frame.
netphys::WorldOp throwOfDrag() {
	netphys::HeldHands held;
	netphys::beginHold(held, GID, PLAYER, START, IDENTITY);
	uint32_t pushesSent = 0;
	for (uint32_t tick = 0; tick < RELEASE_TICK; tick++) {
		if ((uint64_t)pushesSent * netphys::TICK_HZ <= (uint64_t)tick * PUSH_HZ) {
			netphys::moveHandToPush(held, pagePush((double)pushesSent / PUSH_HZ));
			pushesSent++;
		}
	}
	return netphys::releaseHold(held, GID);
}

int run() {
	netphys::WorldOp throwOp = throwOfDrag();
	double oneCode = netphys_velocity_um_per_tick_from_code(1) * (double)netphys::TICK_HZ / 1e6;
	bool atPushVelocity = throwOp.opcode == netphys::WORLD_THROW;
	for (int axis = 0; axis < 3; axis++) {
		atPushVelocity = atPushVelocity && std::fabs(throwOp.p[axis] - THROW_VELOCITY[axis]) <= oneCode;
	}
	printf("THROW-VELOCITY (a hand dragged at (%.0f, %.0f, %.0f) m/s with a push at %u Hz, then released)\n",
	       THROW_VELOCITY[0],
	       THROW_VELOCITY[1],
	       THROW_VELOCITY[2],
	       PUSH_HZ);
	printf("  THROW velocity (%.4f, %.4f, %.4f) m/s, one code is %.6f m/s -> %s\n",
	       throwOp.p[0],
	       throwOp.p[1],
	       throwOp.p[2],
	       oneCode,
	       atPushVelocity ? "the pushes' velocity" : "WRONG");
	printf("  RESULT: %s\n", atPushVelocity ? "a throw leaves the hand at the velocity its pushes carry" : "FAIL");
	return atPushVelocity ? 0 : 1;
}

} // namespace throw_velocity

// A held cube follows a hand that is pushed only when the server's dead reckoning would miss it. The hand
// lifts the cube, draws a circle, turns a sharp corner, tumbles and tosses it. The page pushes the hand when
// netphys_hand_track.h predicts it more than POSITION_EPSILON_UM off, or one of its rotation codes more than
// ROTATION_EPSILON_CODES off, and at least every KEYFRAME_TICKS; the world guest runs the same track between
// pushes. The checks:
//   - pushed every tick, the cube is where the hand was a tick before, less gravity's g dt^2, and turned as
//     it was; so is a cube held by a HOLD op every tick, which shows the tracker turns it in its own frame;
//   - pushed thinned, the cube takes the every-tick path within epsilon; a planted server that holds the
//     hand at the last push, as netphysd's per-tick HOLD op did, does not;
//   - the thinned run, made twice with different seeds, is bit-identical.
namespace hold_samples {

constexpr uint32_t GID = 1; // the first cube of the two-cube scene
constexpr uint32_t GRAB_TICK = 20;
constexpr int64_t POSITION_EPSILON_UM = 1000;
constexpr int64_t ROTATION_EPSILON_CODES = 52; // 0.29 degrees, about 0.9 mm at a corner of the cube
constexpr int64_t KEYFRAME_TICKS = 16; // 250 ms
constexpr double TRACKER_TOLERANCE_UM = 1;
constexpr double FOLLOW_TOLERANCE_UM = 2; // the hand's position is truncated to whole micrometres
constexpr double TURN_TOLERANCE_DEGREES = 0.01; // a held cube turns to the hand's orientation in one tick
constexpr double TICK_SECONDS = 1.0 / (double)netphys::TICK_HZ;

// The hand's phases, in ticks after the grab; the release is the last tick of the toss.
constexpr uint32_t LIFT_TICKS = 48;
constexpr uint32_t CIRCLE_TICKS = 160;
constexpr uint32_t CORNER_TICKS = 80;
constexpr uint32_t TUMBLE_TICKS = 96;
constexpr uint32_t TOSS_TICKS = 20;
constexpr uint32_t CIRCLE_START = LIFT_TICKS;
constexpr uint32_t CORNER_START = CIRCLE_START + CIRCLE_TICKS;
constexpr uint32_t TUMBLE_START = CORNER_START + CORNER_TICKS;
constexpr uint32_t TOSS_START = TUMBLE_START + TUMBLE_TICKS;
constexpr uint32_t HOLD_TICKS = TOSS_START + TOSS_TICKS;
constexpr uint32_t RELEASE_TICK = GRAB_TICK + HOLD_TICKS;
constexpr uint32_t FLIGHT_TICKS = 20; // compared while the tossed cube is in the air
constexpr uint32_t LAST_TICK = RELEASE_TICK + FLIGHT_TICKS;
constexpr uint32_t CLEAR_OF_FLOOR_TICKS = 8; // the hand starts at the cube's rest; the floor holds it up at first

enum class Stream { EVERY_TICK, THINNED, PLANTED_HELD_AT_LAST_PUSH, HOLD_OPS_EVERY_TICK };

// The scripted hand in the canonical frame (Y up), starting at the cube's pose at the grab.
struct HandPath {
	double start[3] = { 0, 0, 0 };
	int16_t startRotationCodes[3] = { 0, 0, 0 };

	void position(uint32_t p_ticksAfterGrab, double r_metres[3]) const {
		const double LIFT_METRES = 0.4, CIRCLE_RADIUS = 0.25, CIRCLE_WOBBLE = 0.06;
		const double CORNER_SPEED = 0.6, CORNER_ACCELERATION = 2.4; // 0.25 s to full speed
		const double TOSS_VELOCITY[3] = { 0.8, 1.5, 0.0 };
		const double SECOND_LEG[3] = { -0.5, 0.0, -0.8660254037844386 }; // a 120 degree turn from +X
		double lifted[3] = { start[0], start[1] + LIFT_METRES, start[2] };
		double corner[3] = { lifted[0] + 0.225, lifted[1], lifted[2] };
		double rested[3];
		for (int axis = 0; axis < 3; axis++) {
			rested[axis] = corner[axis] + SECOND_LEG[axis] * 0.375;
		}
		double ticks = (double)p_ticksAfterGrab;
		if (p_ticksAfterGrab < CIRCLE_START) {
			double share = ticks / LIFT_TICKS;
			r_metres[0] = start[0];
			r_metres[1] = start[1] + LIFT_METRES * (1 - std::cos(NETPHYS_PI * share)) / 2;
			r_metres[2] = start[2];
		} else if (p_ticksAfterGrab < CORNER_START) {
			double share = (ticks - CIRCLE_START) / CIRCLE_TICKS;
			double angle = 2 * NETPHYS_PI * share - std::sin(2 * NETPHYS_PI * share); // at rest at both ends
			r_metres[0] = lifted[0] - CIRCLE_RADIUS + CIRCLE_RADIUS * std::cos(angle);
			r_metres[1] = lifted[1] + CIRCLE_WOBBLE * std::sin(2 * angle);
			r_metres[2] = lifted[2] + CIRCLE_RADIUS * std::sin(angle);
		} else if (p_ticksAfterGrab < TUMBLE_START) {
			double seconds = (ticks - CORNER_START) * TICK_SECONDS;
			if (seconds < 0.5) {
				double along = seconds < 0.25 ? CORNER_ACCELERATION * seconds * seconds / 2
				                              : 0.075 + CORNER_SPEED * (seconds - 0.25);
				r_metres[0] = lifted[0] + along;
				r_metres[1] = lifted[1];
				r_metres[2] = lifted[2];
			} else {
				double after = seconds - 0.5;
				double along = after < 0.5 ? CORNER_SPEED * after
				                           : 0.3 + CORNER_SPEED * (after - 0.5) -
				                                 CORNER_ACCELERATION * (after - 0.5) * (after - 0.5) / 2;
				for (int axis = 0; axis < 3; axis++) {
					r_metres[axis] = corner[axis] + SECOND_LEG[axis] * along;
				}
			}
		} else if (p_ticksAfterGrab < TOSS_START) {
			std::copy(rested, rested + 3, r_metres);
		} else {
			double seconds = (ticks - TOSS_START) * TICK_SECONDS;
			double tossSeconds = TOSS_TICKS * TICK_SECONDS;
			for (int axis = 0; axis < 3; axis++) {
				r_metres[axis] = rested[axis] + TOSS_VELOCITY[axis] * seconds * seconds / (2 * tossSeconds);
			}
		}
	}

	// Still until the tumble; then the swing vector grows, turns twice about +Y and shrinks while the twist
	// turns a quarter, so the axis of rotation keeps changing.
	void rotation(uint32_t p_ticksAfterGrab, int16_t r_codes[3]) const {
		const double SWING_CODES = 4000, TWIST_CODES = 16384;
		std::copy(startRotationCodes, startRotationCodes + 3, r_codes);
		if (p_ticksAfterGrab < TUMBLE_START) {
			return;
		}
		double share = p_ticksAfterGrab < TOSS_START ? (double)(p_ticksAfterGrab - TUMBLE_START) / TUMBLE_TICKS : 1;
		double envelope = (1 - std::cos(2 * NETPHYS_PI * share)) / 2;
		double turn = 4 * NETPHYS_PI * share;
		int64_t swingX = startRotationCodes[0] + std::llround(SWING_CODES * envelope * std::cos(turn));
		int64_t swingZ = startRotationCodes[1] + std::llround(SWING_CODES * envelope * std::sin(turn));
		int64_t twist = startRotationCodes[2] +
		                std::llround(TWIST_CODES * (share - std::sin(2 * NETPHYS_PI * share) / (2 * NETPHYS_PI)));
		r_codes[0] = (int16_t)std::clamp<int64_t>(swingX, -32768, 32767);
		r_codes[1] = (int16_t)std::clamp<int64_t>(swingZ, -32768, 32767);
		r_codes[2] = (int16_t)(uint16_t)twist; // the twist wraps
	}

	// The hand as the page pushes it: micrometres, the velocity over the tick before, rotation codes.
	NetphysMotionSample sample(uint32_t p_ticksAfterGrab) const {
		NetphysMotionSample hand;
		double metres[3], before[3];
		position(p_ticksAfterGrab, metres);
		position(p_ticksAfterGrab > 0 ? p_ticksAfterGrab - 1 : 0, before);
		for (int axis = 0; axis < 3; axis++) {
			hand.positionMicrometres[axis] = netphys::positionMicrometres(metres[axis]);
			hand.velocityCodes[axis] = netphys_velocity_code_from_um_per_tick(
			    hand.positionMicrometres[axis] - netphys::positionMicrometres(before[axis]));
		}
		rotation(p_ticksAfterGrab, hand.rotationCodes);
		return hand;
	}
};

double positionMissUm(NetphysMotionSample const& p_hand, NetphysMotionSample const& p_predicted) {
	double sum = 0;
	for (int axis = 0; axis < 3; axis++) {
		double miss = (double)(p_hand.positionMicrometres[axis] - p_predicted.positionMicrometres[axis]);
		sum += miss * miss;
	}
	return std::sqrt(sum);
}

int64_t rotationMissCodes(NetphysMotionSample const& p_hand, NetphysMotionSample const& p_predicted) {
	int64_t worst = 0;
	for (int axis = 0; axis < 3; axis++) {
		int64_t miss = (int64_t)p_hand.rotationCodes[axis] - p_predicted.rotationCodes[axis];
		if (axis == 2) {
			miss = (int16_t)(uint16_t)miss; // the twist wraps
		}
		worst = std::max(worst, std::abs(miss));
	}
	return worst;
}

// The page: the true hand, and its model of the server's hand, from which a thinned page decides when to push.
struct Page {
	HandPath path;
	NetphysHandTrack server = {}; // the server's hand, as the page models it
	bool thinned = false;
	double worstMissBetweenPushesUm = 0; // the model against the true hand, on ticks without a push

	// The grab, at the cube's pose: the hand starts there.
	NetphysMotionSample grab(Pose const& p_cube) {
		netphys::CubePose cube = broadcast_frames::cubePose(p_cube);
		NetphysMotionSample pose = netphys::motionSample(cube, cube);
		std::copy(cube.pos, cube.pos + 3, path.start);
		std::copy(pose.rotationCodes, pose.rotationCodes + 3, path.startRotationCodes);
		netphys_hand_track_grab(&server, &pose);
		return pose;
	}

	// The hand p_ticksAfterGrab ticks after the grab, in r_hand, and whether the page pushes it: always on the
	// grab's tick and the release's; between them, a thinned page pushes when its model misses.
	bool push(uint32_t p_ticksAfterGrab, NetphysMotionSample& r_hand) {
		if (p_ticksAfterGrab > 0) {
			netphys_hand_track_tick(&server);
		}
		r_hand = path.sample(p_ticksAfterGrab);
		bool push = true;
		if (thinned && p_ticksAfterGrab != 0 && p_ticksAfterGrab != HOLD_TICKS) {
			NetphysMotionSample predicted;
			netphys_hand_track_predict(&server, &predicted);
			double miss = positionMissUm(r_hand, predicted);
			push = miss > POSITION_EPSILON_UM || rotationMissCodes(r_hand, predicted) > ROTATION_EPSILON_CODES ||
			       server.ticksSinceCorrection >= KEYFRAME_TICKS;
			if (!push) {
				worstMissBetweenPushesUm = std::max(worstMissBetweenPushesUm, miss);
			}
		}
		if (push) {
			netphys_hand_track_correct(&server, &r_hand);
		}
		return push;
	}
};

void addHoldSample(std::vector<uint8_t>& r_in, uint32_t p_kind, NetphysMotionSample const& p_sample) {
	size_t offset = r_in.size();
	r_in.resize(offset + OP_BYTES, 0);
	wrU32(&r_in[offset], NETPHYS_WORLD_OP_HOLD_SAMPLE);
	wrU32(&r_in[offset + 4], GID);
	netphys_hold_sample_write(&r_in[offset + 8], p_kind, &p_sample);
	wrU32(&r_in[4], rdU32(&r_in[4]) + 1);
}

// A HOLD op at a push, as netphysd feeds the guest every tick today.
void addHoldOp(std::vector<uint8_t>& r_in, NetphysMotionSample const& p_push) {
	double hold[7];
	for (int axis = 0; axis < 3; axis++) {
		hold[axis] = (double)p_push.positionMicrometres[axis] / 1e6;
	}
	netphys_rotation_codes_to_quaternion(p_push.rotationCodes, hold + 3);
	addOp(r_in, OP_HOLD, GID, hold);
}

// The release: a throw at the last push's velocity codes, as netphysd makes it.
void addRelease(std::vector<uint8_t>& r_in, NetphysMotionSample const& p_push) {
	double velocity[7] = { 0, 0, 0, 0, 0, 0, 0 };
	for (int axis = 0; axis < 3; axis++) {
		velocity[axis] =
		    netphys_velocity_um_per_tick_from_code(p_push.velocityCodes[axis]) * (double)netphys::TICK_HZ / 1e6;
	}
	addOp(r_in, OP_THROW, GID, velocity);
}

struct Run {
	std::vector<TickRec> record;
	std::vector<uint32_t> pushTicks; // ticks after the grab
	double worstMissBetweenPushesUm = 0; // the page's model of the server's hand against the true hand
};

bool hold(std::vector<uint8_t> const& p_elf, Stream p_stream, uint64_t p_seed, Run& r_run) {
	Page page;
	page.thinned = p_stream == Stream::THINNED || p_stream == Stream::PLANTED_HELD_AT_LAST_PUSH;
	bool samples = p_stream == Stream::EVERY_TICK || p_stream == Stream::THINNED;
	NetphysMotionSample lastPush{};
	OpScript script = [&](uint32_t p_tick, TickRec const& p_poses, std::vector<uint8_t>& r_in) {
		r_in = newIn();
		if (p_tick == 0) {
			double scene[7] = { 2, 2, 0, 0, 0, 0, 0 }; // two cubes in a row on the floor
			addOp(r_in, OP_RESET, 0, scene);
			return true;
		}
		if (p_tick < GRAB_TICK || p_tick > RELEASE_TICK) {
			return p_tick < LAST_TICK;
		}
		uint32_t ticksAfterGrab = p_tick - GRAB_TICK;
		if (p_tick == GRAB_TICK) {
			NetphysMotionSample grab = page.grab(p_poses.cubes[GID - 1]);
			if (samples) {
				addHoldSample(r_in, NETPHYS_HOLD_SAMPLE_GRAB, grab);
			}
		}
		NetphysMotionSample hand;
		bool push = page.push(ticksAfterGrab, hand);
		if (push) {
			lastPush = hand;
			r_run.pushTicks.push_back(ticksAfterGrab);
		}
		switch (p_stream) {
		case Stream::EVERY_TICK:
		case Stream::THINNED:
			if (push) {
				addHoldSample(r_in, NETPHYS_HOLD_SAMPLE_PUSH, hand);
			}
			break;
		case Stream::PLANTED_HELD_AT_LAST_PUSH:
		case Stream::HOLD_OPS_EVERY_TICK:
			if (p_tick != RELEASE_TICK) { // netphysd drops the hold before a release's tick
				addHoldOp(r_in, lastPush);
			}
			break;
		}
		if (p_tick == RELEASE_TICK) {
			addRelease(r_in, lastPush);
		}
		return true;
	};
	bool ran = runScript(p_elf, p_seed, script, r_run.record);
	r_run.worstMissBetweenPushesUm = page.worstMissBetweenPushesUm;
	return ran;
}

double degreesApart(const double p_one[4], const double p_other[4]) {
	double dot =
	    std::fabs(p_one[0] * p_other[0] + p_one[1] * p_other[1] + p_one[2] * p_other[2] + p_one[3] * p_other[3]);
	return 2 * std::acos(std::min(1.0, dot)) * 180 / NETPHYS_PI;
}

struct PathGap {
	double holdUm = 0;
	double holdDegrees = 0;
	double flightUm = 0;
};

// How far apart the cube's two paths run, after the grab: while held and while flying after the release.
PathGap gap(Run const& p_one, Run const& p_other) {
	PathGap result;
	for (uint32_t tick = GRAB_TICK + 1; tick <= LAST_TICK && tick < p_one.record.size() && tick < p_other.record.size();
	     tick++) {
		Pose const& one = p_one.record[tick].cubes[GID - 1];
		Pose const& other = p_other.record[tick].cubes[GID - 1];
		double apartUm = dist3(one.pos, other.pos) * 1e6;
		double degrees = degreesApart(one.quat, other.quat);
		if (tick <= RELEASE_TICK) {
			result.holdUm = std::max(result.holdUm, apartUm);
			result.holdDegrees = std::max(result.holdDegrees, degrees);
		} else {
			result.flightUm = std::max(result.flightUm, apartUm);
		}
	}
	return result;
}

struct Follow {
	double worstUm = 0;
	double worstDegrees = 0;
};

// How far the held cube is from the hand one tick after the guest was handed it, less gravity's g dt^2.
Follow follow(Run const& p_run) {
	HandPath path;
	netphys::CubePose cube = broadcast_frames::cubePose(p_run.record[GRAB_TICK].cubes[GID - 1]);
	NetphysMotionSample grab = netphys::motionSample(cube, cube);
	std::copy(cube.pos, cube.pos + 3, path.start);
	std::copy(grab.rotationCodes, grab.rotationCodes + 3, path.startRotationCodes);
	double sagMetres = broadcast_frames::GRAVITY * TICK_SECONDS * TICK_SECONDS;
	Follow result;
	for (uint32_t tick = GRAB_TICK + CLEAR_OF_FLOOR_TICKS; tick < RELEASE_TICK && tick + 1 < p_run.record.size();
	     tick++) {
		NetphysMotionSample hand = path.sample(tick - GRAB_TICK);
		double handMetres[3], handQuaternion[4];
		for (int axis = 0; axis < 3; axis++) {
			handMetres[axis] = (double)hand.positionMicrometres[axis] / 1e6;
		}
		handMetres[broadcast_frames::UP_AXIS] -= sagMetres;
		netphys_rotation_codes_to_quaternion(hand.rotationCodes, handQuaternion);
		Pose const& held = p_run.record[tick + 1].cubes[GID - 1];
		result.worstUm = std::max(result.worstUm, dist3(held.pos, handMetres) * 1e6);
		result.worstDegrees = std::max(result.worstDegrees, degreesApart(held.quat, handQuaternion));
	}
	return result;
}

bool follows(Follow const& p_follow) {
	return p_follow.worstUm <= FOLLOW_TOLERANCE_UM && p_follow.worstDegrees <= TURN_TOLERANCE_DEGREES;
}

// Pushes per second over the ticks [p_from, p_to) after the grab.
double pushRate(Run const& p_run, uint32_t p_from, uint32_t p_to) {
	size_t pushes = 0;
	for (uint32_t pushTick : p_run.pushTicks) {
		pushes += pushTick >= p_from && pushTick < p_to ? 1 : 0;
	}
	return (double)pushes / ((p_to - p_from) * TICK_SECONDS);
}

// The largest angle between two orientations whose codes differ by at most ROTATION_EPSILON_CODES each.
double rotationEpsilonDegrees() {
	double swing = std::sqrt(2.0) * ROTATION_EPSILON_CODES / NETPHYS_SWING_CODES_PER_RADIAN;
	double twist = ROTATION_EPSILON_CODES / NETPHYS_TWIST_CODES_PER_RADIAN;
	return (swing + twist) * 180 / NETPHYS_PI;
}

int run(std::vector<uint8_t> const& p_elf) {
	Run everyTick, holdOps, thinned, thinnedAgain, planted;
	if (!hold(p_elf, Stream::EVERY_TICK, 0x51, everyTick) || !hold(p_elf, Stream::HOLD_OPS_EVERY_TICK, 0x54, holdOps) ||
	    !hold(p_elf, Stream::THINNED, 0x52, thinned) || !hold(p_elf, Stream::THINNED, 0xA7, thinnedAgain) ||
	    !hold(p_elf, Stream::PLANTED_HELD_AT_LAST_PUSH, 0x53, planted)) {
		return 1;
	}
	size_t mismatches = thinned.record.size() == thinnedAgain.record.size() ? 0 : 1;
	for (size_t tick = 0; tick < std::min(thinned.record.size(), thinnedAgain.record.size()); tick++) {
		mismatches += thinned.record[tick].digest != thinnedAgain.record[tick].digest ? 1 : 0;
	}
	PathGap thinnedGap = gap(everyTick, thinned);
	PathGap plantedGap = gap(everyTick, planted);
	double boundUm = POSITION_EPSILON_UM + TRACKER_TOLERANCE_UM;
	double boundDegrees = rotationEpsilonDegrees();
	bool together =
	    thinnedGap.holdUm <= boundUm && thinnedGap.flightUm <= boundUm && thinnedGap.holdDegrees <= boundDegrees;
	bool plantedCaught = plantedGap.holdUm > boundUm;
	Follow samplesFollow = follow(everyTick);
	Follow holdOpsFollow = follow(holdOps);
	printf("HOLD SAMPLES (a held cube follows a hand pushed only when dead reckoning misses it)\n");
	printf("  epsilon %lld um, %lld rotation codes (at most %.3f deg); a keyframe every %lld ticks\n",
	       (long long)POSITION_EPSILON_UM,
	       (long long)ROTATION_EPSILON_CODES,
	       boundDegrees,
	       (long long)KEYFRAME_TICKS);
	printf("  pushes per second, thinned: lift %.1f, circle %.1f, corner %.1f, tumble %.1f, toss %.1f; whole hold "
	       "%.1f (%zu pushes in %.2f s; every tick is 64)\n",
	       pushRate(thinned, 0, CIRCLE_START),
	       pushRate(thinned, CIRCLE_START, CORNER_START),
	       pushRate(thinned, CORNER_START, TUMBLE_START),
	       pushRate(thinned, TUMBLE_START, TOSS_START),
	       pushRate(thinned, TOSS_START, HOLD_TICKS + 1),
	       pushRate(thinned, 0, HOLD_TICKS + 1),
	       thinned.pushTicks.size(),
	       (HOLD_TICKS + 1) * TICK_SECONDS);
	printf("  the server's hand off the true hand between pushes: at most %.0f um\n", thinned.worstMissBetweenPushesUm);
	printf("  a tick after the hand, less g dt^2 (%.0f um): pushed every tick %.1f um and %.4f deg off -> %s; held "
	       "by a HOLD op every tick %.1f um and %.4f deg off -> %s (tolerance %.0f um, %.2f deg)\n",
	       broadcast_frames::GRAVITY * TICK_SECONDS * TICK_SECONDS * 1e6,
	       samplesFollow.worstUm,
	       samplesFollow.worstDegrees,
	       follows(samplesFollow) ? "follows" : "LOST",
	       holdOpsFollow.worstUm,
	       holdOpsFollow.worstDegrees,
	       follows(holdOpsFollow) ? "follows" : "LOST",
	       FOLLOW_TOLERANCE_UM,
	       TURN_TOLERANCE_DEGREES);
	printf("  cube, thinned against every tick: held %.0f um and %.3f deg apart, flying %.0f um -> %s (bound %.0f um, "
	       "%.3f deg)\n",
	       thinnedGap.holdUm,
	       thinnedGap.holdDegrees,
	       thinnedGap.flightUm,
	       together ? "together" : "APART",
	       boundUm,
	       boundDegrees);
	printf("  planted server holding the last push: held %.0f um apart -> %s\n",
	       plantedGap.holdUm,
	       plantedCaught ? "caught" : "NOT CAUGHT");
	printf("  thinned run twice (seeds 0x52, 0xA7): %zu per-tick digest mismatches -> %s\n",
	       mismatches,
	       mismatches == 0 ? "bit-identical" : "DIVERGED");
	bool pass = follows(samplesFollow) && follows(holdOpsFollow) && together && plantedCaught && mismatches == 0;
	printf("  RESULT: %s\n", pass ? "a thinned hand stream drives the cube along the every-tick path" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace hold_samples

// netphysd's hold path against the real guest. The page pushes hold_samples' hand, thinned, and NetphysHold.h
// turns the GRAB, each accepted push, the RELEASE and each island tick into the guest's ops, as netphysd does. A
// hot ghost replays the ops through the op log's codec. The owner dies the tick after a push, mid-circle; the
// pushes of the detect gap are lost; the ghost steps the gap as the owner steps a tick with no input, takes the
// island over with the holds it rebuilt from the log, and takes the pushes after the gap. The checks:
//   - the cube takes the path of a hand pushed every tick within epsilon, so netphysd hands the guest each push;
//   - the ghost is bit-identical to the owner while it replays, and after the takeover to an owner that lived
//     and lost the same pushes;
//   - planted: a codec that keeps only the seven doubles, a gap that feeds the last tick's ops again, and a
//     takeover without the holds, each diverge.
namespace hold_feed {

using hold_samples::GID;
using hold_samples::GRAB_TICK;
using hold_samples::LAST_TICK;
using hold_samples::RELEASE_TICK;
constexpr uint32_t PLAYER = 7;
constexpr uint32_t FAILURE_AFTER = GRAB_TICK + hold_samples::CIRCLE_START + 40; // mid-circle
constexpr uint32_t GAP_TICKS = 12; // the ghost's detect gap, about 190 ms

enum class Ghost { NONE, REPLAYS, DOUBLES_ONLY_CODEC, LAST_TICK_FED_AGAIN, TAKEOVER_WITHOUT_HOLDS };

struct Run {
	std::vector<TickRec> record;
	std::vector<std::vector<netphys::WorldOp>> ops; // per tick, as the guest was fed them
	std::vector<netphys::HeldHands> held; // per tick, the node's holds once the tick's ops are made
	std::vector<uint32_t> pushTicks;
};

// The island on a node: netphysd's holds and the ops it committed since the last tick.
struct Island {
	netphys::HeldHands held;
	std::vector<netphys::WorldOp> committed;
};

// The page's push, as netphysd takes it off the wire.
netphys::EntityPacket pushPacket(NetphysMotionSample const& p_hand) {
	netphys::EntityPacket push;
	push.gid = GID;
	push.classOwner = ((uint32_t)netphys::CLASS_PROP << 24) | PLAYER;
	for (int axis = 0; axis < 3; axis++) {
		push.posUm[axis] = p_hand.positionMicrometres[axis];
		push.vel[axis] = p_hand.velocityCodes[axis];
		push.rot[axis] = p_hand.rotationCodes[axis];
	}
	uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(push, bytes);
	netphys::EntityPacket received;
	netphys::decodeEntityPacket(bytes, received);
	return received;
}

// One island tick of the owner, as netphysd runs it: the GRAB on its tick, the page's push if it reached the
// node, the RELEASE on its tick, the lapse check, then the tick's ops.
std::vector<netphys::WorldOp> ownerTick(Island& r_island,
                                        uint32_t p_tick,
                                        Pose const& p_cube,
                                        bool p_pushed,
                                        NetphysMotionSample const& p_hand) {
	if (p_tick == GRAB_TICK) {
		netphys::beginHold(r_island.held, GID, PLAYER, p_cube.pos, p_cube.quat);
		netphys::appendGrabOps(GID, p_cube.pos, p_cube.quat, r_island.committed);
	}
	if (p_pushed) {
		netphys::EntityPacket push = pushPacket(p_hand);
		netphys::moveHandToPush(r_island.held, push);
		netphys::appendPushOps(r_island.held, push, r_island.committed);
	}
	if (p_tick == RELEASE_TICK) {
		r_island.committed.push_back(netphys::releaseHold(r_island.held, GID));
	}
	for (uint32_t gid : netphys::lapsedHolds(r_island.held)) {
		r_island.committed.push_back(netphys::dropHold(r_island.held, gid));
	}
	std::vector<netphys::WorldOp> ops = netphys::islandTickOps(r_island.held, r_island.committed);
	r_island.committed.clear();
	return ops;
}

// The op log's codec before the hold-sample op: the record as written, read back as the seven doubles.
std::vector<netphys::WorldOp> doublesOnlyRoundTrip(std::vector<netphys::WorldOp> const& p_ops) {
	std::vector<netphys::WorldOp> read;
	read.reserve(p_ops.size());
	for (netphys::WorldOp const& op : p_ops) {
		uint8_t record[OP_BYTES] = {};
		netphys::world_wire::putWorldOp(record, op);
		netphys::WorldOp back;
		back.opcode = rdU32(record);
		back.gid = rdU32(record + 4);
		for (int c = 0; c < 7; c++) {
			back.p[c] = rdF64(record + 8 + (size_t)c * 8);
		}
		read.push_back(back);
	}
	return read;
}

// A run of the island. Without a ghost, one owner, whose pushes on ticks [p_lostFrom, p_lostTo) never arrive.
// With one, p_owner's ops up to p_lostFrom, replayed through the codec; then the ghost steps the gap
// [p_lostFrom, p_lostTo) and takes over.
bool runIsland(std::vector<uint8_t> const& p_elf,
               bool p_thinned,
               uint32_t p_lostFrom,
               uint32_t p_lostTo,
               Ghost p_ghost,
               Run const* p_owner,
               Run& r_run) {
	hold_samples::Page page;
	page.thinned = p_thinned;
	Island island;
	std::vector<netphys::WorldOp> lastReplayed;
	OpScript script = [&](uint32_t p_tick, TickRec const& p_poses, std::vector<uint8_t>& r_in) {
		Pose cube = {};
		if (p_tick > 0 && GID <= p_poses.cubes.size()) {
			cube = p_poses.cubes[GID - 1];
		}
		NetphysMotionSample hand;
		if (p_tick == GRAB_TICK) {
			page.grab(cube);
		}
		bool pushed = p_tick >= GRAB_TICK && p_tick <= RELEASE_TICK && page.push(p_tick - GRAB_TICK, hand);
		if (pushed) {
			r_run.pushTicks.push_back(p_tick);
		}
		bool lost = p_tick >= p_lostFrom && p_tick < p_lostTo;
		std::vector<netphys::WorldOp> ops;
		if (p_tick == 0) {
			netphys::WorldOp reset;
			reset.opcode = netphys::WORLD_RESET;
			reset.p[0] = 2; // two cubes in a row on the floor
			reset.p[1] = 2;
			ops.push_back(reset);
		} else if (p_ghost == Ghost::NONE || p_tick >= p_lostTo) {
			if (p_ghost == Ghost::TAKEOVER_WITHOUT_HOLDS && p_tick == p_lostTo) {
				island.held.clear();
			}
			ops = ownerTick(island, p_tick, cube, pushed && !lost, hand);
		} else if (p_tick < p_lostFrom) {
			std::vector<netphys::WorldOp> const& logged = p_owner->ops[p_tick];
			ops = p_ghost == Ghost::DOUBLES_ONLY_CODEC
			          ? doublesOnlyRoundTrip(logged)
			          : netphys::deserializeWorldOps(netphys::serializeWorldOps(logged));
			netphys::replayHoldOps(island.held, ops);
			lastReplayed = ops;
		} else {
			ops = p_ghost == Ghost::LAST_TICK_FED_AGAIN ? lastReplayed : netphys::islandTickOps(island.held, {});
		}
		r_in = newIn();
		for (netphys::WorldOp const& op : ops) {
			addWorldOp(r_in, op);
		}
		r_run.ops.push_back(ops);
		r_run.held.push_back(island.held);
		return p_tick < LAST_TICK;
	};
	return runScript(p_elf, 0x5A, script, r_run.record);
}

// Ticks in [p_from, p_to) whose digests differ between two runs.
size_t digestMismatches(Run const& p_one, Run const& p_other, uint32_t p_from, uint32_t p_to) {
	size_t mismatches = p_one.record.size() == p_other.record.size() ? 0 : 1;
	for (uint32_t tick = p_from; tick < p_to && tick < p_one.record.size() && tick < p_other.record.size(); tick++) {
		mismatches += p_one.record[tick].digest != p_other.record[tick].digest ? 1 : 0;
	}
	return mismatches;
}

// The tick the owner dies on: the tick after its first push at or after FAILURE_AFTER.
uint32_t failureTick(Run const& p_owner) {
	for (uint32_t pushTick : p_owner.pushTicks) {
		if (pushTick >= FAILURE_AFTER) {
			return pushTick + 1;
		}
	}
	return FAILURE_AFTER;
}

// The cube's two paths as hold_samples measures them.
hold_samples::PathGap gap(Run const& p_one, Run const& p_other) {
	hold_samples::Run one, other;
	one.record = p_one.record;
	other.record = p_other.record;
	return hold_samples::gap(one, other);
}

int run(std::vector<uint8_t> const& p_elf) {
	Run everyTick, owner;
	if (!runIsland(p_elf, false, 0, 0, Ghost::NONE, nullptr, everyTick) ||
	    !runIsland(p_elf, true, 0, 0, Ghost::NONE, nullptr, owner)) {
		return 1;
	}
	uint32_t failure = failureTick(owner);
	uint32_t takeover = failure + GAP_TICKS;
	Run lostPushes, ghost, doublesOnly, fedAgain, withoutHolds;
	if (!runIsland(p_elf, true, failure, takeover, Ghost::NONE, nullptr, lostPushes) ||
	    !runIsland(p_elf, true, failure, takeover, Ghost::REPLAYS, &owner, ghost) ||
	    !runIsland(p_elf, true, failure, takeover, Ghost::DOUBLES_ONLY_CODEC, &owner, doublesOnly) ||
	    !runIsland(p_elf, true, failure, takeover, Ghost::LAST_TICK_FED_AGAIN, &owner, fedAgain) ||
	    !runIsland(p_elf, true, failure, takeover, Ghost::TAKEOVER_WITHOUT_HOLDS, &owner, withoutHolds)) {
		return 1;
	}
	size_t holdOps = 0, sampleOps = 0;
	for (std::vector<netphys::WorldOp> const& tickOps : owner.ops) {
		for (netphys::WorldOp const& op : tickOps) {
			holdOps += op.opcode == netphys::WORLD_HOLD ? 1 : 0;
			sampleOps += op.opcode == netphys::WORLD_HOLD_SAMPLE ? 1 : 0;
		}
	}
	hold_samples::PathGap thinnedGap = gap(everyTick, owner);
	double boundUm = hold_samples::POSITION_EPSILON_UM + hold_samples::TRACKER_TOLERANCE_UM;
	double boundDegrees = hold_samples::rotationEpsilonDegrees();
	bool together =
	    thinnedGap.holdUm <= boundUm && thinnedGap.flightUm <= boundUm && thinnedGap.holdDegrees <= boundDegrees;
	size_t replayMismatches = digestMismatches(owner, ghost, 0, failure);
	size_t takeoverMismatches = digestMismatches(lostPushes, ghost, failure, LAST_TICK + 1);
	size_t doublesOnlyMismatches = digestMismatches(owner, doublesOnly, 0, failure);
	size_t fedAgainMismatches = digestMismatches(lostPushes, fedAgain, failure, LAST_TICK + 1);
	size_t withoutHoldsMismatches = digestMismatches(lostPushes, withoutHolds, failure, LAST_TICK + 1);
	printf("HOLD FEED (netphysd hands the guest a thinned hand's pushes; a ghost replays them and takes over)\n");
	printf("  netphysd fed the guest %zu HOLD ops and %zu hold-sample ops for %zu pushes\n",
	       holdOps,
	       sampleOps,
	       owner.pushTicks.size());
	printf("  cube, fed thinned against every tick: held %.0f um and %.3f deg apart, flying %.0f um -> %s (bound %.0f "
	       "um, %.3f deg)\n",
	       thinnedGap.holdUm,
	       thinnedGap.holdDegrees,
	       thinnedGap.flightUm,
	       together ? "together" : "APART",
	       boundUm,
	       boundDegrees);
	printf("  ghost replaying the op log, ticks 0 to %u: %zu digests differ from the owner's -> %s\n",
	       failure - 1,
	       replayMismatches,
	       replayMismatches == 0 ? "bit-identical" : "DIVERGED");
	printf("  owner dies at tick %u, the tick after a push; the ghost steps %u ticks and takes over: %zu digests "
	       "differ from an owner that lost the same pushes -> %s\n",
	       failure,
	       GAP_TICKS,
	       takeoverMismatches,
	       takeoverMismatches == 0 ? "bit-identical" : "DIVERGED");
	printf("  planted codec that keeps only the seven doubles: %zu digests differ -> %s\n",
	       doublesOnlyMismatches,
	       doublesOnlyMismatches > 0 ? "caught" : "NOT CAUGHT");
	printf("  planted gap that feeds the last tick's ops again: %zu digests differ -> %s\n",
	       fedAgainMismatches,
	       fedAgainMismatches > 0 ? "caught" : "NOT CAUGHT");
	printf("  planted takeover without the holds: %zu digests differ -> %s\n",
	       withoutHoldsMismatches,
	       withoutHoldsMismatches > 0 ? "caught" : "NOT CAUGHT");
	bool pass = together && replayMismatches == 0 && takeoverMismatches == 0 && doublesOnlyMismatches > 0 &&
	            fedAgainMismatches > 0 && withoutHoldsMismatches > 0;
	printf("  RESULT: %s\n",
	       pass ? "netphysd feeds the guest each push, and a ghost replays it and takes over bit-identically" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace hold_feed

// A held cube's STATE frames, built as netphysd builds them, on hold_feed's runs: an owner that takes every
// push, an owner that loses the pushes of a GAP_TICKS gap mid-circle, and a replica that takes the island
// over across that gap. A push re-bases the hand, so the cube jumps on the tick it lands: by up to epsilon
// for a push a thinned page sends, and by centimetres for the first push after the gap. The checks:
//   - while a hand holds the cube, each frame carries the velocity codes of the hand track that the guest
//     runs on its hold samples (netphys_hand_track.h); before the grab and after the release, the cube's
//     motion over the tick;
//   - no held frame carries a speed above the fastest push of the hand, so a viewer never extrapolates a jump;
//   - planted: a frame with the cube's motion over the tick, as netphysd built it before, is off the hand
//     track, and after the gap it carries the jump as a speed the hand never had; a frame that keeps the
//     hand's codes after the release is off the cube's motion.
namespace held_frames {

using hold_feed::Run;
using hold_samples::GID;
constexpr uint32_t ZONE = 3;

// The motion sample of the frame of tick p_tick, given the cube's poses of the tick before and this one.
using Builder = NetphysMotionSample (*)(Run const&, uint32_t, netphys::CubePose const&, netphys::CubePose const&);

// netphysd's: a tick's frames read the holds as the tick before left them.
NetphysMotionSample nodeSample(Run const& p_run,
                               uint32_t p_tick,
                               netphys::CubePose const& p_previous,
                               netphys::CubePose const& p_current) {
	return netphys::frameSampleOfCube(p_run.held[p_tick - 1], p_previous, p_current);
}

// Planted: the cube's motion over the tick, held or not.
NetphysMotionSample tickMotion(Run const& /*p_run*/,
                               uint32_t /*p_tick*/,
                               netphys::CubePose const& p_previous,
                               netphys::CubePose const& p_current) {
	return netphys::motionSample(p_previous, p_current);
}

// Planted: the codes of the newest hand that held the cube, kept after its hold ends.
NetphysMotionSample stickyHand(Run const& p_run,
                               uint32_t p_tick,
                               netphys::CubePose const& p_previous,
                               netphys::CubePose const& p_current) {
	NetphysMotionSample sample = netphys::motionSample(p_previous, p_current);
	for (uint32_t tick = p_tick; tick > 0; tick--) {
		auto found = p_run.held[tick - 1].find(GID);
		if (found != p_run.held[tick - 1].end()) {
			std::copy(found->second.velocityCodes, found->second.velocityCodes + 3, sample.velocityCodes);
			break;
		}
	}
	return sample;
}

// The cube's frame of each tick; tick 0 has no tick before, so its frame stays empty.
std::vector<netphys::EntityPacket> framesOf(Run const& p_run, Builder p_builder) {
	std::vector<netphys::EntityPacket> frames(p_run.record.size());
	for (uint32_t tick = 1; tick < p_run.record.size() && tick <= p_run.held.size(); tick++) {
		netphys::CubePose previous = broadcast_frames::cubePose(p_run.record[tick - 1].cubes[GID - 1]);
		netphys::CubePose current = broadcast_frames::cubePose(p_run.record[tick].cubes[GID - 1]);
		frames[tick] =
		    netphys::frameOfCube(ZONE, GID, p_builder(p_run, tick, previous, current), netphys::CubeAuthority{});
	}
	return frames;
}

using HandCodes = std::optional<std::array<int16_t, 3>>;

// The guest's hand track at each tick's frame, run on the hold samples the guest was fed: the hand's velocity
// codes while it holds the cube, none before the grab and after the release.
std::vector<HandCodes> handCodes(Run const& p_run) {
	std::vector<HandCodes> codes(p_run.record.size());
	NetphysHandTrack track = {};
	bool holding = false;
	for (uint32_t tick = 1; tick < p_run.record.size() && tick <= p_run.ops.size(); tick++) {
		if (holding) {
			netphys_hand_track_tick(&track);
		}
		for (netphys::WorldOp const& op : p_run.ops[tick - 1]) {
			if (op.gid != GID && op.opcode != netphys::WORLD_RESET) {
				continue;
			}
			switch (op.opcode) {
			case netphys::WORLD_HOLD_SAMPLE:
				if (op.sampleKind == NETPHYS_HOLD_SAMPLE_GRAB || !holding) {
					netphys_hand_track_grab(&track, &op.sample);
					holding = true;
				}
				if (op.sampleKind == NETPHYS_HOLD_SAMPLE_PUSH) {
					netphys_hand_track_correct(&track, &op.sample);
				}
				break;
			case netphys::WORLD_THROW:
			case netphys::WORLD_RESET:
				holding = false;
				break;
			default:
				break;
			}
		}
		if (holding) {
			NetphysMotionSample hand;
			netphys_hand_track_predict(&track, &hand);
			codes[tick] = std::array<int16_t, 3>{ hand.velocityCodes[0], hand.velocityCodes[1], hand.velocityCodes[2] };
		}
	}
	return codes;
}

// A velocity's speed, in velocity codes.
double speedCodes(int16_t const (&p_codes)[3]) {
	return std::sqrt((double)p_codes[0] * p_codes[0] + (double)p_codes[1] * p_codes[1] +
	                 (double)p_codes[2] * p_codes[2]);
}

// The fastest push of the hand that the guest was fed, in velocity codes.
double fastestPushCodes(Run const& p_run) {
	double fastest = 0;
	for (std::vector<netphys::WorldOp> const& tickOps : p_run.ops) {
		for (netphys::WorldOp const& op : tickOps) {
			if (op.gid == GID && op.opcode == netphys::WORLD_HOLD_SAMPLE && op.sampleKind == NETPHYS_HOLD_SAMPLE_PUSH) {
				fastest = std::max(fastest, speedCodes(op.sample.velocityCodes));
			}
		}
	}
	return fastest;
}

struct Verdict {
	size_t heldFrames = 0;
	size_t heldOff = 0; // held, and not the hand track's codes
	size_t freeFrames = 0;
	size_t freeOff = 0; // free, and not the motion over the tick
	double fastestPush = 0; // codes
	double fastestHeld = 0; // codes: the fastest held frame
	uint32_t fastestHeldTick = 0;
};

Verdict verdictOf(Run const& p_run, Builder p_builder) {
	std::vector<netphys::EntityPacket> frames = framesOf(p_run, p_builder);
	std::vector<HandCodes> codes = handCodes(p_run);
	Verdict result;
	result.fastestPush = fastestPushCodes(p_run);
	for (uint32_t tick = 1; tick < frames.size() && tick <= p_run.held.size(); tick++) {
		netphys::CubePose previous = broadcast_frames::cubePose(p_run.record[tick - 1].cubes[GID - 1]);
		netphys::CubePose current = broadcast_frames::cubePose(p_run.record[tick].cubes[GID - 1]);
		NetphysMotionSample motion = netphys::motionSample(previous, current);
		int16_t const* expected = codes[tick].has_value() ? codes[tick]->data() : motion.velocityCodes;
		bool off = !std::equal(expected, expected + 3, frames[tick].vel);
		if (!codes[tick].has_value()) {
			result.freeFrames++;
			result.freeOff += off ? 1 : 0;
			continue;
		}
		result.heldFrames++;
		result.heldOff += off ? 1 : 0;
		double speed = speedCodes(frames[tick].vel);
		if (speed > result.fastestHeld) {
			result.fastestHeld = speed;
			result.fastestHeldTick = tick;
		}
	}
	return result;
}

bool carries(Verdict const& p_verdict) {
	return p_verdict.heldFrames > 0 && p_verdict.heldOff == 0 && p_verdict.freeOff == 0;
}

bool noFasterThanPushes(Verdict const& p_verdict) {
	return p_verdict.fastestHeld <= p_verdict.fastestPush;
}

double metresPerSecond(double p_codes) {
	return netphys_velocity_um_per_tick_from_code(1) * p_codes * (double)netphys::TICK_HZ / 1e6;
}

void describe(const char* p_name, Verdict const& p_verdict) {
	printf("    %-38s held frames off the hand track: %zu of %zu; free frames off their motion: %zu of %zu; "
	       "fastest held frame %.2f m/s (tick %u), fastest push %.2f m/s\n",
	       p_name,
	       p_verdict.heldOff,
	       p_verdict.heldFrames,
	       p_verdict.freeOff,
	       p_verdict.freeFrames,
	       metresPerSecond(p_verdict.fastestHeld),
	       p_verdict.fastestHeldTick,
	       metresPerSecond(p_verdict.fastestPush));
}

int run(std::vector<uint8_t> const& p_elf) {
	Run owner, lostPushes, replica;
	if (!hold_feed::runIsland(p_elf, true, 0, 0, hold_feed::Ghost::NONE, nullptr, owner)) {
		return 1;
	}
	uint32_t failure = hold_feed::failureTick(owner);
	uint32_t takeover = failure + hold_feed::GAP_TICKS;
	if (!hold_feed::runIsland(p_elf, true, failure, takeover, hold_feed::Ghost::NONE, nullptr, lostPushes) ||
	    !hold_feed::runIsland(p_elf, true, failure, takeover, hold_feed::Ghost::REPLAYS, &owner, replica)) {
		return 1;
	}
	struct Case {
		const char* name;
		Run const* run;
		bool gap; // the pushes of the gap are lost, so the first push after it moves the cube centimetres
	};
	const Case cases[] = { { "owner, every push taken", &owner, false },
		                   { "owner, the gap's pushes lost", &lostPushes, true },
		                   { "replica, takes over across the gap", &replica, true } };
	bool carried = true;
	bool noSpike = true;
	bool tickMotionOff = true;
	bool tickMotionSpikes = true;
	bool stickyHandOff = true;
	printf("HELD FRAMES (a held cube's frames carry its hand's velocity, so a push's jump is no speed)\n");
	printf("  the owner dies at tick %u; the pushes until tick %u are lost\n", failure, takeover);
	for (Case const& entry : cases) {
		Verdict node = verdictOf(*entry.run, nodeSample);
		Verdict motion = verdictOf(*entry.run, tickMotion);
		Verdict sticky = verdictOf(*entry.run, stickyHand);
		printf("  %s:\n", entry.name);
		describe("netphysd's frames:", node);
		describe("planted motion over the tick:", motion);
		describe("planted hand kept after the release:", sticky);
		carried = carried && carries(node);
		noSpike = noSpike && noFasterThanPushes(node);
		tickMotionOff = tickMotionOff && motion.heldOff > 0;
		tickMotionSpikes = tickMotionSpikes && (!entry.gap || !noFasterThanPushes(motion));
		stickyHandOff = stickyHandOff && sticky.freeOff > 0;
	}
	printf("  a held cube's frames carry its hand track's velocity, a free cube's its motion -> %s\n",
	       carried ? "yes" : "NO");
	printf("  no held frame is faster than the hand's fastest push -> %s\n", noSpike ? "no spike" : "SPIKES");
	printf("  planted motion over the tick: off the hand track -> %s; a spike after the gap -> %s\n",
	       tickMotionOff ? "caught" : "NOT CAUGHT",
	       tickMotionSpikes ? "caught" : "NOT CAUGHT");
	printf("  planted hand kept after the release: off the cube's motion -> %s\n",
	       stickyHandOff ? "caught" : "NOT CAUGHT");
	bool pass = carried && noSpike && tickMotionOff && tickMotionSpikes && stickyHandOff;
	printf("  RESULT: %s\n", pass ? "a held cube's frames carry its hand's velocity, with no spike at a push" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace held_frames

// A held cube is held by the solver, against the real guest, with the hand pushed every tick as the page does.
//   - knock: the hand carries cube 1 past cube 2 so that its corner strikes it. The cube gives way and comes
//     back to the hand's orientation over ticks; no tick takes back more than half of how far it was off.
//     A hold that sets the velocity before the step undoes the knock in one tick: the flicker on the page.
//   - carry: the hand moves at 2 and 4.7 m/s clear of everything; the cube stays within LAG_BOUND_UM and
//     LAG_BOUND_DEGREES of it, the lag printed.
//   - release: a throw leaves the cube flying at the hand's velocity, less gravity's.
namespace hold_in_solver {

using hold_samples::addHoldSample;
using hold_samples::degreesApart;
using hold_samples::GID;
using hold_samples::TICK_SECONDS;

constexpr uint32_t GRAB_TICK = 20;
constexpr uint32_t RISE_TICKS = 24; // up and to the side, eased, from rest to rest
constexpr uint32_t SPEED_UP_TICKS = 8; // then to full speed along +X, at a constant acceleration
constexpr uint32_t CARRY_TICKS = 40;
constexpr uint32_t RELEASE_TICK = GRAB_TICK + RISE_TICKS + SPEED_UP_TICKS + CARRY_TICKS;
constexpr uint32_t FLIGHT_TICKS = 4;
constexpr double KNOCK_SPEED = 3.0; // m/s
constexpr double CARRY_SPEEDS[2] = { 2.0, 4.7 };
constexpr double KNOCKED_DEGREES = 2; // the knock scenario must tip the cube at least this far off the hand
constexpr double TAKEN_BACK_SHARE = 0.5; // of the angle off the hand, at most, in one tick
constexpr double TAKEN_BACK_FROM_DEGREES = 0.5; // below this a tick may take back all of it
constexpr double LAG_BOUND_UM = 1000;
constexpr double LAG_BOUND_DEGREES = 0.5;
constexpr double RELEASE_VELOCITY_SHARE = 0.02;

struct Path {
	double start[3] = { 0, 0, 0 };
	double rise[3] = { 0, 0, 0 };
	double speed = 0;

	// The hand in the canonical frame, p_ticks after the grab.
	void position(uint32_t p_ticks, double r_metres[3]) const {
		double ticks = (double)p_ticks;
		double eased = std::min(ticks, (double)RISE_TICKS) / RISE_TICKS;
		eased = (1 - std::cos(NETPHYS_PI * eased)) / 2;
		double along = 0;
		if (ticks > RISE_TICKS) {
			double accelerating = std::min(ticks - RISE_TICKS, (double)SPEED_UP_TICKS) * TICK_SECONDS;
			double cruising = std::max(0.0, ticks - RISE_TICKS - SPEED_UP_TICKS) * TICK_SECONDS;
			double acceleration = speed / (SPEED_UP_TICKS * TICK_SECONDS);
			along = acceleration * accelerating * accelerating / 2 + speed * cruising;
		}
		for (int axis = 0; axis < 3; axis++) {
			r_metres[axis] = start[axis] + rise[axis] * eased;
		}
		r_metres[0] += along;
	}
};

struct Run {
	std::vector<TickRec> record;
	std::vector<NetphysMotionSample> hands; // by ticks after the grab
};

// Grab cube 1 of the two-cube row, push the path every tick, and throw it at the last push's velocity.
bool carry(std::vector<uint8_t> const& p_elf, Path p_path, Run& r_run) {
	int16_t rotationCodes[3] = { 0, 0, 0 };
	OpScript script = [&](uint32_t p_tick, TickRec const& p_poses, std::vector<uint8_t>& r_in) {
		r_in = newIn();
		if (p_tick == 0) {
			double scene[7] = { 2, 2, 0, 0, 0, 0, 0 };
			addOp(r_in, OP_RESET, 0, scene);
			return true;
		}
		if (p_tick < GRAB_TICK || p_tick > RELEASE_TICK) {
			return p_tick < RELEASE_TICK + FLIGHT_TICKS;
		}
		uint32_t ticks = p_tick - GRAB_TICK;
		if (p_tick == GRAB_TICK) {
			netphys::CubePose cube = broadcast_frames::cubePose(p_poses.cubes[GID - 1]);
			NetphysMotionSample grab = netphys::motionSample(cube, cube);
			std::copy(cube.pos, cube.pos + 3, p_path.start);
			std::copy(grab.rotationCodes, grab.rotationCodes + 3, rotationCodes);
			addHoldSample(r_in, NETPHYS_HOLD_SAMPLE_GRAB, grab);
		}
		NetphysMotionSample hand;
		double metres[3], before[3];
		p_path.position(ticks, metres);
		p_path.position(ticks > 0 ? ticks - 1 : 0, before);
		for (int axis = 0; axis < 3; axis++) {
			hand.positionMicrometres[axis] = netphys::positionMicrometres(metres[axis]);
			hand.velocityCodes[axis] = netphys_velocity_code_from_um_per_tick(
			    hand.positionMicrometres[axis] - netphys::positionMicrometres(before[axis]));
		}
		std::copy(rotationCodes, rotationCodes + 3, hand.rotationCodes);
		r_run.hands.push_back(hand);
		addHoldSample(r_in, NETPHYS_HOLD_SAMPLE_PUSH, hand);
		if (p_tick == RELEASE_TICK) {
			hold_samples::addRelease(r_in, hand);
		}
		return true;
	};
	return runScript(p_elf, 0x61, script, r_run.record);
}

// The cube's pose a tick after the guest was handed push p_ticks.
Pose const& held(Run const& p_run, uint32_t p_ticks) {
	return p_run.record[GRAB_TICK + p_ticks + 1].cubes[GID - 1];
}

struct Knock {
	double worstDegrees = 0; // off the hand's orientation
	double worstStepDegrees = 0; // between consecutive ticks
	double worstTakenBackShare = 0; // of the angle off the hand, in one tick
};

Knock knock(Run const& p_run) {
	Knock result;
	double handQuaternion[4];
	netphys_rotation_codes_to_quaternion(p_run.hands[0].rotationCodes, handQuaternion);
	double offBefore = 0;
	for (uint32_t ticks = 1; ticks + GRAB_TICK < RELEASE_TICK; ticks++) {
		double off = degreesApart(held(p_run, ticks).quat, handQuaternion);
		result.worstDegrees = std::max(result.worstDegrees, off);
		result.worstStepDegrees =
		    std::max(result.worstStepDegrees, degreesApart(held(p_run, ticks).quat, held(p_run, ticks - 1).quat));
		if (offBefore > TAKEN_BACK_FROM_DEGREES && off < offBefore) {
			result.worstTakenBackShare = std::max(result.worstTakenBackShare, (offBefore - off) / offBefore);
		}
		offBefore = off;
	}
	return result;
}

struct Lag {
	double worstUm = 0;
	double worstDegrees = 0;
	double cruisingUm = 0; // the mean over the cruise
	double releaseVelocity[3] = { 0, 0, 0 };
};

Lag lag(Run const& p_run) {
	Lag result;
	double handQuaternion[4];
	netphys_rotation_codes_to_quaternion(p_run.hands[0].rotationCodes, handQuaternion);
	uint32_t cruising = 0;
	for (uint32_t ticks = RISE_TICKS / 2; ticks + GRAB_TICK < RELEASE_TICK; ticks++) {
		double handMetres[3];
		for (int axis = 0; axis < 3; axis++) {
			handMetres[axis] = (double)p_run.hands[ticks].positionMicrometres[axis] / 1e6;
		}
		double offUm = dist3(held(p_run, ticks).pos, handMetres) * 1e6;
		result.worstUm = std::max(result.worstUm, offUm);
		result.worstDegrees = std::max(result.worstDegrees, degreesApart(held(p_run, ticks).quat, handQuaternion));
		if (ticks >= RISE_TICKS + SPEED_UP_TICKS) {
			result.cruisingUm += offUm;
			cruising++;
		}
	}
	result.cruisingUm /= std::max(1u, cruising);
	Pose const& flying = p_run.record[RELEASE_TICK + 2].cubes[GID - 1];
	Pose const& before = p_run.record[RELEASE_TICK + 1].cubes[GID - 1];
	for (int axis = 0; axis < 3; axis++) {
		result.releaseVelocity[axis] = (flying.pos[axis] - before.pos[axis]) / TICK_SECONDS;
	}
	return result;
}

int run(std::vector<uint8_t> const& p_elf) {
	printf("HOLD IN SOLVER (a held cube is welded to the hand inside the step)\n");
	Path knockPath;
	knockPath.rise[1] = 0.06; // the bottom face clears the floor; cube 2 still stands in the way
	knockPath.rise[2] = 0.15; // to the side, so a corner strikes cube 2 and the cube turns
	knockPath.speed = KNOCK_SPEED;
	Run knockRun;
	if (!carry(p_elf, knockPath, knockRun)) {
		return 1;
	}
	Knock knocked = knock(knockRun);
	bool knocks = knocked.worstDegrees >= KNOCKED_DEGREES;
	bool smooth = knocked.worstTakenBackShare <= TAKEN_BACK_SHARE;
	printf("  knock at %.1f m/s: %.2f deg off the hand at most, %.2f deg between ticks at most; one tick takes back "
	       "%.0f%% of it at most -> %s (bound %.0f%%, the knock %s %.0f deg)\n",
	       KNOCK_SPEED,
	       knocked.worstDegrees,
	       knocked.worstStepDegrees,
	       knocked.worstTakenBackShare * 100,
	       smooth ? "smooth" : "SNAPS BACK",
	       TAKEN_BACK_SHARE * 100,
	       knocks ? "passes" : "DOES NOT REACH",
	       KNOCKED_DEGREES);
	bool pass = knocks && smooth;
	for (double speed : CARRY_SPEEDS) {
		Path carryPath;
		carryPath.rise[1] = 0.6; // clear of cube 2
		carryPath.speed = speed;
		Run carryRun;
		if (!carry(p_elf, carryPath, carryRun)) {
			return 1;
		}
		Lag lagged = lag(carryRun);
		bool follows = lagged.worstUm <= LAG_BOUND_UM && lagged.worstDegrees <= LAG_BOUND_DEGREES;
		double fall = broadcast_frames::GRAVITY * 2 * TICK_SECONDS; // two free steps from the throw to the frame
		double velocityMiss =
		    std::sqrt(std::pow(lagged.releaseVelocity[0] - speed, 2) + std::pow(lagged.releaseVelocity[1] + fall, 2) +
		              std::pow(lagged.releaseVelocity[2], 2));
		bool keeps = velocityMiss <= RELEASE_VELOCITY_SHARE * speed;
		printf("  carry at %.1f m/s: %.0f um off the hand cruising, %.0f um and %.3f deg at most -> %s (bound %.0f um, "
		       "%.1f deg); released flying (%.3f, %.3f, %.3f) m/s -> %s\n",
		       speed,
		       lagged.cruisingUm,
		       lagged.worstUm,
		       lagged.worstDegrees,
		       follows ? "follows" : "LAGS",
		       LAG_BOUND_UM,
		       LAG_BOUND_DEGREES,
		       lagged.releaseVelocity[0],
		       lagged.releaseVelocity[1],
		       lagged.releaseVelocity[2],
		       keeps ? "the hand's" : "NOT THE HAND'S");
		pass = pass && follows && keeps;
	}
	printf("  RESULT: %s\n",
	       pass ? "a knock decays over ticks, the cube follows the hand and flies off at its velocity" : "FAIL");
	return pass ? 0 : 1;
}

} // namespace hold_in_solver

int main(int argc, char** argv) {
	if (argc < 3) {
		printf("usage: resident_proof <guest.elf> <scenario>\n");
		return 2;
	}
	std::ifstream f(argv[1], std::ios::binary);
	std::vector<uint8_t> elf((std::istreambuf_iterator<char>(f)), {});
	std::string scn = argv[2];
	bool anyFinite = true;

	if (scn == "broadcast") {
		return broadcast_frames::run(elf);
	}

	if (scn == "release") {
		return release_controls::run();
	}

	if (scn == "spin") {
		return spin_frames::run(elf);
	}

	if (scn == "throw") {
		return throw_velocity::run();
	}

	if (scn == "holdsample") {
		return hold_samples::run(elf);
	}

	if (scn == "holdfeed") {
		return hold_feed::run(elf);
	}

	if (scn == "heldframes") {
		return held_frames::run(elf);
	}

	if (scn == "holdinsolver") {
		return hold_in_solver::run(elf);
	}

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

	if (scn == "holdlease") {
		std::vector<TickRec> a, b;
		bool okA = runScenario(elf, "holdlease", 0x51, 0, a);
		hold_lease::Script first = hold_lease::g_script;
		bool okB = runScenario(elf, "holdlease", 0x52, 0, b);
		size_t mismatches = 0;
		if (okA && okB && a.size() == b.size()) {
			for (size_t index = 0; index < a.size(); index++) {
				mismatches += a[index].digest != b[index].digest ? 1 : 0;
			}
		}
		if (!okA || a.size() <= (size_t)hold_lease::RELEASE_TICK) {
			printf("HOLD-LEASE: the run stopped early\n  RESULT: FAIL\n");
			return 1;
		}
		// A cube on the floor rests at its half size; a held cube is near its hand, 1 m up.
		const double fallenBelow = 0.3;
		const double heldAbove = 0.5;
		Pose const& releasedHeld = a[hold_lease::RELEASE_TICK - 1].cubes[hold_lease::RELEASED_GID - 1];
		Pose const& silentHeld = a[hold_lease::SILENT_TICK - 1].cubes[hold_lease::SILENT_GID - 1];
		Pose const& releasedEnd = a.back().cubes[hold_lease::RELEASED_GID - 1];
		Pose const& silentEnd = a.back().cubes[hold_lease::SILENT_GID - 1];
		bool heldUp = releasedHeld.pos[1] > heldAbove && silentHeld.pos[1] > heldAbove;
		bool releasedFell = !first.releasedHeldAgain && releasedEnd.pos[1] < fallenBelow;
		uint32_t lapseAfter = first.silentLapseTick == 0 ? 0 : first.silentLapseTick - first.lastSilentPushTick;
		bool silentReleased = lapseAfter == netphys::HOLD_LEASE_TICKS && silentEnd.pos[1] < fallenBelow;
		printf("HOLD-LEASE (a push every %u ticks holds a cube up; a RELEASE or %u silent ticks let it fall)\n",
		       hold_lease::PUSH_PERIOD_TICKS,
		       netphys::HOLD_LEASE_TICKS);
		printf("  held by pushes: cube 1 y=%.3f at tick %u, cube 2 y=%.3f at tick %u -> %s\n",
		       releasedHeld.pos[1],
		       hold_lease::RELEASE_TICK - 1,
		       silentHeld.pos[1],
		       hold_lease::SILENT_TICK - 1,
		       heldUp ? "held up" : "NOT HELD");
		printf("  RELEASE then late pushes: cube 1 %s after its RELEASE, y=%.3f at the end -> %s\n",
		       first.releasedHeldAgain ? "held again" : "never held",
		       releasedEnd.pos[1],
		       releasedFell ? "fell" : "NOT FALLEN");
		printf("  silent client: last push at tick %u, hold lapsed %u ticks later, cube 2 y=%.3f at the end -> %s\n",
		       first.lastSilentPushTick,
		       lapseAfter,
		       silentEnd.pos[1],
		       silentReleased ? "released and fell" : "NOT RELEASED");
		bool outlastsThree = hold_lease::holdOutlastsLostKeyframes(3);
		bool lapsesAtFour = !hold_lease::holdOutlastsLostKeyframes(4);
		printf("  a still hand's keyframe every %u ticks: 3 lost in a row -> %s; 4 lost in a row -> %s\n",
		       hold_lease::KEYFRAME_PERIOD_TICKS,
		       outlastsThree ? "still held" : "LAPSED",
		       lapsesAtFour ? "lapsed" : "NOT LAPSED");
		int transactionFaults = hold_lease::lapseTransactionFaults();
		printf("  the lapse's transaction over MemTxn: %d of 4 cases wrong -> %s\n",
		       transactionFaults,
		       transactionFaults == 0 ? "clears only its holder's hold" : "WRONG");
		printf("  double-run digest mismatches: %zu\n", mismatches);
		bool pass = okA && okB && mismatches == 0 && heldUp && releasedFell && silentReleased && outlastsThree &&
		            lapsesAtFour && transactionFaults == 0;
		printf("  RESULT: %s\n", pass ? "a hold lasts while pushes come, and ends on RELEASE or a lapse" : "FAIL");
		return pass ? 0 : 1;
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
