/*
 * NetphysTxnContract.cpp — the failure contract of seam A's Flow adapter (fdbserver/workloads/NetphysFlowTxn.h).
 *
 * Each netphys transaction template that branches on a failure code runs under the same scripted commit
 * failures twice: over MemTxn, the in-memory transaction the netphys tools take as the reference, and over the
 * Flow adapter with an in-memory Flow transaction beneath it. Both runs must end the same way: the same result,
 * or the same failure code escaping, and the same store. A planted adapter whose commit throws TxnError inside
 * its own Flow coroutine, where Flow turns it into unknown_error, must lose the claim's conflict, or the
 * contract proves nothing.
 *
 * NetphysCore::tick's snapshot commit is not run here: it commits only after a FlowRV world steps.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbserver/workloads/NetphysFlowTxn.h"

#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysHold.h"
#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/NetphysRoute.h"
#include "fdbserver/netphys/tools/MemTxn.h"
#include "flow/Platform.h"
#include "flow/flow.h"

#include "fmt/format.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using Store = std::map<std::string, std::string>;
using KeepAlive = std::vector<std::shared_ptr<void>>;
using StateWrites = std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>>;

constexpr uint32_t ZONE = 7777;
constexpr uint64_t ME = 41;
constexpr uint64_t OTHER = 42;
constexpr uint64_t NOW_MS = 1000;
constexpr uint64_t TTL_MS = 3000;
constexpr uint32_t CUBE = 3;
constexpr uint32_t PLAYER = 9;

// The templates keep references to these across their suspensions, so they live for the program.
const StateWrites TICK_WRITES = { { "netphys-contract/state", std::optional<netphys::ByteString>("tick-1") } };
const netphys::ByteString ENDPOINT = "127.0.0.1:7443:7444";
const netphys::ByteString GUARDED_KEY = "netphys-contract/guarded";

// A Flow transaction over MemTxn's store and armed faults, with NativeAPI's method shapes: a failure is a Flow
// Error carrying MemTxn's code, and every call waits a turn of the run loop, as a NativeAPI call waits on the
// network.
struct MemFlowTransaction {
	MemTxn memory;

	template <class T>
	static T flowResult(Sync<T>&& p_task) {
		try {
			return p_task.get();
		} catch (netphys::TxnError& error) {
			throw Error::fromCode(error.code);
		}
	}

	static netphys::ByteView view(StringRef p_bytes) {
		return netphys::ByteView((const char*)p_bytes.begin(), p_bytes.size());
	}

	Future<Optional<Value>> get(Key p_key) {
		co_await delay(0.0);
		std::optional<netphys::ByteString> value = flowResult(memory.get(view(p_key)));
		if (!value.has_value()) {
			co_return Optional<Value>();
		}
		co_return Optional<Value>(Value(StringRef(*value)));
	}

	void set(KeyRef p_key, ValueRef p_value) { memory.set(view(p_key), view(p_value)); }
	void clear(KeyRef p_key) { memory.clear(view(p_key)); }

	Future<Void> commit() {
		co_await delay(0.0);
		flowResult(memory.commit());
		co_return;
	}

	Future<Void> onError(Error p_error) {
		co_await delay(0.0);
		flowResult(memory.onError(p_error.code()));
		co_return;
	}

	void reset() { memory.reset(); }
};

using MemFlowTxnAdapter = netphys::gate::BasicFlowTxnAdapter<MemFlowTransaction>;

// The planted control: commit throws TxnError inside its own Flow coroutine, as the adapter did before the
// failure code. Flow turns it into unknown_error (4000) at the coroutine's boundary, so the 1020 is lost.
struct PlantedFlowTxnAdapter : MemFlowTxnAdapter {
	Future<netphys::Unit> commit() {
		try {
			co_await transaction->commit();
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}
};

// NetphysCore's guarded commit touches no I/O.
struct NullIo final : netphys::IIoDriver {
	uint64_t now_us() override { return 0; }
	void entropy_feed(const uint8_t*, size_t) override {}
	void random_fill(uint8_t* r_buffer, size_t p_count) override { std::fill(r_buffer, r_buffer + p_count, 0); }
	size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override { return 0; }
	void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override {}
};

NullIo g_nullIo;

std::string describe(netphys::ClaimResult const& p_result) {
	return fmt::format("claimed={} epoch={} tick={}", p_result.claimed ? 1 : 0, p_result.epoch, p_result.tick);
}
std::string describe(bool p_result) {
	return p_result ? "true" : "false";
}
std::string describe(int p_result) {
	return fmt::format("{}", p_result);
}

struct Run {
	std::string outcome;
	Store store;
	size_t inFlight = 0;

	bool operator==(Run const&) const = default;
};

template <class Operation>
Run runOverMemory(Operation const& p_operation, Store p_store, MemFaults p_faults) {
	KeepAlive keepAlive;
	MemTxn transaction(&p_store, {}, &p_faults);
	Run run;
	auto task = p_operation(transaction, keepAlive);
	try {
		run.outcome = describe(task.get());
	} catch (netphys::TxnError& error) {
		run.outcome = fmt::format("escaped {}", error.code);
	}
	run.store = p_store;
	run.inFlight = p_faults.inFlight.size();
	return run;
}

template <class Adapter, class Operation>
Future<Run> runOverFlow(Operation p_operation, Store p_store, MemFaults p_faults) {
	KeepAlive keepAlive;
	MemFlowTransaction transaction{ MemTxn(&p_store, {}, &p_faults) };
	Adapter adapter;
	adapter.transaction = &transaction;
	Run run;
	try {
		auto result = co_await p_operation(adapter, keepAlive);
		run.outcome = describe(result);
	} catch (Error& error) {
		run.outcome = fmt::format("escaped {}", error.code());
	}
	run.store = p_store;
	run.inFlight = p_faults.inFlight.size();
	co_return run;
}

struct Case {
	std::string name;
	std::function<void(Store&)> setup;
	std::function<Run(Store, MemFaults)> overMemory;
	std::function<Future<Run>(Store, MemFaults)> overFlow;
	std::function<Future<Run>(Store, MemFaults)> overPlanted;
};

// One operation, written once over any Txn, run three ways.
template <class Operation>
Case makeCase(std::string p_name, std::function<void(Store&)> p_setup, Operation p_operation) {
	Case result;
	result.name = std::move(p_name);
	result.setup = std::move(p_setup);
	result.overMemory = [p_operation](Store p_store, MemFaults p_faults) {
		return runOverMemory(p_operation, std::move(p_store), std::move(p_faults));
	};
	result.overFlow = [p_operation](Store p_store, MemFaults p_faults) {
		return runOverFlow<MemFlowTxnAdapter>(p_operation, std::move(p_store), std::move(p_faults));
	};
	result.overPlanted = [p_operation](Store p_store, MemFaults p_faults) {
		return runOverFlow<PlantedFlowTxnAdapter>(p_operation, std::move(p_store), std::move(p_faults));
	};
	return result;
}

// A setup step, run over MemTxn with no fault.
template <class Operation>
void prepare(Store& r_store, Operation const& p_operation) {
	KeepAlive keepAlive;
	MemTxn transaction(&r_store);
	(void)p_operation(transaction, keepAlive).get();
}

auto claimByMe = [](auto& p_txn, KeepAlive&) { return netphys::leaseClaim(p_txn, ZONE, ME, NOW_MS, TTL_MS); };
auto grabCube = [](auto& p_txn, KeepAlive&) {
	return netphys::rebacApply(p_txn, ZONE, CUBE, PLAYER, netphys::ACTION_GRAB);
};

std::vector<Case> contractCases() {
	auto nothing = [](Store&) {};
	auto claimed = [](Store& r_store) { prepare(r_store, claimByMe); };
	auto held = [](Store& r_store) { prepare(r_store, grabCube); };
	std::vector<Case> cases;
	cases.push_back(makeCase("leaseClaim", nothing, claimByMe));
	cases.push_back(makeCase("leaseRenew", claimed, [](auto& p_txn, KeepAlive&) {
		return netphys::leaseRenew(p_txn, ZONE, ME, 1, NOW_MS + 100, TTL_MS);
	}));
	cases.push_back(makeCase("leaseTransfer", claimed, [](auto& p_txn, KeepAlive&) {
		return netphys::leaseTransfer(p_txn, ZONE, ME, 1, OTHER, NOW_MS + 100, TTL_MS);
	}));
	cases.push_back(makeCase(
	    "leaseRelease", claimed, [](auto& p_txn, KeepAlive&) { return netphys::leaseRelease(p_txn, ZONE, ME, 1); }));
	cases.push_back(makeCase("leaseCommitTick", claimed, [](auto& p_txn, KeepAlive&) {
		return netphys::leaseCommitTick(p_txn, ZONE, ME, 1, 0, NOW_MS + 100, TTL_MS, TICK_WRITES);
	}));
	cases.push_back(makeCase("leaseAdoptCheckpoint", claimed, [](auto& p_txn, KeepAlive&) {
		return netphys::leaseAdoptCheckpoint(p_txn, ZONE, ME, 1, 5, NOW_MS + 100, TTL_MS, TICK_WRITES);
	}));
	cases.push_back(makeCase("rebacApply", nothing, grabCube));
	cases.push_back(makeCase("doGuardedCommit", nothing, [](auto& p_txn, KeepAlive& r_keepAlive) {
		using Txn = std::remove_reference_t<decltype(p_txn)>;
		std::shared_ptr<netphys::NetphysCore<Txn>> core = std::make_shared<netphys::NetphysCore<Txn>>(g_nullIo);
		r_keepAlive.push_back(core);
		return core->doGuardedCommit(p_txn, GUARDED_KEY, PLAYER, 0);
	}));
	cases.push_back(makeCase("releaseLapsedHold", held, [](auto& p_txn, KeepAlive&) {
		return netphys::releaseLapsedHold(p_txn, ZONE, CUBE, PLAYER);
	}));
	cases.push_back(makeCase("nodeEndpointPublish", nothing, [](auto& p_txn, KeepAlive&) {
		return netphys::nodeEndpointPublish(p_txn, ME, ENDPOINT);
	}));
	return cases;
}

struct ScriptedFailure {
	const char* name;
	std::optional<CommitFault> fault;
};

const std::vector<ScriptedFailure> SCRIPTED_FAILURES = {
	{ "none", std::nullopt },
	{ "1020 conflict", CommitFault::CONFLICT },
	{ "1007 too old", CommitFault::TOO_OLD },
	{ "1021 applied", CommitFault::UNKNOWN_APPLIED },
	{ "1021 lost", CommitFault::UNKNOWN_LOST },
	{ "1031 in flight", CommitFault::TIMEOUT_IN_FLIGHT },
	{ "1031 applied", CommitFault::TIMEOUT_APPLIED },
	{ "1101 cancelled", CommitFault::CANCELLED },
};

Future<Void> runContract(int* r_exitCode) {
	co_await delay(0.0);
	int diverged = 0;
	bool plantedLostTheConflict = false;
	int plantedDivergences = 0;
	for (Case const& contractCase : contractCases()) {
		for (ScriptedFailure const& failure : SCRIPTED_FAILURES) {
			Store start;
			contractCase.setup(start);
			MemFaults faults;
			if (failure.fault.has_value()) {
				faults.armed.push_back(*failure.fault);
			}
			Run memory = contractCase.overMemory(start, faults);
			Run flow = co_await contractCase.overFlow(start, faults);
			Run planted = co_await contractCase.overPlanted(start, faults);
			bool same = flow == memory;
			if (!same) {
				diverged++;
			}
			if (!(planted == memory)) {
				plantedDivergences++;
				if (contractCase.name == "leaseClaim" && failure.fault == CommitFault::CONFLICT) {
					plantedLostTheConflict = true;
				}
			}
			fmt::print("  {:<22} {:<16} MemTxn: {:<28} Flow: {:<28} {}{}\n",
			           contractCase.name,
			           failure.name,
			           memory.outcome,
			           flow.outcome,
			           same ? "OK" : "DIVERGED",
			           same || flow.outcome != memory.outcome ? "" : " (store)");
		}
	}
	fmt::print("planted adapter: diverged in {} cases; the claim's 1020 {}\n",
	           plantedDivergences,
	           plantedLostTheConflict ? "was lost, as it must be" : "was NOT lost: the control proves nothing");
	bool passed = diverged == 0 && plantedLostTheConflict;
	fmt::print("RESULT: {}\n", passed ? "OK" : "DIVERGED");
	*r_exitCode = passed ? 0 : 1;
	g_network->stop();
}

} // namespace

int main() {
	platformInit();
	setupNetwork();
	int exitCode = 1;
	Future<Void> contract = runContract(&exitCode);
	runNetwork();
	flushAndExit(exitCode);
}
