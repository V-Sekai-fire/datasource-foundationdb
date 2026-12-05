# netphys_flow_sim — the owner loop's simulation twin: an fdbserver simulation program with a workload of its own,
# built apart from the fork against .#fdbserver-lib (find_package(FdbServer CONFIG) -> fdb::server, which carries
# libfdbserver_main.a and the workloads whole). NetphysFlowTxn.h is in the directory above; the netphys layer
# headers come from the source tree through NETPHYS_INCLUDE_ROOT, as in ../CMakeLists.txt.
cmake_minimum_required(VERSION 3.24)
project(netphys_flow_sim LANGUAGES CXX)

find_package(FdbServer CONFIG REQUIRED)

if(NOT NETPHYS_INCLUDE_ROOT)
  message(FATAL_ERROR "set NETPHYS_INCLUDE_ROOT to the tree root that holds fdbserver/netphys/*.h")
endif()

add_executable(netphys_flow_sim NetphysFlow.cpp)
target_include_directories(netphys_flow_sim PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${NETPHYS_INCLUDE_ROOT}")
target_link_libraries(netphys_flow_sim PRIVATE fdb::server)

install(TARGETS netphys_flow_sim RUNTIME DESTINATION bin)
install(FILES NetphysFlow.toml DESTINATION share/netphys-flow)
