/*
 * NetphysFlowContend.cpp — three owner loops on three simulated tester machines contend for one island's lease,
 * over the one Flow adapter (fdbserver/workloads/NetphysFlowTxn.h), as the NetphysFlowContend workload.
 *
 * Each round every node claims at the same moment, so the claims race and the losers' commits fail with 1020.
 * The winner commits ticks, then stops renewing, so its lease expires before the next round. After the next
 * round's claims, it sends its staged tick again from the old epoch, and the fence must reject it. The gate:
 *   - exactly one claim per epoch, one epoch per round;
 *   - every losing claim ends as claimed=0 (the lease template's 1020 branch), never as an error: a 1020 that
 *     surfaces as Flow's unknown_error (4000) stops the node, and the run fails;
 *   - every superseded winner is fenced and keeps running, and every node finishes every round;
 *   - the claims did race (a commit failed at least once), or the run proves nothing.
 * Two runs with one seed must print the same Unseed (CI compares them).
 *
 * With planted = true, the nodes use an adapter of the shape that turns a 1020 into unknown_error: it throws
 * netphys::TxnError from inside its own Flow coroutine. That run must fail, or the gate cannot see the bug.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/core/TesterInterface.h"
#include "fdbserver/tester/workloads.h"

#include "fdbserver/workloads/NetphysFlowTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"

#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using Writes = std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>>;

constexpr int CONTENDERS = 3;
const std::string RECORD_PREFIX = "netphys_flow_contend/";

uint64_t nowMs() {
	return (uint64_t)(now() * 1000.0);
}

// The adapter the nodes use: the one Flow adapter's commit, counting the commits that fail (the race's losers).
struct CountingAdapter : netphys::gate::FlowTxnAdapter {
	int* failedCommits = nullptr;

	Future<netphys::Unit> commit() {
		try {
			co_await netphys::gate::FlowTxnAdapter::commit();
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() != error_code_actor_cancelled) {
				(*failedCommits)++;
			}
			throw;
		}
	}
};

// The planted control: a commit that throws netphys::TxnError inside its own Flow coroutine, which Flow turns
// into unknown_error before the lease template's catch can see the 1020.
struct PlantedAdapter : netphys::gate::FlowTxnAdapter {
	int* failedCommits = nullptr;

	Future<netphys::Unit> commit() {
		try {
			co_await transaction->commit();
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			(*failedCommits)++;
			throw netphys::TxnError{ error.code() };
		}
	}
};

std::string recordKey(std::string const& p_kind, uint64_t p_first, uint64_t p_second) {
	return RECORD_PREFIX + p_kind + "/" + netphys::keys::valueU64(p_first) + netphys::keys::valueU64(p_second);
}

Future<Void> writeRecord(Database p_database, std::string p_key, std::string p_value) {
	Transaction transaction(p_database);
	for (;;) {
		Error failure;
		try {
			transaction.set(Key(p_key), Value(p_value));
			co_await transaction.commit();
			co_return;
		} catch (Error& error) {
			failure = error;
		}
		co_await transaction.onError(failure);
	}
}

Future<RangeResult> readRecords(Database p_database, std::string p_kind) {
	Transaction transaction(p_database);
	std::string begin = RECORD_PREFIX + p_kind + "/";
	std::string end = RECORD_PREFIX + p_kind + "0"; // '0' follows '/'
	for (;;) {
		Error failure;
		try {
			RangeResult rows = co_await transaction.getRange(KeyRangeRef(Key(begin), Key(end)), 1000);
			co_return rows;
		} catch (Error& error) {
			failure = error;
		}
		co_await transaction.onError(failure);
	}
}

struct NetphysFlowContendWorkload : TestWorkload {
	static constexpr auto NAME = "NetphysFlowContend";

	uint32_t zone;
	uint64_t ttlMs;
	int rounds;
	int ticksPerRound;
	double roundSeconds;
	bool planted;

	explicit NetphysFlowContendWorkload(WorkloadContext const& p_context) : TestWorkload(p_context) {
		zone = (uint32_t)getOption(options, "zone"_sr, 7778);
		ttlMs = (uint64_t)getOption(options, "ttlMs"_sr, 2000);
		rounds = (int)getOption(options, "rounds"_sr, 4);
		ticksPerRound = (int)getOption(options, "ticksPerRound"_sr, 4);
		roundSeconds = getOption(options, "roundSeconds"_sr, 8.0);
		planted = getOption(options, "planted"_sr, false);
	}

	Future<Void> start(Database const& cx) override {
		if (clientId >= CONTENDERS) {
			return Void();
		}
		return planted ? runNode<PlantedAdapter>(this, cx) : runNode<CountingAdapter>(this, cx);
	}

	Future<bool> check(Database const& cx) override { return clientId == 0 ? checkRecords(this, cx) : true; }

	void getMetrics(std::vector<PerfMetric>&) override {}

	// Every node waits for the same round starts, which node 1 writes once.
	static Future<double> firstRoundAt(NetphysFlowContendWorkload* p_self, Database p_database) {
		if (p_self->clientId == 0) {
			double at = now() + 5.0;
			co_await writeRecord(p_database, RECORD_PREFIX + "start", std::to_string(at));
			co_return at;
		}
		for (;;) {
			Transaction transaction(p_database);
			Error failure;
			try {
				Optional<Value> value = co_await transaction.get(Key(RECORD_PREFIX + "start"));
				if (value.present()) {
					co_return std::stod(value.get().toString());
				}
			} catch (Error& error) {
				failure = error;
			}
			if (failure.code() != invalid_error_code) {
				co_await transaction.onError(failure);
			} else {
				co_await delay(0.1);
			}
		}
	}

	template <class Adapter>
	static Future<int> commitTick(Database p_database,
	                              NetphysFlowContendWorkload* p_self,
	                              uint64_t p_node,
	                              netphys::IslandTickChain* r_chain,
	                              int* r_failedCommits) {
		Transaction transaction(p_database);
		Adapter adapter;
		adapter.transaction = &transaction;
		adapter.failedCommits = r_failedCommits;
		int outcome =
		    co_await netphys::leaseCommitStaged(adapter, p_self->zone, p_node, *r_chain, nowMs(), p_self->ttlMs);
		r_chain->resolve(outcome);
		co_return outcome;
	}

	template <class Adapter>
	static Future<Void> runNode(NetphysFlowContendWorkload* p_self, Database p_database) {
		uint64_t node = (uint64_t)p_self->clientId + 1;
		int failedCommits = 0;
		int roundsRun = 0;
		int fenced = 0;
		int stoppedWith = 0;
		try {
			double firstAt = co_await firstRoundAt(p_self, p_database);
			std::optional<netphys::IslandTickChain> superseded; // the chain of this node's last win
			for (int round = 0; round < p_self->rounds; round++) {
				double roundAt = firstAt + round * p_self->roundSeconds;
				co_await delay(std::max(0.0, roundAt - now()));

				netphys::ClaimResult claim;
				{
					Transaction transaction(p_database);
					Adapter adapter;
					adapter.transaction = &transaction;
					adapter.failedCommits = &failedCommits;
					claim = co_await netphys::leaseClaim(adapter, p_self->zone, node, nowMs(), p_self->ttlMs);
				}
				if (claim.claimed) {
					co_await writeRecord(p_database, recordKey("claim", claim.epoch, node), "");
				}

				co_await delay(std::max(0.0, roundAt + 1.0 - now()));
				if (superseded.has_value()) {
					// Its lease expired and this round claimed past it: the stale tick must be fenced.
					int outcome = co_await commitTick<Adapter>(p_database, p_self, node, &*superseded, &failedCommits);
					if (outcome == netphys::LEASE_FENCED) {
						fenced++;
						co_await writeRecord(p_database, recordKey("fenced", superseded->epoch, node), "");
					}
					superseded.reset();
				}

				if (claim.claimed) {
					netphys::IslandTickChain chain{ claim.epoch, claim.tick, std::nullopt };
					for (int tick = 0; tick < p_self->ticksPerRound; tick++) {
						if (chain.stepsWorld()) {
							Writes writes;
							writes.emplace_back(
							    netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, p_self->zone, 0),
							    std::optional<netphys::ByteString>("tick-" + std::to_string(chain.tick)));
							chain.stage(writes);
						}
						int outcome = co_await commitTick<Adapter>(p_database, p_self, node, &chain, &failedCommits);
						if (outcome == netphys::LEASE_FENCED) {
							break;
						}
					}
					// It stops renewing with one tick staged, which it sends again next round.
					if (chain.stepsWorld()) {
						Writes writes;
						writes.emplace_back(netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, p_self->zone, 0),
						                    std::optional<netphys::ByteString>("tick-" + std::to_string(chain.tick)));
						chain.stage(writes);
					}
					superseded = chain;
				}
				roundsRun++;
			}
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			stoppedWith = error.code();
			std::printf("netphys_flow_contend: node %llu stopped in round %d: %s (%d)\n",
			            (unsigned long long)node,
			            roundsRun,
			            error.name(),
			            error.code());
			TraceEvent(SevWarnAlways, "NetphysFlowContendNodeStopped").error(error).detail("Node", node);
		}
		co_await writeRecord(p_database,
		                     recordKey("node", node, 0),
		                     netphys::keys::valueU64((uint64_t)roundsRun) + netphys::keys::valueU64((uint64_t)fenced) +
		                         netphys::keys::valueU64((uint64_t)failedCommits) +
		                         netphys::keys::valueU64((uint64_t)stoppedWith));
	}

	static Future<bool> checkRecords(NetphysFlowContendWorkload* p_self, Database p_database) {
		RangeResult claims = co_await readRecords(p_database, "claim");
		RangeResult fences = co_await readRecords(p_database, "fenced");
		RangeResult nodes = co_await readRecords(p_database, "node");

		size_t keyStart = RECORD_PREFIX.size() + std::string("claim/").size();
		std::map<uint64_t, std::set<uint64_t>> claimersByEpoch;
		for (KeyValueRef const& row : claims) {
			std::string key = row.key.toString();
			claimersByEpoch[netphys::keys::parseU64(key.substr(keyStart, 8))].insert(
			    netphys::keys::parseU64(key.substr(keyStart + 8, 8)));
		}
		bool onePerEpoch = (int)claimersByEpoch.size() == p_self->rounds;
		for (std::pair<const uint64_t, std::set<uint64_t>> const& epoch : claimersByEpoch) {
			onePerEpoch = onePerEpoch && epoch.second.size() == 1;
		}

		int nodesDone = 0;
		int failedCommits = 0;
		int stopped = 0;
		for (KeyValueRef const& row : nodes) {
			std::string value = row.value.toString();
			uint64_t roundsRun = netphys::keys::parseU64(value.substr(0, 8));
			failedCommits += (int)netphys::keys::parseU64(value.substr(16, 8));
			stopped += netphys::keys::parseU64(value.substr(24, 8)) != 0 ? 1 : 0;
			nodesDone += (int)roundsRun == p_self->rounds ? 1 : 0;
		}
		bool everyNodeRan = (int)nodes.size() == CONTENDERS && nodesDone == CONTENDERS && stopped == 0;
		bool everyWinnerFenced = (int)fences.size() == p_self->rounds - 1;
		bool raced = failedCommits > 0;

		std::printf("netphys_flow_contend: %s one claim per epoch (%d epochs over %d rounds)\n",
		            onePerEpoch ? "OK  " : "FAIL",
		            (int)claimersByEpoch.size(),
		            p_self->rounds);
		std::printf("netphys_flow_contend: %s every node ran every round (%d of %d, %d stopped)\n",
		            everyNodeRan ? "OK  " : "FAIL",
		            nodesDone,
		            CONTENDERS,
		            stopped);
		std::printf("netphys_flow_contend: %s every superseded winner was fenced (%d of %d)\n",
		            everyWinnerFenced ? "OK  " : "FAIL",
		            (int)fences.size(),
		            p_self->rounds - 1);
		std::printf(
		    "netphys_flow_contend: %s the claims raced (%d commits failed)\n", raced ? "OK  " : "FAIL", failedCommits);
		TraceEvent("NetphysFlowContend")
		    .detail("Epochs", claimersByEpoch.size())
		    .detail("NodesDone", nodesDone)
		    .detail("Stopped", stopped)
		    .detail("Fenced", fences.size())
		    .detail("FailedCommits", failedCommits);
		co_return onePerEpoch&& everyNodeRan&& everyWinnerFenced&& raced;
	}
};

WorkloadFactory<NetphysFlowContendWorkload> NetphysFlowContendWorkloadFactory;

} // namespace
