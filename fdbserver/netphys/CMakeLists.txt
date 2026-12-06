# fdbserver/netphys/CMakeLists.txt — Plan I Stage 1: the libnetphys layer + the netphysd sidecar.
#
# ADDITIVE ONLY. Added to the build via a single `add_subdirectory(fdbserver/netphys)` line in the
# root CMakeLists.txt. fdbserver.cpp is NEVER edited; neither is any existing target's link list here.
# The gate (Stage 2) adds `netphys` to fdbserver_workloads' link list in workloads/CMakeLists.txt --
# the ONE sanctioned place libnetphys and fdbserver internals meet.

# ---- libnetphys: the runtime-neutral layer ------------------------------------------------------
# The core (NetphysCore.h) is templated over the NetphysTxn concept (seam A) + IIoDriver (seam B), so
# most of it is header-only and instantiated by whoever links it. The concrete, flow-free TUs are the
# wire codecs (now) and the carved RelEngine evaluator (once FENCE lands + the box frees).
add_library(netphys STATIC
  NetphysWire.cpp
  NetphysFeed.cpp
  # The carved COMPUTE layer is header-only, by necessity: the interpreter (FlowRV.h), the relational
  # evaluator (RelEngine.h) and the core (NetphysCore.h: rebacApply / doGuardedCommit / query / the ELF
  # asset fold / the 64 Hz tick / the fz edge pump) are all TEMPLATED over the NetphysTxn concept (seam
  # A), so they are instantiated in each consumer TU -- the gate over the Flow Transaction adapter, and
  # netphysd over the libfdb_c CTask adapter. That is exactly what keeps libnetphys.a flow-free: Flow is
  # named only where the gate instantiates the templates, never in this archive.
)
target_include_directories(netphys PUBLIC
  ${CMAKE_SOURCE_DIR})                 # so #include "fdbserver/netphys/*.h" resolves

# The CRUX of the seal: libnetphys links fz (the sans-io transport) and, later, the MuJoCo guest ELF
# data output -- but NOTHING from flow / fdbclient / fdbserver internals. Do not add fdbserver_* or
# flow targets here; the Nix why-depends check (Stage 7) asserts this closure is flow-free.
target_link_libraries(netphys PUBLIC
  fz_ca
  fz_quic)
# target_link_libraries(netphys PUBLIC mujoco_guest_elf)   # TODO Stage 3/7: the rv64gc ELF data dep

# ---- netphysd: the sealed sidecar binary (its OWN main; NOT add_flow_target) --------------------
# Plain add_executable so no flow/Net2 is dragged in -- the binary links ONLY libnetphys + libfdb_c +
# fz. This is the deploy artifact; under Nix it becomes the .#netphysd output whose closure excludes
# fdbserver internals.
#
# NETPHYS_LIBFDB_C_PREFIX names an installed libfdb_c (lib/libfdb_c.so, include/foundationdb/). The Nix
# build sets it so netphysd links the prebuilt library, and a change here does not recompile libfdb_c.
# Left empty, netphysd links the in-tree fdb_c target.
set(NETPHYS_LIBFDB_C_PREFIX "" CACHE PATH "Prefix of a prebuilt libfdb_c for netphysd to link")
if(NETPHYS_LIBFDB_C_PREFIX)
  add_library(netphys_fdb_c SHARED IMPORTED)
  set_target_properties(netphys_fdb_c PROPERTIES
    IMPORTED_LOCATION "${NETPHYS_LIBFDB_C_PREFIX}/lib/libfdb_c.so"
    IMPORTED_NO_SONAME TRUE            # NEEDED records libfdb_c.so, not a store path
    INTERFACE_INCLUDE_DIRECTORIES "${NETPHYS_LIBFDB_C_PREFIX}/include")
  set(netphys_fdb_c_target netphys_fdb_c)
  set(netphys_fdb_c_include_dirs "")
else()
  set(netphys_fdb_c_target fdb_c)
  set(netphys_fdb_c_include_dirs ${CMAKE_SOURCE_DIR}/bindings/c)  # foundationdb/fdb_c.h
endif()
add_executable(netphysd netphysd_main.cpp)
target_include_directories(netphysd PRIVATE
  ${CMAKE_SOURCE_DIR}
  ${netphys_fdb_c_include_dirs})
target_link_libraries(netphysd PRIVATE
  netphys
  ${netphys_fdb_c_target})             # the official client lib == the sealed seam to FDB
# netphysd is excluded from the default `all`: it is built explicitly (ninja netphysd) / via its Nix
# output, so it never perturbs the fdbserver gate build.
set_target_properties(netphysd PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- netphys_wtclient: the headless two-session WebTransport client (a test driver, NOT deployed) ----
# Links libnetphys (== fz_quic + fz_ca + the wire codecs) only -- NO fdb_c. It opens two real UDP
# sockets and drives the grab/throw/release/reset scenario against a running netphysd, standing in for
# two browser tabs (it presents the mTLS client leaf a browser cannot).
add_executable(netphys_wtclient netphys_wtclient.cpp)
target_include_directories(netphys_wtclient PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(netphys_wtclient PRIVATE netphys)
set_target_properties(netphys_wtclient PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- netphys_loadclient: N bot sessions that grab cubes and stream STATE at a set rate (a load driver) ----
# Links libnetphys only, like netphys_wtclient. `netphys_loadclient self-test` checks its session count and
# pacing against a loopback stub of netphysd's edge, so it needs no FDB and no netphysd.
add_executable(netphys_loadclient tools/netphys_loadclient.cpp)
target_include_directories(netphys_loadclient PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(netphys_loadclient PRIVATE netphys)
set_target_properties(netphys_loadclient PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- resident_proof: the standalone determinism/physics proof harness (a test driver, NOT deployed) ----
# It drives the real content-addressed guest ELF through the real carved FlowRV interpreter over the per-
# tick NETPHYS_TICK protocol -- no FDB, no network -- so a double-run with a different entropy/clock seed
# must produce a bit-identical per-tick digest sequence (the BUGGIFY determinism bar, isolated to the
# compute path). It links libnetphys for the frame builder and the hold bookkeeping (NetphysSnapshot.h and
# NetphysHold.h include NetphysCore.h, which names fz). Built explicitly, never in all.
add_executable(resident_proof tools/resident_proof.cpp)
target_include_directories(resident_proof PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(resident_proof PRIVATE netphys)
set_target_properties(resident_proof PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- lease_differential: the Stage C island-lease differential check (a test driver, NOT deployed) ----
# Runs the REAL C++ lease transactions (NetphysLease.h) over an in-memory Txn on the exact #guard
# scenarios of domain/spec/Hidama/IslandLease.lean (PR #74) and asserts they match the Lean `apply`
# oracle -- including the split-brain crux (a superseded owner's commit fenced out) and the monotone
# release. Header-only deps (NetphysLease.h + NetphysKeys.h + INetphysTxn.h + tools/IslandLeaseReference.h,
# the one oracle it shares with ghost_differential); links nothing. Built explicitly, never in `all`.
add_executable(lease_differential tools/lease_differential.cpp)
target_include_directories(lease_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(lease_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- merge_differential / throw_across_proof: the Stage D merge/split checks (test drivers) ----------
# merge_differential checks the C++ merge determinism against IslandLease.lean's merge_bit_identical
# (#74). throw_across_proof drives NetphysMerge.h's 12-tick swept-AABB and shows a thrown body triggers
# the merge with lead time before interpenetration, the merged set is order-independent, and separation
# splits components. Header-only (NetphysMerge.h), link nothing; explicit targets, never in `all`.
add_executable(merge_differential tools/merge_differential.cpp)
target_include_directories(merge_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(merge_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

add_executable(throw_across_proof tools/throw_across_proof.cpp)
target_include_directories(throw_across_proof PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(throw_across_proof PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- ghost_differential: the Stage E warm-standby failover differential check (a test driver, NOT deployed)
# Runs the REAL C++ failover transactions (leaseClaim / leaseCommitTick / leaseAdoptCheckpoint, NetphysLease.h)
# over an in-memory Txn on the fence scenarios of IslandLease.lean (slow_owner_fenced, returning_owner_fenced)
# plus the ghost adopt_checkpoint, and asserts the fence matches the Lean oracle -- no double-write on failover.
# Header-only deps (NetphysLease.h + NetphysKeys.h + INetphysTxn.h + tools/IslandLeaseReference.h); links
# nothing. Built explicitly.
add_executable(ghost_differential tools/ghost_differential.cpp)
target_include_directories(ghost_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(ghost_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- ghost_replay_proof: the Stage E hot-shadow determinism proof (a test driver, NOT deployed) --------
# A deterministic fixed-point sim (transcribed from IslandLease.lean's abstract sim) proving that op-log
# replay keeps a hot shadow bit-identical to the owner, and that a one-shot adopt_checkpoint reproduces the
# un-killed baseline with zero gap-tick replay and no freeze. Header-only; links nothing. Built explicitly.
add_executable(ghost_replay_proof tools/ghost_replay_proof.cpp)
target_include_directories(ghost_replay_proof PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(ghost_replay_proof PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- predict_differential: the integer position predictor against its Lean spec (a test driver) ---------
# Reads Predict.lean's emitted vectors (tools/predict_golden.csv, vendored from contract-entity-packet) and
# requires netphys_motion_sample.h to match every displacement, and a planted rounding to miss some.
# Header-only; links nothing. Built explicitly, never in `all`.
add_executable(predict_differential tools/predict_differential.cpp)
target_include_directories(predict_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(predict_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- store_tuple_differential: the store v1 tuple codec against the Lean spec's corpus (a test driver) ----
# Reads the codec corpus (tools/store-tuple-v1.txt, generated from domain/spec/Hidama/Tuple.lean in
# hidama-fdb) and requires StoreTuple.h to pack, unpack and order every case, reject every non-canonical
# form, and a planted 0x02->0x01 control to then unpack. Header-only; links nothing. Built explicitly.
add_executable(store_tuple_differential tools/store_tuple_differential.cpp)
target_include_directories(store_tuple_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(store_tuple_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- store_catalog_differential: the store v1 catalog against the Lean spec's rows corpus (a test driver) ----
# Replays the rows corpus (tools/store-rows-v1.txt, generated from domain/spec/Hidama/StoreRowCases.lean in
# hidama-fdb) through StoreCatalog.h: each `schema` row joins or is refused and each row decodes or is
# rejected as the spec answers, and a planted row read before its `schema` row is rejected, then decodes.
add_executable(store_catalog_differential tools/store_catalog_differential.cpp)
target_include_directories(store_catalog_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(store_catalog_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- flowrv_differential: FlowRV.h against the frozen reference interpreter (a test driver) ----
# A random FP corpus with fflags/frm/fcsr reads and writes under every rounding mode, the resident guest
# through a scripted session, a planted control, and the host fenv-call budget. Header-only; links libdl
# for the fenv interposition. Built explicitly, never in `all`.
add_executable(flowrv_differential tools/flowrv_differential.cpp)
target_include_directories(flowrv_differential PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(flowrv_differential PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(flowrv_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- space_feed_proof: netphysd's session table over real fz engines (a test driver, NOT deployed) ----
# An in-memory network and a virtual clock: no FDB, no sockets. Links libnetphys. Built explicitly.
add_executable(space_feed_proof tools/space_feed_proof.cpp)
target_include_directories(space_feed_proof PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(space_feed_proof PRIVATE netphys)
set_target_properties(space_feed_proof PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- route_differential: the Stage F Morton-placement + lease-routing gate (a test driver) -----------
# Runs the REAL Morton encoder (NetphysMorton.h) and the routing reads (NetphysRoute.h) over the same
# in-memory Txn as lease_differential: it asserts the encoder matches PositionalKey.lean on fixed
# vectors, that spatially-adjacent islands co-locate on one node while a far island is placed on
# another, and that a non-owner resolves the owner + endpoint and so redirects. Header-only; links
# nothing. Built explicitly, never in `all`.
add_executable(route_differential tools/route_differential.cpp)
target_include_directories(route_differential PRIVATE ${CMAKE_SOURCE_DIR})
set_target_properties(route_differential PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- seed: the local-cluster seeder (a bring-up helper, NOT deployed) ---------------------------
# Writes the content-addressed guest ELF asset relation + the initial cube world + the REBAC facts into
# a fresh local cluster over libfdb_c (the sealed seam), so run_local.sh can bring the world up without
# a hand-built binary. Links ONLY libfdb_c (the same seal and prebuilt prefix as netphysd). Built explicitly, never in `all`.
add_executable(seed tools/seed.cpp)
target_include_directories(seed PRIVATE ${CMAKE_SOURCE_DIR} ${netphys_fdb_c_include_dirs})
target_link_libraries(seed PRIVATE ${netphys_fdb_c_target})
set_target_properties(seed PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ---- conflict_probe: the zero-forks authority proof at the serializable-transaction level (NOT deployed)
# Two concurrent GRAB transactions on the same cube; exactly one commits, the other gets 1020 -> CONFLICT.
# libfdb_c only. A target so it builds on demand AND lands in the compile DB for clang-tidy.
add_executable(conflict_probe tools/conflict_probe.cpp)
target_include_directories(conflict_probe PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/bindings/c)
target_link_libraries(conflict_probe PRIVATE fdb_c)
set_target_properties(conflict_probe PROPERTIES EXCLUDE_FROM_ALL TRUE)
