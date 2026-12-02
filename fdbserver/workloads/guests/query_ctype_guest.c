// query_ctype_guest.c — RFD66606 Plan E Stage 1: prove the website's content-type logic is a QUERY into
// the logic language, not code. The host seeds the `mime` EDB facts and the stored rule
//   ctype(P,T) :- ext_of(P,E), mime(E,T)
// as data; this guest queries ctype("/index.html") and reports pass iff the engine derives "text/html"
// (ext_of → "html", mime("html") → "text/html"). Same freestanding RV64I build as the netphys guest:
//   clang --target=riscv64 -march=rv64i -mabi=lp64 -nostdlib -static -fuse-ld=lld -O2 \
//     query_ctype_guest.c -o query_ctype_guest.elf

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

static const char REL[]  = "ctype";
static const char ARG[]  = "/index.html";
static const char WANT[] = "text/html";

void _start(void) {
	char buf[64];
	ecall(40, (u64)REL, 5, (u64)ARG, 11);                // query ctype("/index.html")
	i64 n = ecall(41, (u64)buf, sizeof buf, 0, 0);       // next -> derived content-type length (expect 9)
	int ok = (n == 9);
	for (int i = 0; ok && i < 9; i++)
		if (buf[i] != WANT[i]) ok = 0;
	if (ecall(41, 0, 0, 0, 0) != -1) ok = 0;             // exactly one derivation
	ecall(1, ok ? 1 : 0, 0, 0, 0);                       // report pass(1)/fail(0)
	ecall(93, 0, 0, 0, 0);                               // exit
	for (;;) {}
}
