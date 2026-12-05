# netphys_flow — stage 1a: netphysd's owner loop on FoundationDB's own runtime, built apart from the fork
# against .#fdbserver-lib (find_package(FdbServer CONFIG) -> fdb::server, which carries libfdbserver_main.a
# and the workloads whole, so these are fdbserver simulation binaries with a workload of their own). The
# netphys layer headers (NetphysLease.h, the FlowTxnAdapter, INetphysTxn.h) are not in the fdbserver-lib
# export (it subtracts the hidama paths), so NETPHYS_INCLUDE_ROOT points at them in the source tree.
cmake_minimum_required(VERSION 3.24)
project(netphys_flow LANGUAGES CXX)

find_package(FdbServer CONFIG REQUIRED)

if(NOT NETPHYS_INCLUDE_ROOT)
  message(FATAL_ERROR "set NETPHYS_INCLUDE_ROOT to the tree root that holds fdbserver/netphys/*.h")
endif()

add_executable(netphys_flow_sim NetphysFlow.cpp)
target_include_directories(netphys_flow_sim PRIVATE "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_sim PRIVATE fdb::server)

add_executable(netphys_flow_proof NetphysFlowProof.cpp)
target_include_directories(netphys_flow_proof PRIVATE "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_proof PRIVATE fdb::server)

install(TARGETS netphys_flow_sim netphys_flow_proof RUNTIME DESTINATION bin)
install(FILES NetphysFlow.toml NetphysFlowProof.toml NetphysFlowProofPlanted.toml DESTINATION share/netphys-flow)
