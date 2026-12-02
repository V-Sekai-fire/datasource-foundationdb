# Nix dev loop (fast `fdbserver` iteration)

This fork builds `fdbserver`/`libfdb_c` from scratch (~702 TUs, ~40 min cold). The hermetic
`nix build` uses `src = self`, so **any** repo change (a branch, a rebase, an edit) rehashes the
derivation and recompiles everything. For day-to-day iteration use the `nix develop` shell, which
keeps a persistent incremental build tree and recompiles only the TUs you touched.

## The loop

```sh
nix develop            # same toolchain + inputs as the hermetic build

# once per worktree — configure into a persistent, gitignored build/ dir (outside the nix store):
cmake -G Ninja -B build -S . $FDB_CMAKE_FLAGS

# after every edit — rebuilds only changed TUs (seconds, not 40 min):
ninja -C build fdbserver
ninja -C build lib/libfdb_c.so   # the client lib instead
```

`build/` persists across shells, branches and rebases, so a rebuild touches only the changed
translation units plus the final link. `build/` and `result*` are gitignored.

## Why the shell matches the hermetic build

`nix develop` pulls the derivation's exact inputs via `inputsFrom = [ fdb ]`: the gcc-16 stdenv,
`cmake`/`ninja`/`pkg-config`/`git`/`which`/`dotnet-sdk_9`/the jinja2 python, and
`openssl`/`lz4`/`zlib`/`jemalloc` with their `NIX_CFLAGS_COMPILE`. That last part matters — a bare
`ninja` outside the shell fails on `openssl/evp.h: No such file`, because the nix gcc-wrapper ignores
`/usr/include` and only the shell's `NIX_CFLAGS_COMPILE` carries the `-I` for the build inputs.

The configure flags come from `$FDB_CMAKE_FLAGS`, which is the **same** `fdbCmakeFlags` list the
derivation configures with (shared in `flake.nix`). It is a `Release` build with **no**
`-ffast-math` / `-ffp-contract=fast`, so a shell-built binary is functionally equivalent to the gate
binary and simulation determinism holds.

## Dependency sources (boost / fmt / msgpack / toml11)

The hermetic build pins these four and rewrites the cmake URLs to local store tarballs (no network in
the sandbox). The dev shell exposes the same pins as `$BOOST_TARBALL`, `$FMT_TARBALL`,
`$MSGPACK_TARBALL`, `$TOML11_TARBALL`.

- Default: the first `cmake` configure fetches them over the network — the exact same versions, from
  the same URLs the cmake files already hardcode.
- Offline / store-backed: run `fdb-use-local-deps` (a function the shell defines) **before**
  configuring; it rewrites the four cmake URLs to the `$*_TARBALL` store paths, mirroring the
  derivation's `postPatch`. It edits tracked cmake files — revert with
  `git checkout cmake/ CMakeLists.txt`.

## Dev shell vs. the gate — keep them separate

| | Use | Command |
|---|---|---|
| **Dev shell** | fast iteration, incremental | `nix develop` → `ninja -C build fdbserver` |
| **Hermetic gate** | the BUGGIFY determinism gate, reproducibility | `nix build .#fdbserver` |

The dev-shell binary is for iterating. The final BUGGIFY determinism gate (and any reproducibility
claim) **always** runs the hermetic `nix build .#fdbserver` — sandboxed, pinned deps, no host
leakage. The two share flags, so a green dev build is a good predictor of a green gate build, but the
gate is the source of truth.
