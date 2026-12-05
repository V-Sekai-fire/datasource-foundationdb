# fdb_runtime_contract: a main() that links fdbclient. ninja's commands for it are exactly what a C++ program
# using fdbclient compiles and links with, and export_runtime.py copies the runtime from them. Only the
# .#fdb-runtime derivation adds this directory to the build.
add_executable(fdb_runtime_contract EXCLUDE_FROM_ALL contract.cpp)
target_link_libraries(fdb_runtime_contract PRIVATE fdbclient)
