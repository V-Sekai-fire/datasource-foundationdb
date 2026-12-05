/* OwnerLoop.h — netphysd's owner loop for one island, as the netphys tools drive it: the island's tick chain
 * (NetphysLease.h IslandTickChain) over a MemTxn that fails commits the way the FDB client does. A world is
 * the list of payloads it stepped, and each attempt writes its payload as the op-log entry of the tick it
 * commits from, so the durable log is GHOST_OPS_TAG[0, tick). lease_differential holds each send's verdict
 * to hidama-fdb #138's checks; island_tick_proof holds the frames each committed tick sends. Header-only and
 * flow-free. */
#ifndef FDBSERVER_NETPHYS_TOOLS_OWNERLOOP_H
#define FDBSERVER_NETPHYS_TOOLS_OWNERLOOP_H
#pragma once

#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace owner_loop {

inline constexpr uint32_t ZONE = 0;
inline constexpr uint64_t TTL = 1000;

struct Node {
	Node(uint64_t p_id, char p_name) : id(p_id), name(p_name) {}
	uint64_t id = 0;
	char name = 'A';
	netphys::IslandTickChain chain;
	std::vector<std::string> world;
	bool worldUp = false;
	int turns = 0;
	uint64_t simTicks = 0; // the ticks it stepped since it came to host the island: netphysd's Island::simTicks
};

struct Rig {
	std::map<std::string, std::string> store;
	MemFaults faults;
};

inline std::string opLogKey(uint64_t p_tick) {
	return netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, ZONE, (uint32_t)p_tick);
}
inline std::optional<std::string> storedValue(Rig const& p_rig, std::string const& p_key) {
	auto at = p_rig.store.find(p_key);
	return at != p_rig.store.end() ? std::optional<std::string>(at->second) : std::optional<std::string>{};
}
inline bool holdsLease(Rig const& p_rig, Node const& p_node) {
	std::optional<std::string> raw = storedValue(p_rig, netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0));
	std::optional<netphys::keys::LeaseRecord> lease = raw ? netphys::keys::parseLease(*raw) : std::nullopt;
	return lease.has_value() && lease->owner == p_node.id && lease->epoch == p_node.chain.epoch;
}
inline uint64_t durableTick(Rig const& p_rig) {
	std::optional<std::string> raw =
	    storedValue(p_rig, netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0));
	return raw ? netphys::keys::parseU64(*raw) : 0;
}
inline std::vector<std::string> durableLog(Rig const& p_rig) {
	uint64_t tick = durableTick(p_rig);
	std::vector<std::string> log;
	log.reserve(tick);
	for (uint64_t logged = 0; logged < tick; logged++) {
		log.push_back(storedValue(p_rig, opLogKey(logged)).value_or("?"));
	}
	return log;
}
inline std::string stagedPayload(netphys::IslandTickChain const& p_chain) {
	return p_chain.staged.has_value() ? p_chain.staged->stateWrites.front().second.value_or("?") : "-";
}

// One send of the staged attempt, as netphysd makes it: a failed task reads as LEASE_CONFLICT, the
// runToCompletion default, and a fenced island stops. p_verdict sees the outcome before the chain takes it.
template <class Verdict>
int sendStaged(Rig& p_rig, Node& p_node, uint64_t p_now, Verdict&& p_verdict) {
	MemTxn txn{ &p_rig.store, {}, &p_rig.faults };
	int outcome = valueOr(netphys::leaseCommitStaged(txn, ZONE, p_node.id, p_node.chain, p_now, TTL),
	                      (int)netphys::LEASE_CONFLICT);
	p_verdict(outcome);
	if (outcome == netphys::LEASE_FENCED) {
		p_node.worldUp = false;
	}
	p_node.chain.resolve(outcome);
	return outcome;
}

// One owner-loop turn, as netphysd's tick loop runs it: an attempt the chain still holds goes again first,
// then the world steps and the turn's writes are staged and sent. p_send makes each send. The outcome is
// COMMITTED only when the turn's own tick committed.
template <class Send>
int ownerTurn(Node& p_node, Send&& p_send) {
	if (!p_node.chain.stepsWorld()) {
		int outcome = p_send();
		if (outcome != netphys::LEASE_COMMITTED) {
			return outcome;
		}
	}
	p_node.turns++;
	p_node.simTicks++;
	std::string payload = std::string(1, p_node.name) + std::to_string(p_node.turns);
	p_node.world.push_back(payload);
	p_node.chain.stage({ { opLogKey(p_node.chain.tick), payload } });
	return p_send();
}

// A claim, as netphysd's claim pass makes it. A world this node kept after a fence continues when its
// chain resumes; otherwise the winner loads its world from the durable log. Returns whether it resumed.
inline bool claimIsland(Rig& p_rig, Node& p_node, uint64_t p_now) {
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
		p_node.simTicks = 0; // a new island on the node
	}
	return false;
}

// netphysd's renew pass drops the island when this is true, its runToCompletion default included.
inline bool renewDropsIsland(Rig& p_rig, Node const& p_node, uint64_t p_now) {
	MemTxn txn{ &p_rig.store, {}, &p_rig.faults };
	return valueOr(netphys::leaseRenew(txn, ZONE, p_node.id, p_node.chain.epoch, p_now, TTL),
	               (int)netphys::LEASE_CONFLICT) == netphys::LEASE_FENCED;
}

} // namespace owner_loop

#endif // FDBSERVER_NETPHYS_TOOLS_OWNERLOOP_H
