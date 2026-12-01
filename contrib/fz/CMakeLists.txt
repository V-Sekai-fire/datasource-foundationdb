# Spike 5014 (in-sim) — build only the fz WebTransport/QUIC + session-CA libraries, for linking into
# fdbserver's HidamaWt workload. The zone/asset/sqlite/zstd pieces of the upstream fz build are
# omitted. mbedTLS's wall-clock x509 time check is compiled out (see src/mbedtls_config) so the
# handshake is deterministic under the Flow simulator.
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
