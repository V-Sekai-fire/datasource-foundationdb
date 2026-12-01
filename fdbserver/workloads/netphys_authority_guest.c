// netphys_authority_guest.c — the FlowRV netphys REBAC authority guest (spike 5014).
//
// Freestanding RV64I ELF run by the FlowRVStore host actor under FDB's deterministic simulator. It
// drives grab/keep/release as REFEREE-GUARDED commits: the host enforces the REBAC authority check and
// OWNS the authority write (commitGuarded per MODE). The guest only stages non-authority writes (clock)
// and proposes the writer + MODE — it never writes the holds key itself. It tallies committed/denied/
// conflict and asserts the invariants (no cube held by two players => fork-count==0, OCC fired =>
// conflict>0), reporting 0 on pass / the first failing check on fail.
//
// Host ECALL ABI (op in a7; args a0..a3; return a0) — FlowRVStore contract (insim-h3-rebac a8f934607):
//   30 set(keyPtr,keyLen,valPtr,valLen)                     stage a non-authority write;        a0=0
//   31 get(keyPtr,keyLen,outPtr,outCap) -> a0               a0 = value length, or -1 if absent
//   32 commitGuarded(authKeyPtr,authKeyLen,writer,MODE)->a0 THE REFEREE: 0 committed /1 denied /2 conflict
//        MODE 0=claim  (allow if holder==0 || holder==writer; HOST sets authKey=writer)
//        MODE 1=keep   (allow if holder==writer;              no authKey change)
//        MODE 2=release(allow if holder==writer;              HOST clears authKey)
//    1 report(code)      93 exit(code)
// Keys/values are raw bytes in the guest arena, passed as (vaddr,len); keys verbatim (no host prefix).
//
// clang --target=riscv64 -march=rv64i -mabi=lp64 -nostdlib -static -fuse-ld=lld -O2
#include <stdint.h>

#define OP_SET 30
#define OP_GET 31
#define OP_COMMIT_GUARDED 32
#define OP_REPORT 1
#define OP_EXIT 93

static inline long ec(long op, long a0, long a1, long a2, long a3) {
  register long x7 __asm__("a7") = op;
  register long x0 __asm__("a0") = a0;
  register long x1 __asm__("a1") = a1;
  register long x2 __asm__("a2") = a2;
  register long x3 __asm__("a3") = a3;
  __asm__ volatile("ecall" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x7) : "memory");
  return x0;
}

/* --- the three primitives the shared core calls, lowered to ECALLs --- */
void prim_set(const uint8_t *k, int klen, const uint8_t *v, int vlen) {
  ec(OP_SET, (long)k, klen, (long)v, vlen);
}
int prim_get(const uint8_t *k, int klen, uint8_t *out, int outcap) {
  return (int)ec(OP_GET, (long)k, klen, (long)out, outcap);
}
int prim_commit_guarded(const uint8_t *ak, int aklen, uint32_t writer, int mode) {
  return (int)ec(OP_COMMIT_GUARDED, (long)ak, aklen, (long)writer, mode); /* writer=a2, MODE=a3 */
}

/* freestanding: clang may lower array/struct ops to these */
void *memcpy(void *d, const void *s, unsigned long n) {
  unsigned char *D = (unsigned char *)d; const unsigned char *S = (const unsigned char *)s;
  while (n--) *D++ = *S++; return d;
}
void *memset(void *d, int c, unsigned long n) {
  unsigned char *D = (unsigned char *)d; while (n--) *D++ = (unsigned char)c; return d;
}

#include "netphys_authority_core.h"

static netphys_tally t;

void _start(void) {
  int r = netphys_run(&t);
  ec(OP_REPORT, r, 0, 0, 0); /* 0 = pass (fork-free); else bitmask 1=fork 4=no-commit */
  ec(OP_EXIT, r, 0, 0, 0);
  for (;;) {} /* unreachable */
}
