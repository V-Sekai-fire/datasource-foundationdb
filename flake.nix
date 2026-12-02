{
  description =
    "V-Sekai-fire/datasource-foundationdb — FoundationDB 8.0 fork (FlowRVStore/HidamaWt coroutine workloads + contrib/fz). Built from scratch: nixpkgs has no foundationdb_8, and 8.0 dropped the mono actor compiler (Flow actors are C++20 coroutines), so this is a plain gcc-16 derivation, not an overrideAttrs of nixpkgs' 7.3 foundationdb.";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};

      # 8.0's cmake fetches these three over the network (CompileBoost ExternalProject, GetFmt
      # FetchContent, GetMsgpack ExternalProject). A sandboxed build has no network, so each is pinned
      # as a fixed-output source and the cmake URL is rewritten to a local file:// path in postPatch.
      # boost is exactly nixpkgs' already-fetched boost_1_89_0 tarball (1.89.0 matches 8.0's pin).
      boostTar = pkgs.boost189.src;
      fmtTar = pkgs.fetchurl {
        url = "https://github.com/fmtlib/fmt/archive/11.1.4.tar.gz";
        hash = "sha256-rDZre0wunw3eY6WbP+te5Ztnl0sU7l3J6orXiqLB7h4=";
      };
      msgpackTar = pkgs.fetchurl {
        url = "https://github.com/msgpack/msgpack-c/releases/download/cpp-3.3.0/msgpack-3.3.0.tar.gz";
        hash = "sha256-bhFNEqXduMsR9mn4PzIkbkhKit3QzpPydJlvGUHB8Hs=";
      };
      # toml11 3.8.1 EXACT — nixpkgs' toml11 isn't that version, so 8.0's FDBComponents.cmake falls
      # back to a FetchContent download; pin it (sha256 is the cmake's own URL_HASH).
      toml11Tar = pkgs.fetchurl {
        url = "https://github.com/ToruNiina/toml11/archive/v3.8.1.tar.gz";
        sha256 = "6a3d20080ecca5ea42102c078d3415bef80920f6c4ea2258e87572876af77849";
      };

      # Shared by the hermetic derivation AND the `nix develop` shell so a shell-driven build
      # configures with byte-identical flags — same Release build, no -ffast-math/-ffp-contract=fast —
      # keeping a dev-built fdbserver determinism-equivalent to the `nix build` gate binary.
      fdbCmakeFlags = [
        "-DCMAKE_BUILD_TYPE=Release"
        "-DWITH_ROCKSDB=OFF" # avoids the rocksdb 11.1.2 ExternalProject; unused by libfdb_c
        "-DWITH_SWIFT=OFF"
        "-DBUILD_TESTING=OFF"
        "-DWITH_PYTHON_BINDING=OFF"
        "-DWITH_JAVA_BINDING=OFF"
        "-DWITH_GO_BINDING=OFF"
        "-DWITH_RUBY_BINDING=OFF"
        "-DWITH_TLS=ON"
        # nixpkgs splits openssl (dev=headers, out=libs); FindOpenSSL finds the version but not
        # libcrypto, so point it at both outputs explicitly.
        "-DOPENSSL_ROOT_DIR=${pkgs.openssl.dev}"
        "-DOPENSSL_INCLUDE_DIR=${pkgs.openssl.dev}/include"
        "-DOPENSSL_CRYPTO_LIBRARY=${pkgs.lib.getLib pkgs.openssl}/lib/libcrypto.so"
        "-DOPENSSL_SSL_LIBRARY=${pkgs.lib.getLib pkgs.openssl}/lib/libssl.so"
        "-Ddotnet_EXECUTABLE=${pkgs.dotnet-sdk_9}/bin/dotnet"
        # the bench/ dirs call find_package(benchmark); point it at nixpkgs gbenchmark so configure
        # doesn't git-clone google/benchmark (no network in the sandbox). The bench targets aren't in
        # libfdb_c's dep graph, so they configure but never build.
        "-Dbenchmark_ROOT=${pkgs.gbenchmark}"
      ];

      # The default nixos-unstable stdenv is already gcc 16.2.0, which has the -fcoroutines FindCoroutines
      # needs (clang 21 dropped the flag); no stdenv override required.
      fdb = pkgs.stdenv.mkDerivation {
        pname = "foundationdb-vsekai";
        version = "8.0.1";
        src = self;

        nativeBuildInputs = with pkgs; [
          cmake
          ninja
          pkg-config
          git # FDB stamps the build version via git at configure (required find_package(Git))
          which # boost's bootstrap.sh calls `which` to locate the compiler when building b2
          dotnet-sdk_9 # vexillographer (net9.0; its .csproj has no PackageReference, so dotnet builds offline)
          # jinja2/markupsafe: FDB's code generation. build/wheel/setuptools: so bindings/python's
          # `python -m build --version` probe succeeds and configure skips its network venv+pip path
          # (the wheel target itself is never built — only lib/libfdb_c.so is).
          (python3.withPackages (ps: [ ps.jinja2 ps.markupsafe ps.build ps.wheel ps.setuptools ]))
        ];
        # No boost/fmt/msgpack here on purpose: letting find_package fail routes each to the patched
        # local-tarball fetch, so versions match 8.0's exact pins (boost 1.89.0 / fmt 11.1.4 / msgpack 3.3.0).
        buildInputs = with pkgs; [ openssl lz4 zlib jemalloc ];

        # dotnet, offline + writable home (vexillographer runs during the build)
        DOTNET_CLI_TELEMETRY_OPTOUT = "1";
        DOTNET_NOLOGO = "1";
        DOTNET_SKIP_FIRST_TIME_EXPERIENCE = "1";

        postPatch = ''
          substituteInPlace cmake/CompileBoost.cmake \
            --replace-fail 'https://archives.boost.io/release/1.89.0/source/boost_1_89_0.tar.bz2' 'file://${boostTar}'
          substituteInPlace cmake/GetFmt.cmake \
            --replace-fail 'https://github.com/fmtlib/fmt/archive/11.1.4.tar.gz' 'file://${fmtTar}'
          substituteInPlace cmake/GetMsgpack.cmake \
            --replace-fail 'https://github.com/msgpack/msgpack-c/releases/download/cpp-3.3.0/msgpack-3.3.0.tar.gz' 'file://${msgpackTar}'
          substituteInPlace cmake/FDBComponents.cmake \
            --replace-fail 'https://github.com/ToruNiina/toml11/archive/v3.8.1.tar.gz' 'file://${toml11Tar}'
          # FDBComponents sets WITH_DOCUMENTATION ON unconditionally (plain set(), overrides -D), and its
          # CMake does a sphinx venv + pip install (network). Gate the subdir out; docs aren't built here.
          substituteInPlace CMakeLists.txt \
            --replace-fail 'if(WITH_DOCUMENTATION)' 'if(FALSE)'
          # boost's bootstrap calls ./tools/build/src/engine/build.sh, whose shebang is
          # `#!/usr/bin/env sh`; the nix sandbox has no /usr/bin/env, so the kernel reports "not found".
          # Add an ExternalProject PATCH_COMMAND that rewrites the extracted scripts' shebangs to /bin/sh.
          substituteInPlace cmake/CompileBoost.cmake \
            --replace-fail 'URL_HASH           ''${BOOST_SRC_SHA}' 'URL_HASH           ''${BOOST_SRC_SHA}
      PATCH_COMMAND      find . -name "*.sh" -exec sed -i "1s|/usr/bin/env sh|/bin/sh|" {} +'
        '';

        preConfigure = ''
          export HOME="$TMPDIR/home"; mkdir -p "$HOME"
          export DOTNET_CLI_HOME="$HOME"
        '';

        cmakeFlags = fdbCmakeFlags;

        # Client library first: the dependency the cube-sandbox / VR-client session links.
        ninjaFlags = [ "lib/libfdb_c.so" ];

        installPhase = ''
          runHook preInstall
          mkdir -p "$out/lib" "$out/include"
          cp lib/libfdb_c.so "$out/lib/"
          cp "$src/bindings/c/foundationdb/fdb_c.h" "$out/include/" 2>/dev/null || true
          cp fdbclient/include/fdbclient/fdb_c_options.g.h "$out/include/" 2>/dev/null || true
          runHook postInstall
        '';

        dontStrip = false;
      };

      # The simulation server: the same from-scratch 8.0 derivation, but built to the `fdbserver` binary
      # (which compiles the FlowRVStore/RelEngine/HidamaWt/fz workloads) so the BUGGIFY determinism gate
      # can run `fdbserver -r simulation -b on`. ROCKSDB stays off — simulation uses the memory/ssd
      # engines, not rocksdb — so this avoids the heavy rocksdb ExternalProject.
      fdbserverDrv = fdb.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdbserver";
        ninjaFlags = [ "fdbserver" ];
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          cp "$(find . -name fdbserver -type f -executable | head -1)" "$out/bin/fdbserver"
          runHook postInstall
        '';
      });
      # Fast incremental dev loop. Same toolchain and inputs as `fdb` (inputsFrom pulls in its
      # stdenv gcc-16, cmake/ninja/pkg-config/git/which/dotnet-sdk_9/python-with-jinja2, and
      # openssl/lz4/zlib/jemalloc with their NIX_CFLAGS_COMPILE), so a `ninja` build in the shell
      # sees the same -I/-L as the hermetic build — bare `ninja` otherwise fails on openssl/evp.h,
      # because the gcc-wrapper ignores /usr/include and only the shell's NIX_CFLAGS carries the -I.
      #
      # Split: this shell is for iteration; the determinism gate still uses `nix build .#fdbserver`
      # (hermetic, sandboxed, reproducible). Both share fdbCmakeFlags, so a dev binary is built with
      # identical flags (Release, no fast-math) and stays functionally equivalent.
      devShell = pkgs.mkShell {
        name = "fdb-dev";
        inputsFrom = [ fdb ];

        DOTNET_CLI_TELEMETRY_OPTOUT = "1";
        DOTNET_NOLOGO = "1";
        DOTNET_SKIP_FIRST_TIME_EXPERIENCE = "1";

        # The exact pins the hermetic build routes in via postPatch, as local store paths, so a dev
        # configure can be pointed at them for an offline/cache-free resolve (see `fdb-use-local-deps`
        # in the shellHook). Without it, cmake fetches the identical versions from the same URLs.
        BOOST_TARBALL = boostTar;
        FMT_TARBALL = fmtTar;
        MSGPACK_TARBALL = msgpackTar;
        TOML11_TARBALL = toml11Tar;

        # Same flags the derivation configures with, for the one-time `cmake` below.
        FDB_CMAKE_FLAGS = toString fdbCmakeFlags;

        shellHook = ''
          cat <<'LOOP'
          ── datasource-foundationdb nix dev shell ─────────────────────────────────────
          Incremental fdbserver loop (recompiles only changed TUs; ~seconds, not ~40 min):

            1. Configure ONCE into a persistent, gitignored build/ dir (outside the nix store):
                 cmake -G Ninja -B build -S . $FDB_CMAKE_FLAGS
            2. Build (repeat after each edit):
                 ninja -C build fdbserver
               libfdb_c instead:  ninja -C build lib/libfdb_c.so

          build/ persists across shells, branches and rebases, so only touched TUs rebuild.

          Dep sources: step 1 fetches boost/fmt/msgpack/toml11 (the exact pinned versions) over
          the network. For an offline/store-backed configure, run `fdb-use-local-deps` FIRST — it
          rewrites the 4 cmake URLs to the $*_TARBALL store paths (same as the hermetic postPatch;
          it edits tracked cmake files — revert with `git checkout cmake/ CMakeLists.txt`).

          This shell is for fast iteration. The BUGGIFY determinism gate still runs the hermetic
          build:  nix build .#fdbserver   (same flags, sandboxed, reproducible).
          ──────────────────────────────────────────────────────────────────────────────
          LOOP

          fdb-use-local-deps() {
            sed -i "s|https://archives.boost.io/release/1.89.0/source/boost_1_89_0.tar.bz2|file://$BOOST_TARBALL|" cmake/CompileBoost.cmake
            sed -i "s|https://github.com/fmtlib/fmt/archive/11.1.4.tar.gz|file://$FMT_TARBALL|" cmake/GetFmt.cmake
            sed -i "s|https://github.com/msgpack/msgpack-c/releases/download/cpp-3.3.0/msgpack-3.3.0.tar.gz|file://$MSGPACK_TARBALL|" cmake/GetMsgpack.cmake
            sed -i "s|https://github.com/ToruNiina/toml11/archive/v3.8.1.tar.gz|file://$TOML11_TARBALL|" cmake/FDBComponents.cmake
            echo "cmake dep URLs now point at the pinned store tarballs (reconfigure build/ to take effect)."
          }
        '';
      };
    in
    {
      packages.${system} = {
        default = fdb;
        foundationdb = fdb;
        libfdb_c = fdb;
        fdbserver = fdbserverDrv;
      };

      devShells.${system}.default = devShell;
    };
}
