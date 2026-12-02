// query_smoke_guest.c — RFD66606 Plan E Stage 0: prove the relational query ABI on the FlowRV host.
// The host seeds the EDB relation `mime` (ext -> content-type); this guest issues ONE query
// (op 40) for ("mime","html"), drains the result (op 41), and reports pass iff it equals "text/html".
// No rule engine yet — Stage 0 proves the generic query/next ECALLs + a single host-resolved relation,
// deterministically under BUGGIFY. Build (freestanding RV64I, same as the netphys guest):
//   clang --target=riscv64 -march=rv64i -mabi=lp64 -nostdlib -static -fuse-ld=lld -O2 \
//     query_smoke_guest.c -o query_smoke_guest.elf
//
// ECALL ABI (shared with FlowRVStore): a7=op, args a0..a3, result in a0.
//   op 40 query(relPtr,relLen, argPtr,argLen)   op 41 next(outPtr,outCap)->len/-1
//   op 1  report(a0)                            op 93 exit

typedef unsigned long u64;
typedef long i64;

static i64 ecall(u64 op, u64 a0, u64 a1, u64 a2, u64 a3) {
	register u64 A7 asm("a7") = op;
	register u64 A0 asm("a0") = a0;
	register u64 A1 asm("a1") = a1;
	register u64 A2 asm("a2") = a2;
	register u64 A3 asm("a3") = a3;
	asm volatile("ecall" : "+r"(A0) : "r"(A7), "r"(A1), "r"(A2), "r"(A3) : "memory");
	return (i64)A0;
}

static const char REL[]  = "mime";
static const char ARG[]  = "html";
static const char WANT[] = "text/html";

void _start(void) {
	char buf[64];
	ecall(40, (u64)REL, 4, (u64)ARG, 4);                 // query("mime","html")
	i64 n = ecall(41, (u64)buf, sizeof buf, 0, 0);       // next -> result length (expect 9)
	int ok = (n == 9);
	for (int i = 0; ok && i < 9; i++)
		if (buf[i] != WANT[i]) ok = 0;
	i64 m = ecall(41, 0, 0, 0, 0);                        // the relation is a single fact: next is now drained
	if (m != -1) ok = 0;
	ecall(1, ok ? 1 : 0, 0, 0, 0);                        // report pass(1)/fail(0)
	ecall(93, 0, 0, 0, 0);                                // exit
	for (;;) {}
}
