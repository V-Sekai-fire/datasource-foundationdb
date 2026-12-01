// netphys_authority_core.h — shared scenario + invariant for the FlowRV netphys REBAC guest.
//
// Store-agnostic: the op patterns (which authKey, which MODE) and the 9-byte key encoding live here
// ONCE, over three primitives (prim_set / prim_get / prim_commit_guarded). The RISC-V guest backs them
// with ECALLs to the FlowRVStore host; the native mock backs them with an in-memory referee.
//
// THE REFEREE OWNS THE AUTHORITY KEY. commitGuarded tracked-reads the pre-existing holds key and does
// the authority write itself per MODE — the guest NEVER op30-sets holds. The guest stages only
// non-authority writes (clock) and proposes the writer + MODE; the host decides committed/denied/
// conflict and performs the holds mutation. Single holds-key authority (no owner/controls for now).
//
// Keys byte-identical to spec/Hidama/Authority.lean + spike/5014-netphys-rebac/netphys_gen.py:
//   authKey = [tag:1][BE u32 zone][BE u32 gid]  (9 bytes);  tags 9=holds, 4=owner, 5=clock.
//   authority values = BE u32 player (0 = unowned / server).
#ifndef NETPHYS_AUTHORITY_CORE_H
#define NETPHYS_AUTHORITY_CORE_H
#include <stdint.h>

#define TAG_HOLDS 9
#define TAG_OWNER 4   /* reserved (owner/controls); unused in the single-holds-key model */
#define TAG_CLOCK 5

enum { OP_GRAB = 1, OP_KEEP = 2, OP_RELEASE = 3 };        /* scenario actions */
enum { MODE_CLAIM = 0, MODE_KEEP = 1, MODE_RELEASE = 2 }; /* commitGuarded MODE (a3) */
enum { R_COMMITTED = 0, R_DENIED = 1, R_CONFLICT = 2 };   /* commitGuarded verdict (a0) */

/* Primitives — provided by the guest (ECALL) or the mock (in-memory). */
void prim_set(const uint8_t *k, int klen, const uint8_t *v, int vlen); /* non-authority writes only */
int  prim_get(const uint8_t *k, int klen, uint8_t *out, int outcap);   /* -> value len, or -1 absent */
int  prim_commit_guarded(const uint8_t *ak, int aklen, uint32_t writer, int mode); /* -> R_* */

/* scenario shape — hot (contested) cubes are gid < NHOT, hardcoded (no AOI query needed yet). */
#define NPLAYERS 16u
#define NZONES    4u
#define NCUBES   32u   /* per zone */
#define NHOT      2u   /* contested cubes per zone */
#define NSTEPS 4000u

typedef struct {
  uint32_t committed, denied, conflict, grabs, keeps, releases, forks;
} netphys_tally;

static inline void be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint32_t rd32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline void authkey(uint8_t *k9, uint8_t tag, uint32_t zone, uint32_t gid) {
  k9[0] = tag; be32(k9 + 1, zone); be32(k9 + 5, gid);
}
static inline uint32_t xs(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; *s = x; return x; }

/* current holds[zone,gid] holder (0 = none). Reading the authority key is allowed. */
static inline uint32_t rf_holder(uint32_t zone, uint32_t gid) {
  uint8_t k[9], v[4];
  authkey(k, TAG_HOLDS, zone, gid);
  int n = prim_get(k, 9, v, 4);
  return (n == 4) ? rd32(v) : 0u;
}

/* one authority action as a referee-guarded commit. The guest stages ONLY the clock (a non-authority
   write) and proposes (holdsKey, writer, MODE); the HOST tracked-reads holds and performs the holds
   mutation per MODE. The guest never writes holds itself. */
static uint64_t g_hlc = 1;
static inline int rf_commit(int op, uint32_t player, uint32_t zone, uint32_t gid) {
  uint8_t holds[9], clock[9], hlc[8];
  authkey(holds, TAG_HOLDS, zone, gid);
  int mode;
  if (op == OP_RELEASE) {
    mode = MODE_RELEASE; /* no staged writes */
  } else {
    authkey(clock, TAG_CLOCK, zone, gid);
    g_hlc++; for (int i = 0; i < 8; i++) hlc[i] = (uint8_t)(g_hlc >> (56 - (i << 3)));
    prim_set(clock, 9, hlc, 8); /* non-authority write only */
    mode = (op == OP_GRAB) ? MODE_CLAIM : MODE_KEEP;
  }
  return prim_commit_guarded(holds, 9, player, mode); /* referee owns the holds write */
}

/* Run the scenario; fill t; return 0 iff invariants hold:
   fork-count==0 (store never shows a cube held by two) AND conflict>0 (OCC fired) AND committed>0. */
static int netphys_run(netphys_tally *t) {
  static uint32_t shadow[NZONES][NCUBES]; /* client view of the committed holder, cross-checked vs store */
  for (uint32_t z = 0; z < NZONES; z++)
    for (uint32_t g = 0; g < NCUBES; g++) shadow[z][g] = 0;
  t->committed = t->denied = t->conflict = t->grabs = t->keeps = t->releases = t->forks = 0;
  uint32_t s = 0x9e3779b9u;
  for (uint32_t i = 0; i < NSTEPS; i++) {
    /* rv64i has no M extension and we link -nostdlib: no %, /, * — pow2 sizes, mask/shift only. */
    uint32_t player = 1u + (xs(&s) & (NPLAYERS - 1u)); /* 1..NPLAYERS; 0 reserved = server */
    uint32_t zone = xs(&s) & (NZONES - 1u);
    uint32_t r = xs(&s);
    uint32_t gid = (r & 1u) ? ((r >> 1) & (NHOT - 1u))      /* contested cube (gid < NHOT) */
                            : ((r >> 1) & (NCUBES - 1u));   /* any cube (lands contested too) */
    uint32_t amix = xs(&s) & 7u;
    int op = amix < 4u ? OP_GRAB : amix < 6u ? OP_KEEP : OP_RELEASE; /* claim 4/8, keep 2/8, release 2/8 */
    if (op == OP_GRAB) t->grabs++; else if (op == OP_KEEP) t->keeps++; else t->releases++;
    int res = rf_commit(op, player, zone, gid);
    if (res == R_COMMITTED) {
      t->committed++;
      if (op == OP_GRAB) {
        if (shadow[zone][gid] != 0 && shadow[zone][gid] != player) t->forks++; /* referee bug: never */
        shadow[zone][gid] = player;        /* claim: referee set holds = player */
      } else if (op == OP_RELEASE) {
        shadow[zone][gid] = 0;             /* release: referee cleared holds */
      } /* KEEP: holds unchanged (allowed only for the current holder) */
      /* the real fork detector: the store's holder must always equal the committed history. A single
         serializable holds key cannot show two holders, so this stays 0 — the thesis, structurally. */
      if (rf_holder(zone, gid) != shadow[zone][gid]) t->forks++;
    } else if (res == R_DENIED) {
      t->denied++;
    } else {
      t->conflict++; /* OCC not_committed: store unchanged, no shadow update — cannot fork */
    }
  }
  return (t->forks == 0 && t->conflict > 0 && t->committed > 0) ? 0 : 1;
}
#endif
