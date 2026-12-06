// mjc_world_guest.c - the RESIDENT, per-tick-coupled MuJoCo cube-world SERVER guest for the libnetphys
// compute gate. This REPLACES the old fixed-trajectory batch guest (which stepped a canned 1000-step
// trajectory and emitted one digest). The world is now REAL interactive physics: a thrown cube COLLIDES
// with other cubes (momentum transfer, scatter, stack) through mj_step contacts, driven per tick by the
// committed authority inputs the host feeds in.
//
// A normal static riscv64-linux binary (glibc + libstdc++ + libm compiled INTO the guest, no host ecalls
// for math) built -march=rv64gc -mabi=lp64d -ffp-contact=off -fno-fast-math (no RVV, fixed 64 Hz dt,
// double-float). It holds mjModel+mjData across ticks and runs ONE mj_step over the whole world each tick
// so ALL bodies integrate WITH contacts (cube-cube, cube-floor). The ONLY nondeterminism source is the
// input stream, which the host supplies in FDB commit order -- so a double-run is bit-identical per seed.
//
// ---- the per-tick ECALL protocol (the resident coupling) --------------------------------------------
// The guest loops forever. Each iteration it:
//   1. serializes all N cube poses (+ a folded f64 digest) into its OUTPUT buffer,
//   2. issues the NETPHYS_TICK hypercall (raw `ecall`, a7 = NETPHYS_TICK = 1000) handing the host the
//      output buffer and an INPUT buffer to fill; the carved FlowRV interpreter SUSPENDS the run here and
//      returns control to the host (netphysd / the gate), which reads the poses, does its async FDB work
//      (collect this tick's committed grab/throw/release/reset ops, broadcast the STATE feed), writes the
//      committed ops back into the input buffer, and RESUMES the guest,
//   3. applies the committed ops to mjData (grab -> velocity-limited hand tracking; throw/release -> set
//      the cube's free-joint velocity; reset -> mj_resetData + re-init the layout),
//   4. runs the deterministic sleeping + canonical-order contact islanding pass (below),
//   5. mj_step ONCE.
// A hypercall return of < 0 is the host's shutdown signal; the guest exits cleanly.
//
// ---- deterministic sleeping + contact islanding (scale: cost tracks ACTIVE cubes, not world size) ----
// One mj_step over a whole world is superlinear in active contacts, so within-world density must scale by
// SLEEPING + ISLANDING, not a bigger step. Both decisions here are PURE FUNCTIONS of the deterministic
// sim state (velocities, positions, committed inputs) with FIXED constants -- no RNG, no wall clock -- so
// double-run stays bit-identical.
//   * Sleeping: a cube whose |linear| and |angular| velocity stay below a fixed threshold for SLEEP_STEPS
//     consecutive steps is marked asleep: its qpos is pinned and its qvel zeroed, so it costs ~nothing.
//   * Islanding: cubes are partitioned into contact islands (connected components of a canonical-ordered
//     AABB-overlap graph, union-find over ascending body index -- a deterministic partition, NOT MuJoCo's
//     native island solve, whose run-to-run bit-identity we do not rely on). An island is awake if ANY
//     member is moving, is targeted by a committed input this tick, or overlaps an awake body. Every cube
//     in an ALL-asleep island has its geom contacts disabled (contype/conaffinity = 0) before mj_step, so
//     the collision narrowphase + constraint solver -- the superlinear cost -- process only awake-island
//     contacts. The AABB wake graph is computed on POSITIONS (independent of the contact-enable state), so
//     a thrown cube wakes a sleeping pile the moment it enters the wake margin, never tunnelling through.
//   The retired-instruction count the interpreter meters per tick is then ~proportional to the awake set,
//   which is exactly the scale proof.
#if defined(__riscv)
#include "../../netphys/netphys_hand_track.h"
#include "../../netphys/netphys_rotation_codes.h"
#include <mujoco/mujoco.h>
#include <stddef.h>
#include <string.h>

typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;

// ---- raw Linux/netphys syscall ABI (the host bridge emulates these) ---------------------------------
static i64 syscall3(u64 n, u64 a0, u64 a1, u64 a2) {
	register u64 ra7 asm("a7") = n;
	register u64 ra0 asm("a0") = a0;
	register u64 ra1 asm("a1") = a1;
	register u64 ra2 asm("a2") = a2;
	asm volatile("ecall" : "+r"(ra0) : "r"(ra7), "r"(ra1), "r"(ra2) : "memory");
	return (i64)ra0;
}
static i64 syscall4(u64 n, u64 a0, u64 a1, u64 a2, u64 a3) {
	register u64 ra7 asm("a7") = n;
	register u64 ra0 asm("a0") = a0;
	register u64 ra1 asm("a1") = a1;
	register u64 ra2 asm("a2") = a2;
	register u64 ra3 asm("a3") = a3;
	asm volatile("ecall" : "+r"(ra0) : "r"(ra7), "r"(ra1), "r"(ra2), "r"(ra3) : "memory");
	return (i64)ra0;
}
static void sys_write(const char* buffer, u64 length) {
	syscall3(64, 1, (u64)buffer, length);
}
static void sys_exit(int code) {
	syscall3(94, (u64)code, 0, 0);
	for (;;) {
	}
}

// NETPHYS_TICK: hand the host the output buffer (our poses) + an input buffer to fill; the interpreter
// suspends here and resumes us with the committed-op byte count (or < 0 to shut down).
#define NETPHYS_TICK 1000
static i64 netphys_tick(const void* out, u64 outLen, void* in, u64 inCap) {
	return syscall4(NETPHYS_TICK, (u64)out, outLen, (u64)in, inCap);
}

// ---- wire layout shared with the host (little-endian; guest is lp64d LE, host x86 LE) ---------------
#define OUT_MAGIC 0x314F504Eu // 'NPO1'
#define IN_MAGIC 0x3149504Eu // 'NPI1'
// Output: u32 magic, u32 tick, u32 ncube, u32 nactive, u64 digest, u64 stepCount, then ncube * CubePose.
// CubePose: double pos[3], double quat[4], u32 gid, u32 flags. 64 bytes.
// flags is a WIRE CONTRACT the host decodes (NetphysCore.h CubePose): bit0 = asleep (frozen this tick),
// bit1 = forced-awake this tick, bits 8+ = the deterministic union-find island representative (the min
// body index of the cube's AABB-overlap connected component, from the islanding pass below). The host
// reads flags >> 8 to group cubes into sub-islands; bits 1 and 8+ were formerly the g_forcedDbg/g_repDbg
// diagnostics and are now a promise to the host, so this packing must not change without the host.
#define OUT_HEADER 32
#define POSE_BYTES 64
// Input: u32 magic, u32 nops, then nops * Op. Op: u32 opcode, u32 gid, double p[7]. 64 bytes.
#define IN_HEADER 8
#define OP_BYTES 64
#define OP_HOLD 0 // grab / held: track the hand pose (velocity-limited, so contacts never explode)
#define OP_THROW 1 // release / throw: set the free-joint linear+angular velocity
#define OP_RESET 2 // mj_resetData + re-init the layout (p[0] = ncube if > 0, p[1] = layout)
#define OP_NOP 3
// hold sample: a grab or a push of the hand (netphys_hand_track.h); the cube follows the hand dead-reckoned
// between pushes until a HOLD, THROW or RESET ends the hold.
#define OP_HOLD_SAMPLE NETPHYS_WORLD_OP_HOLD_SAMPLE

#define NCUBE_MAX 256
#define TICK_DT 0.015625 // 64 Hz fixed step

// Fixed sleeping/islanding constants -- part of the deterministic state, never tuned at runtime.
#define LIN_SLEEP 0.03 // m/s  : below this (and ANG) for SLEEP_STEPS -> asleep
#define ANG_SLEEP 0.08 // rad/s
#define SLEEP_STEPS 50 // consecutive low-velocity steps before a cube sleeps
#define WAKE_MARGIN 0.06 // m    : AABB inflation for the wake/island graph (sized > fast-cube travel/dt)
#define HOLD_MAX_SPEED 6.0 // m/s : the hand's target stays within this speed of the cube (contacts stay stable)
#define HOLD_MAX_OMEGA 12.0 // rad/s : the same for the turn the target leads by
// The hold is a weld from a mocap hand to the cube, solved with the contacts. Its time constant is two ticks,
// the stiffest MuJoCo keeps stable at this step, critically damped.
#define HOLD_TIME_CONSTANT (2 * TICK_DT)
#define HOLD_DAMPING_RATIO 1.0
// MuJoCo takes a mocap body as at rest, so the weld's damping pulls a held cube toward rest and it trails a
// moving hand by velocity * 2 * time constant * damping ratio^2, less the tick the step integrates: three ticks.
// The hand's target leads by that much.
#define HOLD_LEAD_SECONDS (NETPHYS_HOLD_LEAD_TICKS * TICK_DT)

// ---- little helpers (no libc beyond memcpy/memset; no printf in the hot loop) -----------------------
static void putU32(unsigned char* p, u32 v) {
	memcpy(p, &v, 4);
}
static void putU64(unsigned char* p, u64 v) {
	memcpy(p, &v, 8);
}
static void putF64(unsigned char* p, double v) {
	memcpy(p, &v, 8);
}
static u32 getU32(const unsigned char* p) {
	u32 v;
	memcpy(&v, p, 4);
	return v;
}
static double getF64(const unsigned char* p) {
	double v;
	memcpy(&v, p, 8);
	return v;
}

static u64 dbits(double value) {
	u64 w;
	memcpy(&w, &value, 8);
	return w;
}
static void mix(u64* h, u64 w) {
	*h ^= w;
	*h *= 0x100000001b3UL;
	*h ^= *h >> 29;
}

// Build the cube-world MJCF as a string: N free-joint boxes over a condim=3 floor, gravity -9.81. Layout
// 0 is the interactive 16-cube world (a loose grid + a couple stacked); layout 1 is the scale scene (a
// settled grid that falls into a resting pile, so most cubes sleep and a few stay active). Deterministic
// text -- no RNG, no float formatting surprises (fixed decimal literals).
static int fmtF(char* b, int pos, double v) {
	// Minimal fixed-point formatter (3 decimals) for layout coordinates; deterministic, no libc.
	if (v < 0) {
		b[pos++] = '-';
		v = -v;
	}
	i64 scaled = (i64)(v * 1000.0 + 0.5);
	i64 whole = scaled / 1000, frac = scaled % 1000;
	char tmp[24];
	int t = 0;
	if (whole == 0)
		b[pos++] = '0';
	else {
		while (whole > 0) {
			tmp[t++] = (char)('0' + (int)(whole % 10));
			whole /= 10;
		}
		while (t > 0)
			b[pos++] = tmp[--t];
	}
	b[pos++] = '.';
	b[pos++] = (char)('0' + (int)(frac / 100));
	b[pos++] = (char)('0' + (int)((frac / 10) % 10));
	b[pos++] = (char)('0' + (int)(frac % 10));
	return pos;
}
static int fmtStr(char* b, int pos, const char* s) {
	while (*s)
		b[pos++] = *s++;
	return pos;
}
static int fmtInt(char* b, int pos, int v) {
	char tmp[12];
	int t = 0;
	do {
		tmp[t++] = (char)('0' + v % 10);
		v /= 10;
	} while (v > 0);
	while (t > 0)
		b[pos++] = tmp[--t];
	return pos;
}

static int buildMjcf(char* b, int ncube, int layout) {
	int p = 0;
	p = fmtStr(b,
	           p,
	           "<mujoco model='cubeworld'>"
	           "<option gravity='0 0 -9.81' timestep='0.015625' integrator='Euler'/>"
	           "<default><equality active='false'/></default>"
	           "<worldbody>"
	           "<geom name='floor' type='plane' size='20 20 0.1' condim='3'/>");
	for (int i = 0; i < ncube; i++) {
		// Deterministic layouts (fixed decimal literals, no RNG):
		//   0 interactive world: a 4-wide grid stacked a little above the floor,
		//   1 scale/pile: a wide settled grid (most cubes end asleep) with the LAST cube parked off to the
		//     side as a launcher for the wake-propagation proof,
		//   2 two-cube row: cubes in a line 1.0 m apart on the floor, for the clean A->B momentum proof.
		double x, y, z;
		if (layout == 3) {
			// sparse grid: 0.5 m spacing (> the 0.32 wake margin) so resting cubes form NO islands and
			// waking a few does NOT cascade -- the "N mostly at rest, a few active" scale measurement.
			int cols = 16;
			int gx = i % cols, gy = i / cols;
			x = (gx - cols / 2) * 0.5;
			y = (gy - 4) * 0.5;
			z = 0.1;
		} else if (layout == 2) {
			x = (i - (ncube - 1) * 0.5) * 0.4;
			y = 0.0;
			z = 0.1;
		} else if (layout == 1 && i == ncube - 1) {
			x = -3.0;
			y = 0.0;
			z = 0.11; // the launcher: pile height, aimed +x along the y=0 row
		} else if (layout == 1) {
			int cols = 12;
			int rows = (ncube + cols - 1) / cols;
			int gx = i % cols, gy = (i / cols) % cols, gz = i / (cols * cols);
			x = (gx - cols / 2) * 0.24;
			y = (gy - rows / 2) * 0.24; // centre the pile on y=0
			z = 0.11 + gz * 0.22;
		} else {
			// layout 0: the interactive world. A clean 4x4 grid with GENEROUS 0.35 m spacing (0.15 m face
			// gap) dropped from a small uniform height, so the 16 cubes spawn NON-overlapping and settle
			// into distinct, separated solid blocks -- never a jumbled interpenetrating pile.
			int cols = 4;
			int gx = i % cols, gy = i / cols;
			x = (gx - 2) * 0.35 + 0.175;
			y = (gy - 2) * 0.35 + 0.175;
			z = 0.25;
		}
		p = fmtStr(b, p, "<body name='c");
		p = fmtInt(b, p, i);
		p = fmtStr(b, p, "' pos='");
		p = fmtF(b, p, x);
		b[p++] = ' ';
		p = fmtF(b, p, y);
		b[p++] = ' ';
		p = fmtF(b, p, z);
		p = fmtStr(b, p, "'><freejoint/><geom type='box' size='0.1 0.1 0.1' density='500' condim='3'/></body>");
	}
	// One mocap hand per cube, after every cube, so cube i stays body i + 1; and the weld that holds it.
	for (int i = 0; i < ncube; i++) {
		p = fmtStr(b, p, "<body name='h");
		p = fmtInt(b, p, i);
		p = fmtStr(b, p, "' mocap='true'/>");
	}
	p = fmtStr(b, p, "</worldbody><equality>");
	for (int i = 0; i < ncube; i++) {
		p = fmtStr(b, p, "<weld body1='h");
		p = fmtInt(b, p, i);
		p = fmtStr(b, p, "' body2='c");
		p = fmtInt(b, p, i);
		p = fmtStr(b, p, "' relpose='0 0 0 1 0 0 0'/>");
	}
	p = fmtStr(b, p, "</equality></mujoco>");
	b[p] = '\0';
	return p;
}

// ---- resident world state ---------------------------------------------------------------------------
static char g_xml[1 << 18];
static mjModel* g_m = NULL;
static mjData* g_d = NULL;
static int g_ncube = 0;
static int g_lowCount[NCUBE_MAX]; // consecutive low-velocity steps (the sleep counter)
static int g_asleep[NCUBE_MAX]; // 1 == pinned/frozen this tick
static int g_forcedDbg[NCUBE_MAX]; // diagnostic: forced-awake this tick
static int g_repDbg[NCUBE_MAX]; // diagnostic: canonical island representative
static double g_pinQpos[NCUBE_MAX * 7];
static int g_held[NCUBE_MAX]; // 1 == under hand tracking this tick
static double g_handPos[NCUBE_MAX * 3];
static double g_handQuat[NCUBE_MAX * 4];
static double g_handVel[NCUBE_MAX * 3]; // MuJoCo frame, m/s
static double g_handTurn[NCUBE_MAX * 3]; // the hand's turn over the last tick, a rotation vector in its own frame
static int g_tracked[NCUBE_MAX]; // 1 == held by a hand track (persists across ticks, unlike g_held)
static NetphysHandTrack g_handTrack[NCUBE_MAX];
// union-find over cubes (canonical: representative = min index)
static int g_uf[NCUBE_MAX];
static int ufFind(int a) {
	while (g_uf[a] != a) {
		g_uf[a] = g_uf[g_uf[a]];
		a = g_uf[a];
	}
	return a;
}
static void ufUnion(int a, int b) {
	int ra = ufFind(a), rb = ufFind(b);
	if (ra < rb)
		g_uf[rb] = ra;
	else if (rb < ra)
		g_uf[ra] = rb;
}

static void loadWorld(int ncube, int layout) {
	if (g_d) {
		mj_deleteData(g_d);
		g_d = NULL;
	}
	if (g_m) {
		mj_deleteModel(g_m);
		g_m = NULL;
	}
	if (ncube < 1)
		ncube = 16;
	if (ncube > NCUBE_MAX)
		ncube = NCUBE_MAX;
	buildMjcf(g_xml, ncube, layout);
	mjVFS vfs;
	mj_defaultVFS(&vfs);
	mj_addBufferVFS(&vfs, "world.xml", g_xml, (int)strlen(g_xml));
	char err[512] = { 0 };
	g_m = mj_loadXML("world.xml", &vfs, err, (int)sizeof err);
	mj_deleteVFS(&vfs);
	if (!g_m) {
		sys_write("LOADFAIL ", 9);
		sys_write(err, strlen(err));
		sys_write("\n", 1);
		sys_exit(1);
	}
	for (int i = 0; i < g_m->neq; i++) {
		g_m->eq_solref[(size_t)i * mjNREF] = HOLD_TIME_CONSTANT;
		g_m->eq_solref[(size_t)i * mjNREF + 1] = HOLD_DAMPING_RATIO;
	}
	g_d = mj_makeData(g_m);
	g_ncube = ncube;
	for (int i = 0; i < ncube; i++) {
		g_lowCount[i] = 0;
		g_asleep[i] = 0;
		g_held[i] = 0;
		g_tracked[i] = 0;
	}
}

// qpos/qvel addresses for cube i (free joint i: 7 qpos, 6 qvel, laid out in body order).
static double* qp(int i) {
	return g_d->qpos + g_m->jnt_qposadr[i];
}
static double* qv(int i) {
	return g_d->qvel + g_m->jnt_dofadr[i];
}

static double norm3(const double* v) {
	return mju_sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

// ---- NaN/degenerate guards (the grab-ingest hardening) ----------------------------------------------
// A held-cube stream can carry a degenerate pose: a zero / non-unit quaternion (e.g. a client that leaves
// the rot codes zero decodes to a zero quat), or a NaN/huge position. Feeding that to the velocity-limited
// tracker makes mju_quat2Vel divide by ~0 -> NaN angular velocity -> mj_step NaN -> MuJoCo aborts and the
// resident world halts (the live "grab crashes the server"). These guards neutralise it deterministically.
static int finiteD(double x) {
	return x == x && x < 1e300 && x > -1e300; // false for NaN (x!=x) and +/-Inf
}
static int finite3(const double* v) {
	return finiteD(v[0]) && finiteD(v[1]) && finiteD(v[2]);
}
// Normalise a quaternion in place; a zero / non-finite quat becomes the identity. Returns 1 if the input
// was already a usable (finite, non-degenerate) rotation.
static int normalizeQuat(double* q) {
	double n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
	if (!finiteD(n2) || n2 < 1e-12) {
		q[0] = 1.0;
		q[1] = q[2] = q[3] = 0.0;
		return 0;
	}
	double inv = 1.0 / mju_sqrt(n2);
	q[0] *= inv;
	q[1] *= inv;
	q[2] *= inv;
	q[3] *= inv;
	return 1;
}

// ---- canonical-frame change of basis at the I/O boundary --------------------------------------------
// The wire / FDB / STATE feed is GODOT-native (Y-up, right-handed, -Z forward, metres); the sim runs
// MuJoCo (Z-up, RH) internally. M is the change of basis MuJoCo -> Godot: the proper rotation Rx(-90 deg)
// that sends +Z -> +Y. det(M) = +1 (both frames right-handed, so a pure rotation, never a reflection), so
// this is a clean linear map, not ad-hoc axis negation. Positions and world vectors (velocities):
// p' = M p. Orientations: the matching quaternion similarity q' = qM (x) q (x) qM^-1. The inverse
// (Godot -> MuJoCo, for input ops) is M^T (M is orthonormal). The round-trip M M^T = I is proven as a
// Lean #guard in spec/Hidama/EntityPacket.lean.
static const double M_MJC_TO_GODOT[9] = { 1, 0, 0, 0, 0, 1, 0, -1, 0 }; // row-major Rx(-90 deg)
static const double QM[4] = { 0.70710678118654752440, -0.70710678118654752440, 0, 0 }; // qM {w,x,y,z}
static const double QM_INV[4] = { 0.70710678118654752440, 0.70710678118654752440, 0, 0 };
static void mat3Vec(const double* m, const double* v, double* o) {
	o[0] = m[0] * v[0] + m[1] * v[1] + m[2] * v[2];
	o[1] = m[3] * v[0] + m[4] * v[1] + m[5] * v[2];
	o[2] = m[6] * v[0] + m[7] * v[1] + m[8] * v[2];
}
static void mat3TVec(const double* m, const double* v, double* o) { // M^T v
	o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2];
	o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2];
	o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2];
}
static void quatSim(const double* ql, const double* q, const double* qr, double* o) {
	double t[4];
	mju_mulQuat(t, ql, q);
	mju_mulQuat(o, t, qr);
}
static void poseMjcToGodot(const double* pos, const double* quat, double* posG, double* quatG) {
	mat3Vec(M_MJC_TO_GODOT, pos, posG);
	quatSim(QM, quat, QM_INV, quatG);
}
static void vecGodotToMjc(const double* v, double* o) {
	mat3TVec(M_MJC_TO_GODOT, v, o);
}
static void quatGodotToMjc(const double* quat, double* o) {
	quatSim(QM_INV, quat, QM, o);
}

// The deterministic sleeping + islanding pass, run every tick BEFORE mj_step. Returns the awake count.
static int sleepIslandPass(const unsigned char* inOps, int nops) {
	const double half = 0.1 + WAKE_MARGIN; // box half-extent + wake margin
	// 1. per-cube velocity bookkeeping: a cube below the fixed thresholds accrues low-velocity steps; any
	//    motion resets the counter. Pure function of qvel -- no RNG, no clock. (Asleep cubes keep qvel == 0
	//    so they stay quiescent, which is exactly what we want.)
	for (int i = 0; i < g_ncube; i++) {
		double* v = qv(i);
		int moving = (norm3(v) >= LIN_SLEEP) || (norm3(v + 3) >= ANG_SLEEP);
		g_lowCount[i] = moving ? 0 : (g_lowCount[i] + 1);
	}
	// 2. forced-awake set: held, or targeted by a committed op this tick (a grab/throw/reset target never
	//    sleeps on the tick it is addressed).
	int forced[NCUBE_MAX];
	for (int i = 0; i < g_ncube; i++)
		forced[i] = g_held[i];
	for (int k = 0; k < nops; k++) {
		const unsigned char* op = inOps + IN_HEADER + (size_t)k * OP_BYTES;
		u32 code = getU32(op), gid = getU32(op + 4);
		if (code != OP_RESET && gid >= 1 && (int)gid <= g_ncube)
			forced[gid - 1] = 1;
	}
	// 3. a cube is a sleep CANDIDATE once it has been quiescent for SLEEP_STEPS and is not forced. A cube
	//    that is moving, forced, or still settling is NOT a candidate (so a cube dropped from height falls
	//    normally -- it never freezes mid-air).
	int candidate[NCUBE_MAX];
	for (int i = 0; i < g_ncube; i++)
		candidate[i] = (g_lowCount[i] >= SLEEP_STEPS) && !forced[i];
	// 4. canonical AABB-overlap island graph (union-find over ascending index). Computed on POSITIONS, so
	//    an approaching awake cube links to a sleeping one BEFORE they touch (no tunnelling, never misses a
	//    collision despite the sleeper's contacts being disabled).
	for (int i = 0; i < g_ncube; i++)
		g_uf[i] = i;
	for (int i = 0; i < g_ncube; i++) {
		double* a = qp(i);
		for (int j = i + 1; j < g_ncube; j++) {
			double* bq = qp(j);
			if (a[0] - bq[0] < 2 * half && bq[0] - a[0] < 2 * half && a[1] - bq[1] < 2 * half &&
			    bq[1] - a[1] < 2 * half && a[2] - bq[2] < 2 * half && bq[2] - a[2] < 2 * half)
				ufUnion(i, j);
		}
	}
	// 5. an island is ACTIVE if any member is not a sleep candidate (something moving/forced/settling is in
	//    it). Every candidate in an active island is kept AWAKE -- that is the wake-by-proximity + wake
	//    propagation through the island. A candidate in an all-candidate island sleeps.
	int islandActive[NCUBE_MAX];
	for (int i = 0; i < g_ncube; i++)
		islandActive[i] = 0;
	for (int i = 0; i < g_ncube; i++)
		if (!candidate[i])
			islandActive[ufFind(i)] = 1;
	// 6. final sleep decision + per-cube contact enable (so the solver cost tracks the awake set).
	int awake = 0;
	for (int i = 0; i < g_ncube; i++) {
		g_forcedDbg[i] = forced[i];
		g_repDbg[i] = ufFind(i);
	}
	for (int i = 0; i < g_ncube; i++) {
		g_asleep[i] = candidate[i] && !islandActive[ufFind(i)];
		if (!g_asleep[i])
			awake++;
		// pin asleep cubes, and toggle their geom contacts so the solver skips all-asleep islands.
		int gstart = g_m->body_geomadr[i + 1]; // body 0 is the world; cube i is body i+1
		int gcount = g_m->body_geomnum[i + 1];
		for (int gg = gstart; gg < gstart + gcount; gg++) {
			g_m->geom_contype[gg] = g_asleep[i] ? 0 : 1;
			g_m->geom_conaffinity[gg] = g_asleep[i] ? 0 : 1;
		}
		if (g_asleep[i]) {
			memcpy(g_pinQpos + (size_t)i * 7, qp(i), 7 * sizeof(double));
			double* v = qv(i);
			for (int c = 0; c < 6; c++)
				v[c] = 0.0;
		}
	}
	return awake;
}

// A held cube's hand this tick: the weld from its mocap hand is active, and the hand's target leads the hand
// along its velocity and turn by HOLD_LEAD_SECONDS. The weld is solved with the contacts in mj_step, so a held cube
// that strikes another gives way and comes back over the weld's time constant, never in one tick. The target
// stays within HOLD_MAX_SPEED of the cube, so a far or sudden hand never pulls the cube through a contact.
static void applyHold(int i) {
	double* pos = qp(i);
	double* target = g_handPos + (size_t)i * 3;
	double* velocity = g_handVel + (size_t)i * 3;
	double offset[3];
	for (int c = 0; c < 3; c++)
		offset[c] = target[c] + velocity[c] * HOLD_LEAD_SECONDS - pos[c];
	double reach = norm3(offset), maxReach = HOLD_MAX_SPEED * (HOLD_LEAD_SECONDS + TICK_DT);
	double scale = reach > maxReach ? maxReach / reach : 1.0;
	int mocap = g_m->body_mocapid[g_ncube + 1 + i];
	for (int c = 0; c < 3; c++)
		g_d->mocap_pos[(size_t)mocap * 3 + c] = pos[c] + offset[c] * scale;
	double* quat = g_d->mocap_quat + (size_t)mocap * 4;
	memcpy(quat, g_handQuat + (size_t)i * 4, 4 * sizeof(double));
	mju_quatIntegrate(quat, g_handTurn + (size_t)i * 3, HOLD_LEAD_SECONDS / TICK_DT);
	g_d->eq_active[i] = 1;
}

// Hold cube i at a GODOT-frame hand pose this tick. Convert to MuJoCo (M^T) before touching mjData, and
// harden every converted value -- a degenerate pose from the wire must never reach mj_step.
// p_velocityGodot is NULL for a stream that carries none: the velocity is then the step from the last tick's hand.
// The turn always comes from the last tick's hand, as no stream carries one. Both are zero on the grab's tick.
static void setHandTarget(int i, const double* posGodot, const double* quatGodot, const double* velocityGodot) {
	double handPos[3], handQuat[4], handVel[3] = { 0.0, 0.0, 0.0 }, handTurn[3] = { 0.0, 0.0, 0.0 };
	vecGodotToMjc(posGodot, handPos);
	quatGodotToMjc(quatGodot, handQuat);
	normalizeQuat(handQuat); // zero / non-unit quat -> identity (the usual crash input)
	// clamp the target to a sane world box; drop the hold for this tick on a non-finite position.
	if (!finite3(handPos))
		return;
	for (int c = 0; c < 3; c++)
		handPos[c] = handPos[c] < -50.0 ? -50.0 : (handPos[c] > 50.0 ? 50.0 : handPos[c]);
	int heldLastTick = g_d->eq_active[i];
	if (velocityGodot)
		vecGodotToMjc(velocityGodot, handVel);
	else if (heldLastTick)
		for (int c = 0; c < 3; c++)
			handVel[c] = (handPos[c] - g_handPos[(size_t)i * 3 + c]) / TICK_DT;
	if (heldLastTick)
		mju_subQuat(handTurn, handQuat, g_handQuat + (size_t)i * 4);
	if (!finite3(handVel) || !finite3(handTurn))
		handVel[0] = handVel[1] = handVel[2] = handTurn[0] = handTurn[1] = handTurn[2] = 0.0;
	double turn = norm3(handTurn), maxTurn = HOLD_MAX_OMEGA * TICK_DT;
	if (turn > maxTurn)
		for (int c = 0; c < 3; c++)
			handTurn[c] *= maxTurn / turn;
	g_held[i] = 1;
	memcpy(g_handPos + (size_t)i * 3, handPos, 3 * sizeof(double));
	memcpy(g_handQuat + (size_t)i * 4, handQuat, 4 * sizeof(double));
	memcpy(g_handVel + (size_t)i * 3, handVel, 3 * sizeof(double));
	memcpy(g_handTurn + (size_t)i * 3, handTurn, 3 * sizeof(double));
}

// A grab starts cube i's hand track; a push corrects it (a push without a grab starts one first).
static void applyHoldSample(int i, const unsigned char* payload) {
	NetphysMotionSample sample;
	switch (netphys_hold_sample_read(payload, &sample)) {
	case NETPHYS_HOLD_SAMPLE_GRAB:
		netphys_hand_track_grab(&g_handTrack[i], &sample);
		g_tracked[i] = 1;
		break;
	case NETPHYS_HOLD_SAMPLE_PUSH:
		if (!g_tracked[i]) {
			netphys_hand_track_grab(&g_handTrack[i], &sample);
			g_tracked[i] = 1;
		}
		netphys_hand_track_correct(&g_handTrack[i], &sample);
		break;
	default:
		break;
	}
}

// The hand this tick, dead-reckoned in whole micrometres; only the pose handed to MuJoCo is floating point.
static void holdOnTrack(int i) {
	NetphysMotionSample hand;
	netphys_hand_track_predict(&g_handTrack[i], &hand);
	double posGodot[3], quatGodot[4], velocityGodot[3];
	for (int c = 0; c < 3; c++) {
		posGodot[c] = (double)hand.positionMicrometres[c] / 1e6;
		velocityGodot[c] = netphys_velocity_um_per_tick_from_code(hand.velocityCodes[c]) / (1e6 * TICK_DT);
	}
	netphys_rotation_codes_to_quaternion(hand.rotationCodes, quatGodot);
	setHandTarget(i, posGodot, quatGodot, velocityGodot);
}

static void applyOps(const unsigned char* in, int nops) {
	for (int i = 0; i < g_ncube; i++) {
		g_held[i] = 0;
		if (g_tracked[i])
			netphys_hand_track_tick(&g_handTrack[i]);
	}
	for (int k = 0; k < nops; k++) {
		const unsigned char* op = in + IN_HEADER + (size_t)k * OP_BYTES;
		u32 code = getU32(op), gid = getU32(op + 4);
		double pr[7];
		for (int c = 0; c < 7; c++)
			pr[c] = getF64(op + 8 + (size_t)c * 8);
		if (code == OP_RESET) {
			loadWorld((int)pr[0] > 0 ? (int)pr[0] : g_ncube, (int)pr[1]);
			return; // reset supersedes the rest of this tick's ops
		}
		if (gid < 1 || (int)gid > g_ncube)
			continue;
		int i = (int)gid - 1;
		// throw velocities are GODOT-frame like hold targets; convert to MuJoCo (M^T) before touching mjData,
		// and harden every converted value.
		switch (code) {
		case OP_HOLD: {
			g_tracked[i] = 0;
			setHandTarget(i, pr, pr + 3, NULL); // a pose op carries no velocity
			break;
		}
		case OP_HOLD_SAMPLE:
			applyHoldSample(i, op + 8);
			break;
		case OP_THROW: {
			g_tracked[i] = 0;
			double lin[3], ang[3];
			vecGodotToMjc(pr, lin); // linear velocity (world vector)
			vecGodotToMjc(pr + 3, ang); // angular velocity (pure rotation -> same transform, both RH)
			if (!finite3(lin) || !finite3(ang))
				break; // ignore a garbage release rather than inject NaN
			double* v = qv(i);
			for (int c = 0; c < 3; c++) {
				v[c] = lin[c] < -100.0 ? -100.0 : (lin[c] > 100.0 ? 100.0 : lin[c]);
				v[c + 3] = ang[c] < -200.0 ? -200.0 : (ang[c] > 200.0 ? 200.0 : ang[c]);
			}
			break;
		}
		default:
			break;
		}
	}
	for (int i = 0; i < g_ncube; i++) {
		if (g_tracked[i])
			holdOnTrack(i);
		if (g_held[i])
			applyHold(i);
		else
			g_d->eq_active[i] = 0; // released, thrown or lapsed: the cube is free
	}
}

static u64 worldDigest(void) {
	u64 h = 0x9e3779b97f4a7c15UL;
	for (int i = 0; i < g_m->nq; i++)
		mix(&h, dbits(g_d->qpos[i]));
	for (int i = 0; i < g_m->nv; i++)
		mix(&h, dbits(g_d->qvel[i]));
	return h;
}

static void emitPoses(unsigned char* out, u32 tick, int nactive, u64 stepCount) {
	putU32(out + 0, OUT_MAGIC);
	putU32(out + 4, tick);
	putU32(out + 8, (u32)g_ncube);
	putU32(out + 12, (u32)nactive);
	putU64(out + 16, worldDigest());
	putU64(out + 24, (u64)g_d->ncon); // active contact count (step-cost + collision diagnostic)
	(void)stepCount;
	for (int i = 0; i < g_ncube; i++) {
		unsigned char* r = out + OUT_HEADER + (size_t)i * POSE_BYTES;
		double* pos = qp(i);
		// convert the MuJoCo-frame pose to the GODOT-frame wire pose (p' = M p, q' = qM (x) q (x) qM^-1).
		double posG[3], quatG[4];
		poseMjcToGodot(pos, pos + 3, posG, quatG);
		putF64(r + 0, posG[0]);
		putF64(r + 8, posG[1]);
		putF64(r + 16, posG[2]);
		putF64(r + 24, quatG[0]);
		putF64(r + 32, quatG[1]);
		putF64(r + 40, quatG[2]);
		putF64(r + 48, quatG[3]);
		putU32(r + 56, (u32)(i + 1));
		putU32(r + 60, (u32)(g_asleep[i] ? 1u : 0u) | ((u32)(g_forcedDbg[i] ? 1u : 0u) << 1) | ((u32)g_repDbg[i] << 8));
	}
}

int main(void) {
	loadWorld(16, 0);
	static unsigned char outBuf[OUT_HEADER + NCUBE_MAX * POSE_BYTES];
	static unsigned char inBuf[IN_HEADER + NCUBE_MAX * OP_BYTES];
	u32 tick = 0;
	u64 stepCount = 0;
	for (;;) {
		int nactive = 0;
		// Count the awake set from the previous step's asleep flags for the header (recomputed in-pass).
		for (int i = 0; i < g_ncube; i++)
			if (!g_asleep[i])
				nactive++;
		emitPoses(outBuf, tick, nactive, stepCount);
		i64 inLen = netphys_tick(outBuf, (u64)(OUT_HEADER + g_ncube * POSE_BYTES), inBuf, (u64)sizeof inBuf);
		if (inLen < 0)
			break; // host shutdown
		int nops = 0;
		if (inLen >= IN_HEADER && getU32(inBuf) == IN_MAGIC) {
			nops = (int)getU32(inBuf + 4);
			if (nops * OP_BYTES + IN_HEADER > (int)inLen)
				nops = ((int)inLen - IN_HEADER) / OP_BYTES;
		}
		applyOps(inBuf, nops);
		int awake = sleepIslandPass(inBuf, nops);
		(void)awake;
		// Snapshot the pre-step state, then step. If anything in mjData went non-finite (a degenerate input
		// that slipped every earlier guard), roll back to the snapshot and zero velocities -- the world
		// freezes this tick instead of letting NaN reach the next mj_step and abort MuJoCo. Deterministic
		// (the rollback is a pure function of the detected NaN), so the double-run stays bit-identical.
		static double safeQpos[NCUBE_MAX * 7];
		static double safeQvel[NCUBE_MAX * 6];
		memcpy(safeQpos, g_d->qpos, (size_t)g_m->nq * sizeof(double));
		memcpy(safeQvel, g_d->qvel, (size_t)g_m->nv * sizeof(double));
		mj_step(g_m, g_d);
		int bad = 0;
		for (int k = 0; k < g_m->nq && !bad; k++)
			if (!finiteD(g_d->qpos[k]))
				bad = 1;
		for (int k = 0; k < g_m->nv && !bad; k++)
			if (!finiteD(g_d->qvel[k]))
				bad = 1;
		if (bad) {
			memcpy(g_d->qpos, safeQpos, (size_t)g_m->nq * sizeof(double));
			for (int k = 0; k < g_m->nv; k++)
				g_d->qvel[k] = 0.0;
			mj_forward(g_m, g_d); // re-derive a consistent, finite mjData from the restored qpos
			sys_write("NANGUARD\n", 9);
		}
		// Freeze asleep cubes: restore the pinned qpos + keep qvel zero (gravity still pulls them, so the
		// restore is what holds them static while their contacts are disabled).
		for (int i = 0; i < g_ncube; i++) {
			if (g_asleep[i]) {
				memcpy(qp(i), g_pinQpos + (size_t)i * 7, 7 * sizeof(double));
				double* v = qv(i);
				for (int c = 0; c < 6; c++)
					v[c] = 0.0;
			}
		}
		tick++;
		stepCount++;
	}
	sys_write("RESIDENT_EXIT\n", 14);
	return 0;
}
#else
int main(void) {
	return 0;
} // host builds: the guest is riscv64-only (see tidy.yml guard)
#endif
