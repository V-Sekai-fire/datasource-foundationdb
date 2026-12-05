#!/usr/bin/env python3
"""Copy the Flow runtime out of a built FDB tree and write lib/cmake/FdbRuntime/FdbRuntimeConfig.cmake.

Run in the build directory after ninja has built the contract target. ninja's commands for that target are the
contract: the include directories, defines and flags its source compiles with, and the archives and libraries it
links. Directories and archives in the source or build tree are copied under the prefix; store paths stay as they
are. A word in a command that this script does not know stops the export, so a change in FDB's flags cannot pass
unseen."""

import argparse
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys

HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".ipp", ".inl", ".inc", ".tcc", ".def"}
POSITIONAL_LINK_FLAGS = {
    "-Wl,--whole-archive",
    "-Wl,--no-whole-archive",
    "-Wl,--start-group",
    "-Wl,--end-group",
    "-Wl,-Bstatic",
    "-Wl,-Bdynamic",
    "-Wl,--as-needed",
    "-Wl,--no-as-needed",
}
LINK_OPTION_PREFIXES = ("-fsanitize", "-static-lib", "-pthread", "-fuse-ld=", "-rdynamic", "-no-pie", "-pie")
COMPILE_ONLY_PREFIXES = ("-D", "-W", "-g", "-O", "-std=", "-f", "-m")


def fail(message):
    sys.exit(f"export_runtime: {message}")


def ninja_targets():
    listing = subprocess.run(["ninja", "-t", "targets", "all"], check=True, capture_output=True, text=True).stdout
    targets = {}
    for line in listing.splitlines():
        path, _, rule = line.rpartition(": ")
        targets[path] = rule
    return targets


def ninja_command(output):
    lines = subprocess.run(
        ["ninja", "-t", "commands", "-s", output], check=True, capture_output=True, text=True
    ).stdout.splitlines()
    words = shlex.split(lines[-1])
    # CMake runs a link as ": && <link> && :".
    while words and words[0] in (":", "&&"):
        words.pop(0)
    if "&&" in words:
        words = words[: words.index("&&")]
    return words


def cache_value(cache_text, name):
    found = re.search(rf"^{re.escape(name)}:[A-Z]+=(.*)$", cache_text, re.MULTILINE)
    if not found:
        fail(f"{name} is not in CMakeCache.txt")
    return found.group(1)


def compiler_identity(build_dir):
    for path in sorted(build_dir.glob("CMakeFiles/*/CMakeCXXCompiler.cmake")):
        text = path.read_text()
        identity = re.search(r'set\(CMAKE_CXX_COMPILER_ID "([^"]+)"\)', text)
        version = re.search(r'set\(CMAKE_CXX_COMPILER_VERSION "([^"]+)"\)', text)
        if identity and version:
            return identity.group(1), version.group(1)
    fail("no CMakeCXXCompiler.cmake names the C++ compiler")


class Layout:
    """Where each path the commands name goes under the prefix, as text for the config file."""

    def __init__(self, source_dir, build_dir, store_dir, prefix):
        self.source_dir = source_dir
        self.build_dir = build_dir
        self.store_dir = store_dir
        self.prefix = prefix
        self.archive_names = set()

    def locate(self, word):
        path = pathlib.Path(os.path.normpath(self.build_dir / word))
        if path.is_relative_to(self.build_dir):
            return "build", path.relative_to(self.build_dir)
        if path.is_relative_to(self.source_dir):
            return "source", path.relative_to(self.source_dir)
        if path.is_relative_to(self.store_dir):
            return "store", path
        fail(f"{word} is in neither the source tree, the build tree nor the store")

    def include_directory(self, word):
        tree, path = self.locate(word)
        if tree == "store":
            return str(path)
        origin = (self.build_dir if tree == "build" else self.source_dir) / path
        destination = self.prefix / "include" / tree / path
        destination.mkdir(parents=True, exist_ok=True)
        for root, _, files in os.walk(origin):
            for name in files:
                if pathlib.Path(name).suffix in HEADER_SUFFIXES:
                    relative = pathlib.Path(root, name).relative_to(origin)
                    (destination / relative).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(pathlib.Path(root, name), destination / relative)
        return "${_fdb_runtime_prefix}/" + str(destination.relative_to(self.prefix))

    def library(self, word):
        tree, path = self.locate(word)
        if tree == "store":
            return str(path)
        if path.name in self.archive_names:
            fail(f"two archives are named {path.name}")
        self.archive_names.add(path.name)
        (self.prefix / "lib").mkdir(parents=True, exist_ok=True)
        shutil.copy2((self.build_dir if tree == "build" else self.source_dir) / path, self.prefix / "lib" / path.name)
        return "${_fdb_runtime_prefix}/lib/" + path.name


def split_compile(words, layout):
    include_directories, definitions, options = [], [], []
    remaining = iter(words[1:])
    for word in remaining:
        match word:
            case "-o" | "-MT" | "-MF":
                next(remaining)
            case "-MD" | "-c":
                pass
            case "-I" | "-isystem":
                include_directories.append(layout.include_directory(next(remaining)))
            case _ if word.startswith("-I"):
                include_directories.append(layout.include_directory(word[2:]))
            case _ if word.startswith("-DCOMPILATION_UNIT="):
                pass
            case _ if word.startswith("-D"):
                definitions.append(word[2:])
            case _ if word.startswith("-std="):
                options.append(f"$<$<COMPILE_LANGUAGE:CXX>:{word}>")
            case _ if word.startswith(("-W", "-g", "-O", "-fdiagnostics")):
                pass
            case _ if word.startswith("-"):
                options.append(word)
            case _ if word.endswith(".cpp"):
                pass
            case _:
                fail(f"unexpected word in the compile command: {word}")
    return include_directories, definitions, options


def split_link(words, layout):
    libraries, options = [], []
    remaining = iter(words[1:])
    for word in remaining:
        match word:
            case "-o":
                next(remaining)
            case _ if word.endswith(".o") or word.startswith("-Wl,--dependency-file="):
                pass
            case _ if word in POSITIONAL_LINK_FLAGS or word.startswith("-l"):
                libraries.append(word)
            case _ if word.endswith(".a") or re.search(r"\.so(\.[0-9.]+)?$", word):
                libraries.append(layout.library(word))
            case _ if word.startswith(LINK_OPTION_PREFIXES):
                options.append(word)
            case _ if word.startswith("-Wl,-rpath,"):
                for directory in word.removeprefix("-Wl,-rpath,").split(":"):
                    if layout.locate(directory)[0] != "store":
                        fail(f"the link sets a run path outside the store: {directory}")
                options.append(word)
            case _ if word.startswith("-Wl,"):
                options.append(word)
            case _ if word.startswith(COMPILE_ONLY_PREFIXES):
                pass
            case _:
                fail(f"unexpected word in the link command: {word}")
    return libraries, options


def cmake_list(items):
    for item in items:
        if ";" in item or '"' in item or "\\" in item:
            fail(f"cannot write {item} into a CMake list")
    return ";".join(items)


def main():
    arguments = argparse.ArgumentParser(description=__doc__)
    arguments.add_argument("--prefix", required=True, type=pathlib.Path)
    arguments.add_argument("--target", required=True)
    arguments.add_argument("--template", required=True, type=pathlib.Path)
    arguments.add_argument("--store-dir", default=os.environ.get("NIX_STORE", "/nix/store"), type=pathlib.Path)
    options = arguments.parse_args()

    build_dir = pathlib.Path.cwd()
    cache_text = (build_dir / "CMakeCache.txt").read_text()
    source_dir = pathlib.Path(cache_value(cache_text, "CMAKE_HOME_DIRECTORY"))
    layout = Layout(source_dir, build_dir, options.store_dir, options.prefix)

    targets = ninja_targets()
    objects = [path for path in targets if path.endswith(f"/{options.target}.dir/contract.cpp.o")]
    binaries = [path for path, rule in targets.items() if rule.startswith(f"CXX_EXECUTABLE_LINKER__{options.target}_")]
    if len(objects) != 1 or len(binaries) != 1:
        fail(f"expected one object and one program for {options.target}, found {objects} and {binaries}")

    include_directories, definitions, compile_options = split_compile(ninja_command(objects[0]), layout)
    # The archives include openssl's headers; a consumer without openssl in its environment still finds them.
    include_directories.append(cache_value(cache_text, "OPENSSL_INCLUDE_DIR"))
    libraries, link_options = split_link(ninja_command(binaries[0]), layout)
    compiler_id, compiler_version = compiler_identity(build_dir)

    replacements = {
        "@COMPILER_ID@": compiler_id,
        "@COMPILER_VERSION@": compiler_version,
        "@VERSION@": cache_value(cache_text, "CMAKE_PROJECT_VERSION"),
        "@INCLUDE_DIRECTORIES@": cmake_list(include_directories),
        "@COMPILE_DEFINITIONS@": cmake_list(definitions),
        "@COMPILE_OPTIONS@": cmake_list(compile_options),
        "@LINK_LIBRARIES@": cmake_list(libraries),
        "@LINK_OPTIONS@": cmake_list(link_options),
    }
    config = options.template.read_text()
    for placeholder, value in replacements.items():
        config = config.replace(placeholder, value)
    package_dir = options.prefix / "lib" / "cmake" / "FdbRuntime"
    package_dir.mkdir(parents=True, exist_ok=True)
    (package_dir / "FdbRuntimeConfig.cmake").write_text(config)

    license_dir = options.prefix / "share" / "doc" / "fdb-runtime"
    license_dir.mkdir(parents=True, exist_ok=True)
    for name in ("LICENSE", "ACKNOWLEDGEMENTS"):
        shutil.copy2(source_dir / name, license_dir / name)

    print(f"export_runtime: {len(include_directories)} include directories, {len(layout.archive_names)} archives")
    print(f"  compile definitions: {' '.join(definitions)}")
    print(f"  compile options: {' '.join(compile_options)}")
    print(f"  link: {' '.join(libraries)}")
    print(f"  link options: {' '.join(link_options)}")


if __name__ == "__main__":
    main()
