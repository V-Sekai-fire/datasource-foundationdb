# A simulation program built apart from the fork, the way hidama-netphysd builds netphys-sim against
# .#fdbserver-lib: find_package(FdbServer CONFIG), the IMPORTED target fdb::server, and a workload of its own.
cmake_minimum_required(VERSION 3.24)
project(fdbserver_lib_probe LANGUAGES CXX)

find_package(FdbServer CONFIG REQUIRED)

add_executable(fdbserver_lib_probe FdbServerLibProbe.cpp)
target_link_libraries(fdbserver_lib_probe PRIVATE fdb::server)
install(TARGETS fdbserver_lib_probe RUNTIME DESTINATION bin)
install(FILES FdbServerLibProbe.toml DESTINATION share/fdbserver-lib-probe)
