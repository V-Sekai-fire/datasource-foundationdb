/*
 * NetphysFlowTxn.h — seam A (gate/Flow driver): a Flow `Transaction` (NativeAPI) wrapped as the
 * NetphysTxn concept (INetphysTxn.h), so the flow-free lease and owner-loop templates in NetphysLease.h
 * run over FoundationDB's own runtime. `Result<T>` is Flow `Future<T>`, so a core coroutine instantiated
 * over this adapter is itself a Flow coroutine and legally co_awaits these futures.
 *
 * This is driver glue: it names `Transaction`/`Future`/`Error`, so it lives with the netphys_flow build,
 * not in libnetphys (the carve seal). It is the same adapter the NetphysServer gate workload uses inline;
 * hidama-netphysd's workloads/NetphysFlowTxn.h is its extracted home. The fork keeps this copy next to the
 * netphys_flow build until the cut reconciles the two, so netphysd's Flow port composes the lease
 * templates over it while building against .#fdbserver-lib (no recompile of FoundationDB).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef NETPHYS_FLOW_NETPHYSFLOWTXN_H
#define NETPHYS_FLOW_NETPHYSFLOWTXN_H
#pragma once

#include "fdbclient/NativeAPI.h"
#include "fdbserver/netphys/INetphysTxn.h"

#include <optional>

namespace netphys {

inline StringRef toStringRef(netphys::ByteView bytes) {
	return StringRef((const uint8_t*)bytes.data(), bytes.size());
}
inline netphys::ByteString toByteString(StringRef s) {
	return netphys::ByteString((const char*)s.begin(), s.size());
}

// A Flow Transaction as the NetphysTxn concept. A failed read/commit surfaces the raw FDB code as
// TxnError so the carved lease templates branch 1020 -> terminal CONFLICT; cancellation propagates.
struct FlowTxnAdapter {
	Transaction* transaction = nullptr;

	template <class T>
	using Result = Future<T>;

	Future<std::optional<netphys::ByteString>> get(netphys::ByteView key) {
		Key copied = Key(toStringRef(key));
		try {
			Optional<Value> value = co_await transaction->get(copied);
			if (value.present()) {
				co_return std::optional<netphys::ByteString>(toByteString(value.get()));
			}
			co_return std::optional<netphys::ByteString>();
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	Future<netphys::RangeResult> getRange(netphys::ByteView beginKey, netphys::ByteView endKey, int limit) {
		Key beginCopied = Key(toStringRef(beginKey));
		Key endCopied = Key(toStringRef(endKey));
		try {
			::RangeResult rows = co_await transaction->getRange(KeyRangeRef(beginCopied, endCopied), limit);
			netphys::RangeResult out;
			out.reserve(rows.size());
			for (KeyValueRef const& row : rows) {
				out.push_back(netphys::KeyValue{ toByteString(row.key), toByteString(row.value) });
			}
			co_return out;
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	void set(netphys::ByteView key, netphys::ByteView value) {
		transaction->set(Key(toStringRef(key)), Value(toStringRef(value)));
	}
	void clear(netphys::ByteView key) { transaction->clear(Key(toStringRef(key))); }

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

	Future<netphys::Unit> onError(int code) {
		try {
			co_await transaction->onError(Error::fromCode(code));
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	void reset() { transaction->reset(); }
};

} // namespace netphys

#endif // NETPHYS_FLOW_NETPHYSFLOWTXN_H
