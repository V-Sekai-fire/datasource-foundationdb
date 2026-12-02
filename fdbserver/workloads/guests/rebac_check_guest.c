// rebac_check_guest.c — RFD66606-5021: prove a REBAC check is a recursive query on the same engine.
// The host seeds, as DATA, the membership/subgroup/grant facts and the stored rules
//   member(U,G)   :- member(U,G2), subgroup(G2,G)   (transitive membership — the tuple-to-userset join)
//   can_read(U,O) :- member(U,G), grant(G,O)        (object access through a group grant)
// over a subgroup graph that is CYCLIC (admins -> staff -> everyone -> admins). This guest issues checks
// as queries and reports pass iff:
//   member("alice", ?)   derives exactly {admins, staff, everyone}  (transitivity; terminates on the cycle)
//   can_read("alice", ?)  contains "/secret"                        (ALLOW: alice reaches the granted group)
//   can_read("carol", ?)  excludes "/secret"                        (DENY negative control)
// Freestanding RV64I, same build as query_ctype_guest.c:
//   clang --target=riscv64 -march=rv64i -mabi=lp64 -nostdlib -static -fuse-ld=lld -O2 \
//     rebac_check_guest.c -o rebac_check_guest.elf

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

static int equals(const char* buffer, int length, const char* text, int textLength) {
	if (length != textLength)
		return 0;
	for (int i = 0; i < length; i++)
		if (buffer[i] != text[i])
			return 0;
	return 1;
}

static const char MEMBER[] = "member";
static const char CAN_READ[] = "can_read";
static const char ALICE[] = "alice";
static const char CAROL[] = "carol";
static const char ADMINS[] = "admins";
static const char STAFF[] = "staff";
static const char EVERYONE[] = "everyone";
static const char SECRET[] = "/secret";

void _start(void) {
	char buffer[64];
	int ok = 1;
	i64 length;

	// 1) Transitive membership over the cyclic subgroup graph: alice in exactly {admins, staff, everyone}.
	ecall(40, (u64)MEMBER, 6, (u64)ALICE, 5);
	int count = 0, sawAdmins = 0, sawStaff = 0, sawEveryone = 0;
	while ((length = ecall(41, (u64)buffer, sizeof buffer, 0, 0)) >= 0) {
		count++;
		if (equals(buffer, (int)length, ADMINS, 6))
			sawAdmins = 1;
		else if (equals(buffer, (int)length, STAFF, 5))
			sawStaff = 1;
		else if (equals(buffer, (int)length, EVERYONE, 8))
			sawEveryone = 1;
		else
			ok = 0; // an unexpected group means the closure or the dedup is wrong
	}
	if (!(count == 3 && sawAdmins && sawStaff && sawEveryone))
		ok = 0;

	// 2) ALLOW: alice can_read /secret (reaches everyone, which is granted /secret).
	ecall(40, (u64)CAN_READ, 8, (u64)ALICE, 5);
	int aliceReadsSecret = 0;
	while ((length = ecall(41, (u64)buffer, sizeof buffer, 0, 0)) >= 0)
		if (equals(buffer, (int)length, SECRET, 7))
			aliceReadsSecret = 1;
	if (!aliceReadsSecret)
		ok = 0;

	// 3) DENY (negative control): carol reaches no granted group, so /secret must not appear.
	ecall(40, (u64)CAN_READ, 8, (u64)CAROL, 5);
	int carolReadsSecret = 0;
	while ((length = ecall(41, (u64)buffer, sizeof buffer, 0, 0)) >= 0)
		if (equals(buffer, (int)length, SECRET, 7))
			carolReadsSecret = 1;
	if (carolReadsSecret)
		ok = 0;

	ecall(1, ok ? 1 : 0, 0, 0, 0); // report pass(1)/fail(0)
	ecall(93, 0, 0, 0, 0); // exit
	for (;;) {
	}
}
