{
  description =
    "V-Sekai-fire/datasource-foundationdb — FoundationDB 7.3.79 fork, cross-built for Linux, Windows (llvm-mingw) and macOS (osxcross) by overriding nixpkgs' foundationdb derivation.";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      lib = nixpkgs.lib;

      # msgpack-cxx propagates boost and defaults MSGPACK_USE_BOOST=ON, but FDB's only consumer (the
      # actor-lineage profiler) uses packer/sbuffer/unpack, which need no boost. Building it boostless
      # drops an entire boost from the cross closure — decisive for the mingw/darwin builds.
      boostlessMsgpack =
        set:
        set.msgpack-cxx.overrideAttrs (o: {
          propagatedBuildInputs = [ ];
          cmakeFlags = (o.cmakeFlags or [ ]) ++ [ "-DMSGPACK_USE_BOOST=OFF" ];
        });

      # One override of nixpkgs' foundationdb (mono actorcompiler, boost-1.78-EXACT relaxation, RocksDB
      # off, OpenSSL/zlib wiring, multi-output install), carrying only what the 7.3.79 fork needs, plus
      # per-set extra cmake flags. Applied to the native set (Linux) and to cross sets (Windows/macOS):
      # one Nix build produces every platform, retiring the native CI matrix.
      mkFdb =
        set: extraFlags:
        (set.foundationdb.override { msgpack-cxx = boostlessMsgpack set; }).overrideAttrs (old: {
          pname = "foundationdb-vsekai";
          version = "7.3.79";
          src = self;

          # Drop two nixpkgs patches cut against 7.3.68 (disable-flowbench — the fork already guards it;
          # the bindingtester fetchpatch 8d04c97a — already in 7.3.79); keep the other four.
          patches = builtins.filter (
            p:
            let
              s = builtins.toString p;
            in
            !(lib.hasInfix "disable-flowbench" s) && !(lib.hasInfix "8d04c97a" s)
          ) old.patches;

          # Accept nixpkgs' toml11 4.x (the fork's FDBComponents.cmake otherwise rejects >=4.0.0 and
          # ExternalProject-downloads v3.4.0, which the sandbox has no network for).
          postPatch = (old.postPatch or "") + ''
            substituteInPlace cmake/FDBComponents.cmake \
              --replace-fail 'VERSION_GREATER_EQUAL 4.0.0' 'VERSION_GREATER_EQUAL 99.0.0'
          '';

          cmakeFlags = (old.cmakeFlags or [ ]) ++ [ "-DWITH_FLOWBENCH=OFF" ] ++ extraFlags;

          # nixpkgs marks FDB broken/unsupported off linux+darwin; porting it to Windows is the point.
          meta = (old.meta or { }) // {
            platforms = (old.meta.platforms or [ ]) ++ [
              "x86_64-windows"
              "x86_64-darwin"
            ];
            broken = false;
            badPlatforms = [ ];
          };
        });

      fdb = mkFdb pkgs [ ];

      # The real mstorsjo/llvm-mingw toolchain (prebuilt). nixpkgs' own mingw-llvm cross can't compile
      # Windows resource (.rc) files — `llvm-windres` doesn't find `winver.h` and nixpkgs doesn't wrap
      # windres — so FDB's deps (openssl/zstd/libiconv/boost) fail there. This release ships a complete
      # ucrt sysroot + a working windres, and is what "use llvm-mingw" means. FDB cross-builds against it
      # directly via its cmake toolchain file.
      llvmMingw = pkgs.stdenv.mkDerivation {
        pname = "llvm-mingw";
        version = "20261117";
        src = pkgs.fetchurl {
          url = "https://github.com/mstorsjo/llvm-mingw/releases/download/20261117/llvm-mingw-20261117-ucrt-ubuntu-22.04-x86_64.tar.xz";
          sha256 = "00dp9fv2g32svracqxs7zc84nah5wnmwzl59v3ryk5gal94mm8g7";
        };
        nativeBuildInputs = [ pkgs.autoPatchelfHook ];
        buildInputs = [
          pkgs.stdenv.cc.cc.lib
          pkgs.zlib
          pkgs.zstd
          pkgs.ncurses
          pkgs.libxml2
        ];
        # The tools we use — clang/windres/dlltool/lld — are self-contained; the only unsatisfied deps
        # are old ABIs (libxml2.so.2, liblzma.so.5, …) wanted by unused binaries like lldb-server.
        autoPatchelfIgnoreMissingDeps = true;
        dontConfigure = true;
        dontBuild = true;
        installPhase = ''
          mkdir -p "$out"
          cp -a . "$out/"
        '';
      };
    in
    {
      packages.${system} = {
        default = fdb;
        foundationdb = fdb;

        # The mstorsjo llvm-mingw toolchain, exposed for validation and as the Windows FDB build's
        # toolchain. (The `foundationdb-windows` target is rebuilt on this toolchain next.)
        llvm-mingw = llvmMingw;

        # The client library, per platform — the dependency the VR-client/gateway session links.
        libfdb_c-linux = fdb.lib;
      };
    };
}
