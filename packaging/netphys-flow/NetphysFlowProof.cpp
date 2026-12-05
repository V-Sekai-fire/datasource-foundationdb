/*
 * NetphysFlowProof.cpp — stage 1a: the Flow twin of the bug-A gate (fdbserver/netphys/bug-a-fdb-stall-uaf.md).
 *
 * Bug A: netphysd's libfdb_c loop gave up on a stalled FDB call, freed the waiting coroutine's frame while its
 * callback was still registered, and resumed the freed frame when the call failed later. On FoundationDB's own
 * runtime a Flow coroutine owns the futures it awaits, and dropping it removes its callbacks before its frame is
 * freed. This program checks that over the code netphysd-flow composes: the netphys lease templates (claim,
 * renew, the staged tick commit) and FlowTxnAdapter, on NativeAPI and Net2, built apart from the tree. CI runs it
 * against .#fdb-runtime-asan, where AddressSanitizer is the oracle.
 *
 * It needs no cluster. The only coordinator is a closed port, so every FDB call stalls, as when T2 froze FDB.
 * Each case gives up on a stalled call the way an owner loop does. Two cases then let the call fail late, after
 * its waiter is gone: once on Net2's own timer, once by its owner's cancel. That late failure is the step bug A
 * needed; without it a dropped waiter is never touched again, and a clean run would prove nothing.
 *
 * With --planted it runs the control instead: the same late failure, but the waiter has CTask's shape, a
 * coroutine of its own that resumes from a callback it registered and never removes. Its frame is destroyed,
 * then the late failure runs the callback into it. AddressSanitizer must stop the program there, or the clean
 * run proves nothing.
 *
 * Usage: netphys_flow_proof [--planted] [directory for the cluster file, default the current one]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "flow/ApiVersion.h"
#include "flow/Platform.h"
#include "flow/genericactors.h"

#include "fmt/format.h"

#include "fdbserver/workloads/NetphysFlowTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"

#include <coroutine>
#include <cstdint>
#include <exception>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t ZONE = 7777;
constexpr uint64_t NODE_ID = 41;
constexpr uint64_t LEASE_TTL_MS = 3000;
// An owner loop's give-up on a stalled call; netphysd's runToCompletion waits 5 s.
constexpr double GIVE_UP_SECONDS = 0.25;
constexpr double WAITER_LIFETIME_SECONDS = 0.1;
constexpr double LATE_FAILURE_SECONDS = 0.5;
constexpr double SETTLE_SECONDS = 1.0;
constexpr double WATCHDOG_SECONDS = 30.0;

uint64_t nowMs() {
	return (uint64_t)(now() * 1000.0);
}

netphys::ByteString operationsKey() {
	return netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, ZONE, 0);
}

netphys::IslandTickChain stagedChain() {
	netphys::IslandTickChain chain{ 1, 0, std::nullopt };
	chain.stage({ { operationsKey(), std::optional<netphys::ByteString>("proof") } });
	return chain;
}

struct CaseResult {
	std::string name;
	std::string observed = "never finished";
	bool passed = false;
};

template <class T>
Future<Void> waitFor(Future<T> p_future) {
	try {
		co_await p_future;
	} catch (Error& error) {
		if (error.code() == error_code_actor_cancelled) {
			throw;
		}
	}
}

template <class T>
void recordGiveUp(Optional<T> const& p_result, CaseResult* r_result) {
	r_result->observed = p_result.present() ? "returned" : "dropped at the give-up";
	r_result->passed = !p_result.present();
}

template <class T>
void recordLateFailure(Future<T> const& p_future, int p_expectedCode, CaseResult* r_result) {
	if (!p_future.isReady()) {
		r_result->observed = "still pending";
		return;
	}
	if (!p_future.isError()) {
		r_result->observed = "returned";
		return;
	}
	r_result->observed = std::string("failed late: ") + p_future.getError().name();
	r_result->passed = p_future.getError().code() == p_expectedCode;
}

// Each case owns its transaction, adapter and chain, so they outlive the template coroutines that hold them by
// reference: the case drops or finishes those coroutines before its own frame ends.
Future<Void> claimGivenUp(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	recordGiveUp(co_await timeout(netphys::leaseClaim(adapter, ZONE, NODE_ID, nowMs(), LEASE_TTL_MS), GIVE_UP_SECONDS),
	             r_result);
}

Future<Void> renewGivenUp(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	recordGiveUp(
	    co_await timeout(netphys::leaseRenew(adapter, ZONE, NODE_ID, 1, nowMs(), LEASE_TTL_MS), GIVE_UP_SECONDS),
	    r_result);
}

Future<Void> tickCommitGivenUp(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	netphys::IslandTickChain chain = stagedChain();
	recordGiveUp(co_await timeout(netphys::leaseCommitStaged(adapter, ZONE, NODE_ID, chain, nowMs(), LEASE_TTL_MS),
	                              GIVE_UP_SECONDS),
	             r_result);
}

Future<Void> readGivenUp(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	try {
		co_await timeoutError(adapter.get(operationsKey()), GIVE_UP_SECONDS);
		r_result->observed = "returned";
	} catch (Error& error) {
		r_result->observed = error.name();
		r_result->passed = error.code() == error_code_timed_out;
	}
}

Future<Void> tickCommitFailsAfterItsWaiter(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	netphys::IslandTickChain chain = stagedChain();
	Future<int> commit = timeoutError(netphys::leaseCommitStaged(adapter, ZONE, NODE_ID, chain, nowMs(), LEASE_TTL_MS),
	                                  LATE_FAILURE_SECONDS);
	Future<Void> waiter = waitFor(commit);
	co_await delay(WAITER_LIFETIME_SECONDS);
	waiter = Future<Void>();
	co_await delay(LATE_FAILURE_SECONDS);
	recordLateFailure(commit, error_code_timed_out, r_result);
}

Future<Void> blindCommitCancelledAfterItsWaiter(Database p_database, CaseResult* r_result) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	adapter.set(operationsKey(), "proof");
	Future<netphys::Unit> commit = adapter.commit();
	Future<Void> waiter = waitFor(commit);
	co_await delay(WAITER_LIFETIME_SECONDS);
	waiter = Future<Void>();
	commit.cancel();
	recordLateFailure(commit, error_code_actor_cancelled, r_result);
}

Future<Void> runCases(Database p_database, std::vector<CaseResult>* r_results) {
	*r_results = {
		{ "a stalled claim is dropped at the give-up" },
		{ "a stalled renew is dropped at the give-up" },
		{ "a stalled staged tick commit is dropped at the give-up" },
		{ "a stalled read fails at the give-up" },
		{ "a tick commit fails on Net2's timer after its waiter was dropped" },
		{ "a blind-write commit is cancelled after its waiter was dropped" },
	};
	std::vector<Future<Void>> cases;
	cases.push_back(claimGivenUp(p_database, &(*r_results)[0]));
	cases.push_back(renewGivenUp(p_database, &(*r_results)[1]));
	cases.push_back(tickCommitGivenUp(p_database, &(*r_results)[2]));
	cases.push_back(readGivenUp(p_database, &(*r_results)[3]));
	cases.push_back(tickCommitFailsAfterItsWaiter(p_database, &(*r_results)[4]));
	cases.push_back(blindCommitCancelledAfterItsWaiter(p_database, &(*r_results)[5]));
	co_await waitForAll(cases);
	// The dropped calls' transactions are gone now; Net2 keeps turning so a callback left on a freed frame fires.
	co_await delay(SETTLE_SECONDS);
}

// The control: netphysd's CTask and FutureAwaiter over a Flow future. The awaiter lives in the coroutine frame
// and resumes the coroutine from the future's callback; nothing removes that callback when the frame dies.
template <class T>
struct OwnCallbackAwaiter final : Callback<T> {
	Future<T> future;
	std::coroutine_handle<> waiter;

	explicit OwnCallbackAwaiter(Future<T> p_future) : future(std::move(p_future)) {}

	bool await_ready() const { return future.isReady(); }
	void await_suspend(std::coroutine_handle<> p_waiter) {
		waiter = p_waiter;
		future.addCallbackAndClear(this);
	}
	void await_resume() const {}

	void fire(T const&) override { resumeWaiter(); }
	void fire(T&&) override { resumeWaiter(); }
	void error(Error) override { resumeWaiter(); }

	void resumeWaiter() {
		Callback<T>::remove();
		waiter.resume();
	}
};

struct OwnTask {
	struct promise_type {
		OwnTask get_return_object() { return OwnTask{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_never initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_void() {}
		void unhandled_exception() { std::terminate(); }
	};
	std::coroutine_handle<promise_type> handle;
};

template <class T>
OwnTask waitThroughOwnCallback(Future<T> p_future) {
	co_await OwnCallbackAwaiter<T>(std::move(p_future));
}

Future<Void> plantResumeAfterFree(Database p_database) {
	Transaction transaction(p_database);
	netphys::gate::FlowTxnAdapter adapter{ &transaction };
	adapter.set(operationsKey(), "planted");
	Future<netphys::Unit> commit = timeoutError(adapter.commit(), LATE_FAILURE_SECONDS);
	OwnTask task = waitThroughOwnCallback(commit);
	co_await delay(WAITER_LIFETIME_SECONDS);
	task.handle.destroy(); // bug A's step 4: the frame is freed while its callback is still registered
	co_await delay(LATE_FAILURE_SECONDS + SETTLE_SECONDS);
	fmt::print("netphys_flow bug-A twin: the planted resume into a freed frame was not caught\n");
}

struct ProofRun {
	std::vector<CaseResult> results;
	bool finished = false;
};

Future<Void> runProof(std::string p_clusterFile, bool p_planted, ProofRun* r_run) {
	// createDatabase must run on the network thread, which is only Net2's once runNetwork() turns.
	co_await delay(0.0);
	Database database = Database::createDatabase(p_clusterFile, ApiVersion::LATEST_VERSION);
	try {
		if (p_planted) {
			co_await plantResumeAfterFree(database);
		} else {
			co_await timeoutError(runCases(database, &r_run->results), WATCHDOG_SECONDS);
			r_run->finished = true;
		}
	} catch (Error& error) {
		fmt::print("netphys_flow bug-A twin: the cases did not finish: {}\n", error.name());
	}
	g_network->stop();
}

} // namespace

int main(int argc, char** argv) {
	platformInit();
	std::string directory = ".";
	bool planted = false;
	for (int index = 1; index < argc; index++) {
		std::string argument = argv[index];
		if (argument == "--planted") {
			planted = true;
		} else {
			directory = argument;
		}
	}
	std::string clusterFile = directory + "/netphys-flow-proof.cluster";
	std::ofstream(clusterFile) << "proof:proof@127.0.0.1:1\n";

	setupNetwork();
	ProofRun run;
	Future<Void> proof = runProof(clusterFile, planted, &run);
	runNetwork();

	if (planted) {
		flushAndExit(1);
	}
	bool passed = run.finished;
	fmt::print("netphys_flow bug-A twin, on NativeAPI and Net2 with a closed-port coordinator:\n");
	for (CaseResult const& result : run.results) {
		fmt::print("  {:<66} {:<36} {}\n", result.name, result.observed, result.passed ? "OK" : "DIVERGED");
		passed = passed && result.passed;
	}
	fmt::print("RESULT: {}\n", passed ? "OK" : "DIVERGED");
	flushAndExit(passed ? 0 : 1);
}
