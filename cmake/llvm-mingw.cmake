# Cross-compile FoundationDB 8.0 for Windows x64 from Linux with mstorsjo/llvm-mingw
# (ucrt runtime, clang/lld/libc++). The Nix flake sets LLVM_MINGW to the toolchain root and
# drives every Windows output (.#libfdb_c-windows / .#fdbserver-windows / .#netphysd-windows)
# through this file. Kept deliberately minimal: the flake passes the dependency roots (boost,
# zlib, lz4) as -D cache entries so no find-root juggling is needed here.
#
# Why llvm-mingw and not nixpkgs' pkgsCross.mingw-ucrt-x86_64-llvm: the 7.3 attempt proved
# nixpkgs' cross wrapper cannot build the Windows resource (.rc) files its dep closure pulls in
# (llvm-windres fails to find winver.h; nixpkgs does not wrap windres), and it drags a second
# boost into the cross closure. mstorsjo's release ships a complete ucrt sysroot with a working
# windres, and the from-scratch 8.0 tree has no .rc of its own, so this path is clean.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(LLVM_MINGW "$ENV{LLVM_MINGW}")
if(NOT LLVM_MINGW)
  message(FATAL_ERROR "LLVM_MINGW must point at the llvm-mingw toolchain root")
endif()

set(_tc "${LLVM_MINGW}/bin/x86_64-w64-mingw32")
set(CMAKE_C_COMPILER   "${_tc}-clang")
set(CMAKE_CXX_COMPILER "${_tc}-clang++")
set(CMAKE_RC_COMPILER  "${_tc}-windres")
set(CMAKE_AR           "${LLVM_MINGW}/bin/llvm-ar")
set(CMAKE_RANLIB       "${LLVM_MINGW}/bin/llvm-ranlib")

set(CMAKE_FIND_ROOT_PATH "${LLVM_MINGW}/x86_64-w64-mingw32")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
# BOTH, not ONLY: the cross deps (boost/zlib/lz4/openssl) live in their own nix store paths outside
# the mingw sysroot, and the flake hands their roots in via -D*_ROOT. ONLY would confine find_library
# to the sysroot and miss them (e.g. FindOpenSSL's WIN32 branch re-searches for libcrypto and ignores
# a preset OPENSSL_CRYPTO_LIBRARY).
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

# Determinism (Plan C bar): never let the Windows binary contract or reorder floats differently
# from the reference build. No FMA contraction, no fast-math. (AVX itself is left to FDB's
# ConfigureCompiler, which keys it off the build host and so matches the Linux output.)
set(_fdb_det_flags "-ffp-contract=off -fno-fast-math")
set(CMAKE_C_FLAGS_INIT   "${_fdb_det_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_fdb_det_flags}")
