// flowrv_differential.cpp -- FlowRV.h against the frozen reference interpreter (tools/FlowRVReference.h).
//
//   flowrv_differential corpus [cases]     random FP programs with fflags/frm/fcsr reads and writes, all rm
//   flowrv_differential guest <guest.elf>  the resident MuJoCo guest through a scripted page session
//   flowrv_differential control [cases]    the corpus with a planted fault (fflags lost per slice): must diverge
//   flowrv_differential fenv <guest.elf>   host fenv calls per 1000 guest instructions, at most 1
//
// Both interpreters must agree bit for bit after every slice: x, f, fcsr, pc and the instruction count.
// The host's FP environment is dirtied before every slice, as netphysd's own FP code dirties it.
#include "fdbserver/netphys/FlowRV.h"
#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/tools/FlowRVReference.h"

#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

// Interposed fenv entry points: they count the calls the interpreter makes while `g_countFenv` is set.
bool g_countFenv = false;
uint64_t g_fenvCalls = 0;

template <class Function>
Function nextSymbol(const char* p_name) {
	return reinterpret_cast<Function>(dlsym(RTLD_NEXT, p_name));
}

} // namespace

extern "C" int fesetround(int p_mode) {
	static auto real = nextSymbol<int (*)(int)>("fesetround");
	g_fenvCalls += g_countFenv;
	return real(p_mode);
}
extern "C" int feclearexcept(int p_flags) {
	static auto real = nextSymbol<int (*)(int)>("feclearexcept");
	g_fenvCalls += g_countFenv;
	return real(p_flags);
}
extern "C" int fetestexcept(int p_flags) {
	static auto real = nextSymbol<int (*)(int)>("fetestexcept");
	g_fenvCalls += g_countFenv;
	return real(p_flags);
}

namespace {

struct SeededInputOutput final : netphys::IIoDriver {
	uint64_t clock = 0, state;
	explicit SeededInputOutput(uint64_t p_seed) : state(p_seed ? p_seed : 1) {}
	uint64_t now_us() override { return clock += 1000; }
	void entropy_feed(const uint8_t*, size_t) override {}
	void random_fill(uint8_t* p_bytes, size_t p_count) override {
		for (size_t index = 0; index < p_count; index++)
			p_bytes[index] = (uint8_t)next();
	}
	uint64_t next() {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state;
	}
	size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override { return 0; }
	void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override {}
};

template <class Left, class Right>
bool sameState(Left const& p_left, Right const& p_right, const char* p_where) {
	bool same = p_left.pc == p_right.pc && p_left.instrs == p_right.instrs && p_left.fcsr == p_right.fcsr &&
	            std::memcmp(p_left.x, p_right.x, sizeof p_left.x) == 0 &&
	            std::memcmp(p_left.fpr, p_right.fpr, sizeof p_left.fpr) == 0;
	if (!same) {
		std::fprintf(stderr,
		             "DIVERGED at %s: pc %llx/%llx instrs %llu/%llu fcsr %x/%x\n",
		             p_where,
		             (unsigned long long)p_left.pc,
		             (unsigned long long)p_right.pc,
		             (unsigned long long)p_left.instrs,
		             (unsigned long long)p_right.instrs,
		             p_left.fcsr,
		             p_right.fcsr);
		for (int index = 0; index < 32; index++) {
			if (p_left.x[index] != p_right.x[index] || p_left.fpr[index] != p_right.fpr[index]) {
				std::fprintf(stderr,
				             "  x%d %llx/%llx f%d %llx/%llx\n",
				             index,
				             (unsigned long long)p_left.x[index],
				             (unsigned long long)p_right.x[index],
				             index,
				             (unsigned long long)p_left.fpr[index],
				             (unsigned long long)p_right.fpr[index]);
			}
		}
	}
	return same;
}

void dirtyHostEnvironment() { // what netphysd's own FP code leaves behind between slices
	std::feraiseexcept(FE_ALL_EXCEPT);
}

// ---- the random FP corpus ---------------------------------------------------------------------------
constexpr uint64_t CORPUS_BASE = 0x10000;
constexpr int PROGRAM_LENGTH = 48;
constexpr uint32_t ECALL = 0x00000073;
constexpr uint64_t SPECIAL_DOUBLES[] = {
	0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull, 0x8000000000000001ull, 0x000fffffffffffffull,
	0x0010000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x3fb999999999999aull, 0x3fd5555555555555ull,
	0x4006000000000000ull, 0xc006000000000000ull, 0x7fefffffffffffffull, 0xffefffffffffffffull, 0x7ff0000000000000ull,
	0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff0000000000001ull, 0xfff4000000000001ull, 0x43e0000000000000ull,
	0xc3e0000000000000ull, 0x41dfffffffc00000ull, 0x41efffffffe00000ull, 0x4340000000000001ull, 0x3ff8000000000000ull,
	0x4004000000000000ull, 0x3fe0000000000000ull, 0x4065f00000000000ull,
};
constexpr uint32_t SPECIAL_SINGLES[] = {
	0x00000000u, 0x80000000u, 0x00000001u, 0x807fffffu, 0x00800000u, 0x3f800000u, 0xbf800000u,
	0x3dcccccdu, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u,
	0xffa00001u, 0x4f000000u, 0xcf000000u, 0x5f000000u, 0x3fc00000u, 0x40200000u, 0x3f000000u,
};

uint64_t randomFloatRegister(SeededInputOutput& r_random) {
	switch (r_random.next() % 4) {
	case 0:
		return 0xffffffff00000000ull | SPECIAL_SINGLES[r_random.next() % std::size(SPECIAL_SINGLES)];
	case 1:
		return r_random.next(); // not NaN-boxed: reads as the canonical single NaN
	default:
		return SPECIAL_DOUBLES[r_random.next() % std::size(SPECIAL_DOUBLES)] ^ (r_random.next() % 3 == 0 ? 1 : 0);
	}
}

uint32_t randomInstruction(SeededInputOutput& r_random) {
	auto pick = [&](uint32_t p_count) { return (uint32_t)(r_random.next() % p_count); };
	constexpr uint32_t ROUNDING[] = { 0, 1, 2, 3, 4, 7, 7, 7, 0, 0 };
	uint32_t rm = ROUNDING[pick(std::size(ROUNDING))];
	uint32_t fd = pick(8), fs1 = pick(8), fs2 = pick(8), fs3 = pick(8);
	uint32_t integerDestination = 5 + pick(11); // x5..x15: never x17, which holds the tick hypercall number
	uint32_t integerSource = pick(16);
	uint32_t format = pick(2);
	auto opFp = [](uint32_t p_funct5, uint32_t p_format, uint32_t p_rs2, uint32_t p_rs1, uint32_t p_f3, uint32_t p_rd) {
		return (p_funct5 << 27) | (p_format << 25) | (p_rs2 << 20) | (p_rs1 << 15) | (p_f3 << 12) | (p_rd << 7) | 0x53;
	};
	switch (pick(14)) {
	case 0:
	case 1:
		return opFp(pick(4), format, fs2, fs1, rm, fd); // FADD / FSUB / FMUL / FDIV
	case 2:
		return opFp(0x0b, format, 0, fs1, rm, fd); // FSQRT
	case 3:
		return opFp(0x04, format, fs2, fs1, pick(3), fd); // FSGNJ / FSGNJN / FSGNJX
	case 4:
		return opFp(0x05, format, fs2, fs1, pick(2), fd); // FMIN / FMAX
	case 5:
		return opFp(0x08, format, format ? 0 : 1, fs1, rm, fd); // FCVT.D.S / FCVT.S.D
	case 6:
		return opFp(0x14, format, fs2, fs1, pick(3), integerDestination); // FLE / FLT / FEQ
	case 7:
		return opFp(0x18, format, pick(4), fs1, rm, integerDestination); // FCVT.W[U]/L[U] from a float
	case 8:
		return opFp(0x1a, format, pick(4), integerSource, rm, fd); // FCVT from an integer
	case 9:
		return opFp(0x1c, format, 0, fs1, pick(2), integerDestination); // FMV.X / FCLASS
	case 10:
		return opFp(0x1e, format, 0, integerSource, 0, fd); // FMV from an integer
	case 11: { // FMADD / FMSUB / FNMSUB / FNMADD
		constexpr uint32_t OPCODES[] = { 0x43, 0x47, 0x4b, 0x4f };
		return (fs3 << 27) | (format << 25) | (fs2 << 20) | (fs1 << 15) | (rm << 12) | (fd << 7) | OPCODES[pick(4)];
	}
	default: { // Zicsr on fflags / frm / fcsr: every read and write form, register and immediate sources
		constexpr uint32_t FUNCT3[] = { 1, 2, 3, 5, 6, 7 };
		uint32_t source = pick(2) ? integerSource : pick(32);
		return ((1 + pick(3)) << 20) | (source << 15) | (FUNCT3[pick(6)] << 12) | (integerDestination << 7) | 0x73;
	}
	}
}

template <class Machine>
void setUpCorpusMachine(Machine& r_machine, std::vector<uint32_t> const& p_program, SeededInputOutput p_values) {
	r_machine.memBase = CORPUS_BASE;
	r_machine.mem.assign(0x1000, 0);
	std::memcpy(r_machine.mem.data(), p_program.data(), p_program.size() * 4);
	r_machine.pc = CORPUS_BASE;
	r_machine.started = true;
	for (int index = 0; index < 32; index++) {
		r_machine.fpr[index] = randomFloatRegister(p_values);
		r_machine.x[index] = index == 0 ? 0 : (int64_t)(p_values.next() >> (p_values.next() % 64));
	}
	r_machine.x[17] = (int64_t)netphys::FlowRV::NETPHYS_TICK;
	r_machine.fcsr = (uint32_t)(p_values.next() & 0xff);
}

// One case: the same random program and register file through both interpreters, a slice per tick hypercall.
bool runCorpusCase(uint64_t p_seed, bool p_plantLostFlags) {
	SeededInputOutput random(p_seed * 0x9e3779b97f4a7c15ull + 1);
	std::vector<uint32_t> program;
	for (int index = 0; index < PROGRAM_LENGTH; index++) {
		program.push_back(randomInstruction(random));
		if (random.next() % 8 == 0)
			program.push_back(ECALL); // a slice boundary inside the program
	}
	program.push_back(ECALL);
	SeededInputOutput reference_io(p_seed), candidate_io(p_seed);
	netphys_reference::FlowRV reference;
	netphys::FlowRV candidate;
	setUpCorpusMachine(reference, program, random);
	setUpCorpusMachine(candidate, program, random);
	reference.io = &reference_io;
	candidate.io = &candidate_io;
	for (int slice = 0; reference.pc < CORPUS_BASE + program.size() * 4; slice++) {
		dirtyHostEnvironment();
		auto referenceOutcome = reference.runSlice(reference_io, 1000);
		dirtyHostEnvironment();
		auto candidateOutcome = candidate.runSlice(candidate_io, 1000);
		if (p_plantLostFlags)
			candidate.fcsr &= ~0x1fu;
		std::string where = "corpus case " + std::to_string(p_seed) + " slice " + std::to_string(slice);
		if ((int)referenceOutcome != (int)candidateOutcome || !sameState(reference, candidate, where.c_str()))
			return false;
		if (referenceOutcome != netphys_reference::FlowRV::R_TICK)
			break;
		reference.resumeTick(0);
		candidate.resumeTick(0);
	}
	return true;
}

int corpus(uint64_t p_cases, bool p_control) {
	uint64_t diverged = 0;
	for (uint64_t index = 0; index < p_cases; index++)
		diverged += !runCorpusCase(index, p_control);
	std::printf("flowrv_differential %s: %llu cases, %llu diverged\n",
	            p_control ? "control" : "corpus",
	            (unsigned long long)p_cases,
	            (unsigned long long)diverged);
	if (p_control)
		return diverged > 0 ? 0 : 1; // the planted fault must be caught
	return diverged == 0 ? 0 : 1;
}

// ---- the resident guest through a scripted session ---------------------------------------------------
constexpr uint32_t INPUT_MAGIC = 0x3149504Eu;
constexpr size_t OPERATION_BYTES = 64;
constexpr uint64_t SLICE_BUDGET = 8000000000ull;
constexpr uint64_t ARENA_HEADROOM = uint64_t(256) * 1024 * 1024;

// The committed ops after slice `p_slice`: cube 6 held along an arc, thrown, cube 1 thrown down its row
// into its neighbours, then a RESET, so contacts, sleep and wake all run.
std::vector<uint8_t> sessionInput(uint32_t p_slice) {
	std::vector<uint8_t> bytes(8, 0);
	auto add = [&](uint32_t p_code, uint32_t p_gid, std::initializer_list<double> p_parameters) {
		size_t offset = bytes.size();
		bytes.resize(offset + OPERATION_BYTES, 0);
		std::memcpy(&bytes[offset], &p_code, 4);
		std::memcpy(&bytes[offset + 4], &p_gid, 4);
		size_t index = 0;
		for (double parameter : p_parameters)
			std::memcpy(&bytes[offset + 8 + 8 * index++], &parameter, 8);
		uint32_t count;
		std::memcpy(&count, &bytes[4], 4);
		count++;
		std::memcpy(&bytes[4], &count, 4);
	};
	std::memcpy(&bytes[0], &INPUT_MAGIC, 4);
	if (p_slice >= 150 && p_slice < 270) {
		double progress = (p_slice - 150) / 119.0;
		add(0, 6, { -0.175 + 0.7 * progress, 0.1 + 0.3 * std::sin(M_PI * progress), 0.175, 1, 0, 0, 0 });
	} else if (p_slice == 270) {
		add(1, 6, { -3.0, 1.5, 0.0, 0.0, 0.0, 4.0 });
	} else if (p_slice == 299) {
		add(1, 1, { 4.0, 0.0, 0.0, 0.0, 0.0, 0.0 });
	} else if (p_slice == 450) {
		add(2, 0, { 16.0, 0.0 });
	}
	return bytes;
}

std::vector<uint8_t> readFile(const char* p_path) {
	std::ifstream file(p_path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)), {});
}

constexpr uint32_t SESSION_SLICES = 540;

int guest(const char* p_path) {
	std::vector<uint8_t> elf = readFile(p_path);
	SeededInputOutput reference_io(7), candidate_io(7);
	netphys_reference::FlowRV reference;
	netphys::FlowRV candidate;
	reference.STACK_BYTES = candidate.STACK_BYTES = ARENA_HEADROOM;
	if (!reference.loadElf(elf) || !candidate.loadElf(elf)) {
		std::fprintf(stderr, "flowrv_differential: cannot load %s\n", p_path);
		return 2;
	}
	reference.begin(reference_io);
	candidate.begin(candidate_io);
	for (uint32_t slice = 0; slice <= SESSION_SLICES; slice++) {
		dirtyHostEnvironment();
		auto referenceOutcome = reference.runSlice(reference_io, SLICE_BUDGET);
		dirtyHostEnvironment();
		auto candidateOutcome = candidate.runSlice(candidate_io, SLICE_BUDGET);
		std::string where = "guest slice " + std::to_string(slice);
		if ((int)referenceOutcome != (int)candidateOutcome || !sameState(reference, candidate, where.c_str()))
			return 1;
		if (referenceOutcome != netphys_reference::FlowRV::R_TICK) {
			std::fprintf(stderr, "flowrv_differential: the guest stopped at slice %u\n", slice);
			return 1;
		}
		std::vector<uint8_t> referenceOutput(reference.tickOutLen), candidateOutput(candidate.tickOutLen);
		reference.readGuest(reference.tickOutPtr, referenceOutput.data(), referenceOutput.size());
		candidate.readGuest(candidate.tickOutPtr, candidateOutput.data(), candidateOutput.size());
		if (referenceOutput != candidateOutput) {
			std::fprintf(stderr, "DIVERGED at guest slice %u: the pose buffers differ\n", slice);
			return 1;
		}
		std::vector<uint8_t> input = sessionInput(slice);
		reference.writeGuest(reference.tickInPtr, input.data(), input.size());
		candidate.writeGuest(candidate.tickInPtr, input.data(), input.size());
		reference.resumeTick((int64_t)input.size());
		candidate.resumeTick((int64_t)input.size());
	}
	std::printf("flowrv_differential guest: %u slices, %llu instructions, bit-identical (fcsr %02x)\n",
	            SESSION_SLICES + 1,
	            (unsigned long long)reference.instrs,
	            reference.fcsr);
	return 0;
}

// The fenv budget: a guest FP op must not cost host fenv calls when its rm is RNE.
int fenvBudget(const char* p_path) {
	std::vector<uint8_t> elf = readFile(p_path);
	SeededInputOutput io(7);
	netphys::FlowRV machine;
	machine.STACK_BYTES = ARENA_HEADROOM;
	if (!machine.loadElf(elf))
		return 2;
	machine.begin(io);
	g_countFenv = true;
	for (uint32_t slice = 0; slice <= 300; slice++) {
		if (machine.runSlice(io, SLICE_BUDGET) != netphys::FlowRV::R_TICK)
			return 1;
		std::vector<uint8_t> input = sessionInput(slice);
		machine.writeGuest(machine.tickInPtr, input.data(), input.size());
		machine.resumeTick((int64_t)input.size());
	}
	g_countFenv = false;
	double perThousand = 1000.0 * (double)g_fenvCalls / (double)machine.instrs;
	std::printf("flowrv_differential fenv: %llu host fenv calls over %llu guest instructions = %.3f per 1000 "
	            "(budget 1)\n",
	            (unsigned long long)g_fenvCalls,
	            (unsigned long long)machine.instrs,
	            perThousand);
	return perThousand <= 1.0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
	std::string mode = argc > 1 ? argv[1] : "";
	if (mode == "corpus" || mode == "control")
		return corpus(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 20000, mode == "control");
	if (mode == "guest" && argc > 2)
		return guest(argv[2]);
	if (mode == "fenv" && argc > 2)
		return fenvBudget(argv[2]);
	std::fprintf(stderr, "usage: flowrv_differential corpus|control [cases] | guest|fenv <guest.elf>\n");
	return 2;
}
