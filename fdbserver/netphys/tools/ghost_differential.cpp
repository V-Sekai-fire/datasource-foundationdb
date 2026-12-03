// ghost_differential.cpp -- Stage E (warm-standby hot ghost) differential check: the REAL C++ failover
// transactions (NetphysLease.h leaseClaim / leaseCommitTick / leaseAdoptCheckpoint) against the
// machine-checked oracle domain/spec/Hidama/IslandLease.lean (PR #74). It extends lease_differential.cpp
// to the ghost path: the fenced claim + the one-shot adopt_checkpoint, and the two split-brain hazards
// the Stage E design must survive -- a false-positive claim against an alive-but-slow owner
// (IslandLease.lean `slow_owner_fenced`) and a returning SIGKILLed owner (`returning_owner_fenced`).
//
// adopt_checkpoint is not an op in the Lean `apply` enum (the Lean models the control plane: claim /
// renew / transfer / commit). It is a fence-guarded state write that JUMPS the tick rather than CASing
// it, so its correctness reduces to the SAME fence the Lean proves: a write is admitted iff
// (owner == me AND epoch == myEpoch). We model that as `refAdopt` (the fence guard + tick := target) and
// assert the real leaseAdoptCheckpoint matches it, including the crux -- after a ghost adopts, the dead
// owner's late commit at its old epoch writes NOTHING (no double-write). No FDB, no flow: pure logic.
#include "fdbserver/netphys/NetphysLease.h"

#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using netphys::ByteString;
using netphys::ByteView;
using netphys::TxnError;
using netphys::Unit;

// ---- a synchronous, eager coroutine Result: the whole chain runs to completion at the call site -----
template <class T>
struct Sync {
	struct promise_type {
		T value{};
		Sync get_return_object() { return Sync{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_never initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(T p_value) { value = std::move(p_value); }
		void unhandled_exception() { std::terminate(); }
	};
	std::coroutine_handle<promise_type> handle;
	explicit Sync(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	Sync(Sync&& p_other) noexcept : handle(p_other.handle) { p_other.handle = nullptr; }
	Sync(const Sync&) = delete;
	~Sync() {
		if (handle) {
			handle.destroy();
		}
	}
	bool await_ready() const noexcept { return true; }
	void await_suspend(std::coroutine_handle<>) const noexcept {}
	T await_resume() { return std::move(handle.promise().value); }
	T get() { return std::move(handle.promise().value); }
};

// ---- an in-memory Txn satisfying the seam-A concept (serializable, single-threaded == the Lean fold) --
struct MemTxn {
	std::map<std::string, std::string>* store;
	std::map<std::string, std::optional<std::string>> buffered;

	template <class T>
	using Result = Sync<T>;

	Sync<std::optional<ByteString>> get(ByteView p_key) {
		std::string key(p_key);
		auto b = buffered.find(key);
		if (b != buffered.end()) {
			co_return b->second.has_value() ? std::optional<ByteString>(*b->second) : std::optional<ByteString>{};
		}
		auto s = store->find(key);
		co_return s != store->end() ? std::optional<ByteString>(s->second) : std::optional<ByteString>{};
	}
	void set(ByteView p_key, ByteView p_value) { buffered[std::string(p_key)] = std::string(p_value); }
	void clear(ByteView p_key) { buffered[std::string(p_key)] = std::nullopt; }
	Sync<Unit> commit() {
		for (std::pair<const std::string, std::optional<std::string>> const& w : buffered) {
			if (w.second.has_value()) {
				(*store)[w.first] = *w.second;
			} else {
				store->erase(w.first);
			}
		}
		buffered.clear();
		co_return Unit{};
	}
	Sync<Unit> onError(int) {
		buffered.clear();
		co_return Unit{};
	}
	void reset() { buffered.clear(); }
};

// ---- the ORACLE: IslandLease.lean `apply`, plus the adopt fence (same guard, tick jump) --------------
struct RefRecord {
	uint64_t owner, epoch, expiry, tick;
};
static std::pair<RefRecord, bool> refClaim(RefRecord r, uint64_t me, uint64_t now, uint64_t ttl) {
	return { RefRecord{ me, r.epoch + 1, now + ttl, r.tick }, true }; // claim: epoch += 1, tick untouched
}
static std::pair<RefRecord, bool> refCommit(RefRecord r,
                                            uint64_t me,
                                            uint64_t e,
                                            uint64_t prevTick,
                                            uint64_t now,
                                            uint64_t ttl) {
	if (r.owner == me && r.epoch == e && r.tick == prevTick) {
		return { RefRecord{ r.owner, r.epoch, now + ttl, r.tick + 1 }, true };
	}
	return { r, false };
}
// adopt: the fence guard (owner == me AND epoch == e), then the tick is SET to `target` (not CAS'd).
static std::pair<RefRecord, bool> refAdopt(RefRecord r,
                                           uint64_t me,
                                           uint64_t e,
                                           uint64_t target,
                                           uint64_t now,
                                           uint64_t ttl) {
	if (r.owner == me && r.epoch == e) {
		return { RefRecord{ r.owner, r.epoch, now + ttl, target }, true };
	}
	return { r, false };
}

// ---- drive the real C++ lease op over MemTxn, read back the durable record --------------------------
static const uint32_t ZONE = 0;
static void seed(std::map<std::string, std::string>& store, RefRecord r) {
	store.clear();
	store[netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0)] =
	    netphys::keys::leaseValue(r.owner, r.epoch, r.expiry);
	store[netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0)] = netphys::keys::valueU64(r.tick);
}
static RefRecord readRec(std::map<std::string, std::string>& store) {
	std::optional<netphys::keys::LeaseRecord> l =
	    netphys::keys::parseLease(store[netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0)]);
	uint64_t tick = netphys::keys::parseU64(store[netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0)]);
	return RefRecord{ l ? l->owner : 0, l ? l->epoch : 0, l ? l->expiry : 0, tick };
}

static int g_fail = 0;
static void expectRec(const char* what, RefRecord got, RefRecord ref, bool wroteGot, bool wroteRef) {
	bool ok = wroteGot == wroteRef && got.owner == ref.owner && got.epoch == ref.epoch && got.tick == ref.tick;
	std::printf(
	    "  %-50s cpp(wrote=%d owner=%llu epoch=%llu tick=%llu) lean(wrote=%d owner=%llu epoch=%llu tick=%llu) %s\n",
	    what,
	    (int)wroteGot,
	    (unsigned long long)got.owner,
	    (unsigned long long)got.epoch,
	    (unsigned long long)got.tick,
	    (int)wroteRef,
	    (unsigned long long)ref.owner,
	    (unsigned long long)ref.epoch,
	    (unsigned long long)ref.tick,
	    ok ? "OK" : "DIVERGED");
	if (!ok) {
		g_fail++;
	}
}

int main() {
	std::printf("ghost_differential -- Stage E failover (claim + adopt_checkpoint) vs IslandLease.lean fence\n");
	std::map<std::string, std::string> store;
	const uint64_t FAR = 1'000'000'000ull; // a now past any expiry: the ghost has decided the owner is dead
	RefRecord r0{ 7, 1, 1000, 0 }; // owner 7, epoch 1, tick 0 (the Lean r0)

	// 1. adopt_checkpoint by the lease holder JUMPS the durable tick (no prevTick CAS). A ghost that just
	//    claimed epoch 2 adopts its shadow tick 68, straight from durable tick 0 -- one write, no replay.
	{
		seed(store, RefRecord{ 9, 2, 1000, 0 });
		MemTxn tx{ &store, {} };
		int o = netphys::leaseAdoptCheckpoint(tx, ZONE, 9, 2, 68, 0, 1000, {}).get();
		std::pair<RefRecord, bool> ref = refAdopt(RefRecord{ 9, 2, 1000, 0 }, 9, 2, 68, 0, 1000);
		expectRec("adopt(9,e2)->tick68: jumps the durable tick",
		          readRec(store),
		          ref.first,
		          o == netphys::LEASE_COMMITTED,
		          ref.second);
	}
	// 2. adopt by a STALE epoch is fenced (a ghost that lost the claim race must write nothing).
	{
		seed(store, RefRecord{ 9, 2, 1000, 5 });
		MemTxn tx{ &store, {} };
		int o = netphys::leaseAdoptCheckpoint(tx, ZONE, 7, 1, 68, 0, 1000, {}).get();
		std::pair<RefRecord, bool> ref = refAdopt(RefRecord{ 9, 2, 1000, 5 }, 7, 1, 68, 0, 1000);
		expectRec(
		    "adopt(7,e1) stale-epoch: FENCED", readRec(store), ref.first, o == netphys::LEASE_COMMITTED, ref.second);
	}

	// 3. slow_owner_fenced (IslandLease.lean, lines 227-231). Owner 7 is alive but slow; the ghost
	//    (wrongly) claims -> epoch 2; owner 7's later commit at epoch 1 is FENCED, writes nothing. Run the
	//    whole serialized history on the REAL C++ and compare each step to the oracle.
	{
		seed(store, r0);
		RefRecord ref = r0;
		{
			MemTxn tx{ &store, {} };
			netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, FAR, 1000).get();
			std::pair<RefRecord, bool> rr = refClaim(ref, 9, FAR, 1000);
			ref = rr.first;
			expectRec("slow-owner: ghost 9 claims (false positive) -> e2", readRec(store), ref, c.claimed, rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 0, 0, 1000, {}).get();
			std::pair<RefRecord, bool> rr = refCommit(ref, 7, 1, 0, 0, 1000);
			ref = rr.first;
			expectRec("slow-owner: alive owner 7's commit @e1 FENCED",
			          readRec(store),
			          ref,
			          o == netphys::LEASE_COMMITTED,
			          rr.second);
		}
	}

	// 4. the ghost-failover split-brain crux end to end: owner 7 commits tick0->1; ghost 9 claims (owner
	//    dead) -> e2; ghost 9 adopts its shadow tick 9 in one checkpoint; the RETURNING owner 7's late
	//    commit at e1 is FENCED (returning_owner_fenced), so there is no double-write. Exactly one writer.
	{
		seed(store, r0);
		RefRecord ref = r0;
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 0, 0, 1000, {}).get();
			std::pair<RefRecord, bool> rr = refCommit(ref, 7, 1, 0, 0, 1000);
			ref = rr.first;
			expectRec("failover: owner 7 commits tick0->1 @e1",
			          readRec(store),
			          ref,
			          o == netphys::LEASE_COMMITTED,
			          rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, FAR, 1000).get();
			std::pair<RefRecord, bool> rr = refClaim(ref, 9, FAR, 1000);
			ref = rr.first;
			expectRec("failover: ghost 9 fenced-claims -> e2", readRec(store), ref, c.claimed, rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseAdoptCheckpoint(tx, ZONE, 9, 2, 9, 0, 1000, {}).get();
			std::pair<RefRecord, bool> rr = refAdopt(ref, 9, 2, 9, 0, 1000);
			ref = rr.first;
			expectRec("failover: ghost 9 adopts shadow tick9 @e2",
			          readRec(store),
			          ref,
			          o == netphys::LEASE_COMMITTED,
			          rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 1, 0, 1000, {}).get();
			std::pair<RefRecord, bool> rr = refCommit(ref, 7, 1, 1, 0, 1000);
			ref = rr.first;
			expectRec("failover: returning owner 7's commit @e1 FENCED (no double-write)",
			          readRec(store),
			          ref,
			          o == netphys::LEASE_COMMITTED,
			          rr.second);
		}
	}

	std::printf("RESULT: %s\n",
	            g_fail == 0 ? "C++ ghost failover MATCHES the Lean fence on every scenario" : "DIVERGENCES FOUND");
	return g_fail == 0 ? 0 : 1;
}
