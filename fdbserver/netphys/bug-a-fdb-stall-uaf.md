# Bug A — netphysd resumes a freed coroutine frame after an FDB stall

This records bug A so the reproduction survives in the tree, not only on a closed branch. The original
red-first gate was `V-Sekai-fire/datasource-foundationdb#66` (closed; branch kept at `ca2550905c`). The
fix lands in the Flow-runtime port (stage 1a), where this becomes an ASan gate over netphysd's real
actors; see `fdb8-and-http3-in-fdbserver-plan` / the stage plan.

## The bug

On `main`, netphysd drives one root coroutine on the loop thread through `runToCompletion` over the
hand-rolled libfdb_c adapter (`CTask`, `FutureAwaiter`, `FdbCTxn`). When an FDB call stalls past
`runToCompletion`'s 5 s give-up, netphysd resumes a coroutine frame that has already been freed.

T2's FDB kill ladder found it: in increment 4 netphysd crashed four times, each at the 5 s give-up of a
pending FDB call while FDB was frozen or two of its three servers were killed. It never crashed when FDB
was healthy.

The sequence:

1. A tick commit waits on its FDB commit future. FDB does not answer.
2. `runToCompletion` gives up after 5 s of `epoll_wait` and returns the caller's default.
3. netphysd destroys the transaction. libfdb_c fails the pending commit and runs its callback, which
   queues the suspended coroutine on the loop's ready deque.
4. The task goes out of scope and its frame is freed.
5. The next drain resumes the freed frame — a `coroutine_handle::resume()` to a garbage address.

The root cause is a violation of Flow's actor/future ownership rules: a coroutine's frame is freed
before every future it awaited has had its callback run, and a destroyed transaction's futures still
carry a registered callback.

## The reproduction (the red gate on #66)

`fdbserver/netphys/tools/fdb_adapter_proof.cpp` ran the adapter (moved unchanged into
`NetphysFdbAdapter.h`) over a fake libfdb_c, with no FDB and no network. The fake fails a cancelled or
destroyed future on its own network thread and runs the callback there, as libfdb_c does; freed memory
is filled with a fixed byte (`mallopt(M_PERTURB)`) so a resumed-after-free frame is caught. It checked:

- a coroutine owns every future it awaits;
- cancelling the coroutine cancels them;
- a frame is freed only after their callbacks have run;
- each future is destroyed once.

Red evidence (CI at `ca2550905c`): `netphys-tools` failed at the `fdb_adapter_proof` step — "every
future the adapter got is destroyed: 1 live DIVERGED", "no callback is set when its transaction is
destroyed: 1 transactions DIVERGED", then a segfault in `coroutine_handle::resume()` at the freed
frame's resume pointer.

## The fix

Not a patch to this adapter. netphysd moves onto FDB's own runtime (NativeAPI, Net2, Flow actors):

- **Stage 1a:** `.#netphysd-flow` reaches full behaviour beside `.#netphysd`. This property becomes a
  Flow twin of the gate, run under ASan (`.#fdb-runtime-asan`) against netphysd's own actors, with a
  planted control that must be caught. Bug A ends by construction — the coroutine owns and releases its
  futures through Flow.
- **Stage 1b:** the deploy switches, and this libfdb_c harness, `NetphysFdbAdapter.h` and `CTask` are
  deleted.
