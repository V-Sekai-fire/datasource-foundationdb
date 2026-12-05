# The store v1 tuple codec against fdbclient's Tuple, built apart from the fork the way the probe is:
# find_package(FdbRuntime CONFIG) and fdb::client. The codec header comes from the fork's tree, three levels
# up, so the comparison always reads the one copy of StoreTuple.h that libnetphys builds with.
cmake_minimum_required(VERSION 3.24)
project(store_tuple_fdbclient_match LANGUAGES CXX)

find_package(FdbRuntime CONFIG REQUIRED)

add_executable(store_tuple_fdbclient_match tuple_match.cpp)
target_include_directories(store_tuple_fdbclient_match PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
target_link_libraries(store_tuple_fdbclient_match PRIVATE fdb::client)
install(TARGETS store_tuple_fdbclient_match RUNTIME DESTINATION bin)
