# Spike 5014 (in-sim) — build only the fz WebTransport/QUIC + session-CA libraries, for linking into
# fdbserver's HidamaWt workload. Upstream fz's zone/asset layer (its SQLite journal + casync) is NOT
# vendored here: it is ported to hidama's spec/Hidama/Zone.lean, where the cross-zone hand-over is one
# strict-serializable commit and the SQLite journal becomes relational-logic programming in
# FoundationDB (the ETNF relations are the log, not SQLite). mbedTLS's x509 time check is kept, fed a
# fixed logical clock
# (MBEDTLS_PLATFORM_TIME_ALT + fz_set_fixed_time; see src/mbedtls_config), so cert validity is still
# verified -- deterministically under the Flow simulator, not against the wall clock.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/fz_mbedtls.cmake)

add_library(fz_ca STATIC src/ca/fz_ca.cpp src/ca/fz_entropy.cpp src/ca/fz_simtime.cpp)
target_include_directories(fz_ca PUBLIC src/ca)
target_link_libraries(fz_ca PUBLIC fz_mbedtls)
# mbedTLS's entropy poll calls back into fz_entropy.cpp, so the two archives link as a cycle.
target_link_libraries(fz_mbedtls PUBLIC fz_ca)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/fz_picoquic.cmake)
add_library(fz_quic STATIC src/transport/fz_quic.cpp)
target_include_directories(fz_quic PUBLIC src/transport)
target_link_libraries(fz_quic PUBLIC fz_picoquic fz_ca)

# --- casync content-addressed asset store (spike 5014) -------------------------------------------
# Off by default on the 8.0 base: it needs cmake/CompileZstd.cmake, which 8.0 dropped (zstd handling
# restructured). casync is unused by the HidamaWt/FlowRVStore BUGGIFY workloads; re-home its zstd onto
# the 8.0 path before enabling. The ChunkStore is re-homed onto FoundationDB (src/casync/casync_fdb.h);
# SHA-512/256 is FDB's OpenSSL (EVP), compression the fork's bundled zstd.
if(FZ_BUILD_CASYNC)
  if(NOT TARGET libzstd_static)
    include(${CMAKE_SOURCE_DIR}/cmake/CompileZstd.cmake)
    compile_zstd()
  endif()
  add_library(fz_casync STATIC src/casync/casync.cpp)
  target_include_directories(fz_casync PUBLIC src/casync src/transport ${ZSTD_LIB_INCLUDE_DIR})
  target_link_libraries(fz_casync PUBLIC libzstd_static OpenSSL::SSL)
endif()
