/* fdb_adapter_proof.cpp — netphysd's own FDB adapter (NetphysFdbAdapter.h: CTask, FutureAwaiter, FdbCTxn,
 * runToCompletion) run over a fake libfdb_c, with NO FDB and NO network. It checks Flow's rule for an
 * actor's futures: a coroutine owns every future it waits on, cancelling the coroutine cancels them, its
 * frame is freed only after their callbacks have run, and each future is destroyed once.
 *
 * T2's FDB kill ladder lost the master's node for 6.4 s. A tick commit stalled past runToCompletion's 5 s
 * give-up, netphysd destroyed the transaction, the cancelled commit's callback queued the suspended
 * coroutine, the task's frame was freed, and the next drain resumed freed memory. The gate stalls a commit
 * the same way, once through runToCompletion and once by dropping the task. It fills freed memory with a
 * fixed byte (mallopt(M_PERTURB)), so that a resume of a freed frame faults on every run.
 *
 * The fake completes a future when the adapter registers its callback, on the calling thread, as libfdb_c
 * does for a future that is already ready. A stalled commit never completes by itself. As in libfdb_c, the
 * fake's network thread fails it when it is cancelled or destroyed (1101) or when its transaction is
 * destroyed (1025), and runs its callback there. */
#include "fdbserver/netphys/NetphysFdbAdapter.h"

#include "fdbserver/netphys/NetphysKeys.h"
#include "fdbserver/netphys/NetphysLease.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <malloc.h>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <utility>
#include <vector>

using netphys::fdb::CTask;
using netphys::fdb::FdbCTxn;
using netphys::fdb::LoopState;

// ---- the fake libfdb_c ------------------------------------------------------------------------------
enum class FakeOperation { GET, COMMIT, ON_ERROR, STALLED_COMMIT, EMPTY_RANGE };

struct FDB_database {};

struct FDB_transaction {
	std::map<std::string, std::optional<std::string>> writes; // nullopt == a clear
	std::vector<FDBFuture*> pending; // futures with no result yet
};

struct FDB_future {
	FDBTransaction* transaction = nullptr;
	FakeOperation operation = FakeOperation::GET;
	std::string key;
	fdb_error_t injected = 0; // a GET that fails with this; the code an ON_ERROR was called with
	bool ready = false;
	fdb_error_t error = 0;
	std::optional<std::string> value;
	FDBCallback callback = nullptr;
	void* callbackParameter = nullptr;
};

namespace {

std::mutex g_fakeLock; // guards the store, every fake transaction and future, and the counters
std::map<std::string, std::string> g_store;
int g_liveFutures = 0;
int g_destroyedWithCallback = 0; // transactions destroyed while a future of theirs could still call back
bool g_stallNextCommit = false;
fdb_error_t g_failNextGet = 0;

// The fake's network thread. libfdb_c fails a cancelled future there and runs its callback there.
struct FakeNetworkThread {
	std::mutex lock;
	std::condition_variable wake;
	std::deque<std::function<void()>> work;
	bool stopping = false;
	std::thread thread;

	void start() {
		thread = std::thread([this]() { run(); });
	}
	void stop() {
		{
			std::lock_guard<std::mutex> guard(lock);
			stopping = true;
		}
		wake.notify_all();
		thread.join();
	}
	void post(std::function<void()> p_action) {
		{
			std::lock_guard<std::mutex> guard(lock);
			work.push_back(std::move(p_action));
		}
		wake.notify_all();
	}
	// Return once p_action has run, so that the callbacks it fires are queued before the caller goes on.
	void postAndWait(std::function<void()> p_action) {
		std::mutex doneLock;
		std::condition_variable doneWake;
		bool done = false;
		post([&]() {
			p_action();
			std::lock_guard<std::mutex> guard(doneLock);
			done = true;
			doneWake.notify_all();
		});
		std::unique_lock<std::mutex> guard(doneLock);
		doneWake.wait(guard, [&]() { return done; });
	}
	void run() {
		std::unique_lock<std::mutex> guard(lock);
		for (;;) {
			wake.wait(guard, [this]() { return stopping || !work.empty(); });
			if (work.empty()) {
				return;
			}
			std::function<void()> action = std::move(work.front());
			work.pop_front();
			guard.unlock();
			action();
			guard.lock();
		}
	}
};
FakeNetworkThread g_network;

bool retryable(fdb_error_t p_code) {
	switch (p_code) {
	case 1007: // transaction_too_old
	case 1009: // future_version
	case 1020: // not_committed
	case 1021: // commit_unknown_result
		return true;
	default:
		return false;
	}
}

// Fill p_future's result. Call with g_fakeLock held. A STALLED_COMMIT gets no result here.
bool resolveLocked(FDBFuture* p_future) {
	FDBTransaction* transaction = p_future->transaction;
	switch (p_future->operation) {
	case FakeOperation::GET: {
		if (p_future->injected != 0) {
			p_future->error = p_future->injected;
			return true;
		}
		auto own = transaction->writes.find(p_future->key);
		if (own != transaction->writes.end()) {
			p_future->value = own->second;
			return true;
		}
		auto stored = g_store.find(p_future->key);
		if (stored != g_store.end()) {
			p_future->value = stored->second;
		}
		return true;
	}
	case FakeOperation::COMMIT:
		for (std::pair<const std::string, std::optional<std::string>> const& write : transaction->writes) {
			if (write.second.has_value()) {
				g_store[write.first] = *write.second;
			} else {
				g_store.erase(write.first);
			}
		}
		transaction->writes.clear();
		return true;
	case FakeOperation::ON_ERROR:
		transaction->writes.clear();
		p_future->error = retryable(p_future->injected) ? 0 : p_future->injected;
		return true;
	case FakeOperation::EMPTY_RANGE:
		return true;
	case FakeOperation::STALLED_COMMIT:
		return false;
	}
	return false;
}

// Fail each of p_futures that is still pending with p_error, then run its callback outside the lock.
void failPending(std::vector<FDBFuture*> const& p_futures, fdb_error_t p_error) {
	std::vector<std::pair<FDBFuture*, std::pair<FDBCallback, void*>>> callbacks;
	callbacks.reserve(p_futures.size());
	{
		std::lock_guard<std::mutex> guard(g_fakeLock);
		for (FDBFuture* future : p_futures) {
			if (future->ready) {
				continue;
			}
			future->ready = true;
			future->error = p_error;
			std::vector<FDBFuture*>& pending = future->transaction->pending;
			pending.erase(std::remove(pending.begin(), pending.end(), future), pending.end());
			if (future->callback != nullptr) {
				callbacks.push_back({ future, { future->callback, future->callbackParameter } });
			}
		}
	}
	for (std::pair<FDBFuture*, std::pair<FDBCallback, void*>> const& callback : callbacks) {
		callback.second.first(callback.first, callback.second.second);
	}
}

FDBFuture* newFutureLocked(FDBTransaction* p_transaction, FakeOperation p_operation) {
	auto* future = new FDBFuture();
	future->transaction = p_transaction;
	future->operation = p_operation;
	p_transaction->pending.push_back(future);
	g_liveFutures++;
	return future;
}

} // namespace

extern "C" {

fdb_error_t fdb_create_database(const char*, FDBDatabase** r_database) {
	*r_database = new FDBDatabase();
	return 0;
}

fdb_error_t fdb_database_create_transaction(FDBDatabase*, FDBTransaction** r_transaction) {
	*r_transaction = new FDBTransaction();
	return 0;
}

FDBFuture* fdb_transaction_get(FDBTransaction* p_transaction, uint8_t const* p_key, int p_keyLength, fdb_bool_t) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	FDBFuture* future = newFutureLocked(p_transaction, FakeOperation::GET);
	future->key.assign((const char*)p_key, (size_t)p_keyLength);
	future->injected = g_failNextGet;
	g_failNextGet = 0;
	return future;
}

FDBFuture* fdb_transaction_get_range(FDBTransaction* p_transaction,
                                     uint8_t const*,
                                     int,
                                     fdb_bool_t,
                                     int,
                                     uint8_t const*,
                                     int,
                                     fdb_bool_t,
                                     int,
                                     int,
                                     int,
                                     FDBStreamingMode,
                                     int,
                                     fdb_bool_t,
                                     fdb_bool_t) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	return newFutureLocked(p_transaction, FakeOperation::EMPTY_RANGE);
}

void fdb_transaction_set(FDBTransaction* p_transaction,
                         uint8_t const* p_key,
                         int p_keyLength,
                         uint8_t const* p_value,
                         int p_valueLength) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	p_transaction->writes[std::string((const char*)p_key, (size_t)p_keyLength)] =
	    std::string((const char*)p_value, (size_t)p_valueLength);
}

void fdb_transaction_clear(FDBTransaction* p_transaction, uint8_t const* p_key, int p_keyLength) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	p_transaction->writes[std::string((const char*)p_key, (size_t)p_keyLength)] = std::nullopt;
}

FDBFuture* fdb_transaction_commit(FDBTransaction* p_transaction) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	FakeOperation operation = g_stallNextCommit ? FakeOperation::STALLED_COMMIT : FakeOperation::COMMIT;
	g_stallNextCommit = false;
	return newFutureLocked(p_transaction, operation);
}

FDBFuture* fdb_transaction_on_error(FDBTransaction* p_transaction, fdb_error_t p_error) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	FDBFuture* future = newFutureLocked(p_transaction, FakeOperation::ON_ERROR);
	future->injected = p_error;
	return future;
}

void fdb_transaction_reset(FDBTransaction* p_transaction) {
	std::vector<FDBFuture*> pending;
	{
		std::lock_guard<std::mutex> guard(g_fakeLock);
		p_transaction->writes.clear();
		pending = p_transaction->pending;
	}
	g_network.postAndWait([pending]() { failPending(pending, 1025); }); // transaction_cancelled
}

void fdb_transaction_destroy(FDBTransaction* p_transaction) {
	std::vector<FDBFuture*> pending;
	{
		std::lock_guard<std::mutex> guard(g_fakeLock);
		for (FDBFuture* future : p_transaction->pending) {
			if (future->callback != nullptr) {
				g_destroyedWithCallback++;
				break;
			}
		}
		pending = p_transaction->pending;
	}
	g_network.postAndWait([pending]() { failPending(pending, 1025); }); // transaction_cancelled
	// The transaction stays allocated: a future of it may still be read.
}

fdb_bool_t fdb_future_is_ready(FDBFuture* p_future) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	return p_future->ready;
}

fdb_error_t fdb_future_set_callback(FDBFuture* p_future, FDBCallback p_callback, void* p_parameter) {
	{
		std::lock_guard<std::mutex> guard(g_fakeLock);
		if (!p_future->ready) {
			if (!resolveLocked(p_future)) {
				p_future->callback = p_callback; // stalled: it calls back when it is cancelled
				p_future->callbackParameter = p_parameter;
				return 0;
			}
			p_future->ready = true;
			std::vector<FDBFuture*>& pending = p_future->transaction->pending;
			pending.erase(std::remove(pending.begin(), pending.end(), p_future), pending.end());
		}
	}
	p_callback(p_future, p_parameter); // already ready: libfdb_c calls back at once, on this thread
	return 0;
}

void fdb_future_cancel(FDBFuture* p_future) {
	g_network.post([p_future]() { failPending({ p_future }, 1101); }); // operation_cancelled
}

fdb_error_t fdb_future_get_error(FDBFuture* p_future) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	return p_future->error;
}

fdb_error_t fdb_future_get_value(FDBFuture* p_future,
                                 fdb_bool_t* r_present,
                                 uint8_t const** r_value,
                                 int* r_valueLength) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	*r_present = p_future->value.has_value();
	*r_value = p_future->value.has_value() ? (uint8_t const*)p_future->value->data() : nullptr;
	*r_valueLength = p_future->value.has_value() ? (int)p_future->value->size() : 0;
	return p_future->error;
}

fdb_error_t fdb_future_get_keyvalue_array(FDBFuture* p_future,
                                          FDBKeyValue const** r_rows,
                                          int* r_rowCount,
                                          fdb_bool_t* r_more) {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	*r_rows = nullptr;
	*r_rowCount = 0;
	*r_more = 0;
	return p_future->error;
}

void fdb_future_destroy(FDBFuture* p_future) {
	bool pending = false;
	{
		std::lock_guard<std::mutex> guard(g_fakeLock);
		g_liveFutures--;
		pending = !p_future->ready;
	}
	if (pending) {
		// libfdb_c cancels a pending future it destroys, and a callback set on it still runs.
		g_network.post([p_future]() { failPending({ p_future }, 1101); });
	}
	// The future stays allocated: the fake's network thread may still hold it.
}

} // extern "C"

// ---- the gate ---------------------------------------------------------------------------------------
namespace {

constexpr uint32_t ZONE = 7777;
constexpr uint64_t ME = 1;
constexpr uint64_t EPOCH = 1;
constexpr uint64_t TTL_MS = 3000;
int g_diverged = 0;

void step(const char* p_what) {
	std::printf("  %s\n", p_what);
	std::fflush(stdout);
}

void expect(const char* p_what, std::string const& p_got, bool p_ok) {
	std::printf("    %-60s %-24s %s\n", p_what, p_got.c_str(), p_ok ? "OK" : "DIVERGED");
	std::fflush(stdout);
	if (!p_ok) {
		g_diverged++;
	}
}

std::string outcomeName(int p_outcome) {
	switch (p_outcome) {
	case netphys::LEASE_COMMITTED:
		return "COMMITTED";
	case netphys::LEASE_FENCED:
		return "FENCED";
	case netphys::LEASE_CONFLICT:
		return "CONFLICT";
	default:
		return "outcome " + std::to_string(p_outcome);
	}
}

int liveFutures() {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	return g_liveFutures;
}

int destroyedWithCallback() {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	return g_destroyedWithCallback;
}

// netphysd's loop, as main() sets it up: the completion eventfd in an epoll set.
struct GateLoop {
	LoopState state;
	int epollFd = -1;

	GateLoop() {
		state.completionEventFd = eventfd(0, EFD_NONBLOCK);
		netphys::fdb::g_loop = &state;
		epollFd = epoll_create1(0);
		struct epoll_event registration{};
		registration.events = EPOLLIN;
		registration.data.fd = state.completionEventFd;
		epoll_ctl(epollFd, EPOLL_CTL_ADD, state.completionEventFd, &registration);
	}
};

void seedIsland() {
	std::lock_guard<std::mutex> guard(g_fakeLock);
	g_store[netphys::keys::authKey(netphys::keys::LEASE_TAG, ZONE, 0)] = netphys::keys::leaseValue(ME, EPOCH, ~0ull);
	g_store[netphys::keys::authKey(netphys::keys::LEASE_STATE_TAG, ZONE, 0)] = netphys::keys::valueU64(0);
}

std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> tickWrites(const char* p_payload) {
	std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> writes;
	writes.emplace_back(netphys::keys::authKey(netphys::keys::GHOST_OPS_TAG, ZONE, 0), p_payload);
	return writes;
}

// One lease read through its own transaction, as netphysd's renew pass makes it.
std::optional<netphys::keys::LeaseRecord> readLease(GateLoop& r_loop, FDBDatabase* p_database) {
	FDBTransaction* transaction = nullptr;
	if (fdb_database_create_transaction(p_database, &transaction) != 0) {
		return std::nullopt;
	}
	FdbCTxn txn{ transaction };
	CTask<std::optional<netphys::keys::LeaseRecord>> read = netphys::leaseRead(txn, ZONE);
	std::optional<netphys::keys::LeaseRecord> lease =
	    netphys::fdb::runToCompletion(r_loop.state, r_loop.epollFd, read, std::optional<netphys::keys::LeaseRecord>{});
	fdb_transaction_destroy(transaction);
	return lease;
}

void expectLeaseStillMine(GateLoop& r_loop, FDBDatabase* p_database) {
	std::optional<netphys::keys::LeaseRecord> lease = readLease(r_loop, p_database);
	expect("the next lease read sees the lease still mine",
	       lease.has_value() ? "owner " + std::to_string(lease->owner) + " epoch " + std::to_string(lease->epoch)
	                         : "none",
	       lease.has_value() && lease->owner == ME && lease->epoch == EPOCH);
	int live = liveFutures();
	expect("every future the adapter got is destroyed", std::to_string(live) + " live", live == 0);
}

void failedReadFreesItsFuture(GateLoop& r_loop, FDBDatabase* p_database) {
	step("a lease read whose get fails with 1007, as during a recovery:");
	g_failNextGet = 1007;
	std::optional<netphys::keys::LeaseRecord> lease = readLease(r_loop, p_database);
	expect("the failed read gives the caller's default", lease.has_value() ? "a lease" : "none", !lease.has_value());
	int live = liveFutures();
	expect("every future the adapter got is destroyed", std::to_string(live) + " live", live == 0);
}

void stalledCommitPastTheDeadline(GateLoop& r_loop, FDBDatabase* p_database) {
	step("a tick commit whose FDB commit stalls past runToCompletion's deadline, as when the master's node is "
	     "lost:");
	int callbacksBefore = destroyedWithCallback();
	g_stallNextCommit = true;
	int outcome = -1;
	{
		FDBTransaction* transaction = nullptr;
		if (fdb_database_create_transaction(p_database, &transaction) != 0) {
			expect("a transaction", "none", false);
			return;
		}
		FdbCTxn txn{ transaction };
		// A lazy task reads its reference parameters when it runs, so the writes outlive it.
		std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> writes = tickWrites("A1");
		CTask<int> commit = netphys::leaseCommitTick(txn, ZONE, ME, EPOCH, 0, 0, TTL_MS, writes);
		outcome = netphys::fdb::runToCompletion(r_loop.state, r_loop.epollFd, commit, (int)netphys::LEASE_CONFLICT);
		fdb_transaction_destroy(transaction);
	} // the task's frame is freed here, as netphysd frees it after each commit
	expect("the stalled commit is no fence", outcomeName(outcome), outcome == netphys::LEASE_CONFLICT);
	int callbacks = destroyedWithCallback() - callbacksBefore;
	expect("no callback is set when its transaction is destroyed",
	       std::to_string(callbacks) + " transactions",
	       callbacks == 0);
	expectLeaseStillMine(r_loop, p_database);
}

void droppedCommitTask(GateLoop& r_loop, FDBDatabase* p_database) {
	step("a tick commit task dropped while its FDB commit is stalled:");
	int callbacksBefore = destroyedWithCallback();
	g_stallNextCommit = true;
	FDBTransaction* transaction = nullptr;
	if (fdb_database_create_transaction(p_database, &transaction) != 0) {
		expect("a transaction", "none", false);
		return;
	}
	{
		FdbCTxn txn{ transaction };
		// A lazy task reads its reference parameters when it runs, so the writes outlive it.
		std::vector<std::pair<netphys::ByteString, std::optional<netphys::ByteString>>> writes = tickWrites("A1");
		CTask<int> commit = netphys::leaseCommitTick(txn, ZONE, ME, EPOCH, 0, 0, TTL_MS, writes);
		commit.handle.resume(); // runs until it waits on the stalled commit
	} // the task is dropped here
	fdb_transaction_destroy(transaction);
	int callbacks = destroyedWithCallback() - callbacksBefore;
	expect("no callback is set when its transaction is destroyed",
	       std::to_string(callbacks) + " transactions",
	       callbacks == 0);
	expectLeaseStillMine(r_loop, p_database);
}

} // namespace

int main() {
	mallopt(M_PERTURB, 0xA5); // freed memory reads 0xA5: resuming a freed frame faults on every run
	g_network.start();
	GateLoop loop;
	FDBDatabase* database = netphys::fdb::openDatabase("");
	if (database == nullptr) {
		std::printf("RESULT: netphysd's FDB adapter could not open the fake database\n");
		return 1;
	}
	seedIsland();
	std::printf("netphysd's FDB adapter over a fake libfdb_c, freed memory perturbed:\n");
	failedReadFreesItsFuture(loop, database);
	stalledCommitPastTheDeadline(loop, database);
	droppedCommitTask(loop, database);
	g_network.stop();
	if (g_diverged != 0) {
		std::printf("RESULT: netphysd's FDB adapter DIVERGED on %d checks\n", g_diverged);
		return 1;
	}
	std::printf("RESULT: no frame outlives a future that can still call back, and every future is destroyed\n");
	return 0;
}
