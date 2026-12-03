// Freestanding rv64g f64 determinism guest for the FlowRV harness. No libc; only the FlowRV ECALL
// ABI (a7=op, a0=arg): op 1 = report a 64-bit word, op 93 = exit. Exercises the FP instruction
// classes MuJoCo's integrator + libm lean on: add/sub/mul/div/sqrt, fused multiply-add, int<->fp
// conversions, compares/branches, and integer mul/div (M), over loads/stores to the arena.
typedef unsigned long u64;
typedef long i64;

#ifdef HOST
#include <stdio.h>
static inline void sys_report(u64 v) { printf(" %016lx", v); }
static inline void sys_exit(void) {}
#else
static inline void sys_report(u64 v) {
	register u64 a0 asm("a0") = v;
	register u64 a7 asm("a7") = 1;
	asm volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
}
static inline void sys_exit(void) {
	register u64 a7 asm("a7") = 93;
	asm volatile("ecall" : : "r"(a7) : "memory");
	for (;;) {
	}
}
#endif

static inline u64 bits(double d) {
	u64 u;
	__builtin_memcpy(&u, &d, 8);
	return u;
}

// A self-contained exp via range reduction + a short series — the same FP work shape as a libm call,
// so the interpreter runs real transcendental-style code (not a host ecall).
static double myexp(double x) {
	// reduce x = k*ln2 + r
	const double ln2 = 0.6931471805599453;
	double k = (double)(i64)(x / ln2 + (x < 0 ? -0.5 : 0.5));
	double r = x - k * ln2;
	double term = 1.0, sum = 1.0;
	for (int n = 1; n < 18; n++) {
		term *= r / (double)n;
		sum += term;
	}
	// scale by 2^k via integer exponent assembly
	i64 ki = (i64)k;
	double scale = 1.0;
	double base = (ki < 0) ? 0.5 : 2.0;
	i64 e = ki < 0 ? -ki : ki;
	for (i64 i = 0; i < e; i++)
		scale *= base;
	return sum * scale;
}

#define N 6
int main(void) {
	// Gravitational N-body leapfrog: heavy use of sqrt + div + fma over a non-trivial trajectory.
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
				double r = __builtin_sqrt(r2); // FSQRT.D
				double inv3 = G * m[j] / (r2 * r);
				ax[i] += dx * inv3; // FMADD-shaped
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
	// Mix every state word into a 64-bit rolling hash (order-sensitive), report 3 words.
	u64 h = 0x9e3779b97f4a7c15UL;
	for (int i = 0; i < N; i++) {
		u64 w[6] = { bits(px[i]), bits(py[i]), bits(pz[i]), bits(vx[i]), bits(vy[i]), bits(vz[i]) };
		for (int k = 0; k < 6; k++) {
			h ^= w[k];
			h *= 0x100000001b3UL; // 64-bit mul exercises M
			h ^= h >> 29;
		}
	}
	sys_report(h);
	sys_report(bits(px[0]));
	sys_report(bits(vz[N - 1]));
	return 0;
}

#ifndef HOST
__attribute__((naked)) void _start(void) {
	asm volatile("call main\n"
	             "li a7, 93\n"
	             "ecall\n");
}
#endif
