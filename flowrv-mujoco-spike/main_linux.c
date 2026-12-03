// Normal static riscv64-linux MuJoCo guest: load embedded cube .mjb, mj_makeData, N mj_steps, emit a
// digest of qpos/qvel to stdout. Built with the ordinary glibc crt + libstdc++ + libm; it runs on the
// FlowRV interpreter once the host emulates the Linux syscall subset glibc needs (the real shim shape).
#include <mujoco/mujoco.h>
#include <stdio.h>
#include <string.h>

extern const unsigned char cube_mjb[];
extern const unsigned int cube_mjb_len;

static unsigned long dbits(double d) {
	unsigned long u;
	memcpy(&u, &d, 8);
	return u;
}

int main(void) {
	mjVFS vfs;
	mj_defaultVFS(&vfs);
	mj_addBufferVFS(&vfs, "cube.mjb", cube_mjb, (int)cube_mjb_len);
	mjModel* m = mj_loadModel("cube.mjb", &vfs);
	mj_deleteVFS(&vfs);
	if (!m) {
		printf("LOAD_FAIL\n");
		return 1;
	}
	mjData* d = mj_makeData(m);
	printf("nq=%d nv=%d nbody=%d\n", m->nq, m->nv, m->nbody);
	printf("z_before %.6f %.6f %.6f\n", d->qpos[2], d->qpos[9], d->qpos[16]);
	for (int i = 0; i < 1000; i++)
		mj_step(m, d);
	printf("z_after %.6f %.6f %.6f\n", d->qpos[2], d->qpos[9], d->qpos[16]);
	unsigned long h = 0x9e3779b97f4a7c15UL;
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
	printf("DIGEST %016lx\n", h);
	return 0;
}
