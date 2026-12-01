// netphys_authority_core.h — shared scenario + invariant for the FlowRV netphys REBAC guest.
//
// Store-agnostic: the op patterns (which authKeys, which guard) and the 9-byte key encoding live here
// ONCE, over three primitives (prim_set / prim_get / prim_commit_guarded). The RISC-V guest backs them
// with ECALLs to the FlowRVStore host; the native mock backs them with an in-memory referee. The host
// is the referee: commitGuarded enforces the REBAC authority check — the guest never self-checks.
//
// Keys byte-identical to spec/Hidama/Authority.lean + spike/5014-netphys-rebac/netphys_gen.py:
//   authKey = [tag:1][BE u32 zone][BE u32 gid]  (9 bytes);  tags 9=holds, 4=owner(=controls), 5=clock.
//   authority values = BE u32 player (0 = unowned / server).
#ifndef NETPHYS_AUTHORITY_CORE_H
#define NETPHYS_AUTHORITY_CORE_H
#include <stdint.h>

#define TAG_HOLDS 9
#define TAG_OWNER 4   /* = controls */
#define TAG_CLOCK 5

enum { OP_GRAB = 1, OP_TAKE = 2, OP_RELEASE = 3 };
enum { R_COMMITTED = 0, R_DENIED = 1, R_CONFLICT = 2 };  /* commitGuarded verdict (a0) */

/* Primitives — provided by the guest (ECALL) or the mock (in-memory). */
void prim_set(const uint8_t *k, int klen, const uint8_t *v, int vlen); /* vlen==0 => stage clear */
int  prim_get(const uint8_t *k, int klen, uint8_t *out, int outcap);   /* -> value len, or -1 absent */
int  prim_commit_guarded(const uint8_t *ak, int aklen, uint32_t writer); /* -> R_* */

/* scenario shape — hot (contested) cubes are gid < NHOT, hardcoded (no AOI query needed yet). */
#define NPLAYERS 16u
#define NZONES    4u
#define NCUBES   32u   /* per zone */
#define NHOT      2u   /* contested cubes per zone */
#define NSTEPS 4000u

typedef struct {
  uint32_t committed, denied, conflict, grabs, takes, releases, forks;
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

/* current holds[zone,gid] holder (0 = none). */
static inline uint32_t rf_holder(uint32_t zone, uint32_t gid) {
  uint8_t k[9], v[4];
  authkey(k, TAG_HOLDS, zone, gid);
  int n = prim_get(k, 9, v, 4);
  return (n == 4) ? rd32(v) : 0u;
}

/* one authority action as a referee-guarded commit: stage writes, then commitGuarded on the holds key.
   The HOST decides committed/denied/conflict — the guest only proposes. */
static uint64_t g_hlc = 1;
static inline int rf_commit(int op, uint32_t player, uint32_t zone, uint32_t gid) {
  uint8_t holds[9], owner[9], clock[9], val[4], hlc[8];
  authkey(holds, TAG_HOLDS, zone, gid);
  authkey(owner, TAG_OWNER, zone, gid);
  authkey(clock, TAG_CLOCK, zone, gid);
  be32(val, player);
  if (op == OP_GRAB) {
    prim_set(holds, 9, val, 4);
    prim_set(owner, 9, val, 4);
    g_hlc++; for (int i = 0; i < 8; i++) hlc[i] = (uint8_t)(g_hlc >> (56 - (i << 3)));
    prim_set(clock, 9, hlc, 8);
  } else if (op == OP_TAKE) {
    prim_set(owner, 9, val, 4);
  } else { /* OP_RELEASE */
    prim_set(holds, 9, (const uint8_t *)0, 0); /* clear */
  }
  return prim_commit_guarded(holds, 9, player); /* guard on the holder, always */
}

/* Run the scenario; fill t; return 0 iff invariants hold:
   fork-count==0 (store never shows a cube held by two) AND conflict>0 (OCC fired) AND committed>0. */
static int netphys_run(netphys_tally *t) {
  static uint32_t shadow[NZONES][NCUBES]; /* client view of the committed holder, cross-checked vs store */
  for (uint32_t z = 0; z < NZONES; z++)
    for (uint32_t g = 0; g < NCUBES; g++) shadow[z][g] = 0;
  t->committed = t->denied = t->conflict = t->grabs = t->takes = t->releases = t->forks = 0;
  uint32_t s = 0x9e3779b9u;
  for (uint32_t i = 0; i < NSTEPS; i++) {
    /* rv64i has no M extension and we link -nostdlib, so no %, /, * — all sizes are powers of two
       and we index with masks/shifts only. */
    uint32_t player = 1u + (xs(&s) & (NPLAYERS - 1u)); /* 1..NPLAYERS; 0 reserved = server */
    uint32_t zone = xs(&s) & (NZONES - 1u);
    uint32_t r = xs(&s);
    uint32_t gid = (r & 1u) ? ((r >> 1) & (NHOT - 1u))      /* contested cube (gid < NHOT) */
                            : ((r >> 1) & (NCUBES - 1u));   /* any cube (lands contested too) */
    uint32_t amix = xs(&s) & 7u;
    int op = amix < 5u ? OP_GRAB : amix < 7u ? OP_TAKE : OP_RELEASE; /* 5/8 grab, 2/8 take, 1/8 release */
    if (op == OP_GRAB) t->grabs++; else if (op == OP_TAKE) t->takes++; else t->releases++;
    int res = rf_commit(op, player, zone, gid);
    if (res == R_COMMITTED) {
      t->committed++;
      if (op == OP_GRAB) {
        if (shadow[zone][gid] != 0 && shadow[zone][gid] != player) t->forks++; /* must never happen */
        shadow[zone][gid] = player;
      } else if (op == OP_RELEASE) {
        shadow[zone][gid] = 0; /* a committed release clears holds (a no-op if it was already unheld) */
      } /* TAKE: owner/controls only, holder unchanged */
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
