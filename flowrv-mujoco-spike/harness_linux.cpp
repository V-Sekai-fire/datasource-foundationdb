// FlowRV harness variant that runs a NORMAL static riscv64-linux binary: same interpreter core
// (the verbatim FlowRVStore step/stepCompressed/stepOpFp .inc files) but the ECALL is dispatched as
// the Linux syscall subset glibc/libstdc++ need, plus a System V initial stack and a FENCE no-op.
// This is the "libriscv-style" shim shape: the host emulates syscalls rather than the guest going
// freestanding. Determinism-sensitive syscalls (getrandom, clock_gettime) return fixed bytes.
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cfenv>
#include <limits>
#include <vector>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <cstdio>
#include <string>
#pragma STDC FENV_ACCESS ON

struct FlowRV {
	enum StepR { OK, ECALL, HALT };
	std::vector<uint8_t> mem;
	uint64_t memBase = 0, entry = 0;
	int64_t x[32] = {};
	uint64_t fpr[32] = {};
	uint32_t fcsr = 0;
	uint64_t reservedAddr = 0;
	bool reservationValid = false;
	uint64_t pc = 0, report = 0, instrs = 0, ecalls = 0;
	bool faulted = false;
	uint64_t STACK_BYTES = 256ull * 1024 * 1024;

#include "_mem.inc"
#include "_fp.inc"
#include "_step.inc"
#include "_stepc.inc"

	// --- Linux syscall emulation state ---
	uint64_t brkCur = 0, brkBase = 0;     // program break region
	uint64_t mmapNext = 0, mmapEnd = 0;   // anonymous mmap bump region
	bool exited = false;
	int exitCode = 0;
	uint64_t unimpl = 0, lastUnimpl = 0;

	bool rd(uint64_t a, void* dst, uint64_t n) {
		if (!inArena(a, n))
			return false;
		std::memcpy(dst, mem.data() + (a - memBase), n);
		return true;
	}
	bool wr(uint64_t a, const void* src, uint64_t n) {
		if (!inArena(a, n))
			return false;
		std::memcpy(mem.data() + (a - memBase), src, n);
		return true;
	}

	int64_t syscall(uint64_t n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
		switch (n) {
		case 93: // exit
		case 94: // exit_group
			exited = true;
			exitCode = (int)a0;
			return 0;
		case 64: { // write(fd, buf, len)
			std::vector<char> b(a2);
			if (a2 && !rd(a1, b.data(), a2))
				return -14;
			if (a0 == 1 || a0 == 2)
				fwrite(b.data(), 1, a2, a0 == 2 ? stderr : stdout);
			return (int64_t)a2;
		}
		case 66: { // writev(fd, iov, cnt)
			int64_t total = 0;
			for (uint64_t i = 0; i < a2; i++) {
				uint64_t iov = a1 + i * 16, base, len;
				if (!rd(iov, &base, 8) || !rd(iov + 8, &len, 8))
					return -14;
				std::vector<char> b(len);
				if (len && rd(base, b.data(), len) && (a0 == 1 || a0 == 2))
					fwrite(b.data(), 1, len, a0 == 2 ? stderr : stdout);
				total += len;
			}
			return total;
		}
		case 214: { // brk(addr)
			if (a0 == 0)
				return (int64_t)brkCur;
			uint64_t want = a0;
			if (want >= brkBase && want <= mmapEnd) {
				brkCur = want;
				return (int64_t)brkCur;
			}
			return (int64_t)brkCur; // refuse growth past region; glibc falls back to mmap
		}
		case 222: { // mmap(addr,len,prot,flags,fd,off) -> anonymous bump
			uint64_t len = (a1 + 0xfff) & ~uint64_t(0xfff);
			if (mmapNext + len > mmapEnd)
				return -12; // ENOMEM
			uint64_t p = mmapNext;
			mmapNext += len;
			// MAP_ANONYMOUS zero-fills; arena is already zero, but be explicit for reused regions
			std::fill(mem.begin() + (p - memBase), mem.begin() + (p - memBase) + len, 0);
			return (int64_t)p;
		}
		case 215: // munmap
		case 226: // mprotect
		case 227: // msync
		case 233: // madvise
		case 25:  // fcntl (not really but harmless)
			return 0;
		case 96: // set_tid_address
			return 1;
		case 99:  // set_robust_list
		case 261: // prlimit64
		case 134: // rt_sigaction
		case 135: // rt_sigprocmask
		case 132: // sigaltstack
		case 131: // tgkill (ignore; shouldn't be hit)
			return 0;
		case 278: { // getrandom(buf, len, flags) -> DETERMINISTIC fill (fixed PRNG) for bit-stable runs
			uint64_t seed = 0x1234567890abcdefULL ^ a1;
			for (uint64_t i = 0; i < a1; i++) {
				seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
				uint8_t by = (uint8_t)(seed >> 33);
				if (!wr(a0 + i, &by, 1))
					return -14;
			}
			return (int64_t)a1;
		}
		case 113: // clock_gettime(clk, timespec) -> zero time (deterministic)
		case 403: { // clock_gettime64
			uint64_t ts[2] = { 0, 0 };
			wr(a1, ts, 16);
			return 0;
		}
		case 169: { // gettimeofday
			uint64_t tv[2] = { 0, 0 };
			wr(a0, tv, 16);
			return 0;
		}
		case 174: // getuid
		case 175: // geteuid
		case 176: // getgid
		case 177: // getegid
			return 0;
		case 172: // getpid
		case 178: // gettid
			return 1;
		case 160: { // uname -> fill a minimal utsname (6x65 bytes)
			char u[6 * 65];
			std::memset(u, 0, sizeof(u));
			std::strcpy(u + 0, "Linux");
			std::strcpy(u + 65, "flowrv");
			std::strcpy(u + 130, "6.0.0");
			wr(a0, u, sizeof(u));
			return 0;
		}
		case 29:  // ioctl -> ENOTTY
			return -25;
		case 56:  // openat -> ENOENT (no real files; mjb is the in-memory VFS)
		case 79:  // newfstatat
		case 80:  // fstat
		case 291: // statx
			return -2;
		case 57:  // close
		case 63:  // read (EOF)
			return 0;
		case 98:  // futex -> single-thread, pretend success
		case 124: // sched_yield
			return 0;
		case 258: // riscv_hwprobe -> unsupported, glibc falls back
			return -38;
		default:
			unimpl++;
			lastUnimpl = n;
			if (unimpl <= 12)
				fprintf(stderr, "[unimpl syscall %llu at pc=0x%llx]\n", (unsigned long long)n, (unsigned long long)pc);
			return -38; // ENOSYS
		}
	}

	// Build a System V initial stack: [argc][argv..][NULL][envp NULL][auxv..][AT_NULL] + AT_RANDOM bytes.
	void setupStack() {
		uint64_t top = memBase + mem.size() - 64;
		// 16 random bytes for AT_RANDOM (fixed -> deterministic)
		top -= 16;
		uint64_t atRandom = top;
		const uint8_t rnd[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
		wr(atRandom, rnd, 16);
		// argv[0] string
		const char* prog = "guest";
		top -= 8;
		uint64_t argvStr = top;
		wr(argvStr, prog, 6);
		// align down to 16
		top &= ~uint64_t(0xf);
		// auxv (pairs), pushed so that after argc/argv/envp it reads correctly; build an array then place
		struct Aux {
			uint64_t t, v;
		};
		Aux aux[] = {
			{ 6, 4096 },      // AT_PAGESZ
			{ 25, atRandom }, // AT_RANDOM
			{ 11, 0 },        // AT_UID
			{ 12, 0 },        // AT_EUID
			{ 13, 0 },        // AT_GID
			{ 14, 0 },        // AT_EGID
			{ 23, 0 },        // AT_SECURE
			{ 0, 0 },         // AT_NULL
		};
		// Layout from low to high at sp: argc, argv[0], NULL, envp NULL, auxv...
		uint64_t naux = sizeof(aux) / sizeof(aux[0]);
		uint64_t slots = 1 /*argc*/ + 1 /*argv0*/ + 1 /*argv NULL*/ + 1 /*envp NULL*/ + naux * 2;
		uint64_t sp = (top - slots * 8) & ~uint64_t(0xf);
		uint64_t p = sp;
		auto push = [&](uint64_t v) {
			wr(p, &v, 8);
			p += 8;
		};
		push(1);        // argc
		push(argvStr);  // argv[0]
		push(0);        // argv NULL
		push(0);        // envp NULL
		for (uint64_t i = 0; i < naux; i++) {
			push(aux[i].t);
			push(aux[i].v);
		}
		x[2] = (int64_t)sp;
	}

	bool run(uint64_t maxInstrs) {
		for (int i = 0; i < 32; i++)
			x[i] = 0;
		pc = entry;
		// brk region starts just above the loaded image; mmap region takes the upper half; stack at top.
		uint64_t imgEnd = ((memBase + /*hi-memBase already in mem minus STACK*/ (mem.size() - STACK_BYTES)) + 0xfff) &
		                  ~uint64_t(0xfff);
		brkBase = brkCur = imgEnd;
		mmapNext = imgEnd + (STACK_BYTES / 2);
		mmapEnd = memBase + mem.size() - (16 * 1024 * 1024); // leave 16MB for the stack
		mmapNext = (mmapNext + 0xfff) & ~uint64_t(0xfff);
		setupStack();
		while (instrs < maxInstrs && !exited) {
			// FENCE/FENCE.I are now handled inside the interpreter's own decode (op 0x0f), not here.
			StepR r = step();
			if (r == HALT) {
				faulted = true;
				fprintf(stderr, "TRAP at pc=0x%llx ins=0x%08x instrs=%llu\n", (unsigned long long)pc,
				        inArena(pc, 4) ? fetch(pc) : 0, (unsigned long long)instrs);
				return false;
			}
			if (r == ECALL) {
				ecalls++;
				int64_t ret = syscall((uint64_t)x[17], x[10], x[11], x[12], x[13], x[14], x[15]);
				x[10] = ret;
				pc += 4;
			}
		}
		return exited;
	}
};

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s guest.elf [arenaMiB] [maxInstrs]\n", argv[0]);
		return 2;
	}
	uint64_t arenaMiB = (argc > 2) ? strtoull(argv[2], nullptr, 10) : 256;
	uint64_t maxInstrs = (argc > 3) ? strtoull(argv[3], nullptr, 10) : (uint64_t)20000000000ULL;
	FlowRV vm;
	vm.STACK_BYTES = arenaMiB * 1024 * 1024;
	if (!vm.loadElf(argv[1])) {
		fprintf(stderr, "loadElf failed\n");
		return 3;
	}
	fprintf(stderr, "loaded entry=0x%llx base=0x%llx arena=%llu MiB\n", (unsigned long long)vm.entry,
	        (unsigned long long)vm.memBase, (unsigned long long)(vm.mem.size() >> 20));
	bool ok = vm.run(maxInstrs);
	fprintf(stderr, "done ok=%d exited=%d code=%d faulted=%d instrs=%llu ecalls=%llu unimpl=%llu(last=%llu)\n", ok,
	        vm.exited, vm.exitCode, vm.faulted, (unsigned long long)vm.instrs, (unsigned long long)vm.ecalls,
	        (unsigned long long)vm.unimpl, (unsigned long long)vm.lastUnimpl);
	return ok ? 0 : 1;
}
