/*
 * INetphysTxn.h — Plan I Stage 1 seam A: the transaction interface libnetphys runs behind.
 *
 * libnetphys carries NO flow / fdbclient / fdbserver-internal dependency. It never names
 * `Transaction`, `Future`, `Error`, `RangeResult` or `Database`. Instead its coroutine core is a
 * TEMPLATE parameterised over a transaction type `Txn` that satisfies the `NetphysTxn` concept
 * below. Two adapters slot behind it later, one per driver:
 *   - gate:  wraps the fdbserver-internal `Transaction` (NativeAPI) -> Flow `Future` awaitables,
 *            instantiated only inside the fdbserver test build (the WorkloadFactory gate).
 *   - prod:  wraps a `libfdb_c` client transaction (`FDBTransaction*`) -> a small coroutine
 *            awaitable over `FDBFuture*` + `fdb_future_set_callback`, instantiated in netphysd.
 * Because `Txn` is a compile-time parameter, flow appears only when the GATE instantiates the core;
 * netphysd instantiates it over the libfdb_c adapter and its closure stays flow-free (the Nix
 * `why-depends` seal, Stage 7).
 *
 * The method set is mined verbatim from the two real call sites on `v-sekai-fire/main` @ f247af82ed:
 *   - FlowRVStore.cpp:454-502  doGuardedCommit  (the referee: tracked read-check-write + commit)
 *   - FlowRVStore.cpp:540-645  the ECALL dispatch (set/commit/get/byte-get/guarded/query/next)
 *   - HidamaWt.cpp:81-108      rebacApply       (get x3 / set / clear / commit, conflict -> outcome)
 *   - RelEngine.cpp:214-261    query            (getRange forward + point get, key-ordered)
 */
#ifndef FDBSERVER_NETPHYS_INETPHYSTXN_H
#define FDBSERVER_NETPHYS_INETPHYSTXN_H
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace netphys {

// Neutral byte-string value types. No Flow StringRef/Value/Key — std owns the bytes so the interface
// is self-contained. Adapters copy in/out of StringRef (gate) or the C byte buffers (libfdb_c).
using ByteString = std::string;
using ByteView = std::string_view;

struct KeyValue {
	ByteString key;
	ByteString value;
};
// A forward, key-ordered range result (determinism depends on the order; see the concept notes).
using RangeResult = std::vector<KeyValue>;

/*
 * The FDB error-code space, shared by BOTH adapters. This is the enabler for the seam: Flow's internal
 * `Error::code()` and libfdb_c's `fdb_error_t` use the SAME numbering, so libnetphys branches on raw
 * codes without naming either library's error type. Values match flow/error_definitions.h == fdb_c.h.
 */
enum TxnErrorCode : int {
	TXN_SUCCESS = 0,
	TXN_TRANSACTION_TOO_OLD = 1007, // transient: stale read version -> onError backs off + retries
	TXN_FUTURE_VERSION = 1009, // transient: read version not yet durable -> onError
	TXN_NOT_COMMITTED = 1020, // THE OBSERVED CONFLICT -- terminal, never routed through onError
	TXN_COMMIT_UNKNOWN_RESULT = 1021, // maybe-committed: transient for an idempotent retry via onError
	TXN_TIMED_OUT = 1031, // the transaction timeout fired; a commit it cut off may still land later
	TXN_OPERATION_CANCELLED = 1101, // == Flow actor_cancelled: always rethrown, never swallowed
};

// An awaitable that fails delivers the raw code as this. Adapters translate Flow `Error` /
// `fdb_error_t` -> `TxnError`. libnetphys catches it and branches on `.code` (see the guarded-commit
// contract below). Carrying the integer code (not an opaque library error) is load-bearing.
struct TxnError {
	int code = 0;
};

/*
 * NetphysTxn — the concept every `Txn` adapter must satisfy. Expressed as a concept (not a virtual
 * base) because the read/commit methods return an adapter-specific AWAITABLE (`co_await`-ed in the
 * interpreter loop and the referee); a virtual method cannot return each adapter's distinct awaitable
 * type. The awaitable's value type is given per method; a failed awaitable throws `TxnError`.
 *
 * Required methods (exact set, mined from the call sites named in the file header):
 *
 *   awaitable<std::optional<ByteString>> get(ByteView key);
 *       Non-snapshot, conflict-tracked point read. MUST add `key` to the read-conflict range so a
 *       concurrent writer makes the later commit() fail with TXN_NOT_COMMITTED -- this is what makes
 *       the guarded commit a serializable read-check-write. (gate: tr->get; libfdb_c:
 *       fdb_transaction_get with snapshot=0.)
 *
 *   awaitable<RangeResult> getRange(ByteView beginKey, ByteView endKeyExclusive, int limit);
 *       Forward, key-ordered range [begin, end). `limit` caps rows (RelEngine passes 1000/10000).
 *       Order MUST be ascending-by-key and stable -- RelEngine folds it deterministically.
 *       (gate: tr->getRange(KeyRangeRef, limit); libfdb_c: fdb_transaction_get_range streamed to end.)
 *
 *   void set(ByteView key, ByteView value);   // buffered write, applied at commit()
 *   void clear(ByteView key);                 // buffered single-key clear
 *
 *   awaitable<void> commit();
 *       Attempt the serializable commit. On conflict the awaitable throws TxnError{TXN_NOT_COMMITTED}.
 *
 *   awaitable<void> onError(int code);
 *       Backoff-and-retry handshake for a TRANSIENT code ONLY (1007/1009/1021). It resets the txn and
 *       the awaitable succeeds to signal "replay the attempt". The CALLER must NOT pass 1020 here (see
 *       contract). (gate: tr->onError(Error); libfdb_c: fdb_transaction_on_error.)
 *
 *   void reset();
 *       Return the txn to a clean state; the next get() takes a fresh read version. Replaces the call
 *       sites' `*tr = Transaction(cx)`. (libfdb_c: fdb_transaction_reset.)
 *
 * -------------------------------------------------------------------------------------------------
 * GUARDED-COMMIT CONTRACT (FlowRVStore.cpp:454-502, the one abstraction that could force a redesign)
 * -------------------------------------------------------------------------------------------------
 * The referee is a tracked-read / check / staged-write / commit, with staged non-authority writes
 * held in a HOST-SIDE `pending` buffer (NOT in the txn), re-applied every attempt. The error handling
 * is the crux and the interface is shaped to express it on libfdb_c WITHOUT a redesign:
 *
 *   loop:
 *     try {
 *       holder = co_await get(authKey);              // conflict-tracked read
 *       if (!allowed(holder)) { reset(); return DENIED; }
 *       for (p : pending) p.present ? set(p.k,p.v) : clear(p.k);
 *       applyAuthorityWrite();                       // set/clear authKey per mode
 *       co_await commit();
 *       reset(); return COMMITTED;
 *     } catch (TxnError& e) {
 *       if (e.code == TXN_OPERATION_CANCELLED) throw;         // 1101: never swallow
 *       if (e.code == TXN_NOT_COMMITTED)   { reset(); return CONFLICT; } // 1020: TERMINAL, observed
 *       co_await onError(e.code);                             // 1007/1009/1021: transient -> replay
 *     }
 *
 * The non-negotiable requirement on the interface: a failed get()/commit() MUST surface the raw
 * integer code so libnetphys can branch 1020 -> terminal CONFLICT. If the seam only offered an opaque
 * `onError()` that swallowed every failure and auto-retried (the naive libfdb_c "retry loop" shape),
 * the guest could never observe the conflict (the fork-count==0 proof would be unobservable) and the
 * referee would need a redesign. Surfacing `TxnError{code}` is what keeps it mechanical.
 *
 * -------------------------------------------------------------------------------------------------
 * ASSOCIATED AWAITABLE TYPE (the resolution of the two-driver seam)
 * -------------------------------------------------------------------------------------------------
 * A `Txn` adapter also supplies `template <class T> using Result = <its awaitable of T>`. The carved
 * core functions RETURN that associated type (e.g. `typename Txn::template Result<int>`), so each
 * core coroutine's promise is the one that matches the awaitables it co_awaits:
 *   - gate:  Result<T> = Flow `Future<T>`. The core coroutine's promise is Flow's CoroPromise, whose
 *            `await_transform` accepts the Flow `Future`s the adapter methods return. (A NEUTRAL task
 *            type could NOT work here: Flow's `Future` has no stand-alone `operator co_await`, and
 *            Flow's promise rejects a foreign awaitable -- so the core must BE a Flow coroutine in
 *            this instantiation, which the associated-type return makes it, without libnetphys.a
 *            itself ever naming Flow: the template is compiled into the gate TU, not the archive.)
 *   - prod:  Result<T> = `netphys::CTask<T>`, a coroutine over `FDBFuture*` (netphysd_main.cpp).
 * `Result<void>` is spelled `Result<Unit>` (Flow has no `Future<void>`); methods with no value yield
 * `Unit`.
 */

// The unit value for an awaitable that carries no result (commit / onError). Flow has no
// `Future<void>`, so the seam uses `Result<Unit>` uniformly across both drivers.
struct Unit {};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_INETPHYSTXN_H
