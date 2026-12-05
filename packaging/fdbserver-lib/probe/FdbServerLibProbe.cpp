/* FdbServerLibProbe.cpp — a workload compiled apart from the fork and linked with fdb::server, the way
 * hidama-netphysd builds netphys-sim: the program's main() is fdbserver's own, from libfdbserver_main.a. Run under
 * the simulator with FdbServerLibProbe.toml, client 0 writes a key and its check reads the key back, so the
 * library's simulator, tester and cluster ran a workload that this program registered. */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/core/TesterInterface.h"
#include "fdbserver/tester/workloads.h"

namespace {

const KeyRef PROBE_KEY = "fdbserver-lib-probe"_sr;
const ValueRef PROBE_VALUE = "written by a workload built outside the fork"_sr;

Future<Void> writeProbeKey(Database p_database) {
	Transaction transaction(p_database);
	while (true) {
		Error failure;
		try {
			transaction.set(PROBE_KEY, PROBE_VALUE);
			co_await transaction.commit();
			co_return;
		} catch (Error& error) {
			failure = error;
		}
		co_await transaction.onError(failure);
	}
}

Future<bool> probeKeyReadsBack(Database p_database) {
	Transaction transaction(p_database);
	while (true) {
		Error failure;
		try {
			Optional<Value> value = co_await transaction.get(PROBE_KEY);
			bool matches = value.present() && value.get() == PROBE_VALUE;
			TraceEvent(matches ? SevInfo : SevError, "FdbServerLibProbeReadBack").detail("Present", value.present());
			co_return matches;
		} catch (Error& error) {
			failure = error;
		}
		co_await transaction.onError(failure);
	}
}

struct FdbServerLibProbe : TestWorkload {
	static constexpr auto NAME = "FdbServerLibProbe";

	explicit FdbServerLibProbe(WorkloadContext const& p_context) : TestWorkload(p_context) {}

	Future<Void> start(Database const& p_database) override {
		return clientId == 0 ? writeProbeKey(p_database) : Future<Void>(Void());
	}

	Future<bool> check(Database const& p_database) override {
		return clientId == 0 ? probeKeyReadsBack(p_database) : Future<bool>(true);
	}

	void getMetrics(std::vector<PerfMetric>&) override {}
};

WorkloadFactory<FdbServerLibProbe> FdbServerLibProbeWorkloadFactory;

} // namespace
