#!/usr/bin/env python3
"""Copy a runtime out of a built FDB tree and write the CMake package that gives its compile and link contract.

Run in the build directory after ninja has built --link-output. ninja's commands are the contract: the include
directories, defines and flags that compile --compile-object, and the archives, libraries and linker flags that
link --link-output. Directories and archives in the source or build tree are copied under the prefix; store paths
stay as they are. With --main-archive the program's own objects go into that archive, which the package links
whole, as the program linked them; without it they are dropped. The package's link list names each library once:
first the archives the program links whole, then the others in a --start-group region (see arrange_libraries). A
word in a command that this script does not know stops the export, so a change in FDB's flags cannot pass unseen.
.#fdb-runtime and .#fdbserver-lib both export through it."""

import argparse
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys

HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".ipp", ".inl", ".inc", ".tcc", ".def"}
LINK_OPTION_PREFIXES = ("-fsanitize", "-static-lib", "-pthread", "-fuse-ld=", "-rdynamic", "-no-pie", "-pie")
COMPILE_ONLY_PREFIXES = ("-D", "-W", "-g", "-O", "-std=", "-f", "-m")
# CMake does not keep an imported target's link list as written. It moves and repeats each run of archives
# between two copies of a repeated archive, and it drops a repeated flag, so a --whole-archive bracket around one
# archive comes apart. The package therefore names every library once, in two regions whose flags appear once.
WHOLE_ARCHIVE = ("-Wl,--whole-archive", "-Wl,--no-whole-archive")
GROUP = ("-Wl,--start-group", "-Wl,--end-group")


def fail(message):
    sys.exit(f"export_runtime: {message}")


def ninja_command(output):
    lines = subprocess.run(
        ["ninja", "-t", "commands", "-s", output], check=True, capture_output=True, text=True
    ).stdout.splitlines()
    if not lines:
        fail(f"ninja has no command for {output}")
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
        self.archive_origins = {}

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
        if path == pathlib.Path("."):
            fail(f"the include directory {word} is the whole {tree} tree")
        origin = (self.build_dir if tree == "build" else self.source_dir) / path
        destination = self.prefix / "include" / tree / path
        destination.mkdir(parents=True, exist_ok=True)
        for root, _, files in os.walk(origin):
            for name in files:
                if pathlib.Path(name).suffix in HEADER_SUFFIXES:
                    relative = pathlib.Path(root, name).relative_to(origin)
                    (destination / relative).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(pathlib.Path(root, name), destination / relative)
        return "${_fdb_export_prefix}/" + str(destination.relative_to(self.prefix))

    def claim_archive_name(self, name, origin):
        if name in self.archive_origins:
            fail(f"two archives are named {name}: {self.archive_origins[name]} and {origin}")
        self.archive_origins[name] = origin
        (self.prefix / "lib").mkdir(parents=True, exist_ok=True)
        return self.prefix / "lib" / name

    def library(self, word):
        tree, path = self.locate(word)
        if tree == "store":
            return str(path)
        origin = (self.build_dir if tree == "build" else self.source_dir) / path
        # CMake names an archive again where the link order needs it again; it is copied once.
        if self.archive_origins.get(path.name) != origin:
            shutil.copy2(origin, self.claim_archive_name(path.name, origin))
        return "${_fdb_export_prefix}/lib/" + path.name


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
    """Libraries and the flags that bracket them keep the command's order; driver flags apply to the whole link."""
    objects, libraries, options = [], [], []
    remaining = iter(words[1:])
    for word in remaining:
        match word:
            case "-o":
                next(remaining)
            case _ if word.endswith(".o"):
                objects.append(word)
            case _ if word.startswith("-Wl,--dependency-file="):
                pass
            case _ if word.startswith("-Wl,-rpath,"):
                for directory in word.removeprefix("-Wl,-rpath,").split(":"):
                    if layout.locate(directory)[0] != "store":
                        fail(f"the link sets a run path outside the store: {directory}")
                options.append(word)
            case _ if word.startswith(("-Wl,", "-l")):
                libraries.append(word)
            case _ if word.endswith(".a") or re.search(r"\.so(\.[0-9.]+)?$", word):
                libraries.append(layout.library(word))
            case _ if word.startswith(LINK_OPTION_PREFIXES):
                options.append(word)
            case _ if word.startswith(COMPILE_ONLY_PREFIXES):
                pass
            case _:
                fail(f"unexpected word in the link command: {word}")
    return objects, libraries, options


def pack_objects(objects, name, layout):
    names = [pathlib.Path(word).name for word in objects]
    if not objects or len(set(names)) != len(names):
        fail(f"cannot pack {objects} into {name}")
    archive = layout.claim_archive_name(name, "the program's objects")
    paths = [str(pathlib.Path(os.path.normpath(layout.build_dir / word))) for word in objects]
    subprocess.run([os.environ.get("AR", "ar"), "qcs", str(archive)] + paths, check=True)
    return [WHOLE_ARCHIVE[0], "${_fdb_export_prefix}/lib/" + name, WHOLE_ARCHIVE[1]]


def cmake_list(items):
    for item in items:
        if ";" in item or '"' in item or "\\" in item:
            fail(f"cannot write {item} into a CMake list")
    return ";".join(items)


def arrange_libraries(items):
    """Each library once: the archives the link takes whole in one --whole-archive region, then every other library
    in the order the link first names it, in one --start-group region. ld searches the group's archives again until
    no symbol is left undefined, which does what the link's repeated archives did."""
    whole, rest, saved_states = [], [], []
    whole_now = False
    for item in items:
        match item:
            case "-Wl,--push-state,--whole-archive":
                saved_states.append(whole_now)
                whole_now = True
            case "-Wl,--pop-state":
                if not saved_states:
                    fail("the link pops a linker state that it never pushed")
                whole_now = saved_states.pop()
            case "-Wl,--whole-archive":
                whole_now = True
            case "-Wl,--no-whole-archive":
                whole_now = False
            case _ if item.startswith("-Wl,"):
                fail(f"unexpected linker flag among the libraries: {item}")
            case _ if whole_now:
                if not item.endswith(".a"):
                    fail(f"only an archive can link whole: {item}")
                if item not in whole:
                    whole.append(item)
            case _ if item not in rest:
                rest.append(item)
    if saved_states or whole_now:
        fail("the link leaves a --whole-archive region open")
    rest = [item for item in rest if item not in whole]
    arranged = []
    if whole:
        arranged += [WHOLE_ARCHIVE[0], *whole, WHOLE_ARCHIVE[1]]
    if rest:
        arranged += [GROUP[0], *rest, GROUP[1]]
    return arranged


def check_flags_unique(libraries):
    flags = [item for item in libraries if item.startswith("-") and not item.startswith("-l")]
    repeated = sorted({flag for flag in flags if flags.count(flag) > 1})
    if repeated:
        fail(f"CMake would drop the second of each repeated linker flag in the link list: {' '.join(repeated)}")


def main():
    arguments = argparse.ArgumentParser(description=__doc__)
    arguments.add_argument("--prefix", required=True, type=pathlib.Path)
    arguments.add_argument("--package", required=True, help="the find_package name, such as FdbRuntime")
    arguments.add_argument("--target-name", required=True, help="the IMPORTED target, such as fdb::client")
    arguments.add_argument("--compile-object", required=True, help="the ninja output whose compile is the contract")
    arguments.add_argument("--link-output", required=True, help="the ninja output whose link is the contract")
    arguments.add_argument("--main-archive", help="pack the program's own objects into this archive")
    arguments.add_argument("--template", required=True, type=pathlib.Path)
    arguments.add_argument("--store-dir", default=os.environ.get("NIX_STORE", "/nix/store"), type=pathlib.Path)
    options = arguments.parse_args()

    build_dir = pathlib.Path.cwd()
    cache_text = (build_dir / "CMakeCache.txt").read_text()
    source_dir = pathlib.Path(cache_value(cache_text, "CMAKE_HOME_DIRECTORY"))
    layout = Layout(source_dir, build_dir, options.store_dir, options.prefix)

    include_directories, definitions, compile_options = split_compile(ninja_command(options.compile_object), layout)
    # The archives include openssl's headers; a consumer without openssl in its environment still finds them.
    include_directories.append(cache_value(cache_text, "OPENSSL_INCLUDE_DIR"))
    objects, libraries, link_options = split_link(ninja_command(options.link_output), layout)
    if options.main_archive:
        libraries = pack_objects(objects, options.main_archive, layout) + libraries
    libraries = arrange_libraries(libraries)
    check_flags_unique(libraries)
    compiler_id, compiler_version = compiler_identity(build_dir)

    replacements = {
        "@PACKAGE@": options.package,
        "@TARGET@": options.target_name,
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
    package_dir = options.prefix / "lib" / "cmake" / options.package
    package_dir.mkdir(parents=True, exist_ok=True)
    (package_dir / f"{options.package}Config.cmake").write_text(config)

    license_dir = options.prefix / "share" / "doc" / options.package
    license_dir.mkdir(parents=True, exist_ok=True)
    for name in ("LICENSE", "ACKNOWLEDGEMENTS"):
        shutil.copy2(source_dir / name, license_dir / name)

    print(f"export_runtime: {len(include_directories)} include directories, {len(layout.archive_origins)} archives")
    print(f"  compile definitions: {' '.join(definitions)}")
    print(f"  compile options: {' '.join(compile_options)}")
    print(f"  link: {' '.join(libraries)}")
    print(f"  link options: {' '.join(link_options)}")


if __name__ == "__main__":
    main()
