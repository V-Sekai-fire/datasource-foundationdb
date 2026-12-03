/*
 * FlowRVStore.cpp — RFD66606-5011/5014: the Flow RISC-V interpreter does REAL FDB storage, and loads
 * its guest from an ELF *file* so iterating the guest never recompiles fdbserver. (FDB 8.0 port:
 * Flow actors are C++20 coroutines now — ACTOR/state/wait() became plain functions + co_await/co_return;
 * the interpreter, ELF loader and ECALL ABI are unchanged.)
 *
 * 5010 proved the RV64I interpreter runs as a Flow coroutine with a trivial ECALL (delay(0)). 5011
 * closed the authoritative-zone mechanism: the guest's ECALLs drive the Storage contract against the
 * ambient FoundationDB transaction -- set / commit / get -- and the async ones (commit, get) are a
 * co_await in the interpreter loop, so the guest suspends on the FDB future and resumes with the
 * result. 5014 adds the dev-iteration win: a bounded ELF-file loader + a flat memory arena.
 *   op 20 set(a0=index, a1=value)   op 21 commit   op 22 get(a0=index)->a0   op 1 report   op 93 exit
 */
#include <fstream>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "RelEngine.h"
#include "flowrvstore_guest.h"
#include "flow/Trace.h"

// The scalar float path honors the instruction/fcsr rounding mode via the host FP environment, so the
// compiler must not contract or reorder FP ops across the fesetround calls below. (No -ffast-math in the
// fork's fdbserver flags; std::fma is an explicit, single correctly-rounded fused op, which is deterministic.)
#pragma STDC FENV_ACCESS ON

struct FlowRVStoreWorkload : TestWorkload {
	static constexpr auto NAME = "FlowRVStore";
	static constexpr uint64_t STACK_BYTES =
	    uint64_t(256) * 1024; // arena headroom above the loaded image: stack + scratch

	std::vector<uint8_t> mem; // flat guest arena indexed from memBase: PT_LOAD image, then stack/scratch
	uint64_t memBase = 0, entry = 0;
	int64_t x[32] = {};
	// RV64F/D scalar FP (FlowRV Stage 1). Encodings and semantics follow the RISC-V unprivileged ISA, ext:f /
	// ext:d, release riscv-isa-release-665815a-2026-12-01 (commit 665815afbb78715e1cd51d560a7006bdad53be31):
	// 32 FLEN=64 registers holding raw bits (an f32 is NaN-boxed in the high 32), plus fcsr (frm + fflags).
	uint64_t fpr[32] = {};
	uint32_t fcsr = 0;
	// RV64A LR/SC reservation (single-hart: LR records the address, SC succeeds only if it still matches).
	uint64_t reservedAddr = 0;
	bool reservationValid = false;
	uint64_t pc = 0, report = 0, instrs = 0, ecalls = 0;
	Key prefix;
	bool verified = false, faulted = false;
	int64_t expectReport = 376; // the guest's pass report (5011 Σ(3i+1)=376; netphys guests set it to 0)
	// op-30 non-authority staged writes, applied inside the guarded commit. A host buffer, NOT the FDB
	// txn, so they survive a tr.onError() retry on a transient read/commit. nullopt value = clear.
	std::vector<std::pair<Key, Optional<Value>>> pending;

	// Plan E Stage 0: the relational query ABI (op 40 query / 41 next). A host-side, key-ordered result
	// cursor — the engine's lower shim owns key encoding, so the guest names a relation + arg as raw bytes
	// and never builds keys. Stage 0 resolves the single EDB relation `mime`; Stage 1 replaces resolveQuery with
	// a rules-as-data evaluator (RelEngine). std::vector (not a hash map) keeps iteration deterministic.
	std::vector<Value> queryResults;
	size_t queryCursor = 0;
	bool seedMimeTable = false;
	bool seedRebacGraph = false;

	FlowRVStoreWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {
		prefix = "flowrv/"_sr;
		expectReport = getOption(options, "expectReport"_sr, (int64_t)376);
		seedMimeTable = getOption(options, "seedMimeTable"_sr, false);
		seedRebacGraph = getOption(options, "seedRebacGraph"_sr, false);
		std::string guestElf = getOption(options, "guestElf"_sr, ""_sr).toString();
		if (!guestElf.empty() && loadElf(guestElf)) {
			TraceEvent("FlowRVStoreGuestLoaded")
			    .detail("Path", guestElf)
			    .detail("Entry", entry)
			    .detail("Base", memBase)
			    .detail("Arena", mem.size());
		} else {
			if (!guestElf.empty())
				TraceEvent(SevWarn, "FlowRVStoreGuestLoadFailed").detail("Path", guestElf); // fall back to embedded
			memBase = FLOWRV_BASE;
			entry = FLOWRV_BASE;
			mem.assign(FLOWRV_GUEST, FLOWRV_GUEST + sizeof(FLOWRV_GUEST));
			mem.resize(mem.size() + STACK_BYTES, 0);
		}
	}

	// little-endian field readers over a raw ELF byte buffer
	static uint64_t rd64(const std::vector<uint8_t>& b, size_t o) {
		uint64_t v = 0;
		for (int i = 0; i < 8; i++)
			v |= (uint64_t)b[o + i] << (8 * i);
		return v;
	}
	static uint16_t rd16(const std::vector<uint8_t>& b, size_t o) { return b[o] | (b[o + 1] << 8); }

	// Parse an ELF64 and map its PT_LOAD segments into a flat arena [memBase, memBase+size); set entry.
	bool loadElf(const std::string& path) {
		std::ifstream f(path, std::ios::binary);
		if (!f)
			return false;
		std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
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

	Key keyFor(int64_t i) const { return StringRef(format("%s%08lld", prefix.toString().c_str(), (long long)i)); }
	static Value valFor(uint64_t v) { return StringRef(format("%llu", (unsigned long long)v)); }

	// Byte key/value views into the guest arena (bounds-checked); verbatim bytes, NO prefix, so the
	// netphys guest's (tag,zone,gid) keys match Authority.lean / netphys_gen.py / gateway.cpp. The
	// returned ref aliases `mem`; tr.get/tr.set copy it synchronously, and the coroutine helpers below
	// take a copy (Key) when it must survive a co_await.
	KeyRef arenaBytes(uint64_t ptr, uint64_t len) const {
		if (len == 0 || !inArena(ptr, len))
			return KeyRef();
		return KeyRef((const uint8_t*)mem.data() + (ptr - memBase), (int)len);
	}
	static uint32_t beU32(const ValueRef& v) {
		if (v.size() < 4)
			return 0;
		const uint8_t* p = v.begin();
		return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
	}

	// FDB string-tuple encoding (the engine owns key encoding; the guest passes raw bytes). Each element:
	// 0x02, bytes (0x00 escaped as 0x00 0xff), 0x00 terminator. Matches the peer's libfdb_c TupleCodec.
	static Key encodeTuple(std::vector<StringRef> const& elems) {
		std::string s;
		for (StringRef e : elems) {
			s.push_back('\x02');
			for (int i = 0; i < e.size(); i++) {
				s.push_back((char)e[i]);
				if (e[i] == 0)
					s.push_back('\xff');
			}
			s.push_back('\x00');
		}
		return Key(StringRef(s));
	}

	// Append one all-variable literal to a serialized rule (predicate + variable-index arguments).
	static void appendVariableLiteral(std::string& rule, const char* predicate, std::vector<uint8_t> variableIndices) {
		rule.push_back((char)strlen(predicate));
		rule.append(predicate);
		rule.push_back((char)variableIndices.size());
		for (uint8_t index : variableIndices) {
			rule.push_back('\x00'); // term kind: variable
			rule.push_back((char)index);
		}
	}
	// Serialize the rule  ctype(P0,T1) :- ext_of(P0,E2), mime(E2,T1)  in RelEngine's TLV format (test
	// fixture for Stage 1 — the website/content-type logic as DATA, not code).
	static Value contentTypeRuleBytes() {
		std::string rule;
		rule.push_back('\x02'); // bodyCount = 2
		appendVariableLiteral(rule, "ctype", { 0, 1 }); // head
		appendVariableLiteral(rule, "ext_of", { 0, 2 }); // body 0
		appendVariableLiteral(rule, "mime", { 2, 1 }); // body 1
		return Value(StringRef(rule));
	}
	// Serialize  member(U0,G1) :- member(U0,G2), subgroup(G2,G1)  — recursive transitive membership, the
	// REBAC tuple-to-userset join, as DATA (spike 5021 fixture). Terminates on a cyclic subgroup graph by
	// the engine's depth bound.
	static Value memberTransitiveRuleBytes() {
		std::string rule;
		rule.push_back('\x02'); // bodyCount = 2
		appendVariableLiteral(rule, "member", { 0, 1 }); // head   member(U,G)
		appendVariableLiteral(rule, "member", { 0, 2 }); // body 0 member(U,G2)
		appendVariableLiteral(rule, "subgroup", { 2, 1 }); // body 1 subgroup(G2,G)
		return Value(StringRef(rule));
	}
	// Serialize  can_read(U0,O1) :- member(U0,G2), grant(G2,O1)  — object access through a group grant, as
	// DATA. Body is member-first so the bound subject drives the join (the goal-directed evaluation order).
	static Value canReadRuleBytes() {
		std::string rule;
		rule.push_back('\x02'); // bodyCount = 2
		appendVariableLiteral(rule, "can_read", { 0, 1 }); // head   can_read(U,O)
		appendVariableLiteral(rule, "member", { 0, 2 }); // body 0 member(U,G)
		appendVariableLiteral(rule, "grant", { 2, 1 }); // body 1 grant(G,O)
		return Value(StringRef(rule));
	}

	enum StepR { OK, ECALL, HALT };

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
	void beginRounded(uint32_t rmField) {
		std::fesetround(hostRoundingMode(rmField));
		std::feclearexcept(FE_ALL_EXCEPT);
	}
	void endRounded() { // fold the host's raised IEEE flags into fcsr.fflags, then restore the default mode
		int raised = std::fetestexcept(FE_ALL_EXCEPT);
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
		std::fesetround(FE_TONEAREST);
	}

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
		double rounded = std::nearbyint(value);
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
				double x = readDouble(rs1), y = readDouble(rs2);
				writeDouble(rd, funct5 == 0x00 ? x + y : funct5 == 0x01 ? x - y : funct5 == 0x02 ? x * y : x / y);
			} else {
				float x = readSingle(rs1), y = readSingle(rs2);
				writeSingle(rd, funct5 == 0x00 ? x + y : funct5 == 0x01 ? x - y : funct5 == 0x02 ? x * y : x / y);
			}
			endRounded();
			break;
		case 0x0b: // FSQRT
			beginRounded(f3);
			if (isDouble)
				writeDouble(rd, std::sqrt(readDouble(rs1)));
			else
				writeSingle(rd, std::sqrt(readSingle(rs1)));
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
				writeDouble(rd, (double)readSingle(rs1));
			else
				writeSingle(rd, (float)readDouble(rs1));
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
			if (isDouble) {
				writeDouble(rd,
				            is64Bit ? (isUnsigned ? (double)(uint64_t)x[rs1] : (double)(int64_t)x[rs1])
				                    : (isUnsigned ? (double)(uint32_t)x[rs1] : (double)(int32_t)x[rs1]));
			} else {
				writeSingle(rd,
				            is64Bit ? (isUnsigned ? (float)(uint64_t)x[rs1] : (float)(int64_t)x[rs1])
				                    : (isUnsigned ? (float)(uint32_t)x[rs1] : (float)(int32_t)x[rs1]));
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
				double m1 = readDouble(rs1), m2 = readDouble(rs2), ad = readDouble(rs3);
				writeDouble(rd, std::fma(negateProduct ? -m1 : m1, m2, negateAddend ? -ad : ad));
			} else {
				float m1 = readSingle(rs1), m2 = readSingle(rs2), ad = readSingle(rs3);
				writeSingle(rd, std::fmaf(negateProduct ? -m1 : m1, m2, negateAddend ? -ad : ad));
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

	Future<Void> start(Database const& cx) override {
		if (clientId != 0)
			return Void();
		return _run(this, cx);
	}
	Future<bool> check(Database const& cx) override {
		(void)cx;
		return clientId != 0 ? true : verified;
	}
	void getMetrics(std::vector<PerfMetric>& m) override {}

	// Plan E Stage 0: resolve a relational query into the host-side result cursor (op 40). The guest names
	// the relation + bound arg as raw bytes; the engine owns the key. Stage 0 knows one relation, `mime`
	// (ext -> content-type), a single tracked FDB read. Stage 1 replaces this body with RelEngine
	// evaluating rules-as-data. Results are appended in key order; op 41 drains them.
	static Future<Void> resolveQuery(FlowRVStoreWorkload* self, Transaction* tr, Key rel, Key arg) {
		self->queryResults.clear();
		self->queryCursor = 0;
		// Goal rel(arg, ?Out): a binary relation, input bound + output derived, evaluated by the engine
		// over rules-and-facts-as-data. Covers the EDB `mime` AND the IDB rule `ctype` uniformly.
		std::vector<Optional<Value>> pattern = { Optional<Value>(arg), Optional<Value>() };
		std::vector<std::vector<Value>> rows;
		co_await RelEngine::query(tr, rel, pattern, rows);
		for (std::vector<Value> const& row : rows)
			if (row.size() == 2)
				self->queryResults.push_back(row[1]); // the derived output column
		co_return;
	}

	static Future<Void> doByteGet(FlowRVStoreWorkload* self, Transaction* tr, Key k, uint64_t outPtr, uint64_t outCap) {
		Optional<Value> v;
		bool haveLocal = false;
		// read-your-writes over the pending non-authority buffer (latest stage wins)
		for (int i = (int)self->pending.size() - 1; i >= 0; --i) {
			if (self->pending[i].first == k) {
				v = self->pending[i].second;
				haveLocal = true;
				break;
			}
		}
		if (!haveLocal) {
			while (
			    true) { // a read can hit a transient (future_version 1009 / too_old 1007); onError backs off + retries
				Error err;
				try {
					Optional<Value> g = co_await tr->get(k);
					v = g;
					break;
				} catch (Error& e) {
					if (e.code() == error_code_actor_cancelled)
						throw;
					err = e;
				} // co_await forbidden in a catch handler (C++20) -> onError after
				co_await tr->onError(err);
			}
		}
		if (!v.present())
			self->x[10] = (int64_t)-1;
		else {
			uint64_t n = std::min<uint64_t>(v.get().size(), outCap);
			if (self->inArena(outPtr, n))
				std::copy(v.get().begin(), v.get().begin() + n, self->mem.begin() + (outPtr - self->memBase));
			self->x[10] = (int64_t)v.get().size();
		}
		co_return;
	}

	// The referee: tracked-read the PRE-EXISTING authority (the guest never stages it), apply the
	// authority write per mode, and commit the guest's staged non-authority writes iff the writer
	// holds authority. mode 0 claim (allow if unowned or writer; set=writer) / 1 keep (allow if ==writer)
	// / 2 release (allow if ==writer; clear). Returns 0 committed / 1 denied / 2 conflict in x[10].
	// A transient (1009/1007/1021) replays the whole guarded read-modify-write via onError -- the staged
	// writes live in `pending`, not the resettable txn, so the authKey is re-read fresh every attempt
	// and nothing is lost. A commit conflict (not_committed 1020) is the OBSERVED conflict the guest
	// must see (the fork-count==0 proof): status 2, never retried.
	static Future<Void> doGuardedCommit(FlowRVStoreWorkload* self,
	                                    Transaction* tr,
	                                    Database cx,
	                                    Key ak,
	                                    uint32_t wr,
	                                    uint64_t md) {
		while (true) {
			Error err;
			try {
				Optional<Value> cur = co_await tr->get(ak);
				uint32_t holder = cur.present() ? beU32(cur.get()) : 0;
				bool allow = (md == 0) ? (holder == 0 || holder == wr) : (holder == wr);
				if (!allow) {
					*tr = Transaction(cx);
					self->pending.clear();
					self->x[10] = 1;
					co_return;
				}
				for (std::pair<Key, Optional<Value>> const& p : self->pending) {
					if (p.second.present())
						tr->set(p.first, p.second.get());
					else
						tr->clear(p.first);
				}
				if (md == 0) {
					uint8_t wb[4] = { (uint8_t)(wr >> 24), (uint8_t)(wr >> 16), (uint8_t)(wr >> 8), (uint8_t)wr };
					tr->set(ak, ValueRef(wb, 4));
				} else if (md == 2) {
					tr->clear(ak);
				}
				co_await tr->commit();
				*tr = Transaction(cx);
				self->pending.clear();
				self->x[10] = 0;
				co_return;
			} catch (Error& e) {
				if (e.code() == error_code_actor_cancelled)
					throw;
				if (e.code() == error_code_not_committed) {
					*tr = Transaction(cx);
					self->pending.clear();
					self->x[10] = 2;
					co_return;
				}
				err = e; // co_await forbidden in a catch handler (C++20) -> onError after
			}
			co_await tr->onError(err);
		}
	}

	static Future<Void> _run(FlowRVStoreWorkload* self, Database cx) {
		for (int i = 0; i < 32; i++)
			self->x[i] = 0;
		self->pc = self->entry;
		self->x[2] = (int64_t)(self->memBase + self->mem.size() - 16); // sp at the 16-aligned arena top
		if (self->seedMimeTable || self->seedRebacGraph) { // Plan E / spike 5021 fixtures: rules + facts as data
			Transaction st(cx);
			while (true) {
				Error err;
				try {
					if (self->seedMimeTable) {
						// `mime` EDB facts (multi-valued tuple keys) + the `ctype` IDB rule.
						st.set(encodeTuple({ "edb"_sr, "mime"_sr, "html"_sr, "text/html"_sr }), ""_sr);
						st.set(encodeTuple({ "edb"_sr, "mime"_sr, "css"_sr, "text/css"_sr }), ""_sr);
						st.set(encodeTuple({ "edb"_sr, "mime"_sr, "mjs"_sr, "application/javascript"_sr }), ""_sr);
						st.set(encodeTuple({ "rule"_sr, "ctype"_sr, "0"_sr }), contentTypeRuleBytes());
					}
					if (self->seedRebacGraph) {
						// REBAC graph as data. Each binary fact has a forward ("edb") and reverse ("edbr")
						// index. Membership: alice in admins, carol in guests (base facts).
						st.set(encodeTuple({ "edb"_sr, "member"_sr, "alice"_sr, "admins"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "member"_sr, "admins"_sr, "alice"_sr }), ""_sr);
						st.set(encodeTuple({ "edb"_sr, "member"_sr, "carol"_sr, "guests"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "member"_sr, "guests"_sr, "carol"_sr }), ""_sr);
						// Subgroup chain admins -> staff -> everyone, plus a back edge everyone -> admins that
						// makes the graph CYCLIC: the recursion must still terminate (the depth-bound canary).
						st.set(encodeTuple({ "edb"_sr, "subgroup"_sr, "admins"_sr, "staff"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "subgroup"_sr, "staff"_sr, "admins"_sr }), ""_sr);
						st.set(encodeTuple({ "edb"_sr, "subgroup"_sr, "staff"_sr, "everyone"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "subgroup"_sr, "everyone"_sr, "staff"_sr }), ""_sr);
						st.set(encodeTuple({ "edb"_sr, "subgroup"_sr, "everyone"_sr, "admins"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "subgroup"_sr, "admins"_sr, "everyone"_sr }), ""_sr);
						// Grant: everyone may read /secret.
						st.set(encodeTuple({ "edb"_sr, "grant"_sr, "everyone"_sr, "/secret"_sr }), ""_sr);
						st.set(encodeTuple({ "edbr"_sr, "grant"_sr, "/secret"_sr, "everyone"_sr }), ""_sr);
						// The recursive membership rule and the object-access rule, as data.
						st.set(encodeTuple({ "rule"_sr, "member"_sr, "0"_sr }), memberTransitiveRuleBytes());
						st.set(encodeTuple({ "rule"_sr, "can_read"_sr, "0"_sr }), canReadRuleBytes());
					}
					co_await st.commit();
					break;
				} catch (Error& e) {
					err = e;
				}
				co_await st.onError(err);
			}
		}
		Transaction tr(cx);
		while (true) {
			StepR r = self->step();
			if (r == HALT) {
				self->faulted = true;
				break;
			}
			if (r == ECALL) {
				self->ecalls++;
				uint64_t opn = (uint64_t)self->x[17], a0 = (uint64_t)self->x[10], a1 = (uint64_t)self->x[11];
				uint64_t a2 = (uint64_t)self->x[12], a3 = (uint64_t)self->x[13];
				if (opn == 20) { // set
					tr.set(self->keyFor(a0), valFor(a1));
				} else if (opn == 21) { // commit  (async -> co_await; transient retried via onError)
					while (true) {
						Error err;
						try {
							co_await tr.commit();
							break;
						} catch (Error& e) {
							if (e.code() == error_code_actor_cancelled)
								throw;
							err = e; // co_await forbidden in a catch handler (C++20) -> onError after
						}
						co_await tr.onError(err);
					}
					tr = Transaction(cx); // fresh read version sees the commit
				} else if (opn == 22) { // get     (async -> co_await; transient retried via onError)
					Optional<Value> v;
					while (true) {
						Error err;
						try {
							v = co_await tr.get(self->keyFor(a0));
							break;
						} catch (Error& e) {
							if (e.code() == error_code_actor_cancelled)
								throw;
							err = e; // co_await forbidden in a catch handler (C++20) -> onError after
						}
						co_await tr.onError(err);
					}
					self->x[10] = v.present() ? (int64_t)strtoull(v.get().toString().c_str(), nullptr, 10) : 0;
				} else if (opn == 30) { // byte set/clear (NON-authority) -> host pending buffer: a0,a1 key; a2,a3 val
					                    // (a3==0 clears)
					KeyRef bk =
					    self->arenaBytes(a0, a1); // staged, not committed, until the guarded commit (survives onError)
					self->pending.emplace_back(
					    Key(bk), a3 == 0 ? Optional<Value>() : Optional<Value>(Value(self->arenaBytes(a2, a3))));
					self->x[10] = 0;
				} else if (opn == 31) { // byte get -> a0=len or -1: a0,a1 key; a2 outPtr; a3 outCap
					co_await doByteGet(self, &tr, self->arenaBytes(a0, a1), a2, a3);
				} else if (opn ==
				           32) { // REFEREE guarded commit: a0,a1 authKey; a2 writer; a3 mode(0 claim/1 keep/2 release)
					co_await doGuardedCommit(self, &tr, cx, self->arenaBytes(a0, a1), (uint32_t)a2, a3);
				} else if (opn == 40) { // query: a0,a1 relation name; a2,a3 bound arg -> fills the result cursor
					// resolveQuery clears the cursor on entry, so a transient replays it cleanly via onError
					while (true) {
						Error err;
						try {
							co_await resolveQuery(self, &tr, self->arenaBytes(a0, a1), self->arenaBytes(a2, a3));
							break;
						} catch (Error& e) {
							if (e.code() == error_code_actor_cancelled)
								throw;
							err = e; // co_await forbidden in a catch handler (C++20) -> onError after
						}
						co_await tr.onError(err);
					}
				} else if (opn == 41) { // next: a0 outPtr, a1 outCap -> len of next result, or -1 when drained
					if (self->queryCursor < self->queryResults.size()) {
						const Value& rv = self->queryResults[self->queryCursor++];
						uint64_t n = std::min<uint64_t>(rv.size(), a1);
						if (self->inArena(a0, n))
							std::copy(rv.begin(), rv.begin() + n, self->mem.begin() + (a0 - self->memBase));
						self->x[10] = (int64_t)rv.size();
					} else {
						self->x[10] = (int64_t)-1;
					}
				} else if (opn == 1) { // report
					self->report = a0;
				} else if (opn == 93) { // exit
					break;
				}
				self->pc += 4;
			}
			if (self->instrs % 64 == 0)
				co_await yield();
		}
		TraceEvent("FlowRVStoreResult")
		    .detail("Report", self->report)
		    .detail("Expect", self->expectReport)
		    .detail("Ecalls", self->ecalls)
		    .detail("Instrs", self->instrs)
		    .detail("Faulted", self->faulted);
		ASSERT(!self->faulted && (int64_t)self->report == self->expectReport);
		self->verified = true;
		co_return;
	}
};

WorkloadFactory<FlowRVStoreWorkload> FlowRVStoreWorkloadFactory(UntrustedMode::False);
