{
  description =
    "V-Sekai-fire/datasource-foundationdb — FoundationDB 8.0 fork (FlowRVStore/HidamaWt coroutine workloads + contrib/fz). Built from scratch: nixpkgs has no foundationdb_8, and 8.0 dropped the mono actor compiler (Flow actors are C++20 coroutines), so this is a plain gcc-16 derivation, not an overrideAttrs of nixpkgs' 7.3 foundationdb.";

  # Shared binary cache for the from-scratch fdbserver/libfdb_c derivations. The fork recompiles all
  # ~702 translation units (~40 min cold) on every branch or rebase; this cache lets a store path built
  # once (in CI or on any dev box) be pulled everywhere for the same derivation hash. The cache is a
  # plain Tigris S3 bucket that nix reads/writes natively over s3:// — no server, nothing to run or
  # shut down. This does NOT weaken the BUGGIFY determinism gate: nix content-addressing makes a cached
  # path byte-identical to a local build of the same derivation, and the gate re-runs the simulation on
  # that binary regardless. Bucket + credentials + signing: see contrib/nix-cache/README.md.
  nixConfig = {
    extra-substituters = [ "s3://hidama-fdb?endpoint=https://fly.storage.tigris.dev&region=auto" ];
    extra-trusted-public-keys = [ "hidama-fdb-1:lPmkB1MAG1+RejBB0EROli8vxyMd7cme4ZWP4Rtwh8o=" ];
  };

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

        cmakeFlags = [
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
    in
    {
      packages.${system} = {
        default = fdb;
        foundationdb = fdb;
        libfdb_c = fdb;
        fdbserver = fdbserverDrv;
      };
    };
}
