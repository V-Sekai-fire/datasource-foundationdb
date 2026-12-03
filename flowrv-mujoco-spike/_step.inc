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
			} else
				x[rd] = v;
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
		case 0x0f: // MISC-MEM: FENCE (f3=0, incl. the PAUSE hint) / FENCE.I (f3=1, ext:zifencei). This is a
		           // single-hart, in-order interpreter with no store buffer and no instruction cache -- it
		           // re-fetches every instruction from the arena -- so both are architectural no-ops, per the
		           // unprivileged ISA (ch. "Memory Ordering"/Zifencei). Other f3 encodings are reserved.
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
