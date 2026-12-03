// mjc_canary_guest.c - the physics determinism canary for the carved FlowRV interpreter (Plan I).
//
// A freestanding rv64gc guest built with -march=rv64gc -mabi=lp64d -ffp-contract=off -fno-fast-math.
// It runs the SAME gravitational N-body f64 integrator the de-risk spike 5023 proved bit-identical on
// this interpreter core (sqrt / div / fma / mul over a chaotic trajectory - the exact FP instruction
// classes MuJoCo's mj_step leans on), and it talks the SAME Linux-syscall ABI the real glibc MuJoCo
// guest uses (write / getrandom / clock_gettime / exit_group via raw `ecall`), so it exercises the
// carved interpreter's syscall bridge + the IIoDriver clock/entropy seam end to end. The real
// mujoco-sandbox mjb guest swaps in at this identical seam (same bridge, same stdout-digest out-buffer);
// only the compute differs, and 5023 already proved mj_step runs on this core.
//
// Output (the thin-Variant pose/digest out-buffer, read back from captured fd-1):
//   "NBODY <hex>\n"   the pure N-body digest  -- seed-INDEPENDENT, must equal the cross-host golden
//   "IODIGEST <hex>\n" folds getrandom + clock_gettime -- seed-DEPENDENT, must be double-run stable
typedef unsigned long u64;
typedef long i64;

// ---- raw Linux syscall wrappers (the ABI the host bridge emulates) ----
static i64 syscall3(u64 n, u64 a0, u64 a1, u64 a2) {
	register u64 ra7 asm("a7") = n;
	register u64 ra0 asm("a0") = a0;
	register u64 ra1 asm("a1") = a1;
	register u64 ra2 asm("a2") = a2;
	asm volatile("ecall" : "+r"(ra0) : "r"(ra7), "r"(ra1), "r"(ra2) : "memory");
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
static i64 sys_getrandom(void* buffer, u64 length) {
	return syscall3(278, (u64)buffer, length, 0);
}
static i64 sys_clock_gettime(void* timespecOut) {
	return syscall3(113, 1 /*CLOCK_MONOTONIC*/, (u64)timespecOut, 0);
}

static u64 bits(double value) {
	u64 word;
	__builtin_memcpy(&word, &value, 8);
	return word;
}

// A self-contained exp via range reduction + a short series - the same FP work shape as a libm call.
static double myexp(double x) {
	const double ln2 = 0.6931471805599453;
	double k = (double)(i64)(x / ln2 + (x < 0 ? -0.5 : 0.5));
	double r = x - k * ln2;
	double term = 1.0, sum = 1.0;
	for (int n = 1; n < 18; n++) {
		term *= r / (double)n;
		sum += term;
	}
	i64 ki = (i64)k;
	double scale = 1.0;
	double base = (ki < 0) ? 0.5 : 2.0;
	i64 e = ki < 0 ? -ki : ki;
	for (i64 i = 0; i < e; i++)
		scale *= base;
	return sum * scale;
}

#define N 6
static u64 nbodyDigest(void) {
	double px[N], py[N], pz[N], vx[N], vy[N], vz[N], m[N];
	for (int i = 0; i < N; i++) {
		double fi = (double)(i + 1);
		px[i] = myexp(0.1 * fi) - 1.0;
		py[i] = 0.37 * fi - 1.1;
		pz[i] = -0.2 * fi + 0.5;
		vx[i] = 0.01 * fi;
		vy[i] = -0.02 * fi;
		vz[i] = 0.015 * fi;
		m[i] = 1.0 + 0.5 * fi;
	}
	const double dt = 0.001, G = 1.0, soft = 1e-3;
	for (int step = 0; step < 2000; step++) {
		double ax[N] = { 0 }, ay[N] = { 0 }, az[N] = { 0 };
		for (int i = 0; i < N; i++)
			for (int j = 0; j < N; j++) {
				if (i == j)
					continue;
				double dx = px[j] - px[i], dy = py[j] - py[i], dz = pz[j] - pz[i];
				double r2 = dx * dx + dy * dy + dz * dz + soft;
				double r = __builtin_sqrt(r2);
				double inv3 = G * m[j] / (r2 * r);
				ax[i] += dx * inv3;
				ay[i] += dy * inv3;
				az[i] += dz * inv3;
			}
		for (int i = 0; i < N; i++) {
			vx[i] += ax[i] * dt;
			vy[i] += ay[i] * dt;
			vz[i] += az[i] * dt;
			px[i] += vx[i] * dt;
			py[i] += vy[i] * dt;
			pz[i] += vz[i] * dt;
		}
	}
	u64 h = 0x9e3779b97f4a7c15UL;
	for (int i = 0; i < N; i++) {
		u64 w[6] = { bits(px[i]), bits(py[i]), bits(pz[i]), bits(vx[i]), bits(vy[i]), bits(vz[i]) };
		for (int k = 0; k < 6; k++) {
			h ^= w[k];
			h *= 0x100000001b3UL;
			h ^= h >> 29;
		}
	}
	return h;
}

static void mix(u64* h, u64 word) {
	*h ^= word;
	*h *= 0x100000001b3UL;
	*h ^= *h >> 29;
}

// Emit "<label> <16 hex>\n" over the write syscall (no libc; a hand-rolled formatter).
static void emit(const char* label, u64 value) {
	char line[40];
	int p = 0;
	for (const char* s = label; *s; s++)
		line[p++] = *s;
	line[p++] = ' ';
	for (int shift = 60; shift >= 0; shift -= 4)
		line[p++] = "0123456789abcdef"[(value >> shift) & 0xf];
	line[p++] = '\n';
	sys_write(line, (u64)p);
}

int main(void) {
	emit("NBODY", nbodyDigest());

	// Fold the IIoDriver-seam syscalls: getrandom (entropy source) + clock_gettime (monotonic clock).
	// In the Sim2 gate both are deterministic per seed, so IODIGEST is double-run bit-identical.
	u64 io = 0xcbf29ce484222325UL;
	unsigned char randomBytes[64];
	if (sys_getrandom(randomBytes, sizeof randomBytes) == (i64)sizeof randomBytes)
		for (unsigned i = 0; i < sizeof randomBytes; i++)
			mix(&io, randomBytes[i]);
	u64 timespec[2] = { 0, 0 };
	if (sys_clock_gettime(timespec) == 0) {
		mix(&io, timespec[0]);
		mix(&io, timespec[1]);
	}
	emit("IODIGEST", io);
	return 0;
}

__attribute__((naked)) void _start(void) {
	asm volatile("call main\n li a7,94\n ecall\n");
}
