// byte_smoke_guest.c — RFD66606-5014: smoke test for FlowRVStore's byte-key + referee guarded-commit
// ECALLs. Proves the host surface the netphys authority guest compiles against. Build:
//   clang --target=riscv64 -march=rv64i -nostdlib -static -fuse-ld=lld byte_smoke_guest.c -o byte_smoke_guest.elf
// Run via FlowRVStoreByteSmoke.toml (expectReport=0, guestElf=<this ELF>). report(0) == all checks pass.
typedef unsigned long u64;
typedef unsigned int u32;
typedef unsigned char u8;

static inline u64 ecall4(u64 op, u64 a0, u64 a1, u64 a2, u64 a3) {
	register u64 r0 asm("a0") = a0, r1 asm("a1") = a1, r2 asm("a2") = a2, r3 asm("a3") = a3, r7 asm("a7") = op;
	asm volatile("ecall" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r7) : "memory");
	return r0;
}
// authKey = [tag:1][BE32 zone][BE32 gid] (9 bytes), verbatim (no host prefix).
static void key9(u8* k, u8 tag, u32 z, u32 g) {
	k[0] = tag;
	k[1] = z >> 24;
	k[2] = z >> 16;
	k[3] = z >> 8;
	k[4] = z;
	k[5] = g >> 24;
	k[6] = g >> 16;
	k[7] = g >> 8;
	k[8] = g;
}

__attribute__((noreturn)) void _start(void) {
	u8 ok[9], got[8];
	int fail = 0;
	key9(ok, 4, 7, 5); // ownerKey: tag=4 (owner/controls), zone=7, gid=5

	// claim by 101 on an unowned cube -> committed (0)
	if (ecall4(32, (u64)ok, 9, 101, 0) != 0)
		fail |= 1;
	// owner reads back as BE32(101)
	u64 n = ecall4(31, (u64)ok, 9, (u64)got, 8);
	if (n != 4 || got[0] || got[1] || got[2] || got[3] != 101)
		fail |= 2;
	// a second claim by 202 -> DENIED (1): 101 holds it (the referee read the committed owner, not a stage)
	if (ecall4(32, (u64)ok, 9, 202, 0) != 1)
		fail |= 4;
	// keep (tick) by the owner 101 -> allowed (0)
	if (ecall4(32, (u64)ok, 9, 101, 1) != 0)
		fail |= 8;
	// release by a non-owner 202 -> DENIED (1)
	if (ecall4(32, (u64)ok, 9, 202, 2) != 1)
		fail |= 16;
	// release by the owner 101 -> committed (0); owner cleared
	if (ecall4(32, (u64)ok, 9, 101, 2) != 0)
		fail |= 32;
	// owner now absent -> get returns -1
	if (ecall4(31, (u64)ok, 9, (u64)got, 8) != (u64)-1)
		fail |= 64;

	ecall4(1, (u64)fail, 0, 0, 0); // report: 0 = all checks passed
	ecall4(93, (u64)fail, 0, 0, 0); // exit
	for (;;) {
	}
}
