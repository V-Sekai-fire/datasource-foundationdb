// float_smoke_guest.c — RFD66606 Stage 1 (MuJoCo-on-FlowRV): smoke test for the RV64F/D scalar
// floating-point path added to FlowRVStore::step(), implemented against the RISC-V unprivileged ISA
// (ext:f / ext:d), release 665815a, 2026-12-01. It runs a battery of f64 (and two f32) ops and checks
// each result's IEEE 754 binary64/binary32 bit pattern against values computed independently by a real
// RISC-V F/D implementation (qemu-riscv64). report(1) == every bit pattern matched. Build:
//   clang --target=riscv64 -march=rv64g -mabi=lp64d -nostdlib -nostartfiles -static -fuse-ld=lld \
//         -ffreestanding -O1 -o float_smoke_guest.elf float_smoke_guest.c
// Run via FlowRVStoreFloat.toml (expectReport=1, guestElf=<this ELF>).
typedef unsigned long u64;
typedef unsigned int u32;

static inline u64 ecall2(u64 op, u64 a0) {
	register u64 r0 asm("a0") = a0, r7 asm("a7") = op;
	asm volatile("ecall" : "+r"(r0) : "r"(r7) : "memory");
	return r0;
}

// Operands live in memory (volatile) so the compiler emits the real FP instructions instead of folding.
volatile double da = 1.5, db = 2.25, dc = 0.5, d2 = 2.0, d3 = 3.0, d100 = 100.0, dz = 0.0, dnb = -2.25,
                dna = -1.5;
volatile long li42 = 42, lin7 = -7;

// The op battery: fills r[] with result bit patterns. Identical to the qemu reference generator, so the
// interpreter must reproduce exactly these values.
static void fill(u64* r) {
	double a = da, b = db, c = dc, t;
	float ft;
	long l;
	asm volatile("fadd.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(b));
	r[0] = *(u64*)&t;
	asm volatile("fsub.d %0,%1,%2" : "=f"(t) : "f"(b), "f"(a));
	r[1] = *(u64*)&t;
	asm volatile("fmul.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(b));
	r[2] = *(u64*)&t;
	asm volatile("fdiv.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(b));
	r[3] = *(u64*)&t;
	{
		double x = d2;
		asm volatile("fsqrt.d %0,%1" : "=f"(t) : "f"(x));
		r[4] = *(u64*)&t;
	}
	asm volatile("fmadd.d %0,%1,%2,%3" : "=f"(t) : "f"(a), "f"(b), "f"(c));
	r[5] = *(u64*)&t;
	asm volatile("fmsub.d %0,%1,%2,%3" : "=f"(t) : "f"(a), "f"(b), "f"(c));
	r[6] = *(u64*)&t;
	asm volatile("fnmadd.d %0,%1,%2,%3" : "=f"(t) : "f"(a), "f"(b), "f"(c));
	r[7] = *(u64*)&t;
	asm volatile("fnmsub.d %0,%1,%2,%3" : "=f"(t) : "f"(a), "f"(b), "f"(c));
	r[8] = *(u64*)&t;
	asm volatile("fmin.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(b));
	r[9] = *(u64*)&t;
	asm volatile("fmax.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(b));
	r[10] = *(u64*)&t;
	{
		double y = dnb, z = dna;
		asm volatile("fsgnj.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(y));
		r[11] = *(u64*)&t;
		asm volatile("fsgnjn.d %0,%1,%2" : "=f"(t) : "f"(a), "f"(y));
		r[12] = *(u64*)&t;
		asm volatile("fsgnjx.d %0,%1,%2" : "=f"(t) : "f"(z), "f"(y));
		r[13] = *(u64*)&t;
	}
	{
		long v = li42;
		asm volatile("fcvt.d.l %0,%1" : "=f"(t) : "r"(v));
		r[14] = *(u64*)&t;
		v = lin7;
		asm volatile("fcvt.d.l %0,%1" : "=f"(t) : "r"(v));
		r[15] = *(u64*)&t;
	}
	{
		double x = d3;
		asm volatile("fcvt.l.d %0,%1" : "=r"(l) : "f"(x));
		r[16] = (u64)l;
		x = d100;
		asm volatile("fcvt.wu.d %0,%1" : "=r"(l) : "f"(x));
		r[17] = (u64)l;
	}
	asm volatile("fcvt.s.d %0,%1" : "=f"(ft) : "f"(a));
	r[18] = *(u32*)&ft;
	asm volatile("fcvt.d.s %0,%1" : "=f"(t) : "f"(ft));
	r[19] = *(u64*)&t;
	asm volatile("feq.d %0,%1,%2" : "=r"(l) : "f"(a), "f"(a));
	r[20] = (u64)l;
	asm volatile("feq.d %0,%1,%2" : "=r"(l) : "f"(a), "f"(b));
	r[21] = (u64)l;
	asm volatile("flt.d %0,%1,%2" : "=r"(l) : "f"(a), "f"(b));
	r[22] = (u64)l;
	asm volatile("fle.d %0,%1,%2" : "=r"(l) : "f"(b), "f"(a));
	r[23] = (u64)l;
	{
		double x = dna;
		asm volatile("fclass.d %0,%1" : "=r"(l) : "f"(x));
		r[24] = (u64)l;
		x = dz;
		asm volatile("fclass.d %0,%1" : "=r"(l) : "f"(x));
		r[25] = (u64)l;
	}
	asm volatile("fmv.x.d %0,%1" : "=r"(l) : "f"(a));
	r[26] = (u64)l;
	{
		float p = 1.5f, q = 2.25f;
		asm volatile("fadd.s %0,%1,%2" : "=f"(ft) : "f"(p), "f"(q));
		r[27] = *(u32*)&ft;
	}
}

#define N 28
// Expected IEEE bit patterns, computed by qemu-riscv64 (an independent RISC-V F/D implementation).
static const u64 expected[N] = {
	0x400e000000000000ull, 0x3fe8000000000000ull, 0x400b000000000000ull, 0x3fe5555555555555ull,
	0x3ff6a09e667f3bcdull, 0x400f000000000000ull, 0x4007000000000000ull, 0xc00f000000000000ull,
	0xc007000000000000ull, 0x3ff8000000000000ull, 0x4002000000000000ull, 0xbff8000000000000ull,
	0x3ff8000000000000ull, 0x3ff8000000000000ull, 0x4045000000000000ull, 0xc01c000000000000ull,
	0x0000000000000003ull, 0x0000000000000064ull, 0x000000003fc00000ull, 0x3ff8000000000000ull,
	0x0000000000000001ull, 0x0000000000000000ull, 0x0000000000000001ull, 0x0000000000000000ull,
	0x0000000000000002ull, 0x0000000000000010ull, 0x3ff8000000000000ull, 0x0000000040700000ull,
};

__attribute__((noreturn)) void _start(void) {
	u64 r[N];
	fill(r);
	int pass = 1;
	for (int i = 0; i < N; i++)
		if (r[i] != expected[i])
			pass = 0;
	ecall2(1, (u64)pass); // report: 1 = every bit pattern matched
	ecall2(93, 0); // exit
	for (;;) {
	}
}
