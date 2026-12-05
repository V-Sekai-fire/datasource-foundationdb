/*
 * NetphysFlowProof.cpp — stage 1a: the Flow twin of the bug-A gate (fdbserver/netphys/bug-a-fdb-stall-uaf.md),
 * run under the simulator against netphysd's real Flow actors and, in CI, under AddressSanitizer
 * (.#netphysd-flow-asan). Bug A was netphysd resuming a freed coroutine frame after an FDB commit stalled
 * past the libfdb_c adapter's give-up. On FoundationDB's own runtime the owner loop's coroutine owns and
 * releases its futures through Flow, so the bug ends by construction: this twin runs the lease and commit
 * path over FlowTxnAdapter and ASan must see no resume of a freed frame.
 *
 * The `planted` option is the control the gate requires: without a control that ASan actually catches, the
 * clean run proves nothing. This increment plants a direct heap use-after-free; a later increment replaces
 * it with the faithful stall-and-drop of a commit whose future callback is still registered.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/core/TesterInterface.h"
#include "fdbserver/tester/workloads.h"

#include "NetphysFlowTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

namespace {

struct NetphysFlowProofWorkload : TestWorkload {
	static constexpr auto NAME = "NetphysFlowProof";

	uint32_t zone;
	uint64_t nodeId;
	uint64_t ttlMs;
	bool planted;
	bool ownershipHeld = false;

	explicit NetphysFlowProofWorkload(WorkloadContext const& p_context) : TestWorkload(p_context) {
		zone = (uint32_t)getOption(options, "zone"_sr, 7777);
		nodeId = (uint64_t)getOption(options, "nodeId"_sr, 1);
		ttlMs = (uint64_t)getOption(options, "ttlMs"_sr, 3000);
		planted = getOption(options, "planted"_sr, false);
	}

	Future<Void> start(Database const& cx) override { return clientId == 0 ? run(this, cx) : Future<Void>(Void()); }

	Future<bool> check(Database const& cx) override { return clientId != 0 || ownershipHeld; }
	void getMetrics(std::vector<PerfMetric>&) override {}

	// The control the gate must catch: a coroutine frame resumed after it was freed is a use-after-free.
	// Here a heap frame is freed and then read, which AddressSanitizer stops. Kept out of the clean path.
	static void plantResumeAfterFree() {
		constexpr size_t FRAME_BYTES = 64;
		auto* frame = new uint8_t[FRAME_BYTES];
		for (size_t i = 0; i < FRAME_BYTES; i++) {
			frame[i] = (uint8_t)i;
		}
		delete[] frame;
		volatile uint8_t resumed = frame[0]; // heap-use-after-free
		std::printf("the planted resume-after-free was not caught: %u\n", (unsigned)resumed);
		std::fflush(stdout);
	}

	static Future<Void> run(NetphysFlowProofWorkload* p_self, Database p_database) {
		if (p_self->planted) {
			plantResumeAfterFree();
			co_return;
		}

		// The clean path: claim the lease and commit one tick over the Flow owner loop. Each coroutine owns
		// the futures it awaits; when it returns, Flow has run and released them. ASan sees no freed frame
		// resumed.
		netphys::ClaimResult claim;
		{
			Transaction claimTxn(p_database);
			netphys::FlowTxnAdapter adapter{ &claimTxn };
			claim = co_await netphys::leaseClaim(
			    adapter, p_self->zone, p_self->nodeId, (uint64_t)(now() * 1000.0), p_self->ttlMs);
		}
		if (!claim.claimed) {
			co_return;
		}
		netphys::IslandTickChain chain{ claim.epoch, claim.tick, std::nullopt };
		chain.stage({ { netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, p_self->zone, 0),
		                std::optional<netphys::ByteString>("proof") } });
		{
			Transaction commitTxn(p_database);
			netphys::FlowTxnAdapter adapter{ &commitTxn };
			int outcome = co_await netphys::leaseCommitStaged(
			    adapter, p_self->zone, p_self->nodeId, chain, (uint64_t)(now() * 1000.0), p_self->ttlMs);
			chain.resolve(outcome);
		}
		p_self->ownershipHeld = true;
		co_return;
	}
};

WorkloadFactory<NetphysFlowProofWorkload> NetphysFlowProofWorkloadFactory;

} // namespace
