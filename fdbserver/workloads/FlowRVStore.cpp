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
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "RelEngine.h"
#include "flowrvstore_guest.h"
#include "flow/Trace.h"

struct FlowRVStoreWorkload : TestWorkload {
	static constexpr auto NAME = "FlowRVStore";
	static constexpr uint64_t STACK_BYTES = 256 * 1024; // arena headroom above the loaded image: stack + scratch

	std::vector<uint8_t> mem; // flat guest arena indexed from memBase: PT_LOAD image, then stack/scratch
	uint64_t memBase = 0, entry = 0;
	int64_t x[32] = {};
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
	StepR step() { // full RV64I base decode (FlowRV 5010) + load/store against the arena; ECALL handed up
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
		case 0x73:
			return ECALL;
		default:
			return HALT;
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
		for (int i = (int)self->pending.size() - 1; i >= 0; --i)
			if (self->pending[i].first == k) {
				v = self->pending[i].second;
				haveLocal = true;
				break;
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
