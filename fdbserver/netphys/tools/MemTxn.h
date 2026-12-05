/* MemTxn.h — the in-memory transaction the netphys tools run the real lease, route and ghost transactions
 * over: seam A's NetphysTxn concept with no FDB and no flow. One store and one serial history, so a commit
 * applies at once, as in the Lean's serialized fold.
 *
 * A test can arm commit faults that reproduce what the FDB client reports: a conflict (1020), a stale read
 * version (1007), a commit_unknown_result (1021) after the writes applied or not, a transaction timeout (1031)
 * and a cancelled operation (1101). A commit that timed out may still land later, so its writes stay in
 * flight until the test lands or loses them. A late landing is serializable: it applies only if every key
 * the attempt read still holds what it read.
 * onError retries what the FDB client retries and fails on a timeout, as fdb_transaction_on_error does.
 * Header-only and flow-free. */
#ifndef FDBSERVER_NETPHYS_TOOLS_MEMTXN_H
#define FDBSERVER_NETPHYS_TOOLS_MEMTXN_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"

#include <coroutine>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// A synchronous, eager coroutine Result: the whole chain runs to completion at the call site. An error
// thrown inside reaches the awaiting coroutine through await_resume, as an FDB future's error does.
template <class T>
struct Sync {
	struct promise_type {
		T value{};
		std::exception_ptr failure;
		Sync get_return_object() { return Sync{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_never initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; } // keep the frame so the value is readable
		void return_value(T p_value) { value = std::move(p_value); }
		void unhandled_exception() { failure = std::current_exception(); }
	};
	std::coroutine_handle<promise_type> handle;
	explicit Sync(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	Sync(Sync&& p_other) noexcept : handle(p_other.handle) { p_other.handle = nullptr; }
	Sync(const Sync&) = delete;
	~Sync() {
		if (handle) {
			handle.destroy();
		}
	}
	bool await_ready() const noexcept { return true; } // the awaited coroutine already ran to final_suspend
	void await_suspend(std::coroutine_handle<>) const noexcept {}
	T await_resume() { return get(); }
	T get() {
		if (handle.promise().failure) {
			std::rethrow_exception(handle.promise().failure);
		}
		return std::move(handle.promise().value);
	}
	bool failed() const { return handle.promise().failure != nullptr; }
};

// The value a task returned, or p_onFailure when it failed: netphysd's runToCompletion hands its caller a
// default in the same way.
template <class T>
T valueOr(Sync<T>&& p_task, T p_onFailure) {
	return p_task.failed() ? p_onFailure : p_task.get();
}

// What a commit does instead of applying at once.
enum class CommitFault {
	CONFLICT, // 1020, nothing applied
	UNKNOWN_APPLIED, // 1021 after the writes applied
	UNKNOWN_LOST, // 1021, nothing applied
	TIMEOUT_IN_FLIGHT, // 1031, nothing applied yet: the commit stays in flight and may land later
	TIMEOUT_APPLIED, // 1031 after the writes applied
	TOO_OLD, // 1007, nothing applied
	CANCELLED // 1101, nothing applied
};

using MemWrites = std::map<std::string, std::optional<std::string>>; // nullopt == a clear

// The faults armed for the next commits, taken one per commit in order, and the commits that timed out.
struct MemFaults {
	std::vector<CommitFault> armed;
	struct InFlight {
		MemWrites writes;
		MemWrites reads; // what the attempt read from the store (nullopt == absent)
	};
	std::vector<InFlight> inFlight;
};

inline void applyWrites(std::map<std::string, std::string>& r_store, MemWrites const& p_writes) {
	for (std::pair<const std::string, std::optional<std::string>> const& write : p_writes) {
		if (write.second.has_value()) {
			r_store[write.first] = *write.second;
		} else {
			r_store.erase(write.first);
		}
	}
}

// Land the in-flight commit at p_index, or lose it: it applies only if nothing it read has changed since,
// else it dies, as an FDB commit that fails its conflict check does. Either way it leaves the flight.
inline bool landInFlight(MemFaults& r_faults, std::map<std::string, std::string>& r_store, size_t p_index) {
	MemFaults::InFlight commit = std::move(r_faults.inFlight[p_index]);
	r_faults.inFlight.erase(r_faults.inFlight.begin() + (std::ptrdiff_t)p_index);
	for (std::pair<const std::string, std::optional<std::string>> const& read : commit.reads) {
		auto now = r_store.find(read.first);
		std::optional<std::string> current =
		    now != r_store.end() ? std::optional<std::string>(now->second) : std::optional<std::string>{};
		if (current != read.second) {
			return false;
		}
	}
	applyWrites(r_store, commit.writes);
	return true;
}

// An in-memory Txn satisfying the seam-A concept (serializable, single-threaded).
struct MemTxn {
	std::map<std::string, std::string>* store;
	MemWrites buffered; // staged writes (nullopt == a clear)
	MemFaults* faults = nullptr; // none == every commit applies at once
	MemWrites reads; // the store values this attempt read, for a late landing's conflict check

	explicit MemTxn(std::map<std::string, std::string>* p_store,
	                MemWrites p_buffered = {},
	                MemFaults* p_faults = nullptr)
	  : store(p_store), buffered(std::move(p_buffered)), faults(p_faults) {}

	template <class T>
	using Result = Sync<T>;

	Sync<std::optional<netphys::ByteString>> get(netphys::ByteView p_key) {
		std::string key(p_key);
		auto own = buffered.find(key);
		if (own != buffered.end()) {
			co_return own->second.has_value() ? std::optional<netphys::ByteString>(*own->second)
			                                  : std::optional<netphys::ByteString>{};
		}
		auto stored = store->find(key);
		std::optional<std::string> value =
		    stored != store->end() ? std::optional<std::string>(stored->second) : std::optional<std::string>{};
		reads.try_emplace(key, value);
		co_return value.has_value() ? std::optional<netphys::ByteString>(*value) : std::optional<netphys::ByteString>{};
	}
	void set(netphys::ByteView p_key, netphys::ByteView p_value) {
		buffered[std::string(p_key)] = std::string(p_value);
	}
	void clear(netphys::ByteView p_key) { buffered[std::string(p_key)] = std::nullopt; }
	Sync<netphys::Unit> commit() {
		std::optional<CommitFault> fault;
		if (faults != nullptr && !faults->armed.empty()) {
			fault = faults->armed.front();
			faults->armed.erase(faults->armed.begin());
		}
		MemWrites writes = std::move(buffered);
		MemWrites read = std::move(reads);
		buffered.clear();
		reads.clear();
		if (!fault.has_value()) {
			applyWrites(*store, writes);
			co_return netphys::Unit{};
		}
		switch (*fault) {
		case CommitFault::CONFLICT:
			throw netphys::TxnError{ netphys::TXN_NOT_COMMITTED };
		case CommitFault::UNKNOWN_APPLIED:
			applyWrites(*store, writes);
			throw netphys::TxnError{ netphys::TXN_COMMIT_UNKNOWN_RESULT };
		case CommitFault::UNKNOWN_LOST:
			throw netphys::TxnError{ netphys::TXN_COMMIT_UNKNOWN_RESULT };
		case CommitFault::TIMEOUT_IN_FLIGHT:
			faults->inFlight.push_back(MemFaults::InFlight{ std::move(writes), std::move(read) });
			throw netphys::TxnError{ netphys::TXN_TIMED_OUT };
		case CommitFault::TIMEOUT_APPLIED:
			applyWrites(*store, writes);
			throw netphys::TxnError{ netphys::TXN_TIMED_OUT };
		case CommitFault::TOO_OLD:
			throw netphys::TxnError{ netphys::TXN_TRANSACTION_TOO_OLD };
		case CommitFault::CANCELLED:
			throw netphys::TxnError{ netphys::TXN_OPERATION_CANCELLED };
		}
		co_return netphys::Unit{};
	}
	Sync<netphys::Unit> onError(int p_code) {
		buffered.clear();
		reads.clear();
		switch (p_code) {
		case netphys::TXN_TRANSACTION_TOO_OLD:
		case netphys::TXN_FUTURE_VERSION:
		case netphys::TXN_NOT_COMMITTED:
		case netphys::TXN_COMMIT_UNKNOWN_RESULT:
			co_return netphys::Unit{};
		default:
			throw netphys::TxnError{ p_code }; // not retryable, a timeout among them
		}
	}
	void reset() {
		buffered.clear();
		reads.clear();
	}
};

#endif // FDBSERVER_NETPHYS_TOOLS_MEMTXN_H
