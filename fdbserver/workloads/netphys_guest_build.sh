#!/usr/bin/env bash
# Spike 5014 — build the netphys authority guest ELF (RV64I, freestanding) + run the native mock proof.
# The mock proves the guest LOGIC (fork-count==0, conflict>0) independent of the host; the ELF is what
# FlowRVStore loads for the in-sim run (Stage C, pending the host commitGuarded ECALL).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; cd "$HERE"

echo "== native mock proof (shared core vs in-memory referee) =="
cc -O2 -Wall -Wextra -o netphys_guest_mock_test netphys_guest_mock_test.c
./netphys_guest_mock_test

echo "== rv64i guest ELF (no M extension, -nostdlib) =="
clang --target=riscv64 -march=rv64i -mabi=lp64 -nostdlib -nostartfiles -static -fuse-ld=lld \
  -ffreestanding -fno-builtin -O2 -o netphys_authority_guest.elf netphys_authority_guest.c
file netphys_authority_guest.elf
command -v llvm-readelf >/dev/null 2>&1 && llvm-readelf -h netphys_authority_guest.elf | grep -E 'Machine|Entry|Class' || true
echo "OK"
