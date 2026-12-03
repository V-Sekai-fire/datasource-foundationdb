# FlowRV + MuJoCo de-risk spike (Plan I, Stage 3)

Goal: prove MuJoCo `mj_step` runs deterministically on the FlowRV interpreter via a minimal runtime
ABI shim, before the libnetphys layer carve-out. Verdict below is GREEN.

## What was proven

1. **The interpreter runs real compiled rv64g/rv64gc f64 code, bit-for-bit like a real IEEE machine.**
   `guest.c` is a freestanding rv64g N-body integrator (sqrt/fma/div/mul over a chaotic trajectory,
   ~3.0M instructions, no atomics). Built `-march=rv64g -mabi=lp64d -ffp-contract=off -fno-fast-math
   -fno-math-errno`. Run on the standalone interpreter (`harness.cpp`, the verbatim `FlowRVStore.cpp`
   decode/execute core) it produces a state hash **bit-identical** to the same source compiled and run
   natively on x86-64 with the same FP flags, and identical again when built `-march=rv64gc`
   (compressed). See `evidence/nbody_determinism.txt`.

2. **MuJoCo `mj_step` runs on the interpreter core, deterministically.** `main_linux.c` loads an
   embedded cube `.mjb` (3 boxes + floor + gravity, nq=21/nv=18), `mj_makeData`, 1000 `mj_step`s,
   digests qpos/qvel. Built as an ordinary static riscv64-linux binary with clang-23 against the
   vendored MuJoCo bitcode (`riscv64-mujoco`, v3.14.0) + glibc/libstdc++/libm, `-march=rv64g`. Run on
   `harness_linux.cpp` (the SAME interpreter core + a Linux-syscall bridge):
   - **144,541,464 instructions, clean exit, `faulted=0`** — no trap, no illegal instruction, no arena
     exhaustion.
   - **Physically sensible**: the three cubes fall from z=1.0/1.4/1.8 and rest at ~0.0998/0.2995/0.0999
     (half-extent 0.1 on the floor), matching a host x86 MuJoCo reference run.
   - **Deterministic**: double-run **bit-identical** digest `3d1cb7abfcbe0740`, and identical again
     with a different arena size (relocates stack/brk/mmap) — so the digest is address-independent, the
     property cross-host (FlowRV vs libriscv) determinism needs. See `evidence/mujoco_mjstep.txt`.

## Performance (64 Hz viability)

Marginal cost measured by differencing a 1000-step and an 11000-step run (removes the one-time
static-init + `.mjb` load + `mj_makeData`, ~2.9 s). Cube model, nq=21/nv=18, 3 free bodies + floor
contacts, on the standalone interpreter. **Measured on a heavily loaded box (load ~10.7 on 8 cores),
so these are conservative/pessimistic — an idle box is faster.**

- **~4.94 ms per `mj_step`** (~202 steps/s), **155,782 instructions/step**, ~31.6M interpreted
  instr/s.
- 64 Hz budget = 15.625 ms/step -> the interpreter runs at **0.32x budget, ~3x faster than
  real-time** for this cube count.

Read: the **interpreter alone is 64-Hz-viable for a modest cube world** (the MVP target), with ~3x
headroom on a loaded box. The headroom must also cover the authority commit + transport per tick, and
it erodes as cube/contact count grows (the constraint solve is superlinear in contacts), so expect the
viable ceiling around low-tens of cubes. Conclusion for the **asmjit JIT (spike 5024): nice-to-have,
not mandatory, for the small prod world** — it becomes necessary to scale cube count or to buy back
headroom for transport/authority, not to reach real-time for a few cubes.

## The exact ISA gap (interpreter grows to meet the guest)

Across the whole 144.5M-instruction MuJoCo run the **only** rv64gc instruction the interpreter was
missing is:

- **FENCE** (MISC-MEM, opcode `0x0f`, funct3=0, incl. the PAUSE hint) and **FENCE.I** (funct3=1,
  Zifencei). glibc/atomics emit `fence` for memory ordering. The old decode hit `default -> HALT`.

Fix landed in `fdbserver/workloads/FlowRVStore.cpp` `step()`: on a single-hart, in-order interpreter
with no store buffer and no instruction cache (it re-fetches every instruction from the arena), both
are architectural no-ops per the ratified unprivileged ISA; other funct3 encodings stay reserved
(HALT). With that one case added, MuJoCo runs with no harness-side workaround.

Everything else MuJoCo exercises was already covered: full RV64 **IMAFDC** scalar (including the
F/D arithmetic/convert/compare/min-max/fma/sign-inject/classify), **A** (LR/SC + all AMOs), **M**,
**Zicsr** (fflags/frm/fcsr), and the **C** compressed set. No RVV, no bitmanip (B) — the rebuild flag
`-march=rv64g` keeps them out (the godot-sandbox prebuilt ELFs carry B and, for `mujoco.elf`, V, which
is why those are unusable; `mujoco.double.elf` additionally offloads libm/heap to host ecalls).

Lean oracle sync (`hidama domain/spec/Hidama/FlowRV.lean`): reflect the same case into the minimal
`step` model —
```lean
  | 0x0f => if f3 == 0 || f3 == 1 then okx m.x next else (StepR.halt, m)
```
(moves FENCE/FENCE.I from the maximal frontier into the proven used-subset; the router already routes
`0x0f -> "I" -> step`). Left for a follow-up proof-sync PR.

## The shim: two clean parts

**Part A — the ISA (interpreter):** the FENCE fix above. That is the whole ISA delta.

**Part B — the runtime/ABI (shim).** MuJoCo's own C/C++ needs a libc/libm/crt. The undefined-symbol
surface for cube-load + `mj_step` is entirely standard runtime (no MuJoCo-internal mystery, no RVV):
libm `sin cos tan asin acos atan atan2 exp pow` (+ `sqrt`/`floor` as intrinsics), `malloc/free/
calloc/realloc/aligned_alloc`, `memcpy/memset/memmove/memcmp/bcmp/strlen/strchr/strncpy/snprintf`,
ctype, and a C++ runtime slice (operator new/delete, `__cxa_guard_*`, `std::__throw_*`, and — pulled
in transitively — iostream/`std::thread`/exception plumbing). Two ways to satisfy it:

- *Freestanding* (`main_spike.c` + `shim.c`): own crt + bump-arena malloc + libm subset + mem/str +
  C++ stubs. Smallest, but MuJoCo's C++ (stringstream, unordered_map, exceptions) drags a lot of
  libstdc++.
- *Normal static libc* (`main_linux.c` + `harness_linux.cpp`, used for the proof): build MuJoCo as an
  ordinary static riscv64-linux binary and have the host emulate the ~25 Linux syscalls glibc needs
  (brk/mmap/write/exit/clock_gettime/getrandom/set_tid_address/...). This is the libriscv-style shape
  and is what actually ran `mj_step`. Determinism-sensitive syscalls are pinned: `getrandom` returns a
  fixed PRNG stream, `clock_gettime` returns zero. Only 2 syscalls were hit-but-unimplemented over the
  whole run — `rseq`(293) and `readlinkat`(78) — both optional; glibc tolerates `-ENOSYS`.

## Variant ABI (the owner's "one guest, two hosts") — status

- The existing `mujoco-sandbox-demo` guest **already speaks the godot-sandbox Variant vmcall ABI**:
  `Variant mjc_step()`, `mjc_qpos()->PackedArray<double>`, etc.; `.sandbox_variant`/`SBXV` marker;
  `PUBLIC` exports vmcalled by name. It offloads **libm, malloc, mem-ops AND Variant containers to the
  host** via the `GAME_API_BASE=500` ecall surface (ECALL_VCALL/VEVAL/VCREATE/VFETCH/ARRAY_OPS/
  STRING_*/MATH_OP64/...).
- **FlowRV has none of that ABI.** `FlowRVStore.cpp` runs a guest entry->exit once; its ecalls are
  storage/relational (a7=op; 1/20-22/30-32/40-41/93). Op 40 is a method-by-name + raw-byte-buffer
  shape (Plan-E inspired by the godot-sandbox convention) but is **not** a Variant marshaller and there
  is no vmcall-by-name, no resident-guest call model, no Variant/PackedArray object system.
- **Determinism hazard in the straight reuse path:** the demo guest computes `sin/cos/...` via
  `ECALL_MATH_OP64` on the host. On FlowRV (the authoritative server) that would run fdbserver's host
  libm, whose result depends on the fdbserver build/platform — breaking cross-host and even
  cross-machine determinism. The plan's own requirement (in-guest libm, `-ffp-contract=off`) is the fix
  and is exactly the rebuild this spike used.
- **Recommendation:** the determinism-safe realization of "one guest, two hosts" is a guest with its
  libc/libm/crt **in-guest** (as here), wrapped by a thin Variant-shaped **arena-buffer** entry
  (`mj_step(cmd buffer) -> pose PackedArray buffer`) in the op-40 method-by-name style FlowRV already
  anticipates — NOT a full port of the godot-sandbox host-resident-object ABI (vmcall + Variant system
  + ~40 ecalls) into fdbserver, which is both large and determinism-hazardous (host math).

## Reproduce

Toolchains: clang-23 via `mujoco-sandbox-demo/tools/toolchain` (pixi); clang-21 (swiftly) also targets
rv64g. `extract_interp.sh` regenerates the `_*.inc` from the canonical `FlowRVStore.cpp`. Build the
host MuJoCo reference + `cube.mjb` with `make_mjb.py` (mujoco==3.14.0). See the two source harnesses.
This is a scratch spike preserved for reference; not wired into the CMake build.
