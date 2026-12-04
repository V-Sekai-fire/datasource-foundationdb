#!/usr/bin/env python3
"""Fail when netphys code builds a key that fdbserver/netphys/key_inventory.tsv does not list.

A key is identified by (builder, tag): the key-builder function that makes it and the tag it is given,
a number for the authority builders and the first string for the tuple builders. File names and line
numbers are never part of the identity, so other pull requests can move code without touching the
inventory. Line numbers appear in the output only, to point at the site.

Usage:
  check_netphys_key_inventory.py              scan fdbserver/netphys against its inventory
  check_netphys_key_inventory.py --self-test  prove the checker flags a planted unlisted builder first
"""

import argparse
import csv
import re
import shutil
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

SCANNED_SUFFIXES = {".h", ".hpp", ".cpp"}
PENDING_SECTION_MARKER = "#section pending"

# How each builder yields its tag. An "authority" builder takes a numeric tag as its first argument; a
# "tuple" builder takes a brace list whose first element is a string literal; "fixed" builders imply
# their tag. A call with another argument count is a declaration or an unrelated name, not a key.
BUILDERS = {
    "authKey": {"argument_count": 3, "tag_from": "numeric", "tag_argument": 0},
    "posAuthKey": {"argument_count": 4, "tag_from": "numeric", "tag_argument": 0},
    "nodeKey": {"argument_count": 1, "tag_from": "fixed", "fixed_tag": "NODE_TAG"},
    "encodeTuple": {"argument_count": 1, "tag_from": "string", "tag_argument": 0},
    "foldChunks": {"argument_count": 3, "tag_from": "string", "tag_argument": 1},
}

CALL_PATTERN = re.compile(r"(?<![\w.>])(?:\w+::)*(" + "|".join(BUILDERS) + r")\s*\(")
CONSTANT_PATTERN = re.compile(r"constexpr\s+(?:u?int\d+_t|int|unsigned)\s+(\w+)\s*=\s*(\d+)\s*;")
TUPLE_FIRST_STRING = re.compile(r'^\{\s*(?:ByteView\(\s*)?"([^"]+)"')
NUMBER_PATTERN = re.compile(r"^(?:0[xX][0-9a-fA-F]+|\d+)$")
DECLARATION_PATTERN = re.compile(r"^[\w:<>,&* ]*\s[&*]?\w+$")
FORWARDED_PARAMETER = re.compile(r"^p_\w+$")


@dataclass(frozen=True)
class Site:
    builder: str
    tag: str
    spelling: str
    path: str
    line: int


@dataclass(frozen=True)
class Problem:
    kind: str
    text: str


def strip_comments(text):
    """Blank out comments, keeping string contents and every offset so line numbers stay true."""
    output = []
    index = 0
    state = "code"
    while index < len(text):
        character = text[index]
        following = text[index + 1] if index + 1 < len(text) else ""
        match state:
            case "code":
                if character == "/" and following == "/":
                    state = "line_comment"
                    output.append("  ")
                    index += 2
                    continue
                if character == "/" and following == "*":
                    state = "block_comment"
                    output.append("  ")
                    index += 2
                    continue
                if character == '"':
                    state = "string"
                output.append(character)
            case "string":
                output.append(character)
                if character == "\\":
                    output.append(following)
                    index += 2
                    continue
                if character == '"':
                    state = "code"
            case "line_comment":
                if character == "\n":
                    state = "code"
                    output.append(character)
                else:
                    output.append(" ")
            case "block_comment":
                if character == "*" and following == "/":
                    state = "code"
                    output.append("  ")
                    index += 2
                    continue
                output.append("\n" if character == "\n" else " ")
        index += 1
    return "".join(output)


def split_arguments(text, open_index):
    """The top-level arguments of the call whose '(' is at open_index, or None if it never closes."""
    depth = 0
    arguments = []
    current = []
    in_string = False
    index = open_index
    while index < len(text):
        character = text[index]
        if in_string:
            current.append(character)
            if character == "\\":
                current.append(text[index + 1])
                index += 1
            elif character == '"':
                in_string = False
        elif character == '"':
            in_string = True
            current.append(character)
        elif character in "({[":
            depth += 1
            if depth > 1:
                current.append(character)
        elif character in ")}]":
            depth -= 1
            if depth == 0:
                arguments.append("".join(current).strip())
                return arguments
            current.append(character)
        elif character == "," and depth == 1:
            arguments.append("".join(current).strip())
            current = []
        else:
            current.append(character)
        index += 1
    return None


def collect_constants(texts_by_path):
    """Tag constants by name: per file, plus a global table of names that mean one value everywhere."""
    per_file = {}
    global_values = {}
    for path, text in texts_by_path.items():
        per_file[path] = {name: int(value) for name, value in CONSTANT_PATTERN.findall(text)}
        for name, value in per_file[path].items():
            global_values.setdefault(name, set()).add(value)
    unambiguous = {name: next(iter(values)) for name, values in global_values.items() if len(values) == 1}
    return per_file, unambiguous


def resolve_numeric_tag(expression, file_constants, shared_constants):
    """The tag value, "" for a forwarded parameter, or None when the expression cannot be resolved."""
    bare = expression.split("::")[-1].strip()
    if NUMBER_PATTERN.match(bare):
        return str(int(bare, 0))
    if FORWARDED_PARAMETER.match(bare):
        return ""
    for table in (file_constants, shared_constants):
        if bare in table:
            return str(table[bare])
    return None


def find_sites(root):
    texts_by_path = {}
    for path in sorted(root.rglob("*")):
        if path.suffix in SCANNED_SUFFIXES and path.is_file():
            texts_by_path[path] = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
    per_file, shared_constants = collect_constants(texts_by_path)
    sites = []
    unresolved = []
    for path, text in texts_by_path.items():
        relative = str(path.relative_to(root))
        for match in CALL_PATTERN.finditer(text):
            builder = match.group(1)
            spec = BUILDERS[builder]
            arguments = split_arguments(text, match.end() - 1)
            if arguments is None or len(arguments) != spec["argument_count"]:
                continue
            if any(DECLARATION_PATTERN.match(argument) for argument in arguments if argument):
                continue
            line = text.count("\n", 0, match.start()) + 1
            expression = ""
            match spec["tag_from"]:
                case "fixed":
                    expression = spec["fixed_tag"]
                    tag = resolve_numeric_tag(expression, per_file[path], shared_constants)
                case "numeric":
                    expression = arguments[spec["tag_argument"]]
                    tag = resolve_numeric_tag(expression, per_file[path], shared_constants)
                case "string":
                    expression = arguments[spec["tag_argument"]]
                    first = TUPLE_FIRST_STRING.match(expression)
                    if first:
                        tag = first.group(1)
                    elif expression.startswith("{"):
                        tag = None
                    else:
                        tag = ""
            if tag == "":
                continue
            if tag is None:
                unresolved.append(Site(builder, "?", expression, relative, line))
            else:
                sites.append(Site(builder, tag, expression, relative, line))
    return sites, unresolved


def read_inventory(inventory_path):
    """The (builder, tag) pairs of the main section; everything from the pending marker on is ignored."""
    pairs = set()
    rows = []
    for raw_line in inventory_path.read_text(encoding="utf-8").splitlines():
        if raw_line.startswith(PENDING_SECTION_MARKER):
            break
        if raw_line.strip() and not raw_line.startswith("#"):
            rows.append(raw_line)
    for record in csv.DictReader(rows, delimiter="\t"):
        pairs.add((record["builder"], record["tag"]))
    return pairs


def check(root, inventory_path):
    sites, unresolved = find_sites(root)
    listed = read_inventory(inventory_path)
    found = {}
    for site in sites:
        found.setdefault((site.builder, site.tag), []).append(site)
    problems = []
    for pair in sorted(found):
        if pair not in listed:
            where = ", ".join(f"{site.path}:{site.line} ({site.spelling})" for site in found[pair])
            problems.append(Problem("unlisted", f"{pair[0]} tag {pair[1]}: {where}"))
    for pair in sorted(listed - set(found)):
        problems.append(Problem("stale", f"{pair[0]} tag {pair[1]}: listed, but no call builds it any more"))
    for site in unresolved:
        problems.append(Problem("unresolved", f"{site.builder}({site.spelling}) at {site.path}:{site.line}: tag is not a number or known constant"))
    return problems, len(found)


def run_self_test(fixture_root):
    """A planted unlisted builder must be flagged; a fully listed fixture must pass."""
    # The fixtures carry a .fixture suffix so clang-tidy never compiles them; they get their real names in
    # a scratch copy, so the scanner's suffix filter is the production one.
    scratch = tempfile.TemporaryDirectory()
    fixture_tree = Path(scratch.name)
    for source in (fixture_root / "tree").iterdir():
        shutil.copyfile(source, fixture_tree / source.name.removesuffix(".fixture"))
    partial_problems, _ = check(fixture_tree, fixture_root / "inventory_partial.tsv")
    reported = "\n".join(f"{problem.kind} {problem.text}" for problem in partial_problems)
    expected = [
        "unlisted authKey tag 99",
        "unlisted authKey tag 97",
        "unlisted posAuthKey tag 98",
        "unlisted encodeTuple tag planted_relation",
        "stale authKey tag 55",
        "unresolved authKey(runtimeTag",
    ]
    missing = [needle for needle in expected if needle not in reported]
    if missing:
        print("self-test FAILED: the checker did not flag", missing)
        print(reported)
        return 1
    # authKey tag 1 is listed and used, and a commented-out or declared builder must stay invisible.
    if "tag 1:" in reported or "tag 96" in reported or "tag 95" in reported:
        print("self-test FAILED: the checker flagged a listed, commented-out or declared builder")
        print(reported)
        return 1
    complete_problems, _ = check(fixture_tree, fixture_root / "inventory_complete.tsv")
    if any(problem.kind != "unresolved" for problem in complete_problems) or len(complete_problems) != 1:
        print("self-test FAILED: a complete inventory should leave only the unresolved tag")
        for problem in complete_problems:
            print(f"  {problem.kind} {problem.text}")
        return 1
    print("self-test passed: planted unlisted builders and tags were flagged")
    return 0


def main():
    repository_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--root", type=Path, default=repository_root / "fdbserver" / "netphys")
    parser.add_argument("--inventory", type=Path, default=repository_root / "fdbserver" / "netphys" / "key_inventory.tsv")
    arguments = parser.parse_args()
    if arguments.self_test:
        return run_self_test(Path(__file__).resolve().parent / "key_inventory_selftest")
    problems, pair_count = check(arguments.root, arguments.inventory)
    for problem in problems:
        print(f"{problem.kind.upper():10} {problem.text}")
    if problems:
        print(f"\nkey inventory check FAILED: {len(problems)} problem(s); {pair_count} (builder, tag) pairs found in code")
        print("Add or remove the row in fdbserver/netphys/key_inventory.tsv; see key_inventory.md.")
        return 1
    print(f"key inventory check passed: {pair_count} (builder, tag) pairs, all listed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
