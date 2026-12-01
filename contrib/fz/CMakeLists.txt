# Spike 5014 (in-sim) — build only the fz WebTransport/QUIC + session-CA libraries, for linking into
# fdbserver's HidamaWt workload. Upstream fz's zone/asset layer (its SQLite journal + casync) is NOT
# vendored: the new design keeps zone/entity state in hidama's ETNF-on-FoundationDB via the REBAC
# commit, not SQLite. mbedTLS's x509 time check is kept but fed a fixed logical clock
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
