/*
 * NetphysCore.h — Plan I Stage 1: the libnetphys templated core skeleton.
 *
 * The runtime-neutral heart of the layer. Templated over a `Txn` (the NetphysTxn concept, seam A) and
 * handed an `IIoDriver&` (seam B), so it names no flow / fdbclient / fdbserver-internal type. The GATE
 * instantiates NetphysCore<FlowTxnAdapter> inside the fdbserver test build; netphysd instantiates
 * NetphysCore<FdbCTxnAdapter> and its closure stays flow-free (the Nix why-depends seal, Stage 7).
 *
 * STATUS: FILLED (Plan I Stage 3). The FENCE'd RV64GC interpreter is carved into FlowRV.h; RelEngine is
 * carved into RelEngine.h (templated over Txn); the authority (rebacApply / doGuardedCommit), the
 * relational query, the content-addressed guest-ELF asset fold, the 64 Hz world tick and the sans-io
 * fz_quic edge pump are the member bodies below. The de-risk (spike 5023) proved MuJoCo mj_step runs
 * bit-identically on this exact interpreter core; the physics determinism gate (NetphysCompute) now
 * proves it THROUGH the carved libnetphys.
 *
 * WHAT CARVED IN HERE (see CARVE_MAP.md for the full move/stay table):
 *   - the FlowRV rv64gc interpreter      -> FlowRV.h (verbatim decode/execute + the Linux-syscall bridge)
 *   - rebacApply / guarded-commit        <- FlowRVStore.cpp doGuardedCommit, HidamaWt.cpp rebacApply
 *   - the RelEngine relational evaluator -> RelEngine.h (templated over Txn)
 *   - EntityPacket + rot swing-twist     <- NetphysWire.h (ported from spec/Hidama/EntityPacket.lean)
 *   - the fz_quic WT demux + per-peer map <- stepEdge, driven through IIoDriver
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSCORE_H
#define FDBSERVER_NETPHYS_NETPHYSCORE_H
#pragma once

#include "fdbserver/netphys/FlowRV.h"
#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h" // Stage C: the island-lease + epoch fence (free fns over Txn)
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/RelEngine.h"
#include "fdbserver/netphys/netphys_hand_track.h"

#include <coroutine> // the carved core is co_await-based; libnetphys must not lean on a consumer for this
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// fz_quic is the sans-io transport core; it is linked into libnetphys (buildInputs = contrib/fz) and
// carries no flow dependency. Driven through IIoDriver in stepEdge().
extern "C" {
#include "fz_quic.h"
}

namespace netphys {

// The referee outcomes the guest / wire observe (HidamaWt.cpp:28, FlowRVStore.cpp doGuardedCommit).
enum Outcome : int { OUT_COMMITTED = 0, OUT_DENIED = 1, OUT_CONFLICT = 2, OUT_ERR = 3 };

// The authority action codes the wire carries (NetphysWire.h WireOp; HidamaWt.cpp:27).
enum AuthAction : int { ACTION_GRAB = 0, ACTION_TAKE = 1, ACTION_STATE = 2, ACTION_RELEASE = 3 };

// ---- the resident world tick protocol shared with the guest (mjc_world_guest.c) --------------------
// The guest holds mjModel+mjData across ticks and, each tick, emits all cube poses to its OUTPUT buffer,
// issues the NETPHYS_TICK hypercall, and -- once the host writes this tick's committed ops into the INPUT
// buffer and resumes it -- applies them and runs ONE mj_step with contacts. These layouts are the exact
// little-endian bytes both sides read/write (guest is lp64d LE; every consumer here is LE too).
enum WorldOpCode : uint32_t {
	WORLD_HOLD = 0,
	WORLD_THROW = 1,
	WORLD_RESET = 2,
	WORLD_NOP = 3,
	WORLD_HOLD_SAMPLE = NETPHYS_WORLD_OP_HOLD_SAMPLE
};
// One committed op fed to the guest. HOLD: p = hand pos[3] + quat[4] (velocity-limited tracking). THROW/
// RELEASE: p = linear[3] + angular[3] velocity. RESET: p[0] = cube count (>0), p[1] = layout. HOLD_SAMPLE:
// sample and sampleKind, a held hand's grab pose or push, which the guest dead-reckons (netphys_hand_track.h).
struct WorldOp {
	uint32_t opcode = WORLD_NOP;
	uint32_t gid = 0; // 1-based cube id; ignored for RESET
	double p[7] = { 0, 0, 0, 0, 0, 0, 0 };
	NetphysMotionSample sample = {};
	uint32_t sampleKind = 0;
};
// One cube's pose read back from the guest after a step.
// `flags` is the island-membership wire contract (mjc_world_guest.c packs it at CubePose offset 60):
//   bit0      == asleep  (frozen/pinned this tick)
//   bit1      == forced-awake this tick
//   bits 8..  == the deterministic union-find island REPRESENTATIVE (min body index of the cube's
//                AABB-overlap connected component). `flags >> 8` is the sub-island id.
// The representative is a contract, NOT a diagnostic: the host groups cubes into sub-islands by it each
// tick (netphysd Island::repMembers) to drive which bodies belong to which island, so the guest must not
// change the packing without the host. The guest keeps its OWN union-find (not mjENBL_ISLAND) for bit-
// identity; see mjc_world_guest.c. netphysd uses bit0 to prune asleep writes and bits 8+ for membership.
struct CubePose {
	double pos[3] = { 0, 0, 0 };
	double quat[4] = { 1, 0, 0, 0 };
	uint32_t gid = 0;
	uint32_t flags = 0;
};
namespace world_wire {
inline constexpr uint32_t OUT_MAGIC = 0x314F504Eu; // 'NPO1'
inline constexpr uint32_t IN_MAGIC = 0x3149504Eu; // 'NPI1'
inline constexpr int OUT_HEADER = 32, POSE_BYTES = 64, IN_HEADER = 8, OP_BYTES = 64;
inline void putU32(uint8_t* p, uint32_t v) {
	memcpy(p, &v, 4);
}
inline void putF64(uint8_t* p, double v) {
	memcpy(p, &v, 8);
}
inline uint32_t getU32(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}
inline uint64_t getU64(const uint8_t* p) {
	uint64_t v;
	memcpy(&v, p, 8);
	return v;
}
inline double getF64(const uint8_t* p) {
	double v;
	memcpy(&v, p, 8);
	return v;
}
// One op as its OP_BYTES record: the guest's IN buffer and the op log both lay it out this way.
inline void putWorldOp(uint8_t* r_record, WorldOp const& p_op) {
	putU32(r_record, p_op.opcode);
	putU32(r_record + 4, p_op.gid);
	switch (p_op.opcode) {
	case WORLD_HOLD_SAMPLE:
		netphys_hold_sample_write(r_record + 8, p_op.sampleKind, &p_op.sample);
		break;
	default:
		for (int c = 0; c < 7; c++) {
			putF64(r_record + 8 + (size_t)c * 8, p_op.p[c]);
		}
		break;
	}
}
inline WorldOp getWorldOp(const uint8_t* p_record) {
	WorldOp op;
	op.opcode = getU32(p_record);
	op.gid = getU32(p_record + 4);
	switch (op.opcode) {
	case WORLD_HOLD_SAMPLE:
		op.sampleKind = netphys_hold_sample_read(p_record + 8, &op.sample);
		break;
	default:
		for (int c = 0; c < 7; c++) {
			op.p[c] = getF64(p_record + 8 + (size_t)c * 8);
		}
		break;
	}
	return op;
}
} // namespace world_wire

// Stage E: the per-tick WorldOp log codec, shared by the owner (which folds its committed tick-op
// sequence into the fenced commit at authKey(GHOST_OPS_TAG, zone, tick)) and the hot ghost (which reads
// it back and replays it in lockstep). The layout is the guest IN-buffer op record verbatim (opcode u32,
// gid u32, p[7] f64 == 64 bytes), prefixed with a u32 count, all little-endian -- the one encoding, so
// what the owner feeds the sim is exactly what the ghost feeds its shadow, hence bit-identical.
inline ByteString serializeWorldOps(std::vector<WorldOp> const& p_ops) {
	using namespace world_wire;
	std::vector<uint8_t> bytes(4 + p_ops.size() * (size_t)OP_BYTES, 0);
	putU32(&bytes[0], (uint32_t)p_ops.size());
	for (size_t i = 0; i < p_ops.size(); i++) {
		putWorldOp(&bytes[4 + i * (size_t)OP_BYTES], p_ops[i]);
	}
	return ByteString((const char*)bytes.data(), bytes.size());
}
inline std::vector<WorldOp> deserializeWorldOps(ByteView p_blob) {
	using namespace world_wire;
	std::vector<WorldOp> ops;
	if (p_blob.size() < 4) {
		return ops;
	}
	const uint8_t* bytes = (const uint8_t*)p_blob.data();
	uint32_t count = getU32(bytes);
	for (uint32_t i = 0; i < count && 4 + (size_t)(i + 1) * (size_t)OP_BYTES <= p_blob.size(); i++) {
		ops.push_back(getWorldOp(bytes + 4 + (size_t)i * (size_t)OP_BYTES));
	}
	return ops;
}

namespace detail {

// Authority keyspace (spec/Hidama + netphys_gen.py; HidamaWt.cpp:44-76): tag byte, big-endian zone,
// big-endian gid. The ENCODE codecs live once in NetphysKeys.h (shared with the bring-up tools); these
// are the detail:: names the rest of the core uses, delegating there so there is a single definition.
inline ByteString authKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_gid) {
	return keys::authKey(p_tag, p_zone, p_gid);
}
inline ByteString valueU32(uint32_t p_value) {
	return keys::valueU32(p_value);
}
inline ByteString valueU64(uint64_t p_value) {
	return keys::valueU64(p_value);
}
inline uint32_t bigEndianU32(ByteView p_value) {
	uint32_t result = 0;
	for (int i = 0; i < 4 && i < (int)p_value.size(); i++) {
		result = (result << 8) | (uint8_t)p_value[i];
	}
	return result;
}
inline uint64_t bigEndianU64(ByteView p_value) {
	uint64_t result = 0;
	for (int i = 0; i < 8 && i < (int)p_value.size(); i++) {
		result = (result << 8) | (uint8_t)p_value[i];
	}
	return result;
}

} // namespace detail

// The authority rows a cube's STATE frame carries: the controls of its holder (tag 4, 0 when none) and its
// clock (tag 5).
struct CubeAuthority {
	uint32_t owner = 0;
	uint64_t clock = 0;
};

/*
 * rebacApply — the REBAC authority commit of Authority.lean (holds=9, owner/controls=4, clock=5), generic
 * over the seam-A Txn. The 1020 (not_committed) branch stays terminal CONFLICT -- never routed through
 * onError -- so the conflict is observable (the zero-forks proof). A RELEASE clears the controls with the
 * hold, as releaseTxn hands them back to the server: netphysd simulates a thrown cube itself, so the
 * thrower keeps no authority over it. A commit reports the controls and the clock it wrote through
 * r_committed, so netphysd keeps the rows without reading them back.
 */
template <class Txn>
typename Txn::template Result<int> rebacApply(Txn& p_txn,
                                              uint32_t p_zone,
                                              uint32_t p_gid,
                                              uint32_t p_player,
                                              int p_action,
                                              CubeAuthority* r_committed = nullptr) {
	try {
		std::optional<ByteString> holds = co_await p_txn.get(detail::authKey(9, p_zone, p_gid));
		std::optional<ByteString> owner = co_await p_txn.get(detail::authKey(4, p_zone, p_gid));
		std::optional<ByteString> clock = co_await p_txn.get(detail::authKey(5, p_zone, p_gid));
		uint64_t clockValue = clock.has_value() ? detail::bigEndianU64(*clock) : 0;
		uint32_t controller = owner.has_value() ? detail::bigEndianU32(*owner) : 0;
		bool blocked = holds.has_value() && detail::bigEndianU32(*holds) != p_player; // held by another
		if (p_action == ACTION_GRAB || p_action == ACTION_TAKE) {
			if (blocked) {
				co_return OUT_DENIED;
			}
			if (p_action == ACTION_GRAB) {
				p_txn.set(detail::authKey(9, p_zone, p_gid), detail::valueU32(p_player));
			}
			p_txn.set(detail::authKey(4, p_zone, p_gid), detail::valueU32(p_player)); // a grab takes controls too
			controller = p_player;
		} else if (p_action == ACTION_STATE) {
			if (controller != p_player) {
				co_return OUT_DENIED;
			}
			p_txn.set(detail::authKey(2, p_zone, p_gid), detail::valueU32(p_player)); // stand-in transform
		} else { // RELEASE
			if (!(holds.has_value() && detail::bigEndianU32(*holds) == p_player)) {
				co_return OUT_DENIED;
			}
			p_txn.clear(detail::authKey(9, p_zone, p_gid));
			p_txn.clear(detail::authKey(4, p_zone, p_gid)); // the controls go with the hold
			controller = 0;
		}
		p_txn.set(detail::authKey(5, p_zone, p_gid), detail::valueU64(clockValue + 1));
		co_await p_txn.commit();
		if (r_committed != nullptr) {
			*r_committed = CubeAuthority{ controller, clockValue + 1 };
		}
		co_return OUT_COMMITTED;
	} catch (TxnError& error) {
		if (error.code == TXN_NOT_COMMITTED) {
			co_return OUT_CONFLICT; // 1020: the observed conflict, terminal (never onError)
		}
		co_return OUT_ERR;
	}
}

// One browser peer: its fz_quic engine, keyed in the demux map by (ip,port). Prod uses the real
// (ip,port); the gate uses the sim peer address.
struct Peer {
	fz_quic* quic = nullptr;
	uint32_t ip = 0;
	uint16_t port = 0;
};

// The fixed authority tick: 64 Hz, the whole world's single-writer cadence (no RVV, no variable step).
inline constexpr uint64_t TICK_HZ = 64;
inline constexpr uint64_t TICK_PERIOD_US = 1000000 / TICK_HZ; // 15625 us

/*
 * NetphysCore<Txn> -- one authoritative MuJoCo world + its browser edge. `Txn` satisfies NetphysTxn.
 * `Io` is the async-IO driver (seam B). A single world is single-writer by design (one 64 Hz sim);
 * horizontal scale is N cores over disjoint worlds (Plan I "Scaling"). Every co_await'd method returns
 * the adapter's associated awaitable (`Txn::Result<T>`), so a gate instantiation is a Flow coroutine
 * and a netphysd instantiation a CTask coroutine, without libnetphys ever naming either runtime.
 */
template <class Txn, class Io = IIoDriver>
class NetphysCore {
public:
	explicit NetphysCore(Io& p_io) : io(p_io) {}

	// ---- configuration (the driver wires the world + edge; the layer stays runtime-neutral) ---------
	void setGuest(ByteView p_name, ByteView p_sha256, uint64_t p_arenaBytes, uint64_t p_maxInstrs) {
		guestName = ByteString(p_name);
		guestSha = ByteString(p_sha256);
		guestArenaBytes = p_arenaBytes;
		guestMaxInstrs = p_maxInstrs;
	}
	void setWorldZone(uint32_t p_zone) { worldZone = p_zone; }
	void setServerAddress(uint32_t p_ip, uint16_t p_port) {
		serverIp = p_ip;
		serverPort = p_port;
	}
	void addPeer(fz_quic* p_quic, uint32_t p_ip, uint16_t p_port) {
		peers[((uint64_t)p_ip << 16) | p_port] = Peer{ p_quic, p_ip, p_port };
	}

	// ---- seam A: authority, all relational, all through Txn (co_await'd; no flow type named) --------

	// The REBAC authority commit. Free function netphys::rebacApply(Txn&, ...); this member forwards to it,
	// so a driver can route GRAB/TAKE/STATE/RELEASE through the core.
	typename Txn::template Result<int> routeAuthority(Txn& p_txn, uint32_t p_gid, uint32_t p_player, int p_action) {
		co_return co_await rebacApply(p_txn, worldZone, p_gid, p_player, p_action);
	}

	// The referee guarded read-check-write. Carve: FlowRVStore.cpp doGuardedCommit, over Txn&. Staged
	// non-authority writes live in the HOST-side `pending` buffer, re-applied every attempt; a transient
	// (1007/1009/1021) replays via onError, 1020 (not_committed) is the terminal observed CONFLICT, and
	// 1101 (cancelled) always rethrows. Returns OUT_COMMITTED / OUT_DENIED / OUT_CONFLICT.
	typename Txn::template Result<int> doGuardedCommit(Txn& p_txn,
	                                                   ByteView p_authKey,
	                                                   uint32_t p_writer,
	                                                   uint64_t p_mode) {
		ByteString authKey(p_authKey);
		for (;;) {
			int transient = 0;
			try {
				std::optional<ByteString> current = co_await p_txn.get(authKey);
				uint32_t holder = current.has_value() ? detail::bigEndianU32(*current) : 0;
				bool allow = (p_mode == 0) ? (holder == 0 || holder == p_writer) : (holder == p_writer);
				if (!allow) {
					p_txn.reset();
					pending.clear();
					co_return OUT_DENIED;
				}
				for (std::pair<ByteString, std::optional<ByteString>> const& staged : pending) {
					if (staged.second.has_value())
						p_txn.set(staged.first, *staged.second);
					else
						p_txn.clear(staged.first);
				}
				if (p_mode == 0)
					p_txn.set(authKey, detail::valueU32(p_writer));
				else if (p_mode == 2)
					p_txn.clear(authKey);
				co_await p_txn.commit();
				p_txn.reset();
				pending.clear();
				co_return OUT_COMMITTED;
			} catch (TxnError& error) {
				if (error.code == TXN_OPERATION_CANCELLED)
					throw; // 1101: never swallowed
				if (error.code == TXN_NOT_COMMITTED) {
					p_txn.reset();
					pending.clear();
					co_return OUT_CONFLICT; // 1020: terminal, the observed conflict (fork-count==0 proof)
				}
				transient = error.code; // co_await is forbidden in a catch handler: onError after
			}
			co_await p_txn.onError(transient); // 1007/1009/1021: transient -> replay the attempt
		}
	}
	// Stage one non-authority write for the next guarded commit (nullopt value = a clear).
	void stage(ByteView p_key, std::optional<ByteString> p_value) {
		pending.emplace_back(ByteString(p_key), std::move(p_value));
	}

	// The relational evaluator (RelEngine, Txn-generic). Serves REBAC `check`, content-type, web_body,
	// AND the content-addressed guest-ELF asset fold -- rules and facts as DATA, never new engine code.
	typename Txn::template Result<Unit> query(Txn& p_txn,
	                                          ByteView p_predicate,
	                                          std::vector<std::optional<ByteString>> const& p_argPattern,
	                                          std::vector<std::vector<ByteString>>& p_solutions,
	                                          int p_fuel = 10000) {
		co_await RelEngine<Txn>::query(p_txn, p_predicate, p_argPattern, p_solutions, p_fuel);
		co_return Unit{};
	}

	// ---- the FlowRV rv64gc interpreter running the deterministic MuJoCo guest ----------------------

	// Load the guest ELF as DATA: the web_body-style ordered fold over the content-addressed asset
	// relation ("asset", name, sha256, chunk_i) -> bytes, resolved by a RelEngine query. Guest-as-data
	// in the logical DB -- iterating the guest never recompiles fdbserver or redeploys netphysd.
	typename Txn::template Result<Unit> loadGuestElf(Txn& p_txn, std::vector<uint8_t>& r_elf) {
		co_await RelEngine<Txn>::foldChunks(
		    p_txn, { ByteView("asset"), ByteView(guestName), ByteView(guestSha) }, r_elf);
		co_return Unit{};
	}

	// Load the guest ELF (asset fold) then run the carved rv64gc interpreter over it to completion (the
	// thin-Variant one-shot form: the guest does its mj_steps and writes poses/digest to its stdout
	// out-buffer, read back from capturedStdout). The interpreter is FlowRV.h -- verbatim decode/execute,
	// FENCE'd, with the Linux-syscall bridge routing clock_gettime/getrandom through `io` (seam B).
	typename Txn::template Result<Unit> loadAndStepWorld(Txn& p_txn) {
		std::vector<uint8_t> elf;
		co_await loadGuestElf(p_txn, elf);
		world = std::make_unique<FlowRV>();
		world->STACK_BYTES = guestArenaBytes;
		worldLoaded = !elf.empty() && world->loadElf(elf);
		worldRan = worldLoaded && world->run(io, guestMaxInstrs);
		lastStdout = world ? world->capturedStdout : std::string();
		co_return Unit{};
	}

	// ---- the RESIDENT per-tick world (the interactive-physics replacement for the one-shot batch) ----
	// Load the content-addressed guest ELF, start the interpreter, and advance it to its FIRST tick
	// boundary (the guest emits the initial pose set, then suspends on NETPHYS_TICK). After this returns
	// true the driver drives the world with stepWorldTick() tick by tick. The guest ELF is resolved the
	// same way as the batch path (the asset-relation fold), so a hot-swap is still a pure pointer
	// migration -- point guestSha at a new ELF and beginResidentWorld loads it with no redeploy.
	typename Txn::template Result<bool> beginResidentWorld(Txn& p_txn) {
		std::vector<uint8_t> elf;
		co_await loadGuestElf(p_txn, elf);
		world = std::make_unique<FlowRV>();
		world->STACK_BYTES = guestArenaBytes;
		worldLoaded = !elf.empty() && world->loadElf(elf);
		if (!worldLoaded) {
			residentReady = false;
			co_return false;
		}
		world->begin(io);
		FlowRV::RunR result = world->runSlice(io, guestMaxInstrs);
		residentReady = (result == FlowRV::R_TICK);
		co_return residentReady;
	}

	// Feed this tick's committed ops (in FDB commit order), resume the guest exactly one tick (it applies
	// the ops then runs ONE mj_step with contacts), and read back every cube pose + the world digest.
	// PURE COMPUTE, no Txn: the driver gathers the committed ops from FDB (seam A), calls this, then
	// persists/broadcasts the poses. Returns the awake-cube count, or -1 on fault/exit (world stops).
	int stepWorldTick(std::vector<WorldOp> const& p_ops, std::vector<CubePose>& r_poses, uint64_t& r_digest) {
		using namespace world_wire;
		if (!residentReady || !world) {
			return -1;
		}
		std::vector<uint8_t> in(IN_HEADER, 0);
		putU32(&in[0], IN_MAGIC);
		putU32(&in[4], (uint32_t)p_ops.size());
		for (WorldOp const& op : p_ops) {
			size_t off = in.size();
			in.resize(off + OP_BYTES, 0);
			putWorldOp(&in[off], op);
		}
		if (in.size() > world->tickInCap || !world->writeGuest(world->tickInPtr, in.data(), in.size())) {
			return -1;
		}
		world->resumeTick((int64_t)in.size());
		FlowRV::RunR result = world->runSlice(io, guestMaxInstrs);
		if (result != FlowRV::R_TICK) {
			residentReady = false;
			return -1;
		}
		return readWorldPoses(r_poses, r_digest);
	}

	// Read the poses the guest emitted at the current tick boundary; returns the awake-cube count.
	int readWorldPoses(std::vector<CubePose>& r_poses, uint64_t& r_digest) {
		using namespace world_wire;
		r_poses.clear();
		r_digest = 0;
		if (!world || world->tickOutLen < (uint64_t)OUT_HEADER) {
			return -1;
		}
		std::vector<uint8_t> out(world->tickOutLen);
		if (!world->readGuest(world->tickOutPtr, out.data(), out.size()) || getU32(&out[0]) != OUT_MAGIC) {
			return -1;
		}
		uint32_t ncube = getU32(&out[8]);
		uint32_t nactive = getU32(&out[12]);
		r_digest = getU64(&out[16]);
		for (uint32_t i = 0; i < ncube && OUT_HEADER + (size_t)(i + 1) * POSE_BYTES <= out.size(); i++) {
			const uint8_t* record = &out[OUT_HEADER + (size_t)i * POSE_BYTES];
			CubePose pose;
			for (int c = 0; c < 3; c++) {
				pose.pos[c] = getF64(record + (size_t)c * 8);
			}
			for (int c = 0; c < 4; c++) {
				pose.quat[c] = getF64(record + 24 + (size_t)c * 8);
			}
			pose.gid = getU32(record + 56);
			pose.flags = getU32(record + 60);
			r_poses.push_back(pose);
		}
		return (int)nactive;
	}
	bool residentWorldReady() const { return residentReady; }

	// Stage E: hand a warm resident world between cores (hot-ghost promotion). A ghost that wins a fenced
	// claim transfers its already-stepped FlowRV VM -- holding mjData at the shadow tick -- into the new
	// owner Island, so the taken-over island resumes from the ghost's current tick with NO genesis replay.
	// The resident guest cannot be loaded mid-trajectory, so the warm VM itself is what carries the state.
	std::unique_ptr<FlowRV> detachWorld() {
		residentReady = false;
		worldLoaded = false;
		return std::move(world);
	}
	void attachWorld(std::unique_ptr<FlowRV> p_world) {
		world = std::move(p_world);
		worldLoaded = world != nullptr;
		residentReady = worldLoaded;
	}

	// Stop the resident guest cleanly (resume with the negative shutdown sentinel).
	void stopResidentWorld() {
		if (world && residentReady) {
			world->resumeTick(-1);
			world->runSlice(io, guestMaxInstrs);
			residentReady = false;
		}
	}

	// The fixed 64 Hz world tick: step the MuJoCo guest via the carved interpreter, then snapshot the
	// world's deterministic digest to FDB (seam A) as the authoritative checkpoint. The per-cube
	// EntityPacket STATE feed goes out through broadcastState()/stepEdge(); authority GRAB/TAKE/RELEASE
	// route through routeAuthority(). (The resident-guest / per-cube-pose extraction is a later stage;
	// the one-shot thin-Variant run is the determinism-safe shape the de-risk mandated.)
	typename Txn::template Result<Unit> tick(Txn& p_txn) {
		co_await loadAndStepWorld(p_txn);
		std::optional<uint64_t> digest = digestFromStdout(lastStdout, "MJC");
		if (digest.has_value()) {
			int transient = 0;
			try {
				p_txn.set(detail::authKey(WORLD_SNAPSHOT_TAG, worldZone, 0), detail::valueU64(*digest));
				co_await p_txn.commit();
				p_txn.reset();
				co_return Unit{};
			} catch (TxnError& error) {
				if (error.code == TXN_OPERATION_CANCELLED)
					throw;
				if (error.code == TXN_NOT_COMMITTED) {
					p_txn.reset();
					co_return Unit{};
				}
				transient = error.code;
			}
			co_await p_txn.onError(transient);
		}
		co_return Unit{};
	}

	// ---- seam B: the browser edge, sans-io fz_quic driven through IIoDriver --------------------------

	// One sans-io pump round: udp_poll -> fz_quic_incoming (demux to the (ip,port) Peer), then every
	// peer's fz_quic_prepare -> udp_send. Loop ownership stays in the driver (epoll in netphysd, the
	// co_await pump in the gate); this is the one sans-io step they call. Returns the next wake deadline
	// (min of fz_quic_next_wake over peers, capped at the 64 Hz tick) for the driver to sleep until.
	uint64_t stepEdge(uint64_t p_now) {
		uint8_t buffer[FZ_WT_DATAGRAM_MAX + 400];
		for (int round = 0; round < 64; round++) {
			uint32_t fromIp = 0;
			uint16_t fromPort = 0;
			size_t received = io.udp_poll(&fromIp, &fromPort, buffer, sizeof buffer);
			if (received == 0)
				break;
			auto peer = peers.find(((uint64_t)fromIp << 16) | fromPort);
			if (peer != peers.end() && peer->second.quic)
				fz_quic_incoming(peer->second.quic, buffer, received, fromIp, fromPort, serverIp, serverPort, p_now);
		}
		uint64_t wake = p_now + TICK_PERIOD_US;
		for (std::pair<const uint64_t, Peer>& entry : peers) {
			fz_quic* quic = entry.second.quic;
			if (!quic)
				continue;
			for (int round = 0; round < 64; round++) {
				size_t count = 0;
				uint32_t toIp = 0;
				uint16_t toPort = 0;
				fz_quic_prepare(quic, p_now, buffer, sizeof buffer, &count, &toIp, &toPort);
				if (count == 0)
					break;
				io.udp_send(toIp, toPort, buffer, count);
			}
			uint64_t peerWake = fz_quic_next_wake(quic, p_now);
			if (peerWake < wake)
				wake = peerWake;
		}
		return wake;
	}

	// Broadcast one cube's EntityPacket (STATE feed) to every connected session. Pure wire + fz; the
	// driver then pumps it out with stepEdge().
	void broadcastState(EntityPacket const& p_packet) {
		uint8_t bytes[ENTITY_PACKET_BYTES];
		encodeEntityPacket(p_packet, bytes);
		for (std::pair<const uint64_t, Peer>& entry : peers)
			if (entry.second.quic)
				fz_quic_send_datagram(entry.second.quic, bytes, ENTITY_PACKET_BYTES);
	}

	// ---- results / accessors (the gate reads these to assert the determinism digest) ---------------
	std::string const& lastWorldStdout() const { return lastStdout; }
	bool worldFaulted() const { return world && world->faulted; }
	bool worldExited() const { return worldRan; }
	// Parse "<label> <16 hex>\n" out of the captured guest stdout (the thin-Variant pose/digest buffer).
	static std::optional<uint64_t> digestFromStdout(std::string const& p_out, const char* p_label) {
		std::string key = std::string(p_label) + " ";
		for (size_t pos = p_out.find(key); pos != std::string::npos; pos = p_out.find(key, pos + 1)) {
			if (pos != 0 && p_out[pos - 1] != '\n')
				continue;
			uint64_t value = 0;
			bool any = false;
			for (size_t i = pos + key.size(); i < p_out.size(); i++) {
				char character = p_out[i];
				int nibble;
				if (character >= '0' && character <= '9')
					nibble = character - '0';
				else if (character >= 'a' && character <= 'f')
					nibble = character - 'a' + 10;
				else
					break;
				value = (value << 4) | (uint64_t)nibble;
				any = true;
			}
			if (any)
				return value;
		}
		return std::nullopt;
	}

private:
	static constexpr uint8_t WORLD_SNAPSHOT_TAG = 11; // the authority tag the world checkpoint lands on

	Io& io;
	std::map<uint64_t, Peer> peers; // demux key = (uint64_t(ip) << 16) | port
	std::vector<std::pair<ByteString, std::optional<ByteString>>> pending; // guarded-commit stage buffer

	uint32_t serverIp = 0;
	uint16_t serverPort = 0;
	uint32_t worldZone = 7777;

	ByteString guestName = "mujoco-guest";
	ByteString guestSha;
	uint64_t guestArenaBytes = uint64_t(256) * 1024 * 1024;
	uint64_t guestMaxInstrs = 20000000000ull;

	std::unique_ptr<FlowRV> world;
	bool worldLoaded = false, worldRan = false, residentReady = false;
	std::string lastStdout;
	// EntityPacket / rot codecs live in NetphysWire.h (pure functions, no Txn/Io).
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSCORE_H
