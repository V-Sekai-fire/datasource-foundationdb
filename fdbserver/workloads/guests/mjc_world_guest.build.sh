#!/usr/bin/env bash
# Build mjc_world_guest.elf: the deterministic MuJoCo cube-world SERVER guest the NetphysCompute gate
# loads as a content-addressed asset. It is a plain static riscv64-linux binary (libm/libc/libstdc++
# compiled INTO the guest, no host ecalls for math) so it runs on the FENCE'd FlowRV interpreter in
# libnetphys. The ELF is not committed (3.6 MiB, .gitignore'd); this script reproduces it.
#
# Toolchain and MuJoCo archives come from the V-Sekai interactor-mujoco-sandbox-demo repo, which vendors:
#   tools/toolchain/           pixi: clang/clangxx/lld/llvm-tools ==23.1.1 (libmujoco.a is LLVM 23 bitcode)
#   third_party/riscv64-mujoco MuJoCo 3.14.0 + deps, cross-built for riscv64 as ThinLTO bitcode archives
#   third_party/riscv64-sysroot clang riscv64-linux-gnu sysroot (glibc 14, libstdc++)
# Point DEMO at a checkout of that repo. The cube+floor+gravity model is mjc_world_cube.xml; its embedded
# .mjb bytes are mjc_world_cube_mjb.c (regenerate with mujoco's mj_saveModel if the model changes).
#
#   DEMO=<interactor-mujoco-sandbox-demo checkout> bash mjc_world_guest.build.sh [out.elf]
#
# Expected: ELF64 RISC-V, RVC + double-float ABI (flags 0x5), ~3.6 MiB,
#   sha256 464a2de6db2f699a497c7611bf1e1eadbfbf1a2b74a3ac959ccd1e4ba50d8a98 (toolchain-dependent).
set -euo pipefail
DEMO="${DEMO:?set DEMO to an interactor-mujoco-sandbox-demo checkout}"
BIN="$DEMO/tools/toolchain/.pixi/envs/default/bin"
SYSROOT="$DEMO/third_party/riscv64-sysroot/sysroot"
GCCLIB="$SYSROOT/lib/gcc-cross/14"
MJINC="$DEMO/third_party/riscv64-mujoco/include"
LIB="$DEMO/third_party/riscv64-mujoco/lib"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/mjc_world_guest.elf}"

export PATH="$BIN:$PATH"
clang --version | head -1 | grep -q 'clang version 23' || { echo "need clang 23.x first in PATH" >&2; exit 1; }

# rv64gc, lp64d, -ffp-contract=off, no RVV, static, double-precision -- the deterministic server form.
clang --target=riscv64-unknown-linux-gnu --sysroot="$SYSROOT" \
  -march=rv64gc -mabi=lp64d -ffp-contract=off -fno-fast-math -O2 -static \
  -I"$MJINC" \
  -fuse-ld=lld -B"$GCCLIB" -L"$GCCLIB" \
  "$HERE/mjc_world_guest.c" "$HERE/mjc_world_cube_mjb.c" \
  "$LIB/libmujoco.a" "$LIB/libccd.a" "$LIB/libqhullstatic_r.a" "$LIB/libtinyxml2.a" \
  "$LIB/libtinyobjloader.a" "$LIB/liblodepng.a" "$LIB/libminiz.a" \
  -lstdc++ -lm \
  -o "$OUT"

"$BIN/llvm-readelf" -h "$OUT" | grep -iE 'class|machine|flags|type'
echo "sha256 $(sha256sum "$OUT" | cut -d' ' -f1)  size $(stat -c%s "$OUT")"
