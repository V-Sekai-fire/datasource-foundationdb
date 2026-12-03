// Standalone FlowRV harness: lifts the FlowRVStore.cpp interpreter (step/stepCompressed/stepOpFp +
// ELF loader + FP helpers) VERBATIM out of fdbserver, drops the FDB/coroutine storage ECALLs, and
// runs a guest ELF with only op 1 (report) and op 93 (exit). Determinism of the interpreter is
// therefore identical to the real workload for any guest that touches no storage ECALL.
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
	uint64_t STACK_BYTES = 256 * 1024; // set large before loadElf to reserve heap+stack above the image
	std::vector<uint64_t> reports; // op-1 values, in order (the guest streams its digest here)

#include "_mem.inc"
#include "_fp.inc"
#include "_step.inc"
#include "_stepc.inc"

	// Run until exit (op 93) or a trap. maxInstrs guards against a runaway guest.
	bool run(uint64_t maxInstrs) {
		for (int i = 0; i < 32; i++)
			x[i] = 0;
		pc = entry;
		x[2] = (int64_t)(memBase + mem.size() - 16); // sp at the 16-aligned arena top
		x[3] = (int64_t)(memBase + mem.size() / 2); // a plausible gp; guest crt may reset it
		while (instrs < maxInstrs) {
			StepR r = step();
			if (r == HALT) {
				faulted = true;
				return false;
			}
			if (r == ECALL) {
				ecalls++;
				uint64_t opn = (uint64_t)x[17], a0 = (uint64_t)x[10];
				if (opn == 1) { // report one 64-bit word
					report = a0;
					reports.push_back(a0);
				} else if (opn == 93) { // exit
					return true;
				}
				// any other ECALL: ignore (no storage in this harness), set a0=0
				else {
					x[10] = 0;
				}
				pc += 4;
			}
		}
		faulted = true; // ran out of instruction budget
		return false;
	}
};

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s guest.elf [arenaMiB] [maxInstrs]\n", argv[0]);
		return 2;
	}
	uint64_t arenaMiB = (argc > 2) ? strtoull(argv[2], nullptr, 10) : 64;
	uint64_t maxInstrs = (argc > 3) ? strtoull(argv[3], nullptr, 10) : (uint64_t)4000000000ULL;
	FlowRV vm;
	vm.STACK_BYTES = arenaMiB * 1024 * 1024; // reserve this much above the loaded image for stack+heap
	if (!vm.loadElf(argv[1])) {
		fprintf(stderr, "loadElf failed\n");
		return 3;
	}
	fprintf(stderr, "loaded entry=0x%llx base=0x%llx arena=%llu bytes\n",
	        (unsigned long long)vm.entry, (unsigned long long)vm.memBase, (unsigned long long)vm.mem.size());
	bool ok = vm.run(maxInstrs);
	fprintf(stderr, "halted ok=%d faulted=%d instrs=%llu ecalls=%llu pc=0x%llx\n",
	        ok, vm.faulted, (unsigned long long)vm.instrs, (unsigned long long)vm.ecalls, (unsigned long long)vm.pc);
	// Emit the report stream as the canonical digest line (hex), so a double-run diffs trivially.
	printf("REPORTS %zu:", vm.reports.size());
	for (uint64_t v : vm.reports)
		printf(" %016llx", (unsigned long long)v);
	printf("\n");
	return ok ? 0 : 1;
}
