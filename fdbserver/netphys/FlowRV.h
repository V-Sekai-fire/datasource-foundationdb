/*
 * FlowRV.h - Plan I: the FENCE'd RV64GC FlowRV interpreter, carved out of the fdbserver workload into
 * libnetphys. This is a MOVE, not a rewrite: the decode/execute core (step / stepCompressed / stepOpFp
 * and the FP, memory and ELF helpers) is verbatim from FlowRVStore.cpp @ the FENCE'd main (the de-risk
 * spike 5023 proved MuJoCo mj_step runs bit-identically on this exact core, 144.5M instructions, the
 * only missing opcode being the 0x0f FENCE now decoded here). Two deltas versus the workload:
 *   - it names NO flow / fdbclient / fdbserver-internal type (loadElf takes the asset-relation bytes,
 *     not an ifstream path); it is flow-free and compiles inside libnetphys.
 *   - the ECALL path is the Linux-syscall bridge (carve: harness_linux.cpp), the "libriscv-style" shim
 *     the real MuJoCo glibc guest needs, with the two determinism-sensitive syscalls -- clock_gettime
 *     and getrandom -- routed through the IIoDriver seam (seam B), NEVER hardcoded. In the Sim2 gate
 *     the driver's clock is the sim logical clock and its entropy is a seeded deterministicRandom(), so
 *     a run is fork-free and double-run bit-identical per seed; prod uses CLOCK_MONOTONIC + getrandom.
 *
 * The guest's fd-1/fd-2 writes are captured into `capturedStdout` -- the thin-Variant "pose/digest"
 * out-buffer the host reads back (mj_step(cmd) -> pose, in the de-risk's stdout-digest form). The guest
 * ELF itself is content-addressed data in the logical DB, folded out by a RelEngine query (see
 * NetphysCore::loadGuestElf); FlowRV only runs the bytes it is handed.
 */
#ifndef FDBSERVER_NETPHYS_FLOWRV_H
#define FDBSERVER_NETPHYS_FLOWRV_H
#pragma once

#include "fdbserver/netphys/IIoDriver.h"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

// The scalar float path honors the instruction/fcsr rounding mode via the host FP environment, so the
// compiler must not contract or reorder FP ops across the fesetround calls (carve: FlowRVStore.cpp:28).
#pragma STDC FENV_ACCESS ON

namespace netphys {

struct FlowRV {
	enum StepR { OK, ECALL, HALT };

	// ---- interpreter state (carve: FlowRVStore.cpp:35-46) ------------------------------------------
	std::vector<uint8_t> mem; // flat guest arena from memBase: PT_LOAD image, then stack/brk/mmap
	uint64_t memBase = 0, entry = 0;
	int64_t x[32] = {};
	uint64_t fpr[32] = {}; // RV64F/D: FLEN=64 raw bits, f32 NaN-boxed in the high 32
	uint32_t fcsr = 0;
	uint64_t reservedAddr = 0; // RV64A LR/SC reservation (single-hart)
	bool reservationValid = false;
	uint64_t pc = 0, instrs = 0;
	bool faulted = false;
	uint64_t STACK_BYTES = uint64_t(256) * 1024 * 1024; // arena headroom (stack + brk + mmap); world-sized

	// ---- Linux-syscall bridge state (carve: harness_linux.cpp) -------------------------------------
	IIoDriver* io = nullptr; // seam B: now_us / random_fill -- the only clock + entropy the bridge sees
	uint64_t brkCur = 0, brkBase = 0, mmapNext = 0, mmapEnd = 0;
	bool exited = false;
	int exitCode = 0;
	uint64_t ecalls = 0, unimpl = 0, lastUnimpl = 0;
	std::string capturedStdout; // the guest's fd-1 writes: the thin-Variant pose/digest out-buffer

	// ---- resident (per-tick) coupling: the NETPHYS_TICK hypercall suspend/resume state ---------------
	// The old batch guest runs once to exit via run(). The RESIDENT guest loops forever, issuing the
	// NETPHYS_TICK hypercall (a7 == NETPHYS_TICK) each tick; runSlice() SUSPENDS the interpreter there and
	// returns R_TICK so the host can read the guest's pose buffer, do its async FDB work, write the next
	// tick's committed ops, and resumeTick() back in. All VM state (mem, regs, pc) lives in `this`, so a
	// suspend is just returning from the loop -- no fork, no snapshot -- which is what keeps it
	// double-run bit-identical under BUGGIFY (the only nondeterminism is the fed op stream).
	static constexpr uint64_t NETPHYS_TICK = 1000; // a7 hypercall number (well above the Linux syscall range)
	enum RunR { R_TICK, R_EXIT, R_FAULT, R_BUDGET };
	uint64_t tickOutPtr = 0, tickOutLen = 0, tickInPtr = 0, tickInCap = 0; // the pending hypercall's args
	bool started = false;

	static uint64_t rd64(const std::vector<uint8_t>& b, size_t o) {
		uint64_t v = 0;
		for (int i = 0; i < 8; i++)
			v |= (uint64_t)b[o + i] << (8 * i);
		return v;
	}
	static uint16_t rd16(const std::vector<uint8_t>& b, size_t o) { return b[o] | (b[o + 1] << 8); }

	// Parse an ELF64 and map its PT_LOAD segments into a flat arena [memBase, memBase+size); set entry.
	// Carve: FlowRVStore.cpp:94-130 loadElf, verbatim except the source is the asset-relation bytes `b`
	// (the content-addressed guest ELF folded out of FDB) rather than an ifstream over a host path.
	bool loadElf(const std::vector<uint8_t>& b) {
		if (b.size() < 64 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' || b[4] != 2 /*ELF64*/)
			return false;
		entry = rd64(b, 24);
		uint64_t phoff = rd64(b, 32);
		uint16_t phentsize = rd16(b, 54), phnum = rd16(b, 56);
		uint64_t lo = UINT64_MAX, hi = 0;
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if (ph + 56 > b.size())
				return false;
			if ((rd64(b, ph) & 0xffffffffu) != 1 /*PT_LOAD*/)
				continue; // p_type is the low 4 bytes (p_flags the high)
			uint64_t vaddr = rd64(b, ph + 16), memsz = rd64(b, ph + 40);
			lo = std::min(lo, vaddr);
			hi = std::max(hi, vaddr + memsz);
		}
		if (lo == UINT64_MAX || hi <= lo)
			return false;
		memBase = lo & ~uint64_t(0xfff); // page-align the base down
		mem.assign((size_t)(hi - memBase) + STACK_BYTES, 0);
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if ((rd64(b, ph) & 0xffffffffu) != 1)
				continue;
			uint64_t off = rd64(b, ph + 8), vaddr = rd64(b, ph + 16), filesz = rd64(b, ph + 32);
			if (off + filesz > b.size() || (vaddr - memBase) + filesz > mem.size())
				return false;
			std::copy(b.begin() + off, b.begin() + off + filesz, mem.begin() + (vaddr - memBase));
		}
		return true;
	}

	bool inArena(uint64_t addr, uint64_t width) const {
		return addr >= memBase && (addr - memBase) + width <= mem.size();
	}
	uint32_t fetch(uint64_t a) const {
		if (!inArena(a, 4))
			return 0;
		uint64_t o = a - memBase;
		return mem[o] | (mem[o + 1] << 8) | (mem[o + 2] << 16) | (uint32_t(mem[o + 3]) << 24);
	}
	uint64_t memRead(uint64_t a, int bytes) const {
		uint64_t o = a - memBase, v = 0;
		for (int i = 0; i < bytes; i++)
			v |= (uint64_t)mem[o + i] << (8 * i);
		return v;
	}
	void memWrite(uint64_t a, int bytes, uint64_t v) {
		uint64_t o = a - memBase;
		for (int i = 0; i < bytes; i++)
			mem[o + i] = (uint8_t)(v >> (8 * i));
	}
	// ---- RV64F/D scalar floating point ---------------------------------------------------------------
	// Canonical NaNs and the NaN-box marker for a single (an f32 whose host f-reg upper 32 bits are all 1s).
	static constexpr uint64_t FP_SINGLE_BOX = 0xffffffff00000000ULL;
	static constexpr uint32_t FP_CANONICAL_NAN_32 = 0x7fc00000u;
	static constexpr uint64_t FP_CANONICAL_NAN_64 = 0x7ff8000000000000ULL;

	double readDouble(uint32_t reg) const {
		double value;
		uint64_t bits = fpr[reg];
		std::memcpy(&value, &bits, 8);
		return value;
	}
	void writeDouble(uint32_t reg, double value) { // every NaN arithmetic result is the canonical NaN
		uint64_t bits;
		std::memcpy(&bits, &value, 8);
		fpr[reg] = std::isnan(value) ? FP_CANONICAL_NAN_64 : bits;
	}
	// A non-NaN-boxed register reads as the canonical single NaN for single-precision ops (ISA nanboxing rule).
	uint32_t readSingleBits(uint32_t reg) const {
		uint64_t bits = fpr[reg];
		return ((bits & FP_SINGLE_BOX) == FP_SINGLE_BOX) ? (uint32_t)bits : FP_CANONICAL_NAN_32;
	}
	float readSingle(uint32_t reg) const {
		uint32_t bits = readSingleBits(reg);
		float value;
		std::memcpy(&value, &bits, 4);
		return value;
	}
	void writeSingleBits(uint32_t reg, uint32_t bits) { fpr[reg] = FP_SINGLE_BOX | bits; }
	void writeSingle(uint32_t reg, float value) {
		uint32_t bits;
		std::memcpy(&bits, &value, 4);
		writeSingleBits(reg, std::isnan(value) ? FP_CANONICAL_NAN_32 : bits);
	}

	// Map the instruction rm field (or fcsr.frm when rm == DYN 111) to a host rounding mode. RMM (ties to max
	// magnitude) has no host equivalent; nearest is the closest and the smoke guest only uses RNE.
	int hostRoundingMode(uint32_t rmField) const {
		uint32_t mode = (rmField == 7) ? ((fcsr >> 5) & 7) : rmField;
		switch (mode) {
		case 1:
			return FE_TOWARDZERO; // RTZ
		case 2:
			return FE_DOWNWARD; // RDN
		case 3:
			return FE_UPWARD; // RUP
		default:
			return FE_TONEAREST; // RNE (000) and RMM (100)
		}
	}
	// Lazy fflags: the host's sticky IEEE flags accumulate across guest FP ops and fold into fcsr only where
	// fcsr is observable (a Zicsr access, a guest syscall, a slice boundary), so an FP op costs no fenv call
	// unless its rm is not RNE. Exact because the host raises a flag outside a rounded op only where the
	// guest sets the same flag itself (signalling compares and sNaN tests set NV both ways).
	bool roundingSwitched = false;
	void beginRounded(uint32_t rmField) {
		int mode = hostRoundingMode(rmField);
		roundingSwitched = mode != FE_TONEAREST;
		if (roundingSwitched)
			std::fesetround(mode);
	}
	void endRounded() {
		if (roundingSwitched)
			std::fesetround(FE_TONEAREST);
	}
	void foldHostFlags() { // move the host's raised IEEE flags into fcsr.fflags and clear them
		int raised = std::fetestexcept(FE_ALL_EXCEPT);
		if (raised == 0)
			return;
		if (raised & FE_INEXACT)
			fcsr |= 0x01; // NX
		if (raised & FE_UNDERFLOW)
			fcsr |= 0x02; // UF
		if (raised & FE_OVERFLOW)
			fcsr |= 0x04; // OF
		if (raised & FE_DIVBYZERO)
			fcsr |= 0x08; // DZ
		if (raised & FE_INVALID)
			fcsr |= 0x10; // NV
		std::feclearexcept(FE_ALL_EXCEPT);
	}
	// Without -frounding-math the compiler treats FP ops as independent of the rounding mode and may move them
	// across fesetround. Passing operands and results through these barriers keeps each op inside its region.
	template <class T>
	static T pinned(T value) {
		asm volatile("" : "+x"(value)::"memory");
		return value;
	}
	// Host code between slices (and inside a syscall) raises flags of its own; the guest must never see them.
	static void discardHostFlags() { std::feclearexcept(FE_ALL_EXCEPT); }

	static uint64_t classifyDouble(double value) {
		uint64_t bits;
		std::memcpy(&bits, &value, 8);
		bool sign = (bits >> 63) != 0;
		uint64_t exp = (bits >> 52) & 0x7ff, frac = bits & 0xfffffffffffffULL;
		if (exp == 0x7ff)
			return frac == 0 ? (sign ? (1u << 0) : (1u << 7)) : ((frac >> 51) ? (1u << 9) : (1u << 8));
		if (exp == 0)
			return frac == 0 ? (sign ? (1u << 3) : (1u << 4)) : (sign ? (1u << 2) : (1u << 5));
		return sign ? (1u << 1) : (1u << 6);
	}
	static uint64_t classifySingle(uint32_t bits) {
		bool sign = (bits >> 31) != 0;
		uint32_t exp = (bits >> 23) & 0xff, frac = bits & 0x7fffff;
		if (exp == 0xff)
			return frac == 0 ? (sign ? (1u << 0) : (1u << 7)) : ((frac >> 22) ? (1u << 9) : (1u << 8));
		if (exp == 0)
			return frac == 0 ? (sign ? (1u << 3) : (1u << 4)) : (sign ? (1u << 2) : (1u << 5));
		return sign ? (1u << 1) : (1u << 6);
	}
	static bool isSignalingDouble(double value) {
		if (!std::isnan(value))
			return false;
		uint64_t bits;
		std::memcpy(&bits, &value, 8);
		return ((bits >> 51) & 1) == 0; // a NaN with the quiet bit clear
	}
	static bool isSignalingSingle(uint32_t bits) { return (bits & 0x7fffffff) > 0x7f800000 && ((bits >> 22) & 1) == 0; }

	// minimumNumber / maximumNumber (IEEE 754-2019): one NaN -> the other; both NaN -> canonical; -0 < +0; a
	// signaling-NaN input sets NV even when the result is a number.
	double minMaxDouble(double x, double y, bool isMax) {
		if (isSignalingDouble(x) || isSignalingDouble(y))
			fcsr |= 0x10;
		bool xn = std::isnan(x), yn = std::isnan(y);
		if (xn && yn)
			return std::numeric_limits<double>::quiet_NaN();
		if (xn)
			return y;
		if (yn)
			return x;
		if (x == 0.0 && y == 0.0)
			return std::signbit(x) ? (isMax ? y : x) : (isMax ? x : y);
		return isMax ? (x > y ? x : y) : (x < y ? x : y);
	}
	float minMaxSingle(float x, float y, bool isMax, uint32_t xBits, uint32_t yBits) {
		if (isSignalingSingle(xBits) || isSignalingSingle(yBits))
			fcsr |= 0x10;
		bool xn = std::isnan(x), yn = std::isnan(y);
		if (xn && yn)
			return std::numeric_limits<float>::quiet_NaN();
		if (xn)
			return y;
		if (yn)
			return x;
		if (x == 0.0f && y == 0.0f)
			return std::signbit(x) ? (isMax ? y : x) : (isMax ? x : y);
		return isMax ? (x > y ? x : y) : (x < y ? x : y);
	}

	// FCVT float->int: round per rm, then clip out-of-range/NaN to the saturated endpoint and set NV (ISA
	// table of valid-input domains). The 32-bit results are sign-extended to 64 bits, per FCVT.W[U].*.
	int64_t convertFloatToInt(double value, uint32_t rmField, bool isUnsigned, bool is64Bit) {
		if (std::isnan(value)) {
			fcsr |= 0x10;
			return isUnsigned ? (int64_t)-1 : (is64Bit ? INT64_MAX : (int64_t)INT32_MAX);
		}
		beginRounded(rmField);
		double rounded = pinned(std::nearbyint(pinned(value)));
		endRounded();
		double low = isUnsigned ? 0.0 : (is64Bit ? -9223372036854775808.0 : -2147483648.0);
		double high = isUnsigned ? (is64Bit ? 18446744073709551616.0 : 4294967296.0)
		                         : (is64Bit ? 9223372036854775808.0 : 2147483648.0);
		if (rounded < low) {
			fcsr |= 0x10;
			return isUnsigned ? 0 : (is64Bit ? INT64_MIN : (int64_t)(int32_t)INT32_MIN);
		}
		if (rounded >= high) {
			fcsr |= 0x10;
			return isUnsigned ? (int64_t)-1 : (is64Bit ? INT64_MAX : (int64_t)INT32_MAX);
		}
		if (isUnsigned) {
			uint64_t u = (uint64_t)rounded;
			return is64Bit ? (int64_t)u : (int64_t)(int32_t)(uint32_t)u;
		}
		int64_t s = (int64_t)rounded;
		return is64Bit ? s : (int64_t)(int32_t)s;
	}

	// OP-FP (opcode 0x53): all F/D arithmetic, convert, compare, sign-inject, classify and move ops.
	StepR stepOpFp(uint32_t ins, uint32_t rd, uint32_t f3, uint32_t rs1, uint32_t rs2, uint32_t f7) {
		uint32_t funct5 = f7 >> 2;
		bool isDouble = (f7 & 1) != 0; // fmt: 00 single, 01 double
		switch (funct5) {
		case 0x00: // FADD
		case 0x01: // FSUB
		case 0x02: // FMUL
		case 0x03: // FDIV
			beginRounded(f3);
			if (isDouble) {
				double x = pinned(readDouble(rs1)), y = pinned(readDouble(rs2));
				writeDouble(rd,
				            pinned(funct5 == 0x00   ? x + y
				                   : funct5 == 0x01 ? x - y
				                   : funct5 == 0x02 ? x * y
				                                    : x / y));
			} else {
				float x = pinned(readSingle(rs1)), y = pinned(readSingle(rs2));
				writeSingle(rd,
				            pinned(funct5 == 0x00   ? x + y
				                   : funct5 == 0x01 ? x - y
				                   : funct5 == 0x02 ? x * y
				                                    : x / y));
			}
			endRounded();
			break;
		case 0x0b: // FSQRT
			beginRounded(f3);
			if (isDouble)
				writeDouble(rd, pinned(std::sqrt(pinned(readDouble(rs1)))));
			else
				writeSingle(rd, pinned(std::sqrt(pinned(readSingle(rs1)))));
			endRounded();
			break;
		case 0x04: // FSGNJ / FSGNJN / FSGNJX: take all but the sign from rs1; no flags, no NaN canonicalization
			if (isDouble) {
				uint64_t src = fpr[rs1], sgn = fpr[rs2], mask = 0x8000000000000000ULL;
				uint64_t sign = f3 == 0 ? (sgn & mask) : f3 == 1 ? (~sgn & mask) : ((src ^ sgn) & mask);
				fpr[rd] = (src & ~mask) | sign;
			} else {
				uint32_t src = readSingleBits(rs1), sgn = readSingleBits(rs2), mask = 0x80000000u;
				uint32_t sign = f3 == 0 ? (sgn & mask) : f3 == 1 ? (~sgn & mask) : ((src ^ sgn) & mask);
				writeSingleBits(rd, (src & ~mask) | sign);
			}
			break;
		case 0x05: // FMIN (f3=0) / FMAX (f3=1)
			if (isDouble) {
				writeDouble(rd, minMaxDouble(readDouble(rs1), readDouble(rs2), f3 == 1));
			} else {
				writeSingle(
				    rd,
				    minMaxSingle(readSingle(rs1), readSingle(rs2), f3 == 1, readSingleBits(rs1), readSingleBits(rs2)));
			}
			break;
		case 0x08: // FCVT.S.D (fmt=0, narrows, rounds) / FCVT.D.S (fmt=1, widens, exact)
			beginRounded(f3);
			if (isDouble)
				writeDouble(rd, pinned((double)pinned(readSingle(rs1))));
			else
				writeSingle(rd, pinned((float)pinned(readDouble(rs1))));
			endRounded();
			break;
		case 0x14: { // FEQ (f3=2) / FLT (f3=1) / FLE (f3=0) -> integer rd
			bool unordered, result;
			if (isDouble) {
				double x = readDouble(rs1), y = readDouble(rs2);
				unordered = std::isnan(x) || std::isnan(y);
				if (f3 == 2) { // FEQ: quiet compare, NV only on a signaling NaN
					if (isSignalingDouble(x) || isSignalingDouble(y))
						fcsr |= 0x10;
					result = !unordered && x == y;
				} else { // FLT / FLE: signaling compares, NV on any NaN
					if (unordered)
						fcsr |= 0x10;
					result = !unordered && (f3 == 1 ? x < y : x <= y);
				}
			} else {
				float x = readSingle(rs1), y = readSingle(rs2);
				unordered = std::isnan(x) || std::isnan(y);
				if (f3 == 2) {
					if (isSignalingSingle(readSingleBits(rs1)) || isSignalingSingle(readSingleBits(rs2)))
						fcsr |= 0x10;
					result = !unordered && x == y;
				} else {
					if (unordered)
						fcsr |= 0x10;
					result = !unordered && (f3 == 1 ? x < y : x <= y);
				}
			}
			x[rd] = result ? 1 : 0;
		} break;
		case 0x18: { // FCVT.W/WU/L/LU from a float -> integer rd (rs2: bit0 unsigned, bit1 64-bit)
			double value = isDouble ? readDouble(rs1) : (double)readSingle(rs1);
			x[rd] = convertFloatToInt(value, f3, (rs2 & 1) != 0, (rs2 & 2) != 0);
		} break;
		case 0x1a: { // FCVT.S/D from an integer rs1 (rs2: bit0 unsigned, bit1 64-bit)
			bool isUnsigned = (rs2 & 1) != 0, is64Bit = (rs2 & 2) != 0;
			beginRounded(f3);
			int64_t source = x[rs1];
			asm volatile("" : "+r"(source)::"memory"); // the conversion reads it only after the mode switch
			if (isDouble) {
				writeDouble(rd,
				            pinned(is64Bit ? (isUnsigned ? (double)(uint64_t)source : (double)source)
				                           : (isUnsigned ? (double)(uint32_t)source : (double)(int32_t)source)));
			} else {
				writeSingle(rd,
				            pinned(is64Bit ? (isUnsigned ? (float)(uint64_t)source : (float)source)
				                           : (isUnsigned ? (float)(uint32_t)source : (float)(int32_t)source)));
			}
			endRounded();
		} break;
		case 0x1c: // FMV.X.W / FMV.X.D (f3=0) or FCLASS (f3=1) -> integer rd
			if (f3 == 1) {
				x[rd] =
				    isDouble ? (int64_t)classifyDouble(readDouble(rs1)) : (int64_t)classifySingle(readSingleBits(rs1));
			} else if (isDouble) {
				x[rd] = (int64_t)fpr[rs1]; // FMV.X.D: raw 64 bits
			} else {
				x[rd] = (int64_t)(int32_t)(uint32_t)fpr[rs1]; // FMV.X.W: low 32 bits, sign-extended
			}
			break;
		case 0x1e: // FMV.W.X / FMV.D.X: raw move from integer rs1, preserving non-canonical NaN payloads
			if (isDouble)
				fpr[rd] = (uint64_t)x[rs1];
			else
				writeSingleBits(rd, (uint32_t)x[rs1]);
			break;
		default:
			return HALT;
		}
		return OK;
	}
	StepR step() { // full RV64IMAC base decode (FlowRV 5010/5015) + RV64F/D scalar FP + load/store
		// RVC (compressed): a 16-bit parcel whenever the low two bits != 0b11. Decode + execute the expansion
		// (pc += 2); a full 32-bit instruction (low two bits == 0b11) falls through to the base decode below.
		uint32_t parcel = inArena(pc, 2) ? (uint32_t)memRead(pc, 2) : 0;
		if ((parcel & 3) != 3)
			return stepCompressed(parcel);
		uint32_t ins = fetch(pc);
		uint32_t op = ins & 0x7f, rd = (ins >> 7) & 0x1f, f3 = (ins >> 12) & 7;
		uint32_t rs1 = (ins >> 15) & 0x1f, rs2 = (ins >> 20) & 0x1f, f7 = (ins >> 25) & 0x7f;
		int64_t a = x[rs1], b = x[rs2];
		int64_t immI = (int64_t)((int32_t)ins) >> 20;
		int64_t immU = (int64_t)(int32_t)(ins & 0xfffff000);
		int64_t immS = ((int64_t)((int32_t)ins >> 25) << 5) | ((ins >> 7) & 0x1f);
		int64_t immB = (int64_t)((int32_t)((ins & 0x80000000)) >> 19) | ((ins >> 7) & 1) << 11 |
		               ((ins >> 25) & 0x3f) << 5 | ((ins >> 8) & 0xf) << 1;
		int64_t immJ = (int64_t)((int32_t)(ins & 0x80000000) >> 11) | (ins & 0xff000) | ((ins >> 9) & 0x800) |
		               ((ins >> 20) & 0x7fe);
		uint64_t next = pc + 4;
		switch (op) {
		case 0x37:
			x[rd] = immU;
			break;
		case 0x17:
			x[rd] = (int64_t)pc + immU;
			break;
		case 0x6f:
			x[rd] = pc + 4;
			next = pc + immJ;
			break;
		case 0x67: {
			uint64_t t = (a + immI) & ~1ULL;
			x[rd] = pc + 4;
			next = t;
		} break;
		case 0x63: {
			bool tk = false;
			switch (f3) {
			case 0:
				tk = (a == b);
				break;
			case 1:
				tk = (a != b);
				break;
			case 4:
				tk = (a < b);
				break;
			case 5:
				tk = (a >= b);
				break;
			case 6:
				tk = ((uint64_t)a < (uint64_t)b);
				break;
			case 7:
				tk = ((uint64_t)a >= (uint64_t)b);
				break;
			}
			if (tk)
				next = pc + immB;
		} break;
		case 0x03: {
			uint64_t ad = a + immI;
			int w = (f3 & 3) == 0 ? 1 : (f3 & 3) == 1 ? 2 : (f3 & 3) == 2 ? 4 : 8; // LB/LH/LW/LD + U variants
			if (!inArena(ad, w))
				return HALT;
			uint64_t v = memRead(ad, w);
			if (f3 < 4) {
				uint64_t s = 1ULL << (w * 8 - 1);
				x[rd] = (int64_t)((v ^ s) - s);
			} else {
				x[rd] = v;
			}
		} break; // f3>=4 = unsigned
		case 0x23: {
			uint64_t ad = a + immS;
			int w = f3 == 0 ? 1 : f3 == 1 ? 2 : f3 == 2 ? 4 : 8; // SB/SH/SW/SD
			if (!inArena(ad, w))
				return HALT;
			memWrite(ad, w, (uint64_t)b);
		} break;
		case 0x13:
			switch (f3) {
			case 0:
				x[rd] = a + immI;
				break;
			case 1:
				x[rd] = (int64_t)((uint64_t)a << (immI & 63));
				break;
			case 2:
				x[rd] = (a < immI);
				break;
			case 3:
				x[rd] = ((uint64_t)a < (uint64_t)immI);
				break;
			case 4:
				x[rd] = a ^ immI;
				break;
			case 5:
				x[rd] = ((ins >> 30) & 1) ? a >> (immI & 63) : (int64_t)((uint64_t)a >> (immI & 63));
				break;
			case 6:
				x[rd] = a | immI;
				break;
			case 7:
				x[rd] = a & immI;
				break;
			}
			break;
		case 0x1b:
			switch (f3) {
			case 0:
				x[rd] = (int32_t)(a + immI);
				break;
			case 1:
				x[rd] = (int32_t)((uint32_t)a << (immI & 31));
				break;
			case 5:
				x[rd] =
				    ((ins >> 30) & 1) ? (int32_t)((int32_t)a >> (immI & 31)) : (int32_t)((uint32_t)a >> (immI & 31));
				break;
			}
			break;
		case 0x33:
			if (f7 == 0x01) { // RV64M: MUL/MULH/MULHSU/MULHU/DIV/DIVU/REM/REMU
				switch (f3) {
				case 0: // MUL: low XLEN bits of the product
					x[rd] = (int64_t)((uint64_t)a * (uint64_t)b);
					break;
				case 1: // MULH: high bits, signed * signed
					x[rd] = (int64_t)(((__int128)a * (__int128)b) >> 64);
					break;
				case 2: // MULHSU: high bits, signed rs1 * unsigned rs2
					x[rd] = (int64_t)(((__int128)a * (__int128)(uint64_t)b) >> 64);
					break;
				case 3: // MULHU: high bits, unsigned * unsigned
					x[rd] =
					    (int64_t)(uint64_t)(((unsigned __int128)(uint64_t)a * (unsigned __int128)(uint64_t)b) >> 64);
					break;
				case 4: // DIV: /0 -> -1; INT_MIN/-1 overflow -> INT_MIN
					x[rd] = (b == 0) ? -1 : (a == INT64_MIN && b == -1) ? INT64_MIN : a / b;
					break;
				case 5: // DIVU: /0 -> all-ones
					x[rd] = (b == 0) ? (int64_t)UINT64_MAX : (int64_t)((uint64_t)a / (uint64_t)b);
					break;
				case 6: // REM: /0 -> dividend; INT_MIN/-1 overflow -> 0
					x[rd] = (b == 0) ? a : (a == INT64_MIN && b == -1) ? 0 : a % b;
					break;
				case 7: // REMU: /0 -> dividend
					x[rd] = (b == 0) ? a : (int64_t)((uint64_t)a % (uint64_t)b);
					break;
				}
				break;
			}
			switch (f3) {
			case 0:
				x[rd] = (f7 == 0x20) ? a - b : a + b;
				break;
			case 1:
				x[rd] = (int64_t)((uint64_t)a << (b & 63));
				break;
			case 2:
				x[rd] = (a < b);
				break;
			case 3:
				x[rd] = ((uint64_t)a < (uint64_t)b);
				break;
			case 4:
				x[rd] = a ^ b;
				break;
			case 5:
				x[rd] = (f7 == 0x20) ? a >> (b & 63) : (int64_t)((uint64_t)a >> (b & 63));
				break;
			case 6:
				x[rd] = a | b;
				break;
			case 7:
				x[rd] = a & b;
				break;
			}
			break;
		case 0x3b:
			if (f7 == 0x01) { // RV64M word ops: 32-bit result, sign-extended to 64
				int32_t aw = (int32_t)a, bw = (int32_t)b;
				uint32_t uaw = (uint32_t)a, ubw = (uint32_t)b;
				switch (f3) {
				case 0: // MULW
					x[rd] = (int32_t)(uaw * ubw);
					break;
				case 4: // DIVW: /0 -> -1; INT32_MIN/-1 -> INT32_MIN
					x[rd] = (bw == 0) ? -1 : (aw == INT32_MIN && bw == -1) ? (int64_t)INT32_MIN : (int32_t)(aw / bw);
					break;
				case 5: // DIVUW: /0 -> all-ones (sign-extends to -1)
					x[rd] = (ubw == 0) ? (int64_t)(int32_t)UINT32_MAX : (int32_t)(uaw / ubw);
					break;
				case 6: // REMW: /0 -> dividend; INT32_MIN/-1 -> 0
					x[rd] = (bw == 0) ? (int64_t)aw : (aw == INT32_MIN && bw == -1) ? 0 : (int32_t)(aw % bw);
					break;
				case 7: // REMUW: /0 -> dividend
					x[rd] = (ubw == 0) ? (int64_t)(int32_t)uaw : (int32_t)(uaw % ubw);
					break;
				}
				break;
			}
			switch (f3) {
			case 0:
				x[rd] = (int32_t)((f7 == 0x20) ? (uint32_t)a - (uint32_t)b : (uint32_t)a + (uint32_t)b);
				break;
			case 1:
				x[rd] = (int32_t)((uint32_t)a << (b & 31));
				break;
			case 5:
				x[rd] = (f7 == 0x20) ? (int32_t)((int32_t)a >> (b & 31)) : (int32_t)((uint32_t)a >> (b & 31));
				break;
			}
			break;
		case 0x2f: { // RV64A atomics: rs1 holds the address, rs2 the operand; f3 2=.W (4B,sx) 3=.D (8B)
			if (f3 != 2 && f3 != 3)
				return HALT;
			uint32_t funct5 = f7 >> 2;
			int w = (f3 == 2) ? 4 : 8;
			uint64_t ad = (uint64_t)a;
			if (!inArena(ad, w))
				return HALT;
			if (funct5 == 0x02) { // LR: load + record the reservation
				uint64_t v = memRead(ad, w);
				x[rd] = (w == 4) ? (int64_t)(int32_t)(uint32_t)v : (int64_t)v;
				reservedAddr = ad;
				reservationValid = true;
			} else if (funct5 == 0x03) { // SC: store iff still reserved, rd=0 success / 1 failure
				if (reservationValid && reservedAddr == ad) {
					memWrite(ad, w, (uint64_t)b);
					x[rd] = 0;
				} else {
					x[rd] = 1;
				}
				reservationValid = false;
			} else { // AMO: rd = mem; mem = op(mem, rs2) -- atomic by construction on a single hart
				uint64_t old = memRead(ad, w);
				uint64_t res = 0;
				switch (funct5) {
				case 0x01: // AMOSWAP
					res = (uint64_t)b;
					break;
				case 0x00: // AMOADD
					res = old + (uint64_t)b;
					break;
				case 0x04: // AMOXOR
					res = old ^ (uint64_t)b;
					break;
				case 0x0c: // AMOAND
					res = old & (uint64_t)b;
					break;
				case 0x08: // AMOOR
					res = old | (uint64_t)b;
					break;
				case 0x10: // AMOMIN (signed)
				case 0x14: // AMOMAX (signed)
				case 0x18: // AMOMINU (unsigned)
				case 0x1c: // AMOMAXU (unsigned)
					if (w == 4) {
						int32_t os = (int32_t)old, rs = (int32_t)(uint32_t)b;
						uint32_t ou = (uint32_t)old, ru = (uint32_t)b;
						res = (funct5 == 0x10)   ? (uint32_t)((os < rs) ? os : rs)
						      : (funct5 == 0x14) ? (uint32_t)((os > rs) ? os : rs)
						      : (funct5 == 0x18) ? ((ou < ru) ? ou : ru)
						                         : ((ou > ru) ? ou : ru);
					} else {
						int64_t os = (int64_t)old, rs = b;
						uint64_t ou = old, ru = (uint64_t)b;
						res = (funct5 == 0x10)   ? (uint64_t)((os < rs) ? os : rs)
						      : (funct5 == 0x14) ? (uint64_t)((os > rs) ? os : rs)
						      : (funct5 == 0x18) ? ((ou < ru) ? ou : ru)
						                         : ((ou > ru) ? ou : ru);
					}
					break;
				default:
					return HALT;
				}
				x[rd] = (w == 4) ? (int64_t)(int32_t)(uint32_t)old : (int64_t)old;
				memWrite(ad, w, res);
			}
		} break;
		case 0x07: { // FP load: FLW (f3=2, NaN-boxed) / FLD (f3=3)
			uint64_t ad = a + immI;
			int w = (f3 == 2) ? 4 : 8;
			if ((f3 != 2 && f3 != 3) || !inArena(ad, w))
				return HALT;
			if (w == 4)
				writeSingleBits(rd, (uint32_t)memRead(ad, 4));
			else
				fpr[rd] = memRead(ad, 8);
		} break;
		case 0x27: { // FP store: FSW (f3=2, low 32 bits) / FSD (f3=3)
			uint64_t ad = a + immS;
			int w = (f3 == 2) ? 4 : 8;
			if ((f3 != 2 && f3 != 3) || !inArena(ad, w))
				return HALT;
			memWrite(ad, w, (w == 4) ? (uint64_t)readSingleBits(rs2) : fpr[rs2]);
		} break;
		case 0x43: // FMADD
		case 0x47: // FMSUB
		case 0x4b: // FNMSUB
		case 0x4f: { // FNMADD: R4-type, fmt in bits 26:25, rs3 in bits 31:27, computed as one host fma
			uint32_t fmt = (ins >> 25) & 3, rs3 = (ins >> 27) & 0x1f;
			bool negateProduct = (op == 0x4b || op == 0x4f); // FNMSUB / FNMADD negate the product
			bool negateAddend = (op == 0x47 || op == 0x4f); // FMSUB / FNMADD subtract the addend
			beginRounded(f3);
			if (fmt == 1) {
				double m1 = pinned(readDouble(rs1)), m2 = pinned(readDouble(rs2)), ad = pinned(readDouble(rs3));
				writeDouble(rd, pinned(std::fma(negateProduct ? -m1 : m1, m2, negateAddend ? -ad : ad)));
			} else {
				float m1 = pinned(readSingle(rs1)), m2 = pinned(readSingle(rs2)), ad = pinned(readSingle(rs3));
				writeSingle(rd, pinned(std::fmaf(negateProduct ? -m1 : m1, m2, negateAddend ? -ad : ad)));
			}
			endRounded();
		} break;
		case 0x53: { // OP-FP: all scalar F/D arithmetic, convert, compare, sign-inject, classify and move
			StepR r = stepOpFp(ins, rd, f3, rs1, rs2, f7);
			if (r != OK)
				return r;
		} break;
		case 0x73: {
			if (f3 == 0)
				return ECALL; // ECALL / EBREAK -> host ABI
			// Zicsr, modeling only the F/D status registers: fflags (0x001), frm (0x002), fcsr (0x003).
			uint32_t csr = (ins >> 20) & 0xfff;
			foldHostFlags();
			uint64_t cur;
			if (csr == 0x001)
				cur = fcsr & 0x1f;
			else if (csr == 0x002)
				cur = (fcsr >> 5) & 7;
			else if (csr == 0x003)
				cur = fcsr & 0xff;
			else
				return HALT;
			uint64_t src = (f3 & 4) ? (uint64_t)rs1 : (uint64_t)x[rs1]; // immediate forms carry a 5-bit zimm
			uint64_t wr = (f3 & 3) == 1 ? src : (f3 & 3) == 2 ? (cur | src) : (cur & ~src);
			if ((f3 & 3) == 1 || src != 0) { // CSRRS/C with a zero source is a pure read
				if (csr == 0x001)
					fcsr = (fcsr & ~0x1fu) | (uint32_t)(wr & 0x1f);
				else if (csr == 0x002)
					fcsr = (fcsr & ~0xe0u) | (uint32_t)((wr & 7) << 5);
				else
					fcsr = (uint32_t)(wr & 0xff);
			}
			if (rd != 0)
				x[rd] = (int64_t)cur;
		} break;
		case 0x0f: // MISC-MEM: FENCE (f3=0, incl. the PAUSE hint) / FENCE.I (f3=1, ext:zifencei). Both are
		           // architectural no-ops for THIS interpreter, and no-op is CONFORMING here -- not a shortcut:
		           //  - FENCE orders the issuing hart's memory accesses only as observed by OTHER harts (and I/O).
		           //    This interpreter is the N=1 case: one in-order hart (a single x[]/pc/fpr, one serial
		           //    step() loop; no hart array, no mhartid, no host/guest threads, no store buffer -- memWrite
		           //    commits to the arena in program order). With nothing to reorder and no second hart to
		           //    order against, FENCE has no observable effect, and that N=1 determinism is what the
		           //    double-run digests check. This is NOT "no SMP ever": the multi-hart FlowRV model (being
		           //    formalized in Lean4, single-hart = its N=1 restriction) gives FENCE real cross-hart
		           //    ordering semantics -- then this case becomes a genuine barrier and must stop being a no-op.
		           //  - FENCE.I needs no action because there is no decoded/translated-instruction cache: step()
		           //    re-fetches and re-decodes from the arena every instruction, so self-modifying guest code
		           //    (glibc/newlib) is seen immediately; a JIT would have to flush here, but there is none.
		           // Per the ratified unprivileged ISA (ch. "Memory Ordering" / Zifencei). Other f3: reserved.
			if (f3 != 0 && f3 != 1)
				return HALT;
			break;
		default:
			return HALT;
		}
		pc = next;
		x[0] = 0;
		instrs++;
		return OK;
	}
	// RVC (16-bit) decode: expand one compressed parcel and execute it, advancing pc += 2 (jumps/branches set
	// their own target). Quadrants are bits[1:0]; funct3 is bits[15:13]; x8..x15 are the 3-bit "prime" regs.
	// This is the RV64 set (C.ADDIW replaces RV32's C.JAL) plus the ext:d[] compressed double load/stores
	// (C.FLD/C.FSD/C.FLDSP/C.FSDSP); the all-zero parcel and reserved encodings trap.
	StepR stepCompressed(uint32_t c) {
		if (c == 0)
			return HALT; // defined illegal instruction
		uint64_t next = pc + 2;
		uint32_t quadrant = c & 3, funct3 = (c >> 13) & 7;
		uint32_t rdFull = (c >> 7) & 0x1f, rs2Full = (c >> 2) & 0x1f;
		uint32_t rsPrimeHi = ((c >> 7) & 7) + 8; // rs1'/rd' (bits 9:7) -> x8..x15
		uint32_t rsPrimeLo = ((c >> 2) & 7) + 8; // rs2'/rd' (bits 4:2) -> x8..x15
		int32_t imm6 = (int32_t)((c >> 2) & 0x1f) | ((c & 0x1000) ? ~0x1f : 0); // sign-extended CI 6-bit
		if (quadrant == 0) {
			switch (funct3) {
			case 0: { // C.ADDI4SPN: rd' = sp + nonzero scaled immediate
				uint32_t imm =
				    (((c >> 11) & 3) << 4) | (((c >> 7) & 0xf) << 6) | (((c >> 6) & 1) << 2) | (((c >> 5) & 1) << 3);
				if (imm == 0)
					return HALT; // reserved
				x[rsPrimeLo] = x[2] + imm;
			} break;
			case 1: { // C.FLD (RV64DC): double load into fd', base rs1'
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 5) & 3) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 8))
					return HALT;
				fpr[rsPrimeLo] = memRead(ad, 8);
			} break;
			case 2: { // C.LW
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 6) & 1) << 2) | (((c >> 5) & 1) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 4))
					return HALT;
				x[rsPrimeLo] = (int64_t)(int32_t)(uint32_t)memRead(ad, 4);
			} break;
			case 3: { // C.LD
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 5) & 3) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 8))
					return HALT;
				x[rsPrimeLo] = (int64_t)memRead(ad, 8);
			} break;
			case 5: { // C.FSD (RV64DC): double store from fs2', base rs1'
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 5) & 3) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 8))
					return HALT;
				memWrite(ad, 8, fpr[rsPrimeLo]);
			} break;
			case 6: { // C.SW
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 6) & 1) << 2) | (((c >> 5) & 1) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 4))
					return HALT;
				memWrite(ad, 4, (uint64_t)x[rsPrimeLo]);
			} break;
			case 7: { // C.SD
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 5) & 3) << 6);
				uint64_t ad = (uint64_t)x[rsPrimeHi] + imm;
				if (!inArena(ad, 8))
					return HALT;
				memWrite(ad, 8, (uint64_t)x[rsPrimeLo]);
			} break;
			default:
				return HALT; // reserved
			}
		} else if (quadrant == 1) {
			switch (funct3) {
			case 0: // C.ADDI (rd==0,imm==0 is C.NOP)
				if (rdFull != 0)
					x[rdFull] = x[rdFull] + imm6;
				break;
			case 1: // C.ADDIW (RV64; replaces RV32 C.JAL)
				if (rdFull != 0)
					x[rdFull] = (int32_t)((int32_t)x[rdFull] + imm6);
				break;
			case 2: // C.LI
				if (rdFull != 0)
					x[rdFull] = imm6;
				break;
			case 3: // C.LUI / C.ADDI16SP
				if (rdFull == 2) { // C.ADDI16SP: sp += nonzero scaled immediate
					int32_t imm = (((c >> 12) & 1) << 9) | (((c >> 6) & 1) << 4) | (((c >> 5) & 1) << 6) |
					              (((c >> 3) & 3) << 7) | (((c >> 2) & 1) << 5);
					if (imm & 0x200)
						imm |= 0xfffffc00; // sign-extend bit 9
					x[2] = x[2] + imm;
				} else if (rdFull != 0) { // C.LUI
					int32_t imm = (int32_t)(((c >> 2) & 0x1f) << 12);
					if (c & 0x1000)
						imm |= 0xfffe0000; // sign-extend bit 17
					x[rdFull] = imm;
				}
				break;
			case 4: { // MISC-ALU: C.SRLI/C.SRAI/C.ANDI and the register-register group
				uint32_t sel = (c >> 10) & 3;
				if (sel == 0) { // C.SRLI (logical, RV64 6-bit shamt)
					x[rsPrimeHi] = (int64_t)((uint64_t)x[rsPrimeHi] >> ((((c >> 12) & 1) << 5) | ((c >> 2) & 0x1f)));
				} else if (sel == 1) { // C.SRAI (arithmetic)
					x[rsPrimeHi] = x[rsPrimeHi] >> ((((c >> 12) & 1) << 5) | ((c >> 2) & 0x1f));
				} else if (sel == 2) { // C.ANDI
					x[rsPrimeHi] = x[rsPrimeHi] & imm6;
				} else { // register-register: bit12 picks the word vs full-width group
					int64_t rhs = x[rsPrimeLo];
					if (((c >> 12) & 1) == 0) {
						switch ((c >> 5) & 3) {
						case 0: // C.SUB
							x[rsPrimeHi] = x[rsPrimeHi] - rhs;
							break;
						case 1: // C.XOR
							x[rsPrimeHi] = x[rsPrimeHi] ^ rhs;
							break;
						case 2: // C.OR
							x[rsPrimeHi] = x[rsPrimeHi] | rhs;
							break;
						case 3: // C.AND
							x[rsPrimeHi] = x[rsPrimeHi] & rhs;
							break;
						}
					} else {
						switch ((c >> 5) & 3) {
						case 0: // C.SUBW
							x[rsPrimeHi] = (int32_t)((uint32_t)x[rsPrimeHi] - (uint32_t)rhs);
							break;
						case 1: // C.ADDW
							x[rsPrimeHi] = (int32_t)((uint32_t)x[rsPrimeHi] + (uint32_t)rhs);
							break;
						default:
							return HALT; // reserved
						}
					}
				}
			} break;
			case 5: { // C.J
				int32_t off = (((c >> 12) & 1) << 11) | (((c >> 8) & 1) << 10) | (((c >> 9) & 3) << 8) |
				              (((c >> 6) & 1) << 7) | (((c >> 7) & 1) << 6) | (((c >> 2) & 1) << 5) |
				              (((c >> 11) & 1) << 4) | (((c >> 3) & 7) << 1);
				if (off & 0x800)
					off |= 0xfffff000; // sign-extend bit 11
				next = pc + off;
			} break;
			case 6: { // C.BEQZ
				int32_t off = (((c >> 12) & 1) << 8) | (((c >> 10) & 3) << 3) | (((c >> 5) & 3) << 6) |
				              (((c >> 3) & 3) << 1) | (((c >> 2) & 1) << 5);
				if (off & 0x100)
					off |= 0xffffff00; // sign-extend bit 8
				if (x[rsPrimeHi] == 0)
					next = pc + off;
			} break;
			case 7: { // C.BNEZ
				int32_t off = (((c >> 12) & 1) << 8) | (((c >> 10) & 3) << 3) | (((c >> 5) & 3) << 6) |
				              (((c >> 3) & 3) << 1) | (((c >> 2) & 1) << 5);
				if (off & 0x100)
					off |= 0xffffff00; // sign-extend bit 8
				if (x[rsPrimeHi] != 0)
					next = pc + off;
			} break;
			}
		} else { // quadrant == 2
			switch (funct3) {
			case 0: // C.SLLI (RV64 6-bit shamt)
				if (rdFull != 0)
					x[rdFull] = (int64_t)((uint64_t)x[rdFull] << ((((c >> 12) & 1) << 5) | ((c >> 2) & 0x1f)));
				break;
			case 1: { // C.FLDSP (RV64DC): double load from sp into fd
				uint32_t imm = (((c >> 12) & 1) << 5) | (((c >> 5) & 3) << 3) | (((c >> 2) & 7) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (!inArena(ad, 8))
					return HALT;
				fpr[rdFull] = memRead(ad, 8);
			} break;
			case 2: { // C.LWSP
				uint32_t imm = (((c >> 12) & 1) << 5) | (((c >> 4) & 7) << 2) | (((c >> 2) & 3) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (rdFull == 0 || !inArena(ad, 4))
					return HALT;
				x[rdFull] = (int64_t)(int32_t)(uint32_t)memRead(ad, 4);
			} break;
			case 3: { // C.LDSP
				uint32_t imm = (((c >> 12) & 1) << 5) | (((c >> 5) & 3) << 3) | (((c >> 2) & 7) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (rdFull == 0 || !inArena(ad, 8))
					return HALT;
				x[rdFull] = (int64_t)memRead(ad, 8);
			} break;
			case 4: // C.JR / C.MV / C.EBREAK / C.JALR / C.ADD
				if (((c >> 12) & 1) == 0) {
					if (rs2Full == 0) { // C.JR
						if (rdFull == 0)
							return HALT; // reserved
						next = (uint64_t)x[rdFull] & ~1ULL;
					} else if (rdFull != 0) { // C.MV
						x[rdFull] = x[rs2Full];
					}
				} else {
					if (rdFull == 0 && rs2Full == 0)
						return HALT; // C.EBREAK -> trap
					if (rs2Full == 0) { // C.JALR
						uint64_t t = (uint64_t)x[rdFull] & ~1ULL;
						x[1] = (int64_t)(pc + 2);
						next = t;
					} else if (rdFull != 0) { // C.ADD
						x[rdFull] = x[rdFull] + x[rs2Full];
					}
				}
				break;
			case 5: { // C.FSDSP (RV64DC): double store to sp from fs2
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 7) & 7) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (!inArena(ad, 8))
					return HALT;
				memWrite(ad, 8, fpr[rs2Full]);
			} break;
			case 6: { // C.SWSP
				uint32_t imm = (((c >> 9) & 0xf) << 2) | (((c >> 7) & 3) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (!inArena(ad, 4))
					return HALT;
				memWrite(ad, 4, (uint64_t)x[rs2Full]);
			} break;
			case 7: { // C.SDSP
				uint32_t imm = (((c >> 10) & 7) << 3) | (((c >> 7) & 7) << 6);
				uint64_t ad = (uint64_t)x[2] + imm;
				if (!inArena(ad, 8))
					return HALT;
				memWrite(ad, 8, (uint64_t)x[rs2Full]);
			} break;
			}
		}
		pc = next;
		x[0] = 0;
		instrs++;
		return OK;
	}

	// ---- Linux-syscall bridge: host emulation of the ~25 syscalls glibc needs (carve: harness_linux.cpp)
	// Determinism-sensitive ones route through IIoDriver; the rest are the verbatim libriscv-style subset.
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
		case 64: { // write(fd, buf, len) -> fd 1/2 are captured into capturedStdout, the guest's result buffer
			std::vector<char> buffer(a2);
			if (a2 && !rd(a1, buffer.data(), a2))
				return -14;
			if (a0 == 1 || a0 == 2)
				capturedStdout.append(buffer.data(), a2);
			return (int64_t)a2;
		}
		case 66: { // writev(fd, iov, cnt)
			int64_t total = 0;
			for (uint64_t i = 0; i < a2; i++) {
				uint64_t iov = a1 + i * 16, base, len;
				if (!rd(iov, &base, 8) || !rd(iov + 8, &len, 8))
					return -14;
				std::vector<char> buffer(len);
				if (len && rd(base, buffer.data(), len) && (a0 == 1 || a0 == 2))
					capturedStdout.append(buffer.data(), len);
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
		case 25: // fcntl (not really but harmless)
			return 0;
		case 96: // set_tid_address
			return 1;
		case 99: // set_robust_list
		case 261: // prlimit64
		case 134: // rt_sigaction
		case 135: // rt_sigprocmask
		case 132: // sigaltstack
		case 131: // tgkill (ignore; shouldn't be hit)
			return 0;
		case 278: { // getrandom(buf, len, flags) -> the IIoDriver entropy SOURCE (seam B), never hardcoded:
			// gate fills from a seeded deterministicRandom() (bit-stable per seed, fork-free); prod from
			// getrandom(). A short host buffer is drawn and copied into the guest arena bounds-checked.
			uint8_t chunk[256];
			uint64_t done = 0;
			while (done < a1) {
				size_t want = (size_t)std::min<uint64_t>(a1 - done, sizeof chunk);
				io->random_fill(chunk, want);
				if (!wr(a0 + done, chunk, want))
					return -14;
				done += want;
			}
			return (int64_t)a1;
		}
		case 113: // clock_gettime(clk, timespec) -> the IIoDriver monotonic clock (seam B), deterministic in sim
		case 403: { // clock_gettime64
			uint64_t microseconds = io->now_us();
			uint64_t ts[2] = { microseconds / 1000000ull, (microseconds % 1000000ull) * 1000ull };
			wr(a1, ts, 16);
			return 0;
		}
		case 169: { // gettimeofday -> the IIoDriver clock (seam B)
			uint64_t microseconds = io->now_us();
			uint64_t tv[2] = { microseconds / 1000000ull, microseconds % 1000000ull };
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
		case 29: // ioctl -> ENOTTY
			return -25;
		case 56: // openat -> ENOENT (no real files; mjb is the in-memory VFS)
		case 79: // newfstatat
		case 80: // fstat
		case 291: // statx
			return -2;
		case 57: // close
		case 63: // read (EOF)
			return 0;
		case 98: // futex -> single-thread, pretend success
		case 124: // sched_yield
			return 0;
		case 258: // riscv_hwprobe -> unsupported, glibc falls back
			return -38;
		default:
			unimpl++;
			lastUnimpl = n;
			return -38; // ENOSYS (glibc tolerates it for the optional syscalls: rseq/readlinkat/...)
		}
	}

	// Build a System V initial stack: [argc][argv..][NULL][envp NULL][auxv..][AT_NULL] + AT_RANDOM bytes.
	// Carve: harness_linux.cpp setupStack (glibc reads argv/envp/auxv; AT_RANDOM is fixed for determinism).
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
			{ 6, 4096 }, // AT_PAGESZ
			{ 25, atRandom }, // AT_RANDOM
			{ 11, 0 }, // AT_UID
			{ 12, 0 }, // AT_EUID
			{ 13, 0 }, // AT_GID
			{ 14, 0 }, // AT_EGID
			{ 23, 0 }, // AT_SECURE
			{ 0, 0 }, // AT_NULL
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
		push(1); // argc
		push(argvStr); // argv[0]
		push(0); // argv NULL
		push(0); // envp NULL
		for (uint64_t i = 0; i < naux; i++) {
			push(aux[i].t);
			push(aux[i].v);
		}
		x[2] = (int64_t)sp;
	}

	// Run entry->exit (or a trap / instruction budget). Carve: harness_linux.cpp run(); FENCE/FENCE.I are
	// now decoded inside step() (the one ISA delta the MuJoCo guest needed), not special-cased here.
	// Initialise the machine for execution: zero the regs, set pc to the entry, lay out brk/mmap/stack.
	// Factored out of run() so the resident driver can begin() once then runSlice() tick by tick.
	void begin(IIoDriver& p_io) {
		io = &p_io;
		for (int i = 0; i < 32; i++)
			x[i] = 0;
		pc = entry;
		// brk just above the loaded image; mmap takes the upper region; the stack sits at the arena top.
		uint64_t imageEnd = ((memBase + (mem.size() - STACK_BYTES)) + 0xfff) & ~uint64_t(0xfff);
		brkBase = brkCur = imageEnd;
		mmapNext = imageEnd + (STACK_BYTES / 2);
		mmapEnd = memBase + mem.size() - (uint64_t(16) * 1024 * 1024); // leave 16 MiB for the stack
		mmapNext = (mmapNext + 0xfff) & ~uint64_t(0xfff);
		setupStack();
		started = true;
	}

	bool run(IIoDriver& p_io, uint64_t p_maxInstrs) {
		begin(p_io);
		discardHostFlags();
		bool result = runSteps(p_maxInstrs);
		foldHostFlags();
		return result;
	}
	bool runSteps(uint64_t p_maxInstrs) {
		while (instrs < p_maxInstrs && !exited) {
			StepR result = step();
			if (result == HALT) {
				faulted = true;
				return false;
			}
			if (result == ECALL) {
				ecalls++;
				foldHostFlags();
				int64_t ret = syscall((uint64_t)x[17],
				                      (uint64_t)x[10],
				                      (uint64_t)x[11],
				                      (uint64_t)x[12],
				                      (uint64_t)x[13],
				                      (uint64_t)x[14],
				                      (uint64_t)x[15]);
				discardHostFlags();
				x[10] = ret;
				pc += 4;
			}
		}
		return exited;
	}

	// Run the resident guest until its next NETPHYS_TICK hypercall (R_TICK), clean exit (R_EXIT), trap
	// (R_FAULT), or the per-slice instruction budget (R_BUDGET -- an error between ticks). begin() must
	// have been called once. On R_TICK the hypercall args are latched in tickOut*/tickIn* and pc is NOT
	// advanced; the host reads the pose buffer at [tickOutPtr, tickOutLen), writes the committed ops into
	// [tickInPtr, tickInCap), then calls resumeTick(count) before the next runSlice().
	RunR runSlice(IIoDriver& p_io, uint64_t p_maxInstrsThisSlice) {
		io = &p_io;
		discardHostFlags();
		RunR result = runSliceSteps(p_maxInstrsThisSlice);
		foldHostFlags();
		return result;
	}
	RunR runSliceSteps(uint64_t p_maxInstrsThisSlice) {
		uint64_t sliceStart = instrs;
		while (!exited) {
			if (instrs - sliceStart >= p_maxInstrsThisSlice)
				return R_BUDGET;
			StepR result = step();
			if (result == HALT) {
				faulted = true;
				return R_FAULT;
			}
			if (result == ECALL) {
				uint64_t number = (uint64_t)x[17];
				if (number == NETPHYS_TICK) {
					// Suspend at the tick boundary: latch the buffers, leave pc on the ecall so resumeTick
					// (called after the host fills the input) advances past it with the return value.
					tickOutPtr = (uint64_t)x[10];
					tickOutLen = (uint64_t)x[11];
					tickInPtr = (uint64_t)x[12];
					tickInCap = (uint64_t)x[13];
					return R_TICK;
				}
				ecalls++;
				foldHostFlags();
				int64_t ret = syscall(number,
				                      (uint64_t)x[10],
				                      (uint64_t)x[11],
				                      (uint64_t)x[12],
				                      (uint64_t)x[13],
				                      (uint64_t)x[14],
				                      (uint64_t)x[15]);
				discardHostFlags();
				x[10] = ret;
				pc += 4;
			}
		}
		return R_EXIT;
	}
	// Resume the guest from a suspended NETPHYS_TICK: set its return value (committed-op byte count, or a
	// negative to signal shutdown) and step past the ecall.
	void resumeTick(int64_t p_return) {
		x[10] = p_return;
		pc += 4;
	}
	// Copy the guest's pose buffer out / the committed-op buffer in (bounds-checked against the arena).
	bool readGuest(uint64_t p_addr, void* p_dst, uint64_t p_count) { return rd(p_addr, p_dst, p_count); }
	bool writeGuest(uint64_t p_addr, const void* p_src, uint64_t p_count) { return wr(p_addr, p_src, p_count); }
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_FLOWRV_H
