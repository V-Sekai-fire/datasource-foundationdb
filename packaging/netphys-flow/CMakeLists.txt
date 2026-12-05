# netphys_flow — stage 1a: netphysd on FoundationDB's own runtime (NativeAPI, Net2, Flow coroutine actors), built
# apart from the fork the way another repository builds against .#fdb-runtime: find_package(FdbRuntime CONFIG)
# and the IMPORTED target fdb::client, no fdbserver. Against .#fdb-runtime-asan, fdb::client carries
# AddressSanitizer to these programs. No export carries the netphys layer, so NETPHYS_INCLUDE_ROOT points at the
# tree that holds fdbserver/netphys and NETPHYS_FZ_ROOT at its contrib/fz. The simulation twin is its own project
# in sim/, because it links fdbserver's main through .#fdbserver-lib.
cmake_minimum_required(VERSION 3.24)
project(netphys_flow LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(FdbRuntime CONFIG REQUIRED)

if(NOT NETPHYS_INCLUDE_ROOT)
  message(FATAL_ERROR "set NETPHYS_INCLUDE_ROOT to the tree root that holds fdbserver/netphys")
endif()
if(NOT NETPHYS_FZ_ROOT)
  message(FATAL_ERROR "set NETPHYS_FZ_ROOT to the tree's contrib/fz")
endif()

# The space's WebTransport edge, compiled from the tree: fz, whose CMake stands alone, and the two translation
# units of fdbserver/netphys/CMakeLists.txt's netphys target.
add_subdirectory("${NETPHYS_FZ_ROOT}" fz)
add_library(netphys STATIC
  "${NETPHYS_INCLUDE_ROOT}/fdbserver/netphys/NetphysWire.cpp"
  "${NETPHYS_INCLUDE_ROOT}/fdbserver/netphys/NetphysFeed.cpp")
target_include_directories(netphys PUBLIC "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys PUBLIC fz_ca fz_quic)

# Under .#fdb-runtime-asan the edge is compiled with the sanitizer flags fdb::client carries, so AddressSanitizer
# checks the whole program, the edge included.
get_target_property(fdb_client_compile_options fdb::client INTERFACE_COMPILE_OPTIONS)
set(netphys_sanitizer_options "")
foreach(option IN LISTS fdb_client_compile_options)
  if(option MATCHES "^-fsanitize")
    list(APPEND netphys_sanitizer_options "${option}")
  endif()
endforeach()
foreach(edge_target IN ITEMS netphys fz_ca fz_quic fz_picoquic fz_mbedtls)
  target_compile_options(${edge_target} PRIVATE ${netphys_sanitizer_options})
endforeach()

add_executable(netphysd_flow NetphysdFlow.cpp)
target_link_libraries(netphysd_flow PRIVATE netphys fdb::client)

# The edge's gate: no bufferbloat between the feed and the socket.
add_executable(netphys_flow_edge_proof NetphysFlowEdgeProof.cpp)
target_link_libraries(netphys_flow_edge_proof PRIVATE netphys fdb::client)

add_executable(netphys_flow_proof NetphysFlowProof.cpp)
target_include_directories(netphys_flow_proof PRIVATE "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_proof PRIVATE fdb::client)

install(TARGETS netphysd_flow netphys_flow_edge_proof netphys_flow_proof RUNTIME DESTINATION bin)
