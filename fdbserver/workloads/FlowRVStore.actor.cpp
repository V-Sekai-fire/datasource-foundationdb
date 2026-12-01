/*
 * FlowRVStore.actor.cpp — RFD66606-5011/5014: the Flow RISC-V interpreter does REAL FDB storage,
 * and loads its guest from an ELF *file* so iterating the guest never recompiles fdbserver.
 *
 * 5010 proved the RV64I interpreter runs as a Flow actor with a trivial ECALL (delay(0)). 5011
 * closed the authoritative-zone mechanism: the guest's ECALLs drive the Storage contract against the
 * ambient FoundationDB transaction -- set / commit / get -- and the async ones (commit, get) are a
 * Flow wait() in the interpreter loop, so the guest suspends on the FDB future and resumes with the
 * result. 5014 adds the dev-iteration win: a bounded ELF-file loader + a flat memory arena (so a
 * clang-built guest with a stack works) replacing the embedded byte array. Point the `guestElf`
 * option at an ELF path and rebuild only the guest (seconds); the host stays put.
 *   op 20 set(a0=index, a1=value)   op 21 commit   op 22 get(a0=index)->a0   op 1 report   op 93 exit
 */
#include <fstream>
#include "fdbclient/NativeAPI.actor.h"
#include "fdbserver/workloads/workloads.actor.h"
#include "fdbserver/workloads/flowrvstore_guest.h"
#include "flow/Trace.h"
#include "flow/actorcompiler.h" // This must be the last #include.

struct FlowRVStoreWorkload : TestWorkload {
	static constexpr auto NAME = "FlowRVStore";
	static constexpr uint64_t STACK_BYTES = 256 * 1024; // arena headroom above the loaded image: stack + scratch

	std::vector<uint8_t> mem; // flat guest arena indexed from memBase: PT_LOAD image, then stack/scratch
	uint64_t memBase = 0, entry = 0;
	int64_t x[32] = {};
	uint64_t pc = 0, report = 0, instrs = 0, ecalls = 0;
	Key prefix;
	bool verified = false, faulted = false;

	FlowRVStoreWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {
		prefix = "flowrv/"_sr;
		std::string guestElf = getOption(options, "guestElf"_sr, ""_sr).toString();
		if (!guestElf.empty() && loadElf(guestElf)) {
			TraceEvent("FlowRVStoreGuestLoaded").detail("Path", guestElf).detail("Entry", entry)
			    .detail("Base", memBase).detail("Arena", mem.size());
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
		for (int i = 0; i < 8; i++) v |= (uint64_t)b[o + i] << (8 * i);
		return v;
	}
	static uint16_t rd16(const std::vector<uint8_t>& b, size_t o) { return b[o] | (b[o + 1] << 8); }

	// Parse an ELF64 and map its PT_LOAD segments into a flat arena [memBase, memBase+size); set entry.
	bool loadElf(const std::string& path) {
		std::ifstream f(path, std::ios::binary);
		if (!f) return false;
		std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		if (b.size() < 64 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' || b[4] != 2 /*ELF64*/)
			return false;
		entry = rd64(b, 24);
		uint64_t phoff = rd64(b, 32);
		uint16_t phentsize = rd16(b, 54), phnum = rd16(b, 56);
		uint64_t lo = UINT64_MAX, hi = 0;
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if (ph + 56 > b.size()) return false;
			if ((rd64(b, ph) & 0xffffffffu) != 1 /*PT_LOAD*/) continue; // p_type is the low 4 bytes (p_flags the high)
			uint64_t vaddr = rd64(b, ph + 16), memsz = rd64(b, ph + 40);
			lo = std::min(lo, vaddr);
			hi = std::max(hi, vaddr + memsz);
		}
		if (lo == UINT64_MAX || hi <= lo) return false;
		memBase = lo & ~uint64_t(0xfff); // page-align the base down
		mem.assign((size_t)(hi - memBase) + STACK_BYTES, 0);
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if ((rd64(b, ph) & 0xffffffffu) != 1) continue;
			uint64_t off = rd64(b, ph + 8), vaddr = rd64(b, ph + 16), filesz = rd64(b, ph + 32);
			if (off + filesz > b.size() || (vaddr - memBase) + filesz > mem.size()) return false;
			std::copy(b.begin() + off, b.begin() + off + filesz, mem.begin() + (vaddr - memBase));
		}
		return true;
	}

	bool inArena(uint64_t addr, uint64_t width) const {
		return addr >= memBase && (addr - memBase) + width <= mem.size();
	}
	uint32_t fetch(uint64_t a) const {
		if (!inArena(a, 4)) return 0;
		uint64_t o = a - memBase;
		return mem[o] | (mem[o+1]<<8) | (mem[o+2]<<16) | (uint32_t(mem[o+3])<<24);
	}
	uint64_t memRead(uint64_t a, int bytes) const {
		uint64_t o = a - memBase, v = 0;
		for (int i = 0; i < bytes; i++) v |= (uint64_t)mem[o + i] << (8 * i);
		return v;
	}
	void memWrite(uint64_t a, int bytes, uint64_t v) {
		uint64_t o = a - memBase;
		for (int i = 0; i < bytes; i++) mem[o + i] = (uint8_t)(v >> (8 * i));
	}

	Key keyFor(int64_t i) const { return StringRef(format("%s%08lld", prefix.toString().c_str(), (long long)i)); }
	static Value valFor(uint64_t v) { return StringRef(format("%llu", (unsigned long long)v)); }

	enum StepR { OK, ECALL, HALT };
	StepR step() { // full RV64I base decode (FlowRV 5010) + load/store against the arena; ECALL handed up
		uint32_t ins = fetch(pc);
		uint32_t op = ins & 0x7f, rd = (ins>>7)&0x1f, f3 = (ins>>12)&7;
		uint32_t rs1 = (ins>>15)&0x1f, rs2 = (ins>>20)&0x1f, f7 = (ins>>25)&0x7f;
		int64_t a = x[rs1], b = x[rs2];
		int64_t immI = (int64_t)((int32_t)ins) >> 20;
		int64_t immU = (int64_t)(int32_t)(ins & 0xfffff000);
		int64_t immS = ((int64_t)((int32_t)ins >> 25) << 5) | ((ins>>7)&0x1f);
		int64_t immB = (int64_t)((int32_t)((ins&0x80000000)) >> 19) | ((ins>>7)&1)<<11 | ((ins>>25)&0x3f)<<5 | ((ins>>8)&0xf)<<1;
		int64_t immJ = (int64_t)((int32_t)(ins&0x80000000) >> 11) | (ins&0xff000) | ((ins>>9)&0x800) | ((ins>>20)&0x7fe);
		uint64_t next = pc + 4;
		switch (op) {
		case 0x37: x[rd] = immU; break;
		case 0x17: x[rd] = (int64_t)pc + immU; break;
		case 0x6f: x[rd] = pc + 4; next = pc + immJ; break;
		case 0x67: { uint64_t t = (a + immI) & ~1ULL; x[rd] = pc + 4; next = t; } break;
		case 0x63: { bool tk=false; switch(f3){ case 0:tk=(a==b);break; case 1:tk=(a!=b);break;
			case 4:tk=(a<b);break; case 5:tk=(a>=b);break; case 6:tk=((uint64_t)a<(uint64_t)b);break;
			case 7:tk=((uint64_t)a>=(uint64_t)b);break; } if(tk) next = pc + immB; } break;
		case 0x03: { uint64_t ad = a + immI; int w = (f3&3)==0?1:(f3&3)==1?2:(f3&3)==2?4:8; // LB/LH/LW/LD + U variants
			if (!inArena(ad, w)) return HALT;
			uint64_t v = memRead(ad, w);
			if (f3 < 4) { uint64_t s = 1ULL << (w*8-1); x[rd] = (int64_t)((v ^ s) - s); } else x[rd] = v; } break; // f3>=4 = unsigned
		case 0x23: { uint64_t ad = a + immS; int w = f3==0?1:f3==1?2:f3==2?4:8; // SB/SH/SW/SD
			if (!inArena(ad, w)) return HALT;
			memWrite(ad, w, (uint64_t)b); } break;
		case 0x13: switch(f3){ case 0: x[rd]=a+immI; break; case 1: x[rd]=(int64_t)((uint64_t)a<<(immI&63)); break;
			case 2: x[rd]=(a<immI); break; case 3: x[rd]=((uint64_t)a<(uint64_t)immI); break;
			case 4: x[rd]=a^immI; break; case 5: x[rd]=((ins>>30)&1)? a>>(immI&63) : (int64_t)((uint64_t)a>>(immI&63)); break;
			case 6: x[rd]=a|immI; break; case 7: x[rd]=a&immI; break; } break;
		case 0x1b: switch(f3){ case 0: x[rd]=(int32_t)(a+immI); break; case 1: x[rd]=(int32_t)((uint32_t)a<<(immI&31)); break;
			case 5: x[rd]=((ins>>30)&1)? (int32_t)((int32_t)a>>(immI&31)) : (int32_t)((uint32_t)a>>(immI&31)); break; } break;
		case 0x33: switch(f3){ case 0: x[rd]=(f7==0x20)?a-b:a+b; break; case 1: x[rd]=(int64_t)((uint64_t)a<<(b&63)); break;
			case 2: x[rd]=(a<b); break; case 3: x[rd]=((uint64_t)a<(uint64_t)b); break; case 4: x[rd]=a^b; break;
			case 5: x[rd]=(f7==0x20)? a>>(b&63) : (int64_t)((uint64_t)a>>(b&63)); break; case 6: x[rd]=a|b; break; case 7: x[rd]=a&b; break; } break;
		case 0x3b: switch(f3){ case 0: x[rd]=(int32_t)((f7==0x20)?(uint32_t)a-(uint32_t)b:(uint32_t)a+(uint32_t)b); break;
			case 1: x[rd]=(int32_t)((uint32_t)a<<(b&31)); break;
			case 5: x[rd]=(f7==0x20)? (int32_t)((int32_t)a>>(b&31)) : (int32_t)((uint32_t)a>>(b&31)); break; } break;
		case 0x73: return ECALL;
		default: return HALT;
		}
		pc = next; x[0] = 0; instrs++;
		return OK;
	}

	Future<Void> start(Database const& cx) override { if (clientId != 0) return Void(); return _run(this, cx); }
	Future<bool> check(Database const& cx) override { if (clientId != 0) return true; return _check(this, cx); }
	void getMetrics(std::vector<PerfMetric>& m) override {}

	ACTOR static Future<Void> _run(FlowRVStoreWorkload* self, Database cx) {
		for (int i = 0; i < 32; i++) self->x[i] = 0;
		self->pc = self->entry;
		self->x[2] = (int64_t)(self->memBase + self->mem.size() - 16); // sp at the 16-aligned arena top
		state Transaction tr(cx);
		loop {
			StepR r = self->step();
			if (r == HALT) { self->faulted = true; break; }
			if (r == ECALL) {
				self->ecalls++;
				uint64_t opn = (uint64_t)self->x[17], a0 = (uint64_t)self->x[10], a1 = (uint64_t)self->x[11];
				if (opn == 20) {                              // set
					tr.set(self->keyFor(a0), valFor(a1));
				} else if (opn == 21) {                       // commit  (async -> wait)
					wait(tr.commit());
					tr = Transaction(cx);                     // fresh read version sees the commit
				} else if (opn == 22) {                       // get     (async -> wait)
					Optional<Value> v = wait(tr.get(self->keyFor(a0)));
					self->x[10] = v.present() ? (int64_t)strtoull(v.get().toString().c_str(), nullptr, 10) : 0;
				} else if (opn == 1) {                        // report
					self->report = a0;
				} else if (opn == 93) {                       // exit
					break;
				}
				self->pc += 4;
			}
			if (self->instrs % 64 == 0) wait(yield());
		}
		uint64_t expect = 0; for (int i = 0; i < 16; i++) expect += (uint64_t)((i<<1)+i+1);
		TraceEvent("FlowRVStoreResult").detail("Report", self->report).detail("Expect", expect)
		    .detail("Ecalls", self->ecalls).detail("Instrs", self->instrs).detail("Faulted", self->faulted);
		ASSERT(!self->faulted && self->report == expect);
		self->verified = true;
		return Void();
	}

	ACTOR static Future<bool> _check(FlowRVStoreWorkload* self, Database cx) {
		state Transaction tr(cx);
		state int i = 0;
		state int present = 0;
		for (; i < 16; i++) {
			loop {
				try {
					Optional<Value> v = wait(tr.get(self->keyFor(i)));
					ASSERT(v.present() && v.get() == valFor((uint64_t)((i<<1)+i+1)));
					present++; break;
				} catch (Error& e) { wait(tr.onError(e)); }
			}
		}
		TraceEvent("FlowRVStoreChecked").detail("Present", present);
		return self->verified && present == 16;
	}
};

WorkloadFactory<FlowRVStoreWorkload> FlowRVStoreWorkloadFactory;
