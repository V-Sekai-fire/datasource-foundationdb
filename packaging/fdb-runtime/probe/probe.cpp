/* probe.cpp — a NativeAPI and Net2 program built apart from the fork through find_package(FdbRuntime CONFIG)
 * and fdb::client, the way another repository builds against .#fdb-runtime. It runs the Net2 loop, a timer,
 * and one read through NativeAPI. The read's only coordinator is a closed port, so the read must end in
 * timed_out: the client, its transport and the timers all ran.
 *
 * Usage: fdb_runtime_probe [directory for the cluster file, default the current directory] */
#include "fdbclient/NativeAPI.h"
#include "flow/ApiVersion.h"
#include "flow/Platform.h"
#include "flow/genericactors.h"

#include <cstdio>
#include <fstream>
#include <string>

namespace {

constexpr double READ_TIMEOUT_SECONDS = 2.0;

struct ProbeOutcome {
	bool timerFired = false;
	bool readReturned = false;
	int readErrorCode = 0;
	const char* readErrorName = "none";
};

Future<Void> probeRuntime(std::string p_clusterFile, ProbeOutcome* r_outcome) {
	co_await delay(0.01);
	r_outcome->timerFired = true;
	try {
		Database database = Database::createDatabase(p_clusterFile, ApiVersion::LATEST_VERSION);
		Transaction transaction(database);
		co_await timeoutError(transaction.get("fdb-runtime-probe"_sr), READ_TIMEOUT_SECONDS);
		r_outcome->readReturned = true;
	} catch (Error& error) {
		r_outcome->readErrorCode = error.code();
		r_outcome->readErrorName = error.name();
	}
	g_network->stop();
}

const char* verdict(bool p_expected) {
	return p_expected ? "OK" : "DIVERGED";
}

} // namespace

int main(int argc, char** argv) {
	platformInit();
	std::string clusterFile = std::string(argc > 1 ? argv[1] : ".") + "/fdb-runtime-probe.cluster";
	std::ofstream(clusterFile) << "probe:probe@127.0.0.1:1\n";

	setupNetwork();
	ProbeOutcome outcome;
	Future<Void> probe = probeRuntime(clusterFile, &outcome);
	runNetwork();

	bool readTimedOut = !outcome.readReturned && outcome.readErrorCode == error_code_timed_out;
	bool passed = outcome.timerFired && readTimedOut;
	std::printf("fdb-runtime probe, built through find_package(FdbRuntime CONFIG) and fdb::client:\n");
	std::printf("  Net2 fires a 10 ms timer                                    %-12s %s\n",
	            outcome.timerFired ? "fired" : "never",
	            verdict(outcome.timerFired));
	std::printf("  a NativeAPI read whose only coordinator is a closed port    %-12s %s\n",
	            outcome.readReturned ? "returned" : outcome.readErrorName,
	            verdict(readTimedOut));
	std::printf("RESULT: %s\n", passed ? "OK" : "DIVERGED");
	std::fflush(stdout);
	flushAndExit(passed ? 0 : 1);
}
