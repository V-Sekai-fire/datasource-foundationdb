// lease_differential.cpp -- Stage C differential check: the REAL C++ lease transactions
// (NetphysLease.h) against the machine-checked oracle domain/spec/Hidama/IslandLease.lean (PR #74,
// reconciled with the fork's claim policy and a monotone release in hidama-fdb #123).
//
// The Lean `apply`/`writes` state machine is the shared reference fold in IslandLeaseReference.h;
// the ACTUAL leaseClaim/leaseRenew/leaseTransfer/leaseCommitTick/leaseRelease run over an in-memory Txn
// that satisfies the NetphysTxn seam-A concept (serializable single-thread == the Lean's serialized fold).
// We replay IslandLease.lean's own #guard scenarios (the claim policy, the release and the split-brain
// crux) and the model's shrunk release counterexample through BOTH and assert identical (wrote?, owner,
// epoch, tick). If they ever diverge, the C++ has drifted from the proof. Section 9 replays hidama-fdb
// #138's owner-loop schedules through netphysd's IslandTickChain over a MemTxn that fails commits the way
// the FDB client does. No FDB, no flow: this is the pure-logic gate, mirroring the Lean's.
#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/tools/IslandLeaseReference.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

using netphys::ByteString;
using netphys::ByteView;
using netphys::TxnError;
using netphys::Unit;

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

// ---- 9. the owner loop's tick commit under FDB faults: hidama-fdb #138's owner-loop schedules ----------
// netphysd drives each island through netphys::IslandTickChain. Each turn, an attempt the chain still
// holds goes again first; then, if the chain says the world steps, the loop steps it, stages the turn's
// writes and sends them. Here a world is the list of payloads it stepped, and each attempt writes its
// payload as the op-log entry of the tick it commits from, so the durable log is GHOST_OPS_TAG[0, tick).
// The checks are #138's: the owner's world is the log plus at most its one staged attempt
// (appliedMatchesLog, the strict reading), a fence needs the lease to have moved (noFalseFence), and a
// commit holds the payload its attempt carried (noUnknownCountedAsSuccess).
static const uint64_t TTL = 1000;

struct OwnerNode {
	OwnerNode(uint64_t p_id, char p_name) : id(p_id), name(p_name) {}
	uint64_t id = 0;
	char name = 'A';
	netphys::IslandTickChain chain;
	std::vector<std::string> world;
	bool worldUp = false;
	int turns = 0;
};

struct OwnerLoopRig {
	std::map<std::string, std::string> store;
	MemFaults faults;
};

static std::string opLogKey(uint64_t p_tick) {
	return netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, ZONE, (uint32_t)p_tick);
}
static std::optional<std::string> storedValue(OwnerLoopRig const& p_rig, std::string const& p_key) {
	auto at = p_rig.store.find(p_key);
	return at != p_rig.store.end() ? std::optional<std::string>(at->second) : std::optional<std::string>{};
}
static bool holdsLease(OwnerLoopRig const& p_rig, OwnerNode const& p_node) {
	std::optional<std::string> raw = storedValue(p_rig, netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0));
	std::optional<netphys::keys::LeaseRecord> lease = raw ? netphys::keys::parseLease(*raw) : std::nullopt;
	return lease.has_value() && lease->owner == p_node.id && lease->epoch == p_node.chain.epoch;
}
static std::vector<std::string> durableLog(OwnerLoopRig const& p_rig) {
	std::optional<std::string> raw =
	    storedValue(p_rig, netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0));
	uint64_t tick = raw ? netphys::keys::parseU64(*raw) : 0;
	std::vector<std::string> log;
	log.reserve(tick);
	for (uint64_t logged = 0; logged < tick; logged++) {
		log.push_back(storedValue(p_rig, opLogKey(logged)).value_or("?"));
	}
	return log;
}
static std::string stagedPayload(netphys::IslandTickChain const& p_chain) {
	return p_chain.staged.has_value() ? p_chain.staged->stateWrites.front().second.value_or("?") : "-";
}
static std::string joined(std::vector<std::string> const& p_items) {
	std::string out = "[";
	for (std::string const& item : p_items) {
		out += (out.size() > 1 ? " " : "") + item;
	}
	return out + "]";
}
static bool g_planted = false; // a planted control runs: a broken check is what it must show
static int g_caught = 0;
static void expectLoop(const char* p_what, bool p_ok, std::string const& p_detail) {
	if (g_planted) {
		std::printf("  %-52s %-40s %s\n", p_what, p_detail.c_str(), p_ok ? "MISSED" : "CAUGHT");
		g_caught += p_ok ? 0 : 1;
		return;
	}
	std::printf("  %-52s %-40s %s\n", p_what, p_detail.c_str(), p_ok ? "OK" : "DIVERGED");
	if (!p_ok) {
		g_fail++;
	}
}

// appliedMatchesLog, strict: the owner's world is the durable log, or the log plus its staged attempt.
static void checkWorld(OwnerLoopRig const& p_rig, OwnerNode const& p_node, const char* p_what) {
	std::vector<std::string> log = durableLog(p_rig);
	std::vector<std::string> withStaged = log;
	if (p_node.chain.staged.has_value()) {
		withStaged.push_back(stagedPayload(p_node.chain));
	}
	bool owner = p_node.worldUp && holdsLease(p_rig, p_node);
	bool ok = !owner || p_node.world == log || p_node.world == withStaged;
	expectLoop(
	    p_what, ok, "world=" + joined(p_node.world) + " log=" + joined(log) + " staged=" + stagedPayload(p_node.chain));
}

// One send of the staged attempt, as netphysd makes it (a failed task reads as LEASE_CONFLICT, the
// runToCompletion default), and the checks on its verdict.
static int sendStaged(OwnerLoopRig& p_rig, OwnerNode& p_node, uint64_t p_now, const char* p_what) {
	uint64_t prevTick = p_node.chain.tick;
	std::string payload = stagedPayload(p_node.chain);
	MemTxn txn{ &p_rig.store, {}, &p_rig.faults };
	int outcome = valueOr(netphys::leaseCommitStaged(txn, ZONE, p_node.id, p_node.chain, p_now, TTL),
	                      (int)netphys::LEASE_CONFLICT);
	switch (outcome) {
	case netphys::LEASE_COMMITTED: {
		std::string logged = storedValue(p_rig, opLogKey(prevTick)).value_or("-");
		expectLoop(p_what, logged == payload, "COMMITTED " + payload + ", logged " + logged);
		break;
	}
	case netphys::LEASE_FENCED: {
		bool held = holdsLease(p_rig, p_node);
		expectLoop(p_what, !held, "FENCED " + payload + (held ? ", lease still mine" : ", lease moved"));
		p_node.worldUp = false;
		break;
	}
	default:
		break;
	}
	p_node.chain.resolve(outcome);
	return outcome;
}

// One owner-loop turn, as netphysd's tick loop runs it.
static int ownerTurn(OwnerLoopRig& p_rig, OwnerNode& p_node, uint64_t p_now, const char* p_what) {
	if (!p_node.chain.stepsWorld()) {
		int outcome = sendStaged(p_rig, p_node, p_now, p_what);
		if (outcome != netphys::LEASE_COMMITTED) {
			return outcome;
		}
	}
	p_node.turns++;
	std::string payload = std::string(1, p_node.name) + std::to_string(p_node.turns);
	p_node.world.push_back(payload);
	p_node.chain.stage({ { opLogKey(p_node.chain.tick), payload } });
	return sendStaged(p_rig, p_node, p_now, p_what);
}

// A claim, as netphysd's claim pass makes it. A world this node kept after a fence continues when its
// chain resumes; otherwise the winner loads its world from the durable log. Returns whether it resumed.
static bool claimIsland(OwnerLoopRig& p_rig, OwnerNode& p_node, uint64_t p_now) {
	MemTxn txn{ &p_rig.store, {}, &p_rig.faults };
	netphys::ClaimResult claim = valueOr(netphys::leaseClaim(txn, ZONE, p_node.id, p_now, TTL), netphys::ClaimResult{});
	if (!p_node.world.empty() && p_node.chain.resumes(claim)) {
		p_node.worldUp = true;
		return true;
	}
	if (claim.claimed) {
		p_node.chain = netphys::IslandTickChain{ claim.epoch, claim.tick, std::nullopt };
		p_node.world = durableLog(p_rig);
		p_node.worldUp = true;
	}
	return false;
}

// netphysd's renew pass drops the island when this is true, its runToCompletion default included.
static bool renewDropsIsland(OwnerLoopRig& p_rig, OwnerNode const& p_node, uint64_t p_now) {
	MemTxn txn{ &p_rig.store, {}, &p_rig.faults };
	return valueOr(netphys::leaseRenew(txn, ZONE, p_node.id, p_node.chain.epoch, p_now, TTL),
	               (int)netphys::LEASE_CONFLICT) == netphys::LEASE_FENCED;
}

static void ownerLoopSchedules() {
	std::printf("owner-loop schedules (hidama-fdb #138) through a fault-injecting MemTxn:\n");
	{
		// pinnedReplay: the commit applied, then 1021; the replay reads its own commit.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		claimIsland(rig, a, 0);
		rig.faults.armed = { CommitFault::UNKNOWN_APPLIED };
		ownerTurn(rig, a, 0, "replay: a 1021 after the commit applied");
	}
	{
		// pinnedToday, the strict reading: the commit times out while it is still in flight.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		claimIsland(rig, a, 0);
		rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
		ownerTurn(rig, a, 0, "today: the commit times out in flight");
		checkWorld(rig, a, "today: at the timeout, world = log + staged");
		expectLoop("today: the timed-out commit lands later", landInFlight(rig.faults, rig.store, 0), "");
		ownerTurn(rig, a, 0, "today: the next turn after it landed");
		checkWorld(rig, a, "today: then world = log + staged");
	}
	{
		// pinnedAnyAttempt: the commit applied, then the wait timed out.
		OwnerLoopRig rig;
		OwnerNode b{ 9, 'B' };
		claimIsland(rig, b, 0);
		rig.faults.armed = { CommitFault::TIMEOUT_APPLIED };
		ownerTurn(rig, b, 0, "any-attempt: the commit applies, then times out");
		checkWorld(rig, b, "any-attempt: then world = log + staged");
		ownerTurn(rig, b, 0, "any-attempt: the next turn");
		checkWorld(rig, b, "any-attempt: then world = log + staged");
	}
	{
		// A serializable conflict (1020): nothing landed, and the next turn commits the same attempt.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		claimIsland(rig, a, 0);
		rig.faults.armed = { CommitFault::CONFLICT };
		ownerTurn(rig, a, 0, "conflict: a 1020");
		checkWorld(rig, a, "conflict: then world = log + staged");
		ownerTurn(rig, a, 0, "conflict: the next turn");
		checkWorld(rig, a, "conflict: then world = log + staged");
	}
	{
		// A renew that conflicts or times out has not seen the lease move: it is no fence.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		claimIsland(rig, a, 0);
		rig.faults.armed = { CommitFault::CONFLICT };
		expectLoop("renew: a 1020 is no fence", !renewDropsIsland(rig, a, 0), "lease still 7 at epoch 1");
		rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
		expectLoop("renew: a timeout is no fence", !renewDropsIsland(rig, a, 0), "lease still 7 at epoch 1");
	}
	{
		// A moved lease still fences: B claims after A's lease expired, A's attempt in flight dies on its
		// read of the lease, and A's next turn is fenced.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		OwnerNode b{ 9, 'B' };
		claimIsland(rig, a, 0);
		rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
		ownerTurn(rig, a, 0, "moved lease: A's commit times out in flight");
		claimIsland(rig, b, TTL);
		expectLoop("moved lease: A's attempt in flight dies", !landInFlight(rig.faults, rig.store, 0), "");
		ownerTurn(rig, a, TTL, "moved lease: A's next turn");
	}
	{
		// A fence that no other node follows with a commit: A keeps its world, re-claims at the same durable
		// tick and continues it, and its staged attempt goes again under the new epoch.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		OwnerNode b{ 9, 'B' };
		claimIsland(rig, a, 0);
		ownerTurn(rig, a, 0, "re-claim: A commits A1");
		rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
		ownerTurn(rig, a, 0, "re-claim: A2 times out in flight");
		claimIsland(rig, b, TTL);
		ownerTurn(rig, a, TTL, "re-claim: B claimed, so A is fenced");
		expectLoop("re-claim: A continues its own world", claimIsland(rig, a, 2 * TTL), "durable tick unchanged");
		checkWorld(rig, a, "re-claim: then world = log + staged");
		ownerTurn(rig, a, 2 * TTL, "re-claim: A's next turn");
		checkWorld(rig, a, "re-claim: then world = log + staged");
	}
	{
		// The same, but B commits before A re-claims: A's kept world is stale and does not continue.
		OwnerLoopRig rig;
		OwnerNode a{ 7, 'A' };
		OwnerNode b{ 9, 'B' };
		claimIsland(rig, a, 0);
		ownerTurn(rig, a, 0, "stale: A commits A1");
		claimIsland(rig, b, TTL);
		ownerTurn(rig, b, TTL, "stale: B claims and commits B1");
		ownerTurn(rig, a, TTL, "stale: A is fenced");
		expectLoop("stale: A's kept world does not continue", !claimIsland(rig, a, 3 * TTL), "B advanced the tick");
		checkWorld(rig, a, "stale: A loads the durable log");
	}
	{
		// Planted control: recognizing a fresh attempt is unsound. B1 applied, then timed out; a loop that
		// stepped B2 and sent it as a resend would believe B2 at the tick B1 wrote. The commit check must
		// catch it.
		OwnerLoopRig rig;
		OwnerNode b{ 9, 'B' };
		claimIsland(rig, b, 0);
		rig.faults.armed = { CommitFault::TIMEOUT_APPLIED };
		ownerTurn(rig, b, 0, "planted: B1 applies, then times out");
		b.world.push_back("B2");
		b.chain.staged = netphys::StagedTick{ { { opLogKey(b.chain.tick), "B2" } }, true };
		g_planted = true;
		sendStaged(rig, b, 0, "planted: B2 sent as a resend of B1");
		g_planted = false;
		expectLoop("planted: the commit check catches it", g_caught == 1, "");
	}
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
		bool w = netphys::leaseRenew(tx, ZONE, 8, 1, 0, 1000).get() == netphys::LEASE_COMMITTED;
		expectRec("renew(8) by non-owner: rejected",
		          readRec(store),
		          refRenew(r0, 8, 1, 0, 1000).first,
		          w,
		          refRenew(r0, 8, 1, 0, 1000).second);
	}
	{
		seed(store, r0);
		MemTxn tx{ &store, {} };
		bool w = netphys::leaseRenew(tx, ZONE, 7, 1, 0, 1000).get() == netphys::LEASE_COMMITTED;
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

	ownerLoopSchedules();

	std::printf("RESULT: %s\n",
	            g_fail == 0 ? "C++ lease MATCHES the Lean oracle on every scenario" : "DIVERGENCES FOUND");
	return g_fail == 0 ? 0 : 1;
}
