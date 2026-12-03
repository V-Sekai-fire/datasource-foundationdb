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
			if (isDouble)
				writeDouble(rd, minMaxDouble(readDouble(rs1), readDouble(rs2), f3 == 1));
			else
				writeSingle(
				    rd,
				    minMaxSingle(readSingle(rs1), readSingle(rs2), f3 == 1, readSingleBits(rs1), readSingleBits(rs2)));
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
			if (isDouble)
				writeDouble(rd,
				            is64Bit ? (isUnsigned ? (double)(uint64_t)x[rs1] : (double)(int64_t)x[rs1])
				                    : (isUnsigned ? (double)(uint32_t)x[rs1] : (double)(int32_t)x[rs1]));
			else
				writeSingle(rd,
				            is64Bit ? (isUnsigned ? (float)(uint64_t)x[rs1] : (float)(int64_t)x[rs1])
				                    : (isUnsigned ? (float)(uint32_t)x[rs1] : (float)(int32_t)x[rs1]));
			endRounded();
		} break;
		case 0x1c: // FMV.X.W / FMV.X.D (f3=0) or FCLASS (f3=1) -> integer rd
			if (f3 == 1)
				x[rd] =
				    isDouble ? (int64_t)classifyDouble(readDouble(rs1)) : (int64_t)classifySingle(readSingleBits(rs1));
			else if (isDouble)
				x[rd] = (int64_t)fpr[rs1]; // FMV.X.D: raw 64 bits
			else
				x[rd] = (int64_t)(int32_t)(uint32_t)fpr[rs1]; // FMV.X.W: low 32 bits, sign-extended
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
