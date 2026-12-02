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

      # Windows cross via llvm-mingw: the ucrt + clang/lld/libc++ cross set (the real llvm-mingw flavor).
      # TLS off and jemalloc off match the native Windows recipe — jemalloc off also avoids the target
      # `bash` (→ sigset_t) that the GCC-mingw path dragged in.
      pkgsWin = pkgs.pkgsCross.mingw-ucrt-x86_64-llvm;
      fdbWindows = mkFdb pkgsWin [
        "-DWITH_TLS=OFF"
        "-DUSE_JEMALLOC=OFF"
      ];
    in
    {
      packages.${system} = {
        default = fdb;
        foundationdb = fdb;
        foundationdb-windows = fdbWindows;

        # The client library, per platform — the dependency the VR-client/gateway session links.
        libfdb_c-linux = fdb.lib;
        libfdb_c-windows = fdbWindows.lib;
      };
    };
}
