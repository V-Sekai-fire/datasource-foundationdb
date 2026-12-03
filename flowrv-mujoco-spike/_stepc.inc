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
