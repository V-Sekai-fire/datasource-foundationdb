# netphys_flow — stage 1a: netphysd on FoundationDB's own runtime (NativeAPI, Net2, Flow coroutine actors), built
# apart from the fork the way another repository builds against .#fdb-runtime: find_package(FdbRuntime CONFIG)
# and the IMPORTED target fdb::client, no fdbserver. Against .#fdb-runtime-asan, fdb::client carries
# AddressSanitizer to these programs. No export carries the netphys layer headers (NetphysLease.h, INetphysTxn.h),
# so NETPHYS_INCLUDE_ROOT points at them in the source tree. The simulation twin is its own project in sim/,
# because it links fdbserver's main through .#fdbserver-lib.
cmake_minimum_required(VERSION 3.24)
project(netphys_flow LANGUAGES CXX)

find_package(FdbRuntime CONFIG REQUIRED)

if(NOT NETPHYS_INCLUDE_ROOT)
  message(FATAL_ERROR "set NETPHYS_INCLUDE_ROOT to the tree root that holds fdbserver/netphys/*.h")
endif()

add_executable(netphys_flow_proof NetphysFlowProof.cpp)
target_include_directories(netphys_flow_proof PRIVATE "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_proof PRIVATE fdb::client)

install(TARGETS netphys_flow_proof RUNTIME DESTINATION bin)
