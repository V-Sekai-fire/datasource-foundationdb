# netphys_flow_sim — the owner loop's simulation twin: an fdbserver simulation program with a workload of its own,
# built apart from the fork against .#fdbserver-lib (find_package(FdbServer CONFIG) -> fdb::server, which carries
# libfdbserver_main.a and the workloads whole). The netphys layer headers and the shared Flow adapter
# (fdbserver/workloads/NetphysFlowTxn.h) come from the source tree through NETPHYS_INCLUDE_ROOT, as in ../CMakeLists.txt.
cmake_minimum_required(VERSION 3.24)
project(netphys_flow_sim LANGUAGES CXX)

find_package(FdbServer CONFIG REQUIRED)

if(NOT NETPHYS_INCLUDE_ROOT)
  message(FATAL_ERROR "set NETPHYS_INCLUDE_ROOT to the tree root that holds fdbserver/netphys/*.h")
endif()

add_executable(netphys_flow_sim NetphysFlow.cpp NetphysFlowContend.cpp)
target_include_directories(netphys_flow_sim PRIVATE "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_sim PRIVATE fdb::server)

install(TARGETS netphys_flow_sim RUNTIME DESTINATION bin)
install(FILES NetphysFlow.toml NetphysFlowContend.toml NetphysFlowContendPlanted.toml DESTINATION share/netphys-flow)
