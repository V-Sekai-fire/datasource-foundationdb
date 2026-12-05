/*
 * NetphysFlowTxn.h — seam A's gate adapter: a Flow transaction as the NetphysTxn concept
 * (fdbserver/netphys/INetphysTxn.h), so the flow-free netphys templates run on FoundationDB's own runtime.
 * `Result<T>` is Flow `Future<T>`, so a template instantiated over this adapter is itself a Flow coroutine
 * and co_awaits these futures. It names Transaction, Future and Error, so it stays out of libnetphys.
 *
 * Every Flow driver uses this one adapter. FlowTxnAdapter wraps a NativeAPI Transaction; BasicFlowTxnAdapter
 * takes the transaction type as a parameter, so a test can put another Flow transaction beneath the same code.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FDBSERVER_WORKLOADS_NETPHYSFLOWTXN_H
#define FDBSERVER_WORKLOADS_NETPHYSFLOWTXN_H
#pragma once

#include "fdbclient/NativeAPI.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "flow/flow.h"

#include <optional>

namespace netphys {
namespace gate {

inline StringRef toStringRef(ByteView p_bytes) {
	return StringRef((const uint8_t*)p_bytes.data(), p_bytes.size());
}

inline ByteString toByteString(StringRef p_bytes) {
	return ByteString((const char*)p_bytes.begin(), p_bytes.size());
}

template <class FlowTransaction>
struct BasicFlowTxnAdapter {
	FlowTransaction* transaction = nullptr;

	template <class T>
	using Result = Future<T>;

	// Non-snapshot, conflict-tracked point read. A failed read surfaces the raw FDB code as TxnError so the
	// carved guarded commit and rebacApply can branch on 1020; cancellation propagates.
	Future<std::optional<ByteString>> get(ByteView p_key) {
		Key copied = Key(toStringRef(p_key));
		try {
			Optional<Value> value = co_await transaction->get(copied);
			if (value.present()) {
				co_return std::optional<ByteString>(toByteString(value.get()));
			}
			co_return std::optional<ByteString>();
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw TxnError{ error.code() };
		}
	}

	// Forward, key-ordered range [begin, end); `limit` caps rows. Only RelEngine's read fold uses it, and it
	// re-raises Flow's Error unchanged: a TxnError, not being an Error, would reach the fold's caller as
	// unknown_error (4000), which flow/Error.cpp logs as a SevError, while the raw Error keeps its code for the
	// caller's onError.
	Future<RangeResult> getRange(ByteView p_beginKey, ByteView p_endKey, int p_limit) {
		Key beginCopied = Key(toStringRef(p_beginKey));
		Key endCopied = Key(toStringRef(p_endKey));
		::RangeResult rows = co_await transaction->getRange(KeyRangeRef(beginCopied, endCopied), p_limit);
		RangeResult out;
		out.reserve(rows.size());
		for (KeyValueRef const& row : rows) {
			out.push_back(KeyValue{ toByteString(row.key), toByteString(row.value) });
		}
		co_return out;
	}

	void set(ByteView p_key, ByteView p_value) {
		transaction->set(Key(toStringRef(p_key)), Value(toStringRef(p_value)));
	}
	void clear(ByteView p_key) { transaction->clear(Key(toStringRef(p_key))); }

	Future<Unit> commit() {
		try {
			co_await transaction->commit();
			co_return Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw TxnError{ error.code() }; // 1020 (not_committed) -> the caller's terminal CONFLICT
		}
	}

	Future<Unit> onError(int p_code) {
		try {
			co_await transaction->onError(Error::fromCode(p_code));
			co_return Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw TxnError{ error.code() };
		}
	}

	void reset() { transaction->reset(); }
};

using FlowTxnAdapter = BasicFlowTxnAdapter<Transaction>;

} // namespace gate
} // namespace netphys

#endif // FDBSERVER_WORKLOADS_NETPHYSFLOWTXN_H
