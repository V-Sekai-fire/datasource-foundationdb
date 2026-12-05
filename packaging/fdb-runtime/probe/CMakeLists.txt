# A program built apart from the fork, the way another repository builds against .#fdb-runtime:
# find_package(FdbRuntime CONFIG) and the IMPORTED target fdb::client, nothing else.
cmake_minimum_required(VERSION 3.24)
project(fdb_runtime_probe LANGUAGES CXX)

find_package(FdbRuntime CONFIG REQUIRED)

add_executable(fdb_runtime_probe probe.cpp)
target_link_libraries(fdb_runtime_probe PRIVATE fdb::client)
install(TARGETS fdb_runtime_probe RUNTIME DESTINATION bin)
