/* NetphysFdbAdapter.h — netphysd's prod seam-A adapter over libfdb_c: a libfdb_c transaction wrapped as
 * the NetphysTxn concept (FdbCTxn), over a hand-rolled coroutine `CTask<T>` that suspends on `FDBFuture*`,
 * and runToCompletion, which drives one root task on the loop thread. The FDB network thread only
 * enqueues the coroutine to resume and signals an eventfd; the loop thread resumes it. netphysd and the
 * gate tools/fdb_adapter_proof.cpp, which runs it over a fake libfdb_c, include this one copy. It also
 * chooses the libfdb_c API version they compile against. */
#ifndef FDBSERVER_NETPHYS_NETPHYSFDBADAPTER_H
#define FDBSERVER_NETPHYS_NETPHYSFDBADAPTER_H
#pragma once

#ifndef FDB_API_VERSION
#define FDB_API_VERSION 800
#endif
#include "foundationdb/fdb_c.h"

#include "fdbserver/netphys/INetphysTxn.h"

#include <coroutine>
#include <cstdint>
#include <deque>
#include <exception>
#include <optional>
#include <string>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>

namespace netphys::fdb {

// The loop's resume queue: an FDBFuture callback (fired on the fdb network thread) pushes the suspended
// coroutine handle here and signals the eventfd; the epoll loop drains it and resumes on its own thread.
struct LoopState {
	int completionEventFd = -1;
	std::deque<std::coroutine_handle<>> ready;
};
inline LoopState* g_loop = nullptr;

// ---- CTask<T>: the prod seam's awaitable (a lazy, symmetric-transfer coroutine over FDBFuture*) -----
// Result<T> for the prod adapter. Its promise defines NO await_transform, so a CTask coroutine can
// co_await any standard awaiter -- the FDBFuture awaiter below, and nested CTasks -- which is exactly
// what lets the carved core (NetphysCore.h) instantiate over this adapter with no Flow dependency.
template <class T>
struct CTask {
	struct promise_type {
		std::optional<T> value;
		std::exception_ptr failure;
		std::coroutine_handle<> continuation;

		CTask get_return_object() { return CTask{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_always initial_suspend() noexcept { return {}; }
		void return_value(T p_value) { value = std::move(p_value); }
		void unhandled_exception() { failure = std::current_exception(); }

		// On completion, transfer control straight to whoever awaited this task (symmetric transfer).
		struct FinalAwaiter {
			bool await_ready() const noexcept { return false; }
			std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> p_self) const noexcept {
				std::coroutine_handle<> next = p_self.promise().continuation;
				return next ? next : std::noop_coroutine();
			}
			void await_resume() const noexcept {}
		};
		FinalAwaiter final_suspend() noexcept { return {}; }
	};

	std::coroutine_handle<promise_type> handle;

	explicit CTask(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	CTask(CTask&& p_other) noexcept : handle(p_other.handle) { p_other.handle = nullptr; }
	CTask(const CTask&) = delete;
	CTask& operator=(const CTask&) = delete;
	~CTask() {
		if (handle) {
			handle.destroy();
		}
	}

	// CTask is itself awaitable (a core coroutine co_awaits txn.get(), which returns a CTask).
	bool await_ready() const noexcept { return !handle || handle.done(); }
	std::coroutine_handle<> await_suspend(std::coroutine_handle<> p_awaiting) noexcept {
		handle.promise().continuation = p_awaiting;
		return handle; // start this task; control returns to p_awaiting via FinalAwaiter
	}
	T await_resume() {
		if (handle.promise().failure) {
			std::rethrow_exception(handle.promise().failure);
		}
		return std::move(*handle.promise().value);
	}
};

// ---- the FDBFuture awaiter: suspend until the future is ready, then surface its error as TxnError ---
struct FutureAwaiter {
	FDBFuture* future = nullptr;

	bool await_ready() const { return fdb_future_is_ready(future); }
	void await_suspend(std::coroutine_handle<> p_handle) {
		// Resume on the loop thread when the future completes: the callback runs on the fdb network
		// thread, so it only enqueues + signals; it never resumes the coroutine directly.
		handleToResume = p_handle;
		fdb_error_t registered = fdb_future_set_callback(future, &FutureAwaiter::onReady, this);
		if (registered != 0) {
			// Could not register: resume on the next loop turn so the coroutine is never stranded.
			g_loop->ready.push_back(p_handle);
		}
	}
	void await_resume() const {}

	std::coroutine_handle<> handleToResume;
	static void onReady(FDBFuture*, void* p_context) {
		auto* self = static_cast<FutureAwaiter*>(p_context);
		g_loop->ready.push_back(self->handleToResume);
		uint64_t one = 1;
		ssize_t written = write(g_loop->completionEventFd, &one, sizeof one);
		(void)written;
	}
};

// Throw TxnError carrying the raw fdb_error_t, unless it is the always-rethrown cancellation code.
inline void throwIfError(fdb_error_t p_error) {
	if (p_error == 0) {
		return;
	}
	if (p_error == 1101 /* operation_cancelled */) {
		throw netphys::TxnError{ (int)p_error };
	}
	throw netphys::TxnError{ (int)p_error };
}

// ---- seam A (prod): a libfdb_c transaction satisfying the NetphysTxn concept -----------------------
struct FdbCTxn {
	FDBTransaction* transaction = nullptr;

	template <class T>
	using Result = CTask<T>;

	CTask<std::optional<netphys::ByteString>> get(netphys::ByteView key) {
		FDBFuture* future = fdb_transaction_get(transaction, (const uint8_t*)key.data(), (int)key.size(), 0);
		co_await FutureAwaiter{ future };
		throwIfError(fdb_future_get_error(future));
		fdb_bool_t present = 0;
		const uint8_t* value = nullptr;
		int valueLength = 0;
		throwIfError(fdb_future_get_value(future, &present, &value, &valueLength));
		std::optional<netphys::ByteString> result;
		if (present) {
			result = netphys::ByteString((const char*)value, (size_t)valueLength);
		}
		fdb_future_destroy(future);
		co_return result;
	}

	CTask<netphys::RangeResult> getRange(netphys::ByteView beginKey, netphys::ByteView endKey, int limit) {
		FDBFuture* future = fdb_transaction_get_range(transaction,
		                                              (const uint8_t*)beginKey.data(),
		                                              (int)beginKey.size(),
		                                              0,
		                                              1, // begin: firstGreaterOrEqual
		                                              (const uint8_t*)endKey.data(),
		                                              (int)endKey.size(),
		                                              0,
		                                              1, // end: firstGreaterOrEqual
		                                              limit,
		                                              0,
		                                              FDB_STREAMING_MODE_WANT_ALL,
		                                              0,
		                                              0,
		                                              0);
		co_await FutureAwaiter{ future };
		throwIfError(fdb_future_get_error(future));
		const FDBKeyValue* rows = nullptr;
		int rowCount = 0;
		fdb_bool_t more = 0;
		throwIfError(fdb_future_get_keyvalue_array(future, &rows, &rowCount, &more));
		netphys::RangeResult out;
		out.reserve((size_t)rowCount);
		for (int rowIndex = 0; rowIndex < rowCount; rowIndex++) {
			out.push_back(netphys::KeyValue{
			    netphys::ByteString((const char*)rows[rowIndex].key, (size_t)rows[rowIndex].key_length),
			    netphys::ByteString((const char*)rows[rowIndex].value, (size_t)rows[rowIndex].value_length) });
		}
		fdb_future_destroy(future);
		co_return out;
	}

	void set(netphys::ByteView key, netphys::ByteView value) {
		fdb_transaction_set(
		    transaction, (const uint8_t*)key.data(), (int)key.size(), (const uint8_t*)value.data(), (int)value.size());
	}
	void clear(netphys::ByteView key) {
		fdb_transaction_clear(transaction, (const uint8_t*)key.data(), (int)key.size());
	}

	CTask<netphys::Unit> commit() {
		FDBFuture* future = fdb_transaction_commit(transaction);
		co_await FutureAwaiter{ future };
		fdb_error_t error = fdb_future_get_error(future);
		fdb_future_destroy(future);
		throwIfError(error); // 1020 (not_committed) -> the caller's terminal CONFLICT
		co_return netphys::Unit{};
	}

	CTask<netphys::Unit> onError(int code) {
		FDBFuture* future = fdb_transaction_on_error(transaction, (fdb_error_t)code);
		co_await FutureAwaiter{ future };
		fdb_error_t error = fdb_future_get_error(future);
		fdb_future_destroy(future);
		throwIfError(error);
		co_return netphys::Unit{};
	}

	void reset() { fdb_transaction_reset(transaction); }
};

// Drive one root CTask<T> to completion on the loop thread: resume it, then pump fdb completions
// (signalled on the eventfd by the network-thread callback) until it finishes. UDP is NOT serviced
// during a drive -- inbound packets queue in the kernel socket buffer and are drained on the next loop
// turn. Authority ops are short, so the stall is sub-millisecond.
template <class T>
T runToCompletion(LoopState& loop, int epollFd, CTask<T>& task, T onTimeout) {
	task.handle.resume();
	struct epoll_event events[8];
	while (!task.handle.done()) {
		int ready = epoll_wait(epollFd, events, 8, 5000);
		if (ready <= 0) {
			return onTimeout;
		}
		uint64_t drained = 0;
		ssize_t got = read(loop.completionEventFd, &drained, sizeof drained);
		(void)got;
		while (!loop.ready.empty()) {
			std::coroutine_handle<> next = loop.ready.front();
			loop.ready.pop_front();
			next.resume();
		}
	}
	if (task.handle.promise().value.has_value()) {
		return *task.handle.promise().value;
	}
	return onTimeout;
}

// Open the database netphysd commits through; nullptr when the client cannot create it.
inline FDBDatabase* openDatabase(std::string const& p_clusterFile) {
	FDBDatabase* database = nullptr;
	if (fdb_create_database(p_clusterFile.empty() ? nullptr : p_clusterFile.c_str(), &database) != 0) {
		return nullptr;
	}
	return database;
}

} // namespace netphys::fdb

#endif // FDBSERVER_NETPHYS_NETPHYSFDBADAPTER_H
