// FlowRV MuJoCo spike guest: load an embedded cube .mjb, mj_makeData, run N mj_steps, stream a
// bit-digest of qpos/qvel out over the FlowRV ECALL ABI (a7=op; op 1 report, op 93 exit). No libc
// runtime: a bump allocator over a static BSS heap feeds MuJoCo's malloc; the arena never calls brk.
#include <mujoco/mujoco.h>

typedef unsigned long u64;
typedef unsigned int u32;

extern const unsigned char cube_mjb[];
extern const unsigned int cube_mjb_len;

static void sys_report(u64 v) {
	register u64 a0 asm("a0") = v;
	register u64 a7 asm("a7") = 1;
	asm volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
}
static void sys_exit(void) {
	register u64 a7 asm("a7") = 93;
	asm volatile("ecall" : : "r"(a7) : "memory");
	for (;;) {
	}
}
static u64 dbits(double d) {
	u64 u;
	__builtin_memcpy(&u, &d, 8);
	return u;
}

int main(void) {
	mjVFS vfs;
	mj_defaultVFS(&vfs);
	if (mj_addBufferVFS(&vfs, "cube.mjb", cube_mjb, (int)cube_mjb_len) != 0) {
		sys_report(0xDEAD0000UL);
		return 0;
	}
	mjModel* m = mj_loadModel("cube.mjb", &vfs);
	mj_deleteVFS(&vfs);
	if (!m) {
		sys_report(0xDEAD0001UL);
		return 0;
	}
	sys_report(0xA11CE000UL | (u64)m->nq); // marker + nq
	sys_report((u64)m->nv);
	mjData* d = mj_makeData(m);
	if (!d) {
		sys_report(0xDEAD0002UL);
		return 0;
	}
	sys_report(dbits(d->qpos[2])); // body0 z before
	sys_report(dbits(d->qpos[9])); // body1 z before
	for (int i = 0; i < 1000; i++)
		mj_step(m, d);
	sys_report(dbits(d->qpos[2])); // body0 z after
	sys_report(dbits(d->qpos[9])); // body1 z after
	u64 h = 0x9e3779b97f4a7c15UL;
	for (int i = 0; i < m->nq; i++) {
		h ^= dbits(d->qpos[i]);
		h *= 0x100000001b3UL;
		h ^= h >> 29;
	}
	for (int i = 0; i < m->nv; i++) {
		h ^= dbits(d->qvel[i]);
		h *= 0x100000001b3UL;
		h ^= h >> 29;
	}
	sys_report(h); // the determinism digest
	return 0;
}

// --- minimal freestanding runtime: bump allocator over a static heap + mem ops ----------------
#define HEAP_BYTES (48u * 1024u * 1024u)
static unsigned char g_heap[HEAP_BYTES];
static u64 g_off = 0;

static void* bump(u64 n) {
	g_off = (g_off + 15) & ~(u64)15;
	if (g_off + n > HEAP_BYTES)
		return 0;
	void* p = &g_heap[g_off];
	g_off += n;
	return p;
}
void* malloc(u64 n) { return bump(n); }
void free(void* p) { (void)p; }
void* calloc(u64 a, u64 b) {
	u64 n = a * b;
	unsigned char* p = (unsigned char*)bump(n);
	if (p)
		for (u64 i = 0; i < n; i++)
			p[i] = 0;
	return p;
}
void* realloc(void* p, u64 n) { // bump allocator: fresh block + copy up to n (old size unknown, copy n)
	(void)p;
	void* q = bump(n);
	if (q && p)
		__builtin_memcpy(q, p, n);
	return q;
}
void* memset(void* s, int c, u64 n) {
	unsigned char* p = (unsigned char*)s;
	while (n--)
		*p++ = (unsigned char)c;
	return s;
}
void* memcpy(void* d, const void* s, u64 n) {
	unsigned char* a = (unsigned char*)d;
	const unsigned char* b = (const unsigned char*)s;
	while (n--)
		*a++ = *b++;
	return d;
}
void* memmove(void* d, const void* s, u64 n) {
	unsigned char* a = (unsigned char*)d;
	const unsigned char* b = (const unsigned char*)s;
	if (a < b)
		while (n--)
			*a++ = *b++;
	else {
		a += n;
		b += n;
		while (n--)
			*--a = *--b;
	}
	return d;
}

__attribute__((naked)) void _start(void) {
	asm volatile("call main\n li a7,93\n ecall\n");
}
