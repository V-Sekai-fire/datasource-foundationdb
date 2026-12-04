// lease_differential.cpp -- Stage C differential check: the REAL C++ lease transactions
// (NetphysLease.h) against the machine-checked oracle domain/spec/Hidama/IslandLease.lean (PR #74,
// reconciled with the fork's claim policy and a monotone release in hidama-fdb #123).
//
// The Lean `apply`/`writes` state machine is ported here as `refApply` (a few lines, no dependency);
// the ACTUAL leaseClaim/leaseRenew/leaseTransfer/leaseCommitTick/leaseRelease run over an in-memory Txn
// that satisfies the NetphysTxn seam-A concept (serializable single-thread == the Lean's serialized fold).
// We replay IslandLease.lean's own #guard scenarios (the claim policy, the release and the split-brain
// crux) and the model's shrunk release counterexample through BOTH and assert identical (wrote?, owner,
// epoch, tick). If they ever diverge, the C++ has drifted from the proof. No FDB, no flow: this is the
// pure-logic gate, mirroring the Lean's.
#include "fdbserver/netphys/NetphysLease.h"

#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>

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
		std::suspend_never initial_suspend() noexcept { return {}; } // run eagerly
		std::suspend_always final_suspend() noexcept { return {}; } // keep the frame so the value is readable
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
	bool await_ready() const noexcept { return true; } // the awaited coroutine already ran to final_suspend
	void await_suspend(std::coroutine_handle<>) const noexcept {}
	T await_resume() { return std::move(handle.promise().value); }
	T get() { return std::move(handle.promise().value); }
};

// ---- an in-memory Txn satisfying the seam-A concept (serializable, single-threaded) ----------------
struct MemTxn {
	std::map<std::string, std::string>* store;
	std::map<std::string, std::optional<std::string>> buffered; // staged writes (nullopt == a clear)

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
		for (auto const& w : buffered) {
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

// ---- the ORACLE: domain/spec/Hidama/IslandLease.lean `apply`, ported verbatim ------------------------
struct RefRecord {
	uint64_t owner, epoch, expiry, tick;
};
// returns (record', wrote?) exactly as Lean `apply`.
static std::pair<RefRecord, bool> refClaim(RefRecord r, uint64_t me, uint64_t now, uint64_t ttl) {
	if (r.owner != me && now < r.expiry)
		return { r, false }; // another owner's lease is still live: the fork's claim policy
	return { RefRecord{ me, r.epoch + 1, now + ttl, r.tick }, true }; // epoch += 1, tick untouched
}
static std::pair<RefRecord, bool> refRenew(RefRecord r, uint64_t me, uint64_t e, uint64_t now, uint64_t ttl) {
	if (r.owner == me && r.epoch == e)
		return { RefRecord{ r.owner, r.epoch, now + ttl, r.tick }, true };
	return { r, false };
}
static std::pair<RefRecord, bool> refTransfer(RefRecord r,
                                              uint64_t frm,
                                              uint64_t dst,
                                              uint64_t e,
                                              uint64_t now,
                                              uint64_t ttl) {
	if (r.owner == frm && r.epoch == e)
		return { RefRecord{ dst, r.epoch + 1, now + ttl, r.tick }, true };
	return { r, false };
}
static std::pair<RefRecord, bool> refCommit(RefRecord r,
                                            uint64_t me,
                                            uint64_t e,
                                            uint64_t prevTick,
                                            uint64_t now,
                                            uint64_t ttl) {
	if (r.owner == me && r.epoch == e && r.tick == prevTick)
		return { RefRecord{ r.owner, r.epoch, now + ttl, r.tick + 1 }, true };
	return { r, false };
}
// A release is a transfer to nobody (owner 0, expiry 0) that bumps the epoch, so it never goes backwards.
static std::pair<RefRecord, bool> refRelease(RefRecord r, uint64_t me, uint64_t e) {
	if (r.owner == me && r.epoch == e)
		return { RefRecord{ 0, r.epoch + 1, 0, r.tick }, true };
	return { r, false };
}

// ---- the C++ side: run a lease op over MemTxn, read the resulting durable record --------------------
static const uint32_t ZONE = 0;
static void seed(std::map<std::string, std::string>& store, RefRecord r) {
	store.clear();
	store[netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0)] =
	    netphys::keys::leaseValue(r.owner, r.epoch, r.expiry);
	store[netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0)] = netphys::keys::valueU64(r.tick);
}
static RefRecord readRec(std::map<std::string, std::string>& store) {
	auto l = netphys::keys::parseLease(store[netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0)]);
	uint64_t tick = netphys::keys::parseU64(store[netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0)]);
	return RefRecord{ l ? l->owner : 0, l ? l->epoch : 0, l ? l->expiry : 0, tick };
}

static int g_fail = 0;
static void expectRec(const char* what, RefRecord got, RefRecord ref, bool wroteGot, bool wroteRef) {
	bool ok = wroteGot == wroteRef && got.owner == ref.owner && got.epoch == ref.epoch && got.tick == ref.tick;
	std::printf(
	    "  %-46s cpp(wrote=%d owner=%llu epoch=%llu tick=%llu) lean(wrote=%d owner=%llu epoch=%llu tick=%llu) %s\n",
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
	if (!ok)
		g_fail++;
}

int main() {
	std::printf("lease_differential -- C++ NetphysLease.h vs IslandLease.lean `apply` (#guard scenarios)\n");
	std::map<std::string, std::string> store;
	RefRecord r0{ 7, 1, 1000, 0 }; // IslandLease.lean r0 (owner 7, epoch 1), tick 0

	// 1. claim 9 at now=1000, the moment r0's lease expires -> epoch 2, owner 9 (Lean #guard).
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, 1000, 1000).get();
		auto ref = refClaim(r0, 9, 1000, 1000);
		expectRec("claim(9): bumps epoch, installs owner", readRec(store), ref.first, c.claimed, ref.second);
	}
	// 2. renew by a non-owner rejected; by the owner accepted (Lean #guard).
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseRenew(tx, ZONE, 8, 1, 0, 1000).get();
		expectRec("renew(8) by non-owner: rejected",
		          readRec(store),
		          refRenew(r0, 8, 1, 0, 1000).first,
		          w,
		          refRenew(r0, 8, 1, 0, 1000).second);
	}
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseRenew(tx, ZONE, 7, 1, 0, 1000).get();
		expectRec("renew(7) by owner: accepted",
		          readRec(store),
		          refRenew(r0, 7, 1, 0, 1000).first,
		          w,
		          refRenew(r0, 7, 1, 0, 1000).second);
	}
	// 3. the per-tick commit CASes the tick: right prevTick commits, stale prevTick rejected (Lean #guard).
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 0, 0, 1000, {}).get();
		expectRec("commit(7,e1,prev0): committed, tick->1",
		          readRec(store),
		          refCommit(r0, 7, 1, 0, 0, 1000).first,
		          o == netphys::LEASE_COMMITTED,
		          refCommit(r0, 7, 1, 0, 0, 1000).second);
	}
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 5, 0, 1000, {}).get();
		expectRec("commit(7,e1,prev5): stale tick rejected",
		          readRec(store),
		          refCommit(r0, 7, 1, 5, 0, 1000).first,
		          o == netphys::LEASE_COMMITTED,
		          refCommit(r0, 7, 1, 5, 0, 1000).second);
	}
	// 4. transfer hands the island to a new owner, bumps the epoch (Lean #guard).
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseTransfer(tx, ZONE, 7, 1, 9, 0, 1000).get();
		expectRec("transfer(7->9): owner 9, epoch 2",
		          readRec(store),
		          refTransfer(r0, 7, 9, 1, 0, 1000).first,
		          w,
		          refTransfer(r0, 7, 9, 1, 0, 1000).second);
	}
	// 5. the split-brain crux, end to end (Lean #guard): 7 commits tick0->1 @e1; 9 claims (false positive)
	//    -> e2; 7's stale-epoch commit is FENCED; 9 commits @e2. Run the whole serialized history on the
	//    C++ over one store, mirroring the Lean fold, and compare each step to the oracle.
	{
		seed(store, r0);
		RefRecord ref = r0;
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 0, 0, 1000, {}).get();
			auto rr = refCommit(ref, 7, 1, 0, 0, 1000);
			ref = rr.first;
			expectRec(
			    "split-brain: 7 commits tick0->1 @e1", readRec(store), ref, o == netphys::LEASE_COMMITTED, rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, 1000, 1000).get();
			auto rr = refClaim(ref, 9, 1000, 1000);
			ref = rr.first;
			expectRec("split-brain: 9 claims -> e2", readRec(store), ref, c.claimed, rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 7, 1, 1, 0, 1000, {}).get();
			auto rr = refCommit(ref, 7, 1, 1, 0, 1000);
			ref = rr.first;
			expectRec("split-brain: 7's stale-epoch commit FENCED",
			          readRec(store),
			          ref,
			          o == netphys::LEASE_COMMITTED,
			          rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			int o = netphys::leaseCommitTick(tx, ZONE, 9, 2, 1, 0, 1000, {}).get();
			auto rr = refCommit(ref, 9, 2, 1, 0, 1000);
			ref = rr.first;
			expectRec("split-brain: 9 commits @e2", readRec(store), ref, o == netphys::LEASE_COMMITTED, rr.second);
		}
	}
	// 6. the claim policy (Lean #guard): a claim against another owner's LIVE lease is refused, so a
	//    healthy owner is never preempted; the owner's own re-claim is admitted.
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, 500, 1000).get(); // now=500 < expiry=1000
		auto ref = refClaim(r0, 9, 500, 1000);
		expectRec("claim(9) vs live owner 7: refused", readRec(store), ref.first, c.claimed, ref.second);
	}
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 7, 500, 1000).get();
		auto ref = refClaim(r0, 7, 500, 1000);
		expectRec("claim(7) by the live owner: admitted", readRec(store), ref.first, c.claimed, ref.second);
	}
	// 7. release is fenced on both owner and epoch, hands the island to nobody, and the next claim bumps
	//    past the released epoch (Lean #guard).
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseRelease(tx, ZONE, 8, 1).get();
		auto ref = refRelease(r0, 8, 1);
		expectRec("release(8) by non-owner: refused", readRec(store), ref.first, w, ref.second);
	}
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseRelease(tx, ZONE, 7, 0).get();
		auto ref = refRelease(r0, 7, 0);
		expectRec("release(7,e0) at a stale epoch: refused", readRec(store), ref.first, w, ref.second);
	}
	{
		seed(store, r0);
		RefRecord ref = r0;
		{
			MemTxn tx{ &store, {} };
			bool w = netphys::leaseRelease(tx, ZONE, 7, 1).get();
			auto rr = refRelease(ref, 7, 1);
			ref = rr.first;
			expectRec("release(7) by owner: nobody, epoch 2", readRec(store), ref, w, rr.second);
		}
		{
			MemTxn tx{ &store, {} };
			netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 9, 0, 1000).get();
			auto rr = refClaim(ref, 9, 0, 1000);
			ref = rr.first;
			expectRec("claim(9) after the release: epoch 3", readRec(store), ref, c.claimed, rr.second);
		}
	}

	// 8. the model's shrunk release counterexample, pasted unchanged from hidama-fdb #123.
	// clang-format off
	// hidama system-witnesses (#80), Plausible seed 0x5EED: the release-reset counterexample, shrunk.
	// Expected: the monotone release (owner 0, epoch + 1). Fork main clears the key on release, so the
	// reclaim restarts at epoch 1 and a second owner commits under epoch 1.
	{
		seed(store, RefRecord{ 0, 0, 0, 0 });
		{ MemTxn tx{ &store, {} }; netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 2, 1, 2).get(); expectRec("release-reset: claim(2,1,2)", readRec(store), RefRecord{ 2, 1, 3, 0 }, c.claimed, true); }
		{ MemTxn tx{ &store, {} }; int o = netphys::leaseCommitTick(tx, ZONE, 2, 1, 0, 2, 2, {}).get(); expectRec("release-reset: commit(2,1,0,2,2)", readRec(store), RefRecord{ 2, 1, 4, 1 }, o == netphys::LEASE_COMMITTED, true); }
		{ MemTxn tx{ &store, {} }; bool w = netphys::leaseRelease(tx, ZONE, 2, 1).get(); expectRec("release-reset: release(2,1)", readRec(store), RefRecord{ 0, 2, 0, 1 }, w, true); }
		{ MemTxn tx{ &store, {} }; netphys::ClaimResult c = netphys::leaseClaim(tx, ZONE, 1, 1, 2).get(); expectRec("release-reset: claim(1,1,2)", readRec(store), RefRecord{ 1, 3, 3, 1 }, c.claimed, true); }
		{ MemTxn tx{ &store, {} }; int o = netphys::leaseCommitTick(tx, ZONE, 1, 1, 1, 2, 2, {}).get(); expectRec("release-reset: commit(1,1,1,2,2)", readRec(store), RefRecord{ 1, 3, 3, 1 }, o == netphys::LEASE_COMMITTED, false); }
	}
	// clang-format on

	std::printf("RESULT: %s\n",
	            g_fail == 0 ? "C++ lease MATCHES the Lean oracle on every scenario" : "DIVERGENCES FOUND");
	return g_fail == 0 ? 0 : 1;
}
