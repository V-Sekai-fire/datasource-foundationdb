/*
 * NetphysCore.h — Plan I Stage 1: the libnetphys templated core skeleton.
 *
 * The runtime-neutral heart of the layer. Templated over a `Txn` (the NetphysTxn concept, seam A) and
 * handed an `IIoDriver&` (seam B), so it names no flow / fdbclient / fdbserver-internal type. The GATE
 * instantiates NetphysCore<FlowTxnAdapter> inside the fdbserver test build; netphysd instantiates
 * NetphysCore<FdbCTxnAdapter> and its closure stays flow-free (the Nix why-depends seal, Stage 7).
 *
 * STATUS: SKELETON + STUBS. Bodies are filled in mechanically once (a) the FENCE/FENCE.I interpreter
 * fix lands on `v-sekai-fire/main` (the de-risk spike is mid-committing it to FlowRVStore.cpp) and the
 * real interpreter is rebased in, and (b) the box frees for a build. Each stub names its carve source
 * at f247af82ed. Nothing here is compiled yet (Plan I Stage 1 = editing only).
 *
 * WHAT CARVES IN HERE (see CARVE_MAP.md for the full move/stay table):
 *   - the FlowRV rv64gc interpreter      <- FlowRVStore.cpp:212-370 step(), :504-645 _run loop
 *   - rebacApply / guarded-commit        <- FlowRVStore.cpp:446-502, HidamaWt.cpp:81-108
 *   - the RelEngine relational evaluator <- RelEngine.{h,cpp} (templated over Txn)
 *   - EntityPacket + rot swing-twist     <- NetphysWire.h (ported from spec/Hidama/EntityPacket.lean)
 *   - the fz_quic WT demux + per-peer map <- new; fz_quic.h sans-io calls driven via IIoDriver
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSCORE_H
#define FDBSERVER_NETPHYS_NETPHYSCORE_H
#pragma once

#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysWire.h"

#include <coroutine> // the carved core is co_await-based; libnetphys must not lean on a consumer for this
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

// fz_quic is the sans-io transport core; it is linked into libnetphys (buildInputs = contrib/fz) and
// carries no flow dependency. Opaque here; driven through IIoDriver in stepEdge().
extern "C" {
struct fz_quic;
}

namespace netphys {

// The referee outcomes the guest / wire observe (HidamaWt.cpp:28, FlowRVStore.cpp doGuardedCommit).
enum Outcome : int { OUT_COMMITTED = 0, OUT_DENIED = 1, OUT_CONFLICT = 2, OUT_ERR = 3 };

// The authority action codes the wire carries (NetphysWire.h WireOp; HidamaWt.cpp:27).
enum AuthAction : int { ACTION_GRAB = 0, ACTION_TAKE = 1, ACTION_STATE = 2, ACTION_RELEASE = 3 };

namespace detail {

// Authority keyspace (spec/Hidama + netphys_gen.py; HidamaWt.cpp:44-76): tag byte, big-endian zone,
// big-endian gid. Carried verbatim out of the Flow workload; the only change is std bytes for StringRef.
inline ByteString authKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_gid) {
	ByteString key(9, '\0');
	key[0] = (char)p_tag;
	for (int i = 0; i < 4; i++) {
		key[1 + i] = (char)(p_zone >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		key[5 + i] = (char)(p_gid >> (24 - 8 * i));
	}
	return key;
}
inline ByteString valueU32(uint32_t p_value) {
	ByteString value(4, '\0');
	for (int i = 0; i < 4; i++) {
		value[i] = (char)(p_value >> (24 - 8 * i));
	}
	return value;
}
inline ByteString valueU64(uint64_t p_value) {
	ByteString value(8, '\0');
	for (int i = 0; i < 8; i++) {
		value[i] = (char)(p_value >> (56 - 8 * i));
	}
	return value;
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

/*
 * rebacApply — the REBAC authority commit, carved VERBATIM from HidamaWt.cpp:104-136 (Authority.lean:
 * holds=9, owner/controls=4, clock=5), made `Txn`-generic. The only edits versus the Flow original are
 * the seam swaps the carve mandates: `Transaction tr(cx)` + `tr.get/set/clear/commit` -> the `Txn&`
 * seam-A methods, `Optional<Value>` -> `std::optional<ByteString>`, and `catch (Error&) e.code()` ->
 * `catch (TxnError&) e.code`. The 1020 (not_committed) branch stays terminal CONFLICT -- never routed
 * through onError -- so the conflict is observable (the zero-forks proof). Logic unchanged.
 */
template <class Txn>
typename Txn::template Result<int> rebacApply(Txn& p_txn,
                                              uint32_t p_zone,
                                              uint32_t p_gid,
                                              uint32_t p_player,
                                              int p_action) {
	try {
		std::optional<ByteString> holds = co_await p_txn.get(detail::authKey(9, p_zone, p_gid));
		std::optional<ByteString> owner = co_await p_txn.get(detail::authKey(4, p_zone, p_gid));
		std::optional<ByteString> clock = co_await p_txn.get(detail::authKey(5, p_zone, p_gid));
		uint64_t clockValue = clock.has_value() ? detail::bigEndianU64(*clock) : 0;
		bool blocked = holds.has_value() && detail::bigEndianU32(*holds) != p_player; // held by another
		if (p_action == ACTION_GRAB || p_action == ACTION_TAKE) {
			if (blocked) {
				co_return OUT_DENIED;
			}
			if (p_action == ACTION_GRAB) {
				p_txn.set(detail::authKey(9, p_zone, p_gid), detail::valueU32(p_player));
			}
			p_txn.set(detail::authKey(4, p_zone, p_gid), detail::valueU32(p_player)); // a grab takes controls too
		} else if (p_action == ACTION_STATE) {
			uint32_t controller = owner.has_value() ? detail::bigEndianU32(*owner) : 0;
			if (controller != p_player) {
				co_return OUT_DENIED;
			}
			p_txn.set(detail::authKey(2, p_zone, p_gid), detail::valueU32(p_player)); // stand-in transform
		} else { // RELEASE
			if (!(holds.has_value() && detail::bigEndianU32(*holds) == p_player)) {
				co_return OUT_DENIED;
			}
			p_txn.clear(detail::authKey(9, p_zone, p_gid));
		}
		p_txn.set(detail::authKey(5, p_zone, p_gid), detail::valueU64(clockValue + 1));
		co_await p_txn.commit();
		co_return OUT_COMMITTED;
	} catch (TxnError& error) {
		if (error.code == TXN_NOT_COMMITTED) {
			co_return OUT_CONFLICT; // 1020: the observed conflict, terminal (never onError)
		}
		co_return OUT_ERR;
	}
}

// One browser peer: its fz_quic engine, keyed in the demux map by (ip,port). Prod uses full
// NetworkAddress-equivalent (ip,port); the gate uses the sim peer address.
struct Peer {
	fz_quic* quic = nullptr;
	uint32_t ip = 0;
	uint16_t port = 0;
};

/*
 * NetphysCore<Txn> — one authoritative MuJoCo world + its browser edge. `Txn` satisfies NetphysTxn.
 * `Io` is the async-IO driver (seam B). A single world is single-writer by design (one 64 Hz sim);
 * horizontal scale is N cores over disjoint worlds (Plan I "Scaling").
 */
template <class Txn, class Io = IIoDriver>
class NetphysCore {
public:
	NetphysCore(Io& p_io) : io(p_io) {}

	// ---- seam A: authority, all relational, all through Txn (co_await'd; no flow type named) --------

	// The REBAC authority commit. Carve: HidamaWt.cpp:81-108 rebacApply, made Txn-generic. Returns an
	// Outcome; TXN_NOT_COMMITTED -> OUT_CONFLICT (observed, not retried).
	// auto rebacApply(Txn& tr, uint32_t zone, uint32_t gid, uint32_t player, int action)
	//     -> /* awaitable<int> */;                                                     // TODO carve

	// The referee guarded read-check-write. Carve: FlowRVStore.cpp:454-502 doGuardedCommit. Staged
	// non-authority writes live in `pending` (host-side), re-applied each attempt; 1020 is terminal.
	// See INetphysTxn.h for the full contract this body must honour.
	// auto doGuardedCommit(Txn& tr, ByteView authKey, uint32_t writer, uint64_t mode)
	//     -> /* awaitable<int> */;                                                     // TODO carve
	// std::vector<std::pair<ByteString, std::optional<ByteString>>> pending;           // the stage buffer

	// The relational evaluator: predicate(argumentPattern) -> solutions, goal-directed, fuel-bounded,
	// key-ordered (deterministic). Carve: RelEngine.{h,cpp}, template param Txn replacing Transaction*.
	// Serves REBAC `check`, content-type, web_body, AND the content-addressed guest-ELF asset fold.
	// auto query(Txn& tr, ByteView predicate, std::vector<std::optional<ByteString>> const& argPattern,
	//            std::vector<std::vector<ByteString>>& solutions, int fuel = 10000)
	//     -> /* awaitable<void> */;                                                     // TODO carve

	// ---- the FlowRV rv64gc interpreter running the deterministic MuJoCo guest ----------------------

	// Load the guest ELF by resolving its content-addressed asset relation (an ordered-range-fold
	// query over `asset(name,sha256,chunk_i)->bytes`), then run the rv64gc interpreter over the f64
	// MuJoCo guest. Carve: FlowRVStore.cpp:212-370 step() + :504-645 _run; flowrvstore_guest.h.
	// REBASE GATE: the real interpreter carve rebases onto the FENCE/FENCE.I'd main (do NOT copy the
	// pre-FENCE step() -- it lacks the 0x0f FENCE opcode the MuJoCo guest emits).
	// auto loadAndStepWorld(Txn& tr) -> /* awaitable<void> */;                          // TODO carve

	// ---- seam B: the browser edge, sans-io fz_quic driven through IIoDriver --------------------------

	// One sans-io pump round: udp_poll -> fz_quic_incoming (demux to the (ip,port) Peer) ->
	// take_datagram -> decode EntityPacket req -> rebacApply/guarded-commit -> on COMMITTED apply to
	// the MuJoCo world + broadcast STATE via send_datagram -> fz_quic_prepare -> udp_send. Returns the
	// next wake deadline (min of fz_quic_next_wake over peers and the 64 Hz tick) for the outer loop.
	// uint64_t stepEdge(uint64_t now);                                                  // TODO fill

	// The fixed 64 Hz world tick: mj_step the guest, snapshot to FDB (seam A), broadcast STATE.
	// auto tick(Txn& tr) -> /* awaitable<void> */;                                      // TODO fill

private:
	Io& io;
	std::map<uint64_t, Peer> peers; // demux key = (uint64_t(ip) << 16) | port
	// EntityPacket / rot codecs live in NetphysWire.h (pure functions, no Txn/Io).
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSCORE_H
