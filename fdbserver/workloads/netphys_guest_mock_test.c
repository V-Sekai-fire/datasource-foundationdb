// netphys_guest_mock_test.c — native proof of the netphys guest LOGIC against a mock referee.
//
// Runs the SAME shared core (netphys_authority_core.h) the RISC-V guest runs, but backs the three
// primitives with an in-memory referee that implements the host's commitGuarded MODE contract exactly:
//   holder = present ? BE-u32(holds value) : 0.  THE REFEREE OWNS THE HOLDS WRITE:
//     MODE claim   : allow if holder==0||holder==writer; on commit HOST sets holds=writer.
//     MODE keep    : allow if holder==writer;            no holds change.
//     MODE release : allow if holder==writer;            on commit HOST clears holds.
//   else DENIED. A deterministic OCC CONFLICT is injected on contested cubes so conflict-count>0 (the
//   real host generates these under concurrency; this double exercises the guest's three verdict paths).
//   The guest never stages the holds key — only clock — so staged writes contain no authority write.
//   Asserts fork-count==0 AND conflict>0 AND committed>0.
//
// cc -O2 -o netphys_guest_mock_test netphys_guest_mock_test.c && ./netphys_guest_mock_test
#include <stdint.h>
#include <stdio.h>

/* committed store: indexed (tag-slot, zone, gid). store_len<0 => absent. */
#define SLOTS 3 /* 0=holds(9) 1=owner(4) 2=clock(5) */
static int slot_of(uint8_t tag) { return tag == 9 ? 0 : tag == 4 ? 1 : 2; }
#include "netphys_authority_core.h"

static uint8_t  store_val[SLOTS][NZONES][NCUBES][8];
static int      store_len[SLOTS][NZONES][NCUBES]; /* -1 = absent */

/* staged non-authority writes; committed or discarded by commitGuarded. The holds key is NEVER staged
   (the referee owns it), so this only ever carries clock writes. */
typedef struct { int slot; uint32_t zone, gid; uint8_t val[8]; int len; } staged_t;
#define MAXSTAGE 8
static staged_t stage[MAXSTAGE];
static int nstage;

static void parse(const uint8_t *k, int klen, int *slot, uint32_t *z, uint32_t *g) {
  (void)klen; *slot = slot_of(k[0]); *z = rd32(k + 1); *g = rd32(k + 5);
}

void prim_set(const uint8_t *k, int klen, const uint8_t *v, int vlen) {
  int slot; uint32_t z, g; parse(k, klen, &slot, &z, &g);
  staged_t *s = &stage[nstage++];
  s->slot = slot; s->zone = z; s->gid = g; s->len = vlen;
  for (int i = 0; i < vlen && i < 8; i++) s->val[i] = v[i];
}
int prim_get(const uint8_t *k, int klen, uint8_t *out, int outcap) {
  int slot; uint32_t z, g; parse(k, klen, &slot, &z, &g);
  int n = store_len[slot][z][g];
  if (n < 0) return -1;
  for (int i = 0; i < n && i < outcap; i++) out[i] = store_val[slot][z][g][i];
  return n;
}

static void apply_stage(void) {
  for (int i = 0; i < nstage; i++) {
    staged_t *s = &stage[i];
    store_len[s->slot][s->zone][s->gid] = s->len ? s->len : -1;
    for (int j = 0; j < s->len; j++) store_val[s->slot][s->zone][s->gid][j] = s->val[j];
  }
  nstage = 0;
}

static long g_hotcommits; /* deterministic OCC conflict injection on contested cubes */
int prim_commit_guarded(const uint8_t *ak, int aklen, uint32_t writer, int mode) {
  int slot; uint32_t z, g; parse(ak, aklen, &slot, &z, &g); /* guard key is always holds (slot 0) */
  uint32_t holder = store_len[slot][z][g] == 4 ? rd32(store_val[slot][z][g]) : 0;
  int allowed = (mode == MODE_CLAIM) ? (holder == 0 || holder == writer) : (holder == writer);
  if (!allowed) { nstage = 0; return R_DENIED; }
  /* OCC: on a contested cube, every 5th otherwise-committable commit races a concurrent winner that
     committed first (not_committed). The real host generates these under concurrency; here it is a
     deterministic double so the guest's conflict path is exercised. */
  if (g < NHOT && (++g_hotcommits % 5) == 0) { nstage = 0; return R_CONFLICT; }
  apply_stage();                              /* commit the staged non-authority writes */
  if (mode == MODE_CLAIM) {                   /* referee owns the holds write */
    be32(store_val[0][z][g], writer); store_len[0][z][g] = 4;
  } else if (mode == MODE_RELEASE) {
    store_len[0][z][g] = -1;                  /* clear holds */
  } /* MODE_KEEP: holds unchanged */
  return R_COMMITTED;
}

int main(void) {
  for (int a = 0; a < SLOTS; a++) for (uint32_t z = 0; z < NZONES; z++)
    for (uint32_t g = 0; g < NCUBES; g++) store_len[a][z][g] = -1;
  netphys_tally t;
  int r = netphys_run(&t);
  printf("netphys mock: steps=%u grabs=%u keeps=%u releases=%u | committed=%u denied=%u conflict=%u | fork=%u -> %s\n",
         NSTEPS, t.grabs, t.keeps, t.releases, t.committed, t.denied, t.conflict, t.forks,
         r == 0 ? "PASS" : "FAIL");
  if (t.forks != 0)    { fprintf(stderr, "FAIL: fork-count != 0 (authority forked)\n"); return 1; }
  if (t.conflict == 0) { fprintf(stderr, "FAIL: conflict-count == 0 (OCC never exercised)\n"); return 1; }
  if (t.committed == 0){ fprintf(stderr, "FAIL: committed == 0 (nothing happened)\n"); return 1; }
  return r; /* 0 = all invariants held */
}
