#!/usr/bin/env python3
"""Fail when an edit to the hidama code moves libfdb_c or the Flow runtime.

.#libfdb_c, .#fdb-runtime and .#fdb-runtime-asan build without the hidama code (the flake's lib.hidamaPaths), so
an edit to that code must keep their derivation paths. Then the binary cache keeps serving them, and no hidama
change rebuilds FoundationDB. The check edits a scratch copy of HEAD's tracked files (git archive) and only
evaluates derivation paths; it builds nothing.

1. Append a byte to every tracked file of every hidama path. The three outputs must keep their derivation paths,
   and .#fdbserver and .#netphysd, which compile the hidama code, must move, or the edit reached nothing.
2. Planted control: append a byte to flow/Error.cpp instead. The three outputs must move, or their derivation
   paths do not follow the tree, and step 1 proves nothing.

Usage: check_library_leaves_out_hidama.py
"""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

SYSTEM = "x86_64-linux"
KEPT = ["libfdb_c", "fdb-runtime", "fdb-runtime-asan"]
MOVED = ["fdbserver", "netphysd"]
PLANTED_FILE = "flow/Error.cpp"


def output(command: list[str]) -> str:
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{' '.join(command[:4])} failed with exit status {result.returncode}")
    return result.stdout


def evaluate(tree: Path, attribute: str, apply: str | None = None):
    command = ["nix", "eval", "--json", f"git+file://{tree}#{attribute}"]
    if apply is not None:
        command += ["--apply", apply]
    return json.loads(output(command))


def derivation_paths(tree: Path) -> dict[str, str]:
    names = " ".join(f'"{name}"' for name in KEPT + MOVED)
    return evaluate(
        tree,
        f"packages.{SYSTEM}",
        f"packages: builtins.listToAttrs (map (name: {{ inherit name; value = packages.${{name}}.drvPath; }}) [ {names} ])",
    )


def append_byte(tree: Path, names: list[str]) -> None:
    for name in names:
        with open(tree / name, "ab") as handle:
            handle.write(b"\n")


def restore(tree: Path) -> None:
    output(["git", "-C", str(tree), "checkout", "--quiet", "--", "."])


def check(tree: Path) -> int:
    hidama_paths = evaluate(tree, "lib.hidamaPaths")
    files = [name for name in output(["git", "-C", str(tree), "ls-files", "-z", "--", *hidama_paths]).split("\0") if name]
    before = derivation_paths(tree)

    append_byte(tree, files)
    edited = derivation_paths(tree)
    restore(tree)
    append_byte(tree, [PLANTED_FILE])
    planted = derivation_paths(tree)
    restore(tree)

    failures = []
    leaking = []
    for name in KEPT:
        if edited[name] != before[name]:
            failures.append(f"{name} moved with the hidama edit: {before[name]} -> {edited[name]}")
            leaking.append(name)
        if planted[name] == before[name]:
            failures.append(f"planted control: {name} did not move with a byte appended to {PLANTED_FILE}")
    for name in MOVED:
        if edited[name] == before[name]:
            failures.append(f"{name} did not move with the hidama edit, so the edit reached nothing")
    for line in failures:
        print(line)
    for name in leaking:
        source = Path(evaluate(tree, f"packages.{SYSTEM}.{name}.src.outPath"))
        inside = [path for path in hidama_paths if (source / path).exists()]
        print(f"{name}'s source holds these hidama paths: {', '.join(inside) or 'none; another input carries the edit'}")
    if failures:
        return 1
    print(
        f"a byte appended to {len(files)} hidama files kept {', '.join(KEPT)} and moved {', '.join(MOVED)}; "
        f"the planted byte in {PLANTED_FILE} moved all three"
    )
    return 0


def main() -> int:
    argparse.ArgumentParser(description=__doc__.splitlines()[0]).parse_args()
    root = Path(output(["git", "rev-parse", "--show-toplevel"]).strip())
    with tempfile.TemporaryDirectory() as scratch:
        tree = Path(scratch) / "tree"
        tree.mkdir()
        # A plain copy of the tracked files with a git index of its own, so the edits can be undone and nix
        # reads it as a plain git tree, whatever the checkout is (a shallow clone, a merge ref). --force adds the
        # tracked files that a .gitignore pattern matches too, so the copy tracks exactly what HEAD tracks.
        subprocess.run(f"git -C '{root}' archive HEAD | tar -x -C '{tree}'", shell=True, check=True)
        output(["git", "-C", str(tree), "init", "--quiet"])
        output(["git", "-C", str(tree), "add", "--all", "--force"])
        output(["git", "-C", str(tree), "-c", "user.name=check", "-c", "user.email=check@localhost", "commit", "--quiet", "--message", "scratch"])
        return check(tree)


if __name__ == "__main__":
    sys.exit(main())
