/*
 * NetphysLease.h — Plan I Stage C: the island-lease + epoch fence (the one load-bearing primitive).
 *
 * A faithful C++ port of the PROVEN design: hidama `spike/5025-island-lease` (lease.py) + the
 * epoch/heartbeat `spike/5027-warm-standby` (lease2.py), whose invariants are machine-checked in
 * `domain/spec/Hidama/IslandLease.lean` (PR #74; claim and release reconciled in hidama-fdb #123). DO NOT
 * redesign — the Lean is the oracle, and `tools/lease_differential.cpp` differential-checks these
 * functions against it on its #guard scenarios.
 *
 * The one primitive: a lease `authKey(LEASE_TAG, zone, 0) -> (owner, epoch, expiry)` in FDB. claim /
 * renew / transfer / commit / release are single SERIALIZABLE FDB transactions -- FDB's commit IS the
 * agreement (no Paxos/Raft of our own). The lease is BOTH authority (who may write the island) AND the
 * routing directory (read it to find an island's owner).
 *
 * THE FENCE (split-brain guard): every owner write checks (owner == me AND epoch == my_epoch) in the
 * SAME serializable txn as the write, so a superseded owner is CAS-rejected -- this IS the Lean
 * `at_most_one_writer` / `stale_epoch_rejected`. `claim`/`transfer`/`release` BUMP the epoch;
 * `renew`/`commit` KEEP it. A release is a transfer to nobody, so an island's epoch never goes backwards
 * and a reclaim never reuses an epoch. The per-tick commit additionally CASes a durable tick (prevTick ->
 * prevTick+1): the no-double-apply invariant that makes failover bit-identical (`failover_resume`).
 * expiry governs failover LATENCY only (the TTL), never correctness.
 *
 * These are free functions templated over the NetphysTxn concept (seam A), exactly like rebacApply, and
 * they follow doGuardedCommit's serializable read-check-write discipline: a 1020 (not_committed) is the
 * terminal observed CONFLICT, 1101 (cancelled) always rethrows, and 1007/1009/1021 replay via onError.
 * No flow / fdbclient / fdbserver type is named, so the carve stays sealed.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSLEASE_H
#define FDBSERVER_NETPHYS_NETPHYSLEASE_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"

#include <coroutine> // the lease txns are co_await-based; this header must not lean on a consumer for it
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace netphys {

// The result of a claim attempt. claimed == false means a live owner still holds the island (the
// expiry has not passed) or the serializable claim lost its race; the epoch/tick are then unset.
struct ClaimResult {
	bool claimed = false;
	uint64_t epoch = 0; // the epoch we now hold (bumped past the previous owner's) -- the fence token
	uint64_t tick = 0; // the durable committed tick we inherit (claim preserves it -> bit-identical resume)
};

// The outcome of a fenced per-tick commit.
enum LeaseCommitOutcome : int {
	LEASE_COMMITTED = 0, // wrote tick prevTick+1 (+ the staged state) under our held epoch
	LEASE_FENCED = 1, // we no longer hold (owner/epoch moved) OR the tick was stale: nothing written
	LEASE_CONFLICT = 2 // 1020: a serializable conflict, terminal (retry the whole tick)
};

// The owner of a released lease: nobody (owner 0 in IslandLease.lean). No node id is 0: netphysd refuses
// NETPHYSD_NODE_ID=0 in lease mode and maps a zero machine-id hash to 1. So no node passes the fence of a
// released record, and every lease reader takes this owner as unowned, the same as a missing key.
inline constexpr uint64_t LEASE_OWNER_NOBODY = 0;

// Read the lease (the routing directory + the claim/renew decision input). nullopt == never leased; an
// owner of LEASE_OWNER_NOBODY == released. Both mean the island is unowned.
template <class Txn>
typename Txn::template Result<std::optional<keys::LeaseRecord>> leaseRead(Txn& p_txn, uint32_t p_zone) {
	std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
	if (!raw.has_value()) {
		co_return std::optional<keys::LeaseRecord>{};
	}
	co_return keys::parseLease(*raw);
}

/*
 * claim — a takeover. Port of lease2.py `claim_fenced` with 5025's expiry policy: claim iff the island
 * is free (never leased, or released with expiry 0), EXPIRED, or already ours (a live other owner blocks
 * us). The claim BUMPS the epoch (the fence that will CAS-reject the old owner) -- past a released epoch
 * too, so a reclaim never reuses one -- and reads back the durable committed tick (claim PRESERVES it --
 * the Lean models claim as epoch += 1 with tick untouched). The epoch bump itself is unconditional once
 * we decide to claim; that is exactly why the Lean split-brain proof covers a false-positive claim
 * against an alive-but-slow owner.
 */
template <class Txn>
typename Txn::template Result<ClaimResult> leaseClaim(Txn& p_txn,
                                                      uint32_t p_zone,
                                                      uint64_t p_me,
                                                      uint64_t p_nowMs,
                                                      uint64_t p_ttlMs) {
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (cur.has_value() && cur->owner != p_me && cur->expiry > p_nowMs) {
				p_txn.reset();
				co_return ClaimResult{ false, 0, 0 }; // held by a live owner (expiry is the latency policy)
			}
			uint64_t newEpoch = cur.has_value() ? cur->epoch + 1 : 1; // claim BUMPS the epoch
			std::optional<ByteString> sraw = co_await p_txn.get(keys::authKey(keys::LEASE_STATE_TAG, p_zone, 0));
			uint64_t tick = sraw.has_value() ? keys::parseU64(*sraw) : 0; // claim PRESERVES the durable tick
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0), keys::leaseValue(p_me, newEpoch, p_nowMs + p_ttlMs));
			co_await p_txn.commit();
			p_txn.reset();
			co_return ClaimResult{ true, newEpoch, tick };
		} catch (TxnError& error) {
			if (error.code == TXN_OPERATION_CANCELLED) {
				throw; // 1101: never swallowed
			}
			if (error.code == TXN_NOT_COMMITTED) {
				p_txn.reset();
				co_return ClaimResult{ false, 0, 0 }; // 1020: another claimer won the serializable race
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

// renew — the owner extends its expiry; epoch UNCHANGED; FENCED. LEASE_FENCED == we were fenced out
// (another node claimed, bumping the epoch past ours) -> the driver drops the island. A conflict or a
// timeout saw no move of the lease: LEASE_CONFLICT, and the next pass renews again.
template <class Txn>
typename Txn::template Result<int> leaseRenew(Txn& p_txn,
                                              uint32_t p_zone,
                                              uint64_t p_me,
                                              uint64_t p_epoch,
                                              uint64_t p_nowMs,
                                              uint64_t p_ttlMs) {
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (!cur.has_value() || cur->owner != p_me || cur->epoch != p_epoch) {
				p_txn.reset();
				co_return LEASE_FENCED; // (owner == me AND epoch == my_epoch) failed
			}
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0), keys::leaseValue(p_me, p_epoch, p_nowMs + p_ttlMs));
			co_await p_txn.commit();
			p_txn.reset();
			co_return LEASE_COMMITTED;
		} catch (TxnError& error) {
			switch (error.code) {
			case TXN_OPERATION_CANCELLED:
				throw;
			case TXN_NOT_COMMITTED:
			case TXN_TIMED_OUT:
				p_txn.reset();
				co_return LEASE_CONFLICT;
			default:
				break;
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

// transfer — the merge handoff frm -> to in one txn; FENCED on frm's (owner, epoch), BUMPS the epoch so
// frm is fenced out. Not wired into a merge yet (Stage D); provided as the proven lease primitive.
template <class Txn>
typename Txn::template Result<bool> leaseTransfer(Txn& p_txn,
                                                  uint32_t p_zone,
                                                  uint64_t p_from,
                                                  uint64_t p_epoch,
                                                  uint64_t p_to,
                                                  uint64_t p_nowMs,
                                                  uint64_t p_ttlMs) {
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (!cur.has_value() || cur->owner != p_from || cur->epoch != p_epoch) {
				p_txn.reset();
				co_return false;
			}
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0),
			          keys::leaseValue(p_to, cur->epoch + 1, p_nowMs + p_ttlMs)); // BUMP the epoch on handoff
			co_await p_txn.commit();
			p_txn.reset();
			co_return true;
		} catch (TxnError& error) {
			if (error.code == TXN_OPERATION_CANCELLED) {
				throw;
			}
			if (error.code == TXN_NOT_COMMITTED) {
				p_txn.reset();
				co_return false;
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

// release — the owner relinquishes an island it holds (the Stage D split hands a separated island back
// so another node can claim it). A transfer to nobody, as IslandLease.lean `release`: the record stays,
// with owner LEASE_OWNER_NOBODY, the epoch bumped and expiry 0, so the next claim is admitted at once and
// bumps again. Clearing the key instead would restart the epoch at 1 and let a second owner commit under
// an epoch the first already used. FENCED: only if we still hold it at our epoch, so a superseded
// owner's release is a no-op. false == we were already fenced out (nothing to release).
template <class Txn>
typename Txn::template Result<bool> leaseRelease(Txn& p_txn, uint32_t p_zone, uint64_t p_me, uint64_t p_epoch) {
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (!cur.has_value() || cur->owner != p_me || cur->epoch != p_epoch) {
				p_txn.reset();
				co_return false; // already fenced out: not ours to release
			}
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0),
			          keys::leaseValue(LEASE_OWNER_NOBODY, cur->epoch + 1, 0));
			co_await p_txn.commit();
			p_txn.reset();
			co_return true;
		} catch (TxnError& error) {
			if (error.code == TXN_OPERATION_CANCELLED) {
				throw;
			}
			if (error.code == TXN_NOT_COMMITTED) {
				p_txn.reset();
				co_return false;
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

/*
 * commit — the gated per-tick write. In ONE serializable txn: verify we still hold the lease (owner ==
 * me AND epoch == my_epoch), CAS the durable tick (== prevTick -> prevTick+1), apply the caller's staged
 * state writes (the island's cube transforms + digest), and renew the expiry. A superseded owner's
 * commit is rejected having written NOTHING -- this plus the monotone epoch is the split-brain proof.
 * `p_stateWrites` are the island's state mutations (nullopt value == a clear), applied only inside the
 * fence, exactly as doGuardedCommit replays its `pending` buffer.
 *
 * Only this node commits under its epoch. So when the tick is one past prevTick under (me, epoch), an
 * earlier send of these same writes landed: on a resend (`p_resend`, the same bytes as an earlier send
 * from prevTick) or on a replay after a 1021, that is LEASE_COMMITTED, not a fence. A 1031 timeout
 * returns LEASE_CONFLICT, as a 1020 does: the commit may still land, and the caller sends the same
 * writes again (IslandTickChain).
 */
template <class Txn>
typename Txn::template Result<int> leaseCommitTick(
    Txn& p_txn,
    uint32_t p_zone,
    uint64_t p_me,
    uint64_t p_epoch,
    uint64_t p_prevTick,
    uint64_t p_nowMs,
    uint64_t p_ttlMs,
    std::vector<std::pair<ByteString, std::optional<ByteString>>> const& p_stateWrites,
    bool p_resend = false) {
	bool unknownResult = false;
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (!cur.has_value() || cur->owner != p_me || cur->epoch != p_epoch) {
				p_txn.reset();
				co_return LEASE_FENCED; // the fence rejected us: owner/epoch moved on
			}
			std::optional<ByteString> sraw = co_await p_txn.get(keys::authKey(keys::LEASE_STATE_TAG, p_zone, 0));
			uint64_t curTick = sraw.has_value() ? keys::parseU64(*sraw) : 0;
			if (curTick != p_prevTick) {
				p_txn.reset();
				if (curTick == p_prevTick + 1 && (p_resend || unknownResult)) {
					co_return LEASE_COMMITTED; // an earlier send of these writes landed
				}
				co_return LEASE_FENCED; // stale tick: another writer advanced it (no double-apply)
			}
			for (std::pair<ByteString, std::optional<ByteString>> const& staged : p_stateWrites) {
				if (staged.second.has_value()) {
					p_txn.set(staged.first, *staged.second);
				} else {
					p_txn.clear(staged.first);
				}
			}
			p_txn.set(keys::authKey(keys::LEASE_STATE_TAG, p_zone, 0), keys::valueU64(p_prevTick + 1));
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0), keys::leaseValue(p_me, p_epoch, p_nowMs + p_ttlMs));
			co_await p_txn.commit();
			p_txn.reset();
			co_return LEASE_COMMITTED;
		} catch (TxnError& error) {
			switch (error.code) {
			case TXN_OPERATION_CANCELLED:
				throw;
			case TXN_NOT_COMMITTED:
			case TXN_TIMED_OUT:
				p_txn.reset();
				co_return LEASE_CONFLICT; // 1020 is terminal; a 1031 commit may still land
			case TXN_COMMIT_UNKNOWN_RESULT:
				unknownResult = true; // the replay may find this commit landed
				break;
			default:
				break;
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

// The state writes an owner's world staged when it stepped from the chain's tick, and whether an earlier
// send of them may have landed.
struct StagedTick {
	std::vector<std::pair<ByteString, std::optional<ByteString>>> stateWrites;
	bool sent = false;
};

/*
 * IslandTickChain — one island's tick commits as netphysd's owner loop drives them: the epoch the node
 * holds, the durable tick it commits from, and the attempt its world staged. Each turn the loop asks
 * stepsWorld(); when the world steps, the loop stages the turn's writes, sends them with
 * leaseCommitStaged, and hands the outcome to resolve(). tools/lease_differential.cpp drives this same
 * struct through hidama-fdb #138's owner-loop schedules.
 */
struct IslandTickChain {
	uint64_t epoch = 0;
	uint64_t tick = 0;
	std::optional<StagedTick> staged;

	// The world steps only when no attempt is staged, so it is always the durable log plus at most this
	// one attempt (#138's appliedMatchesLog, strict reading).
	bool stepsWorld() const { return !staged.has_value(); }
	void stage(std::vector<std::pair<ByteString, std::optional<ByteString>>> p_stateWrites) {
		staged = StagedTick{ std::move(p_stateWrites), false };
	}
	// A commit advances the tick. Any other outcome keeps the attempt: after a LEASE_CONFLICT (a 1020, or a
	// commit that timed out and may still land) the same writes go again, so a tick one past ours under our
	// epoch can only be this attempt landing. A fenced island keeps it with its world.
	void resolve(int p_outcome) {
		switch (p_outcome) {
		case LEASE_COMMITTED:
			tick++;
			staged.reset();
			break;
		default:
			if (staged.has_value()) {
				staged->sent = true;
			}
			break;
		}
	}
	// A chain kept with its world after a fence continues under this node's re-claim only while the
	// durable tick is still the one it commits from: every tick commit advances it, so no other node has
	// committed a tick of the island since. Its staged attempt then goes again under the new epoch.
	bool resumes(ClaimResult const& p_claim) {
		if (!p_claim.claimed || p_claim.tick != tick) {
			return false;
		}
		epoch = p_claim.epoch;
		return true;
	}
};

// The island tick a node's frames and heartbeats carry (contract-entity-packet PropPayload.lean). Under a
// lease (p_lease) it is the chain's durable tick, which every node that hosts the island after this one
// continues; without one, the node's own count of the ticks it stepped. One source, so a frame and a
// heartbeat never disagree.
inline uint64_t islandTick(IslandTickChain const* p_lease, uint64_t p_simTicks) {
	return p_lease != nullptr ? p_lease->tick : p_simTicks;
}

// Whether an island's poses are a committed tick's, so a frame of them may go out.
inline bool posesCommitted(IslandTickChain const* /*p_lease*/) {
	return true;
}

// Send the chain's staged attempt as the fenced per-tick commit from the chain's tick.
template <class Txn>
typename Txn::template Result<int> leaseCommitStaged(Txn& p_txn,
                                                     uint32_t p_zone,
                                                     uint64_t p_me,
                                                     IslandTickChain const& p_chain,
                                                     uint64_t p_nowMs,
                                                     uint64_t p_ttlMs) {
	co_return co_await leaseCommitTick(p_txn,
	                                   p_zone,
	                                   p_me,
	                                   p_chain.epoch,
	                                   p_chain.tick,
	                                   p_nowMs,
	                                   p_ttlMs,
	                                   p_chain.staged->stateWrites,
	                                   p_chain.staged->sent);
}

/*
 * adoptCheckpoint — Plan I Stage E: a hot ghost that already holds the island's current real-time state
 * jumps the durable tick STRAIGHT to `p_tick` in ONE fenced txn, with no per-tick CAS replay of the
 * detection-gap ticks. Port of the PROVEN spike/5027-warm-standby `lease2.py adopt_checkpoint`. Unlike
 * commit, it does NOT CAS the previous tick (prevTick -> prevTick+1): a ghost's shadow is ahead of the
 * dead owner's durable tick, so there is no previous tick to match -- it SETS the tick. Soundness rests
 * on two facts, not on the tick CAS: (1) the epoch fence (owner == me AND epoch == my_epoch, checked in
 * this same serializable txn) makes us the SOLE writer, so no other node is advancing the tick; and
 * (2) the sim is deterministic, so the ghost's state at `p_tick` is bit-identical to what the dead
 * owner's per-tick commit chain would have produced -- the invariant IslandLease.lean `failover_resume`
 * states as deterministic replay. Only ever called by a ghost that has ALREADY won the fenced claim
 * (leaseClaim bumped the epoch), so `p_me`/`p_epoch` are the just-claimed fence token. The jump is the
 * whole point: it collapses the cold standby's gap-tick replay to a single write (the sub-tick handoff).
 */
template <class Txn>
typename Txn::template Result<int> leaseAdoptCheckpoint(
    Txn& p_txn,
    uint32_t p_zone,
    uint64_t p_me,
    uint64_t p_epoch,
    uint64_t p_tick,
    uint64_t p_nowMs,
    uint64_t p_ttlMs,
    std::vector<std::pair<ByteString, std::optional<ByteString>>> const& p_stateWrites) {
	for (;;) {
		int transient = 0;
		try {
			std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::LEASE_TAG, p_zone, 0));
			std::optional<keys::LeaseRecord> cur = raw.has_value() ? keys::parseLease(*raw) : std::nullopt;
			if (!cur.has_value() || cur->owner != p_me || cur->epoch != p_epoch) {
				p_txn.reset();
				co_return LEASE_FENCED; // the fence rejected us: owner/epoch moved on
			}
			for (std::pair<ByteString, std::optional<ByteString>> const& staged : p_stateWrites) {
				if (staged.second.has_value()) {
					p_txn.set(staged.first, *staged.second);
				} else {
					p_txn.clear(staged.first);
				}
			}
			p_txn.set(keys::authKey(keys::LEASE_STATE_TAG, p_zone, 0), keys::valueU64(p_tick)); // JUMP, not CAS
			p_txn.set(keys::authKey(keys::LEASE_TAG, p_zone, 0), keys::leaseValue(p_me, p_epoch, p_nowMs + p_ttlMs));
			co_await p_txn.commit();
			p_txn.reset();
			co_return LEASE_COMMITTED;
		} catch (TxnError& error) {
			if (error.code == TXN_OPERATION_CANCELLED) {
				throw;
			}
			if (error.code == TXN_NOT_COMMITTED) {
				p_txn.reset();
				co_return LEASE_CONFLICT; // 1020: terminal, the observed serializable conflict
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSLEASE_H
