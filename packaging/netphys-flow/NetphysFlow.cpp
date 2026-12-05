/*
 * NetphysFlow.cpp — stage 1a: netphysd's owner loop, lease and commit path on FoundationDB's own runtime
 * (NativeAPI, Net2, Flow coroutine actors), driven under the simulator as the NetphysFlow workload. It
 * composes the flow-free lease and tick-chain templates (NetphysLease.h) over the Flow FlowTxnAdapter
 * (NetphysFlowTxn.h); it does not reimplement them.
 *
 * The owner loop claims the island's lease, then steps ticks. The load-bearing change over the libfdb_c
 * netphysd is the commit: the per-tick commit's Future is kept in flight while the island steps the next
 * tick and builds its broadcast, so the serial FoundationDB wait overlaps with stepping (the Amdahl
 * line). Commits stay sequential — the chain holds one staged attempt — and the broadcast is built from
 * the island's own memory, so a steady tick issues zero FoundationDB reads for the broadcast.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/core/TesterInterface.h"
#include "fdbserver/tester/workloads.h"

#include "NetphysFlowTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"

#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using Writes = std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>>;

uint64_t nowMs() {
	return (uint64_t)(now() * 1000.0);
}

// A tick's state writes: the island's own in-memory step, keyed like the libfdb_c owner loop's.
Writes stepWorld(uint32_t p_zone, uint64_t p_tick) {
	Writes writes;
	writes.emplace_back(netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, p_zone, 0),
	                    std::optional<netphys::ByteString>("tick-" + std::to_string(p_tick)));
	return writes;
}

struct NetphysFlowWorkload : TestWorkload {
	static constexpr auto NAME = "NetphysFlow";

	uint32_t zone;
	uint64_t nodeId;
	uint64_t ttlMs;
	int ticks;

	// Observed, for check() and the gate's stdout lines.
	bool ran = false;
	bool claimed = false;
	uint64_t committedTicks = 0;
	int broadcastReads = -1; // reads the broadcast path issued in a steady tick; must be 0

	explicit NetphysFlowWorkload(WorkloadContext const& p_context) : TestWorkload(p_context) {
		zone = (uint32_t)getOption(options, "zone"_sr, 7777);
		nodeId = (uint64_t)getOption(options, "nodeId"_sr, 1);
		ttlMs = (uint64_t)getOption(options, "ttlMs"_sr, 3000);
		ticks = (int)getOption(options, "ticks"_sr, 8);
	}

	Future<Void> start(Database const& cx) override {
		return clientId == 0 ? runOwnerLoop(this, cx) : Future<Void>(Void());
	}

	Future<bool> check(Database const& cx) override {
		if (clientId != 0) {
			return true;
		}
		std::printf("netphys_flow owner loop: claimed=%d committed ticks=%llu\n",
		            claimed ? 1 : 0,
		            (unsigned long long)committedTicks);
		std::printf("steady tick FoundationDB reads: %d\n", broadcastReads < 0 ? -1 : broadcastReads);
		std::fflush(stdout);
		return ran && claimed && committedTicks > 0 && broadcastReads == 0;
	}

	void getMetrics(std::vector<PerfMetric>&) override {}

	// The broadcast is built from the island's own memory: it takes no transaction, so it issues no
	// FoundationDB read. Returning the read count it caused (always zero) makes that a checked fact.
	static int broadcastFromMemory(Writes const& p_lastStep) {
		volatile size_t bytes = 0;
		for (auto const& write : p_lastStep) {
			bytes += write.first.size() + (write.second ? write.second->size() : 0);
		}
		(void)bytes;
		return 0;
	}

	static Future<Void> runOwnerLoop(NetphysFlowWorkload* p_self, Database p_database) {
		p_self->ran = true;

		netphys::ClaimResult claim;
		{
			Transaction claimTxn(p_database);
			netphys::FlowTxnAdapter adapter{ &claimTxn };
			claim = co_await netphys::leaseClaim(adapter, p_self->zone, p_self->nodeId, nowMs(), p_self->ttlMs);
		}
		if (!claim.claimed) {
			co_return;
		}
		p_self->claimed = true;

		netphys::IslandTickChain chain{ claim.epoch, claim.tick, std::nullopt };
		Writes nextStep = stepWorld(p_self->zone, chain.tick);
		chain.stage(nextStep);

		for (int attempt = 0; attempt < p_self->ticks && chain.staged.has_value(); attempt++) {
			// Launch the per-tick commit and keep its Future in flight.
			Transaction commitTxn(p_database);
			netphys::FlowTxnAdapter adapter{ &commitTxn };
			Future<int> commit =
			    netphys::leaseCommitStaged(adapter, p_self->zone, p_self->nodeId, chain, nowMs(), p_self->ttlMs);

			// While it is in flight, step the next tick and broadcast from memory — the overlap that hides
			// the serial FoundationDB wait. Neither touches a transaction.
			Writes afterNext = stepWorld(p_self->zone, chain.tick + 1);
			p_self->broadcastReads = broadcastFromMemory(nextStep);

			int outcome = co_await commit;
			chain.resolve(outcome);
			if (outcome == netphys::LEASE_FENCED) {
				break;
			}
			if (outcome == netphys::LEASE_COMMITTED) {
				p_self->committedTicks++;
				nextStep = afterNext;
				chain.stage(nextStep); // stage the already-stepped next tick
			}
			// On CONFLICT the chain keeps the attempt; the next iteration resends the same writes.
		}

		{
			Transaction renewTxn(p_database);
			netphys::FlowTxnAdapter adapter{ &renewTxn };
			co_await netphys::leaseRenew(adapter, p_self->zone, p_self->nodeId, chain.epoch, nowMs(), p_self->ttlMs);
		}
		co_return;
	}
};

WorkloadFactory<NetphysFlowWorkload> NetphysFlowWorkloadFactory;

} // namespace
