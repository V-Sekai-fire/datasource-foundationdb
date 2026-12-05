# The failure contract of seam A's Flow adapter, built apart from the fork the way the probe is:
# find_package(FdbRuntime CONFIG) and fdb::client. The netphys templates, MemTxn, the adapter and the fz header
# NetphysCore.h includes come from the fork's tree, three levels up, so the contract always runs the one copy of
# each that netphysd and the gate workloads build with.
cmake_minimum_required(VERSION 3.24)
project(netphys_txn_contract LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(FdbRuntime CONFIG REQUIRED)

set(NETPHYS_TREE ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
add_executable(netphys_txn_contract NetphysTxnContract.cpp)
target_include_directories(netphys_txn_contract PRIVATE ${NETPHYS_TREE} ${NETPHYS_TREE}/contrib/fz/src/transport)
target_link_libraries(netphys_txn_contract PRIVATE fdb::client)
install(TARGETS netphys_txn_contract RUNTIME DESTINATION bin)
