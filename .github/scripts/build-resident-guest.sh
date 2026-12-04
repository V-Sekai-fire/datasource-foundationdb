#!/usr/bin/env bash
# Builds the resident MuJoCo guest ELF (mjc_world_guest.elf) that resident_proof drives, with the toolchain
# pinned in interactor-mujoco-sandbox-demo-guest: pixi clang 23.1.1, its riscv64 sysroot and the MuJoCo
# riscv64 archives. Needs git and pixi on PATH.
#
#   build-resident-guest.sh <out.elf>
set -euo pipefail

out="$(realpath -m "$1")"
demoRevision=6fec7717bc103fee373a48b0269123d1dedd1c96
demo="${RUNNER_TEMP:-${TMPDIR:-/tmp}}/interactor-mujoco-sandbox-demo-guest"
repository="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

rm -rf "$demo"
git init --quiet "$demo"
git -C "$demo" fetch --quiet --depth 1 \
	https://github.com/V-Sekai-fire/interactor-mujoco-sandbox-demo-guest.git "$demoRevision"
git -C "$demo" checkout --quiet FETCH_HEAD

pixi install --manifest-path "$demo/tools/toolchain/pixi.toml"
mkdir -p "$(dirname "$out")"
DEMO="$demo" bash "$repository/fdbserver/workloads/guests/mjc_world_guest.build.sh" "$out"
