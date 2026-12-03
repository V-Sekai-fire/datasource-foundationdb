#!/usr/bin/env bash
# Build mjc_world_guest.elf: the RESIDENT, per-tick-coupled MuJoCo cube-world SERVER guest the
# NetphysCompute gate / netphysd load as a content-addressed asset. It is a plain static riscv64-linux
# binary (libm/libc/libstdc++/tinyxml2 compiled INTO the guest, no host ecalls for math) so it runs on
# the FENCE'd FlowRV interpreter in libnetphys. The world MJCF is built as a string at runtime and loaded
# with mj_loadXML over an in-memory VFS (tinyxml2 is linked in), so one ELF serves the 16-cube
# interactive world AND the N-cube scale scenes -- no baked .mjb. The ELF is not committed (~5 MiB,
# .gitignore'd); this script reproduces it.
#
# Toolchain + MuJoCo archives come from the interactor-mujoco-sandbox-demo repo (pixi clang 23.1.1,
# MuJoCo 3.14.0 riscv64 ThinLTO bitcode, clang riscv64-linux-gnu sysroot). Point DEMO at a checkout.
#
#   DEMO=<interactor-mujoco-sandbox-demo checkout> bash mjc_world_guest.build.sh [out.elf]
#
# Expected: ELF64 RISC-V, RVC + double-float ABI (flags 0x5), ~5.3 MiB (toolchain-dependent sha).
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
# (The MuJoCo bitcode archives emit cosmetic "Hard-float 'd' ABI" per-object notes; the final ELF is
# flags 0x5 double-float, which llvm-readelf confirms below.)
clang --target=riscv64-unknown-linux-gnu --sysroot="$SYSROOT" \
  -march=rv64gc -mabi=lp64d -ffp-contract=off -fno-fast-math -O2 -static \
  -I"$MJINC" \
  -fuse-ld=lld -B"$GCCLIB" -L"$GCCLIB" \
  "$HERE/mjc_world_guest.c" \
  "$LIB/libmujoco.a" "$LIB/libccd.a" "$LIB/libqhullstatic_r.a" "$LIB/libtinyxml2.a" \
  "$LIB/libtinyobjloader.a" "$LIB/liblodepng.a" "$LIB/libminiz.a" \
  -lstdc++ -lm \
  -o "$OUT" 2> >(grep -v "Hard-float 'd' ABI" >&2)

"$BIN/llvm-readelf" -h "$OUT" | grep -iE 'class|machine|flags|type'
echo "sha256 $(sha256sum "$OUT" | cut -d' ' -f1)  size $(stat -c%s "$OUT")"
