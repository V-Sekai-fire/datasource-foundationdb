# libnetphys carve map — Plan I Stage 1

Base: `v-sekai-fire/main` @ `f247af82ed`. This enumerates exactly what moves into `libnetphys`, what
stays in the workload, and the two seam boundaries. Stage 1 is **editing/scaffolding only** — the
interpreter carve is deferred until the FENCE/FENCE.I fix lands on `main` (see "Rebase gate").

## The two seams (the crux — `INetphysTxn.h`, `IIoDriver.h`)

| Seam | File | Shape | Gate impl | Prod impl |
|---|---|---|---|---|
| A — transaction | `INetphysTxn.h` | C++20 **concept** `NetphysTxn` (awaitable-bearing, so template not virtual) | fdbserver `Transaction` → Flow `Future` | `libfdb_c` `FDBTransaction*` → `FDBFuture*` coroutine |
| B — async-IO | `IIoDriver.h` | pure-**virtual** class (POD signatures, synchronous) | Sim2 `IUDPSocket` + sim clock + `deterministicRandom()` | POSIX UDP + `clock_gettime` + `getrandom` |

Seam A method set (mined from the real call sites):
`get` (conflict-tracked), `getRange` (forward, key-ordered), `set`, `clear`, `commit`, `onError`
(transient codes only), `reset`. Failures throw `TxnError{code}` carrying the raw FDB error number so
the guarded commit can branch `1020` → terminal CONFLICT.

Seam B method set: `now_us`, `entropy_feed`, `udp_poll`, `udp_send` — 1:1 onto the fz_quic sans-io six
(`incoming`/`prepare`/`next_wake`/`send_datagram`/`take_datagram`/`session`). Loop ownership stays in
the driver (epoll in netphysd, co_await pump in the gate); libnetphys exposes a sans-io step.

## MOVES INTO `libnetphys` (runtime-neutral, templated over seam A, driven by seam B)

| What | Carve source @ f247af82ed | Target | Change on carve |
|---|---|---|---|
| FlowRV rv64gc interpreter | `fdbserver/workloads/FlowRVStore.cpp:212-370` `step()`, `:504-645` `_run` loop, `flowrvstore_guest.h` | `NetphysCore::loadAndStepWorld` + a `FlowRV` TU | drop `TestWorkload` base; ECALL dispatch calls seam A instead of the ambient `Transaction`; **rebase onto FENCE'd `step()`** |
| guarded commit (referee) | `FlowRVStore.cpp:446-502` `doGuardedCommit` | `NetphysCore::doGuardedCommit` | `Transaction*`/`Database` → `Txn&` + `reset()`; `pending` stays host-side |
| byte get (read-your-writes) | `FlowRVStore.cpp:409-444` `doByteGet` | `NetphysCore` | same, over `Txn&` |
| rebacApply | `fdbserver/workloads/HidamaWt.cpp:81-108` | `NetphysCore::rebacApply` | `Database`→`Txn&`; `not_committed`→`OUT_CONFLICT` unchanged |
| RelEngine evaluator | `fdbserver/workloads/RelEngine.{h,cpp}` (whole) | `netphys::RelEngine` templated over `Txn` | the single edit `Transaction*` → `Txn&`; logic (SLD, fuel, key-ordered fold) untouched |
| content-addressed ELF asset fold | the `web_body`/ordered-range-fold rule path used by RelEngine | via `RelEngine::query` | none (it is a stored rule, resolved by the evaluator) |
| EntityPacket + rot swing-twist codecs | `spec/Hidama/EntityPacket.lean`, hidama `net/entity-packet.mjs`, `net/rot.mjs` (ported — NOT in the fork today) | `NetphysWire.{h,cpp}` | new C++ port; pure byte functions, no seam deps |
| fz_quic WT demux + per-peer engine map | new (fz driven in-sim today by `HidamaWt`, over a socket by `FlowQuicUdp`) | `NetphysCore::stepEdge` + `peers` map | `(ip,port)→fz_quic*` demux; drive via `IIoDriver` |

## STAYS OUT of `libnetphys`

| What | Where it stays | Why |
|---|---|---|
| `WorkloadFactory<>` registration + `TestWorkload` subclass | the reworked `fdbserver/workloads/NetphysServer.cpp` (Stage 2) | fdbserver test-harness glue; this is the sim-gate DRIVER, not the layer |
| the gate IO driver (Sim2 `IUDPSocket`) | the workload (reuse `FlowQuicUdp.cpp:54-128` sendTo/receiveFrom) | names Flow `IUDPSocket`/`NetworkAddress` — must not leak into the layer |
| the gate txn adapter (Flow `Transaction`→awaitable) | the workload | names `Transaction`/`Database`/`Future` |
| the sim clock + `deterministicRandom()` entropy | the gate driver (`HidamaWt.cpp:72-78,110-115`) | Flow-sim specific |
| `fz_ca` cert minting / `fz_set_fixed_time` | gate: the workload; prod: `netphysd_main.cpp` | driver policy (sim fixed-time vs real-clock ≤13-day leaf, Stage 6) |
| the prod epoll loop + POSIX UDP + libfdb_c network thread | `netphysd_main.cpp` | the prod DRIVER |
| `fdbserver.cpp` | untouched, upstream-pure | the primitive is never edited |

## Boundaries (the seal)

- `libnetphys` depends on: `contrib/fz` (`fz_ca`, `fz_quic`) + the `.#mujoco-guest` ELF data. **Never**
  `flow`, `fdbclient`, or any `fdbserver_*` target.
- `netphysd` depends on: `libnetphys` + `fdb_c` (the client) + `fz`. **Never** fdbserver internals, no
  `add_flow_target` (plain `add_executable`).
- `netphys-gate` is the only build where `libnetphys` and fdbserver internals legitimately coexist.
- Proof: `nix why-depends .#netphysd .#fdbserver` is empty; `.#netphysd`/`.#libnetphys` closures
  exclude `flow`/`fdbclient` (`flake.nix` → `checks.sealNetphysd`, Stage 7).

## Rebase gate (coordinate with the FENCE commit)

The de-risk spike is mid-committing the FENCE/FENCE.I interpreter fix to `FlowRVStore.cpp:step()` on
`main` (the MuJoCo guest emits the `0x0f` FENCE opcode the pre-FENCE decoder rejects). The real
interpreter carve MUST rebase onto the FENCE'd `main` — do not copy the pre-FENCE `step()`. Everything
else in this map (seams, RelEngine, codecs, CMake, flake) is carved against current `main` now and is
independent of FENCE.

## Ready to fill the moment FENCE lands + the box frees (mechanical)

1. Carve `RelEngine.{h,cpp}` into `fdbserver/netphys/`, replace `Transaction*`→`Txn&` (one type edit).
2. Carve the FENCE'd `step()`/`_run`/`doGuardedCommit`/`doByteGet`/`rebacApply` into `NetphysCore`,
   routing ECALLs through seam A.
3. Port the EntityPacket/rot codecs into `NetphysWire.cpp` (the contract is pinned).
4. Write the two prod adapters in `netphysd_main.cpp` + the epoll loop; write the gate adapters in the
   reworked `NetphysServer.cpp` (Stage 2).
5. Flip `add_library(netphys STATIC)` source list on (uncomment `RelEngine.cpp`/`NetphysCore.cpp`).
6. `nix develop` → `ninja -C build netphys` then `ninja -C build netphysd`; enable `checks.sealNetphysd`.
