#!/usr/bin/env python3
"""Fail when netphys's own sources name a hosting vendor.

Identifiers, environment variables, file names and code comments in netphys stay vendor-neutral. A
platform's name belongs only in that platform's deploy recipe, which lives outside this repository.
Code under a thirdparty directory is not ours and is not scanned.

Usage:
  check_netphys_vendor_names.py              scan the netphys sources
  check_netphys_vendor_names.py --self-test  prove the checker flags planted vendor names first
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

SCANNED_PATHS = [
    "fdbserver/netphys",
    "fdbserver/workloads/guests",
    "contrib/fz",
    ".github/workflows/netphys.yml",
]
NOT_OURS = ":(exclude,glob)**/thirdparty/**"

# The vendor's domains, its command-line tool, its environment variables, its UDP service host and its
# name. "fly" as a verb and names such as DragonFly do not match.
VENDOR_PATTERN = re.compile(r"fly\.io|fly\.dev|flyctl|fly-global-services|\bFLY_[A-Z0-9_]+|\bFly\b")

PLANTED_VENDOR_LINES = [
    "// On Fly, bind the service address.",
    'std::string machine = envOr("FLY_MACHINE_ID", "");',
    "# the page dials cube-sandbox.fly.dev",
    "flyctl deploy -a cube-sandbox",
    "udp_bind=$(getent hosts fly-global-services)",
]
PLANTED_OTHER_LINES = [
    "// the guest builds the world on the fly",
    "#if defined(__DragonFly__)",
    "double p[7] = { 5.0 }; // GODOT frame: fly +X and up (+Y)",
    "const int butterfly_count = 0;",
]


def scanned_files(root: Path) -> list[Path]:
    listed = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z", "--", *SCANNED_PATHS, NOT_OURS],
        check=True,
        capture_output=True,
    ).stdout.decode()
    return [root / name for name in listed.split("\0") if name]


def self_test() -> int:
    unflagged = [line for line in PLANTED_VENDOR_LINES if not VENDOR_PATTERN.search(line)]
    flagged = [line for line in PLANTED_OTHER_LINES if VENDOR_PATTERN.search(line)]
    for line in unflagged:
        print(f"self-test: a planted vendor name was not flagged: {line}")
    for line in flagged:
        print(f"self-test: a line with no vendor name was flagged: {line}")
    if unflagged or flagged:
        return 1
    print(
        f"self-test: {len(PLANTED_VENDOR_LINES)} planted vendor names flagged, "
        f"{len(PLANTED_OTHER_LINES)} other lines passed"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true", help="check the checker on planted lines")
    if parser.parse_args().self_test:
        return self_test()
    root = Path(
        subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True, capture_output=True, text=True).stdout.strip()
    )
    files = scanned_files(root)
    hits = 0
    for path in files:
        try:
            lines = path.read_text(encoding="utf-8").splitlines()
        except (UnicodeDecodeError, IsADirectoryError):
            continue
        for number, line in enumerate(lines, 1):
            if VENDOR_PATTERN.search(line):
                print(f"{path.relative_to(root)}:{number}: {line.strip()}")
                hits += 1
    if hits:
        print(
            f"{hits} lines in the netphys sources name a hosting vendor. Write each name or comment without "
            "it: only the vendor's own deploy recipe names the vendor."
        )
        return 1
    print(f"no hosting vendor is named in {len(files)} netphys files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
