// mjc_world_guest.c - the DETERMINISTIC MuJoCo cube-world SERVER guest for the libnetphys compute gate.
//
// A normal static riscv64-linux binary (glibc + libstdc++ + libm compiled INTO the guest, no host
// ecalls for math) that loads the embedded cube+floor+gravity model, runs the real mj_step, and writes
// two digests to its stdout out-buffer (read back from the host's capturedStdout):
//   "MJC <hex>\n"      the qpos/qvel digest after N real mj_steps -- the cross-host golden value, seed-
//                      independent (the FENCE'd FlowRV interpreter preserves the exact f64 semantics).
//   "IODIGEST <hex>\n" folds getrandom (entropy) + clock_gettime (monotonic clock) through the Linux-
//                      syscall bridge, which routes both to the IIoDriver seam -- double-run stable.
// Built -march=rv64gc -mabi=lp64d -ffp-contract=off -fno-fast-math (no RVV); fixed 1000-step world.
#include <mujoco/mujoco.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/random.h>

extern const unsigned char cube_mjb[];
extern const unsigned int cube_mjb_len;

static unsigned long dbits(double value) {
	unsigned long word;
	memcpy(&word, &value, 8);
	return word;
}
static void mix(unsigned long *digest, unsigned long word) {
	*digest ^= word;
	*digest *= 0x100000001b3UL;
	*digest ^= *digest >> 29;
}

int main(void) {
	mjVFS vfs;
	mj_defaultVFS(&vfs);
	mj_addBufferVFS(&vfs, "cube.mjb", cube_mjb, (int)cube_mjb_len);
	mjModel *m = mj_loadModel("cube.mjb", &vfs);
	mj_deleteVFS(&vfs);
	if (!m) {
		printf("LOAD_FAIL\n");
		return 1;
	}
	mjData *d = mj_makeData(m);
	printf("nq=%d nv=%d nbody=%d\n", m->nq, m->nv, m->nbody);
	printf("z_before %.6f %.6f %.6f\n", d->qpos[2], d->qpos[9], d->qpos[16]);
	for (int i = 0; i < 1000; i++)
		mj_step(m, d);
	printf("z_after %.6f %.6f %.6f\n", d->qpos[2], d->qpos[9], d->qpos[16]);

	unsigned long h = 0x9e3779b97f4a7c15UL;
	for (int i = 0; i < m->nq; i++)
		mix(&h, dbits(d->qpos[i]));
	for (int i = 0; i < m->nv; i++)
		mix(&h, dbits(d->qvel[i]));
	printf("MJC %016lx\n", h);

	// Fold the IIoDriver-seam syscalls: both are deterministic per sim seed, so IODIGEST is double-run
	// bit-identical and the carved Linux-syscall bridge is exercised end to end.
	unsigned long io = 0xcbf29ce484222325UL;
	unsigned char randomBytes[64];
	if (getrandom(randomBytes, sizeof randomBytes, 0) == (long)sizeof randomBytes)
		for (unsigned i = 0; i < sizeof randomBytes; i++)
			mix(&io, randomBytes[i]);
	struct timespec now = { 0, 0 };
	if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
		mix(&io, (unsigned long)now.tv_sec);
		mix(&io, (unsigned long)now.tv_nsec);
	}
	printf("IODIGEST %016lx\n", io);
	return 0;
}
