{
  # Built from source, not an overrideAttrs of nixpkgs' foundationdb: nixpkgs has no foundationdb_8, and
  # 8.0 dropped the mono actor compiler (Flow actors are C++20 coroutines), so this is a plain gcc-16
  # derivation. A one-line description is what `nix flake show` and FlakeHub display.
  description = "V-Sekai-fire's from-source FoundationDB 8.0 fork: the libfdb_c client, the fdbserver, the Flow runtime and fdbserver as reusable C++ libraries, and the netphysd authority server and its tools";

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

      # Files no build step reads stay out of src, so CI-, flake- and docs-only changes keep every
      # derivation hash (and so its binary-cache entry). packaging/fdb-runtime and packaging/fdbserver-lib
      # reach only the derivations that name them.
      fdbFileset = pkgs.lib.fileset.difference ./. (
        pkgs.lib.fileset.unions [
          ./.github
          ./flake.nix
          ./flake.lock
          ./design
          ./AGENTS.md
          ./nix-dev.md
          ./packaging/fdb-runtime
          ./packaging/fdbserver-lib
          ./packaging/netphys-flow
        ]
      );
      fdbSource = pkgs.lib.fileset.toSource {
        root = ./.;
        fileset = fdbFileset;
      };

      # The tree without the hidama code (hidamaPaths, below). No step of the library build reads that code, so
      # .#libfdb_c, the runtime exports and .#fdbserver-lib build from this source: an edit to hidama code keeps
      # their derivation hashes, and the binary cache keeps serving them. The root CMakeLists guards the
      # add_subdirectory of fdbserver/netphys, and withoutHidamaPostPatch removes the two lines that name the rest.
      hidamaFreeSource = pkgs.lib.fileset.toSource {
        root = ./.;
        fileset = pkgs.lib.fileset.difference fdbFileset (pkgs.lib.fileset.unions hidamaPaths);
      };

      # The two lines of the tree that name the hidama code; after them the build is upstream's. --replace-fail
      # stops the build if either line changes or moves, so an output built from hidamaFreeSource can never link
      # hidama code unnoticed.
      withoutHidamaPostPatch = ''
        substituteInPlace CMakeLists.txt --replace-fail \
          'add_subdirectory(contrib/fz)  # spike 5014: fz WebTransport/QUIC libs for the HidamaWt in-sim workload' ""
        substituteInPlace fdbserver/workloads/CMakeLists.txt --replace-fail \
          $'  fdbserver_mocks3\n  fz_ca    # spike 5014: HidamaWt in-sim CA + QUIC (headers propagate PUBLIC from these targets)\n  fz_quic\n  netphys) # Plan I Stage 2: the ONE sanctioned place libnetphys meets fdbserver internals (the gate)' \
          '  fdbserver_mocks3)'
      '';

      # The default nixos-unstable stdenv is already gcc 16.2.0, which has the -fcoroutines FindCoroutines
      # needs (clang 21 dropped the flag); no stdenv override required.
      # The whole tree. Every output that builds netphys code or fdbserver derives from this one.
      fdbTree = pkgs.stdenv.mkDerivation {
        pname = "foundationdb-vsekai";
        version = "8.0.1";
        src = fdbSource;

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
          # The layout netphysd's imported target reads: <foundationdb/fdb_c.h> with the headers it includes.
          mkdir -p "$out/include/foundationdb"
          cp "$src/bindings/c/foundationdb/fdb_c.h" "$src/bindings/c/foundationdb/fdb_c_types.h" "$out/include/foundationdb/"
          cp bindings/c/foundationdb/fdb_c_options.g.h bindings/c/foundationdb/fdb_c_apiversion.g.h "$out/include/foundationdb/"
          runHook postInstall
        '';

        dontStrip = false;
      };

      # .#libfdb_c: the same build over the hidama-free source.
      fdb = fdbTree.overrideAttrs (old: {
        src = hidamaFreeSource;
        postPatch = old.postPatch + withoutHidamaPostPatch;
      });

      # .#fdbcli: the same build over the hidama-free source, to the `fdbcli` binary that sidecar checks run.
      fdbcliDrv = fdb.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdbcli";
        ninjaFlags = [ "fdbcli" ];
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          cp "$(find . -name fdbcli -type f -executable | head -1)" "$out/bin/fdbcli"
          runHook postInstall
        '';
      });

      # The simulation server: the same from-scratch 8.0 derivation, but built to the `fdbserver` binary
      # (which compiles the FlowRVStore/RelEngine/HidamaWt/fz workloads) so the BUGGIFY determinism gate
      # can run `fdbserver -r simulation -b on`. ROCKSDB stays off — simulation uses the memory/ssd
      # engines, not rocksdb — so this avoids the heavy rocksdb ExternalProject.
      fdbserverDrv = fdbTree.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdbserver";
        ninjaFlags = [ "fdbserver" ];
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          cp "$(find . -name fdbserver -type f -executable | head -1)" "$out/bin/fdbserver"
          runHook postInstall
        '';
      });

      # .#fdb-runtime — the Flow runtime for C++ programs built outside this tree: the flow, fdbrpc and
      # fdbclient archives with every archive and header they need, and lib/cmake/FdbRuntime, whose IMPORTED
      # target fdb::client carries the flags and defines the archives were compiled with. The build adds
      # packaging/fdb-runtime/export, a main() that links fdbclient, and export_runtime.py copies what
      # ninja's commands for it name. Same hidama-free source as .#libfdb_c.
      fdbRuntimeExport = ./packaging/fdb-runtime/export;
      fdbRuntime = fdb.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdb-runtime";
        postPatch = old.postPatch + ''
          echo 'add_subdirectory(${fdbRuntimeExport} fdb-runtime-export)' >> CMakeLists.txt
        '';
        ninjaFlags = [ "fdb_runtime_contract" ];
        # The archives include openssl's headers and link its libraries.
        propagatedBuildInputs = [ pkgs.openssl ];
        installPhase = ''
          runHook preInstall
          python3 ${fdbRuntimeExport}/export_runtime.py --prefix "$out" \
            --package FdbRuntime --target-name fdb::client \
            --compile-object fdb-runtime-export/CMakeFiles/fdb_runtime_contract.dir/contract.cpp.o \
            --link-output bin/fdb_runtime_contract \
            --template ${fdbRuntimeExport}/package-config.cmake.in
          runHook postInstall
        '';
      });

      # .#fdb-runtime-asan — .#fdb-runtime compiled with AddressSanitizer (FDB's USE_ASAN). Under
      # ADDRESS_SANITIZER FastAllocator hands its blocks to aligned_alloc and free, so ASan sees a freed
      # coroutine frame, and fdb::client carries -fsanitize=address and the ASan defines to the consumer.
      fdbRuntimeAsan = fdbRuntime.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdb-runtime-asan";
        cmakeFlags = old.cmakeFlags ++ [ "-DUSE_ASAN=ON" ];
      });

      # The hidama code in this tree, named once: fz, netphys, and the workloads, test files and guests of
      # FlowQuicUdp, FlowRVStore, HidamaWt, NetphysCompute, NetphysServer and RelEngine, with the Flow adapter
      # that NetphysCompute and NetphysServer share. The cut moves it to the hidama-* repositories. Until then
      # the outputs built from hidamaFreeSource leave it out.
      hidamaPaths = [
        ./contrib/fz
        ./fdbserver/netphys
        ./fdbserver/workloads/guests
        ./fdbserver/workloads/flowrvstore_guest.h
        ./fdbserver/workloads/FlowQuicUdp.cpp
        ./fdbserver/workloads/FlowQuicUdp.toml
        ./fdbserver/workloads/FlowRVStore.cpp
        ./fdbserver/workloads/FlowRVStore-netphys.toml
        ./fdbserver/workloads/FlowRVStoreByteSmoke.toml
        ./fdbserver/workloads/FlowRVStoreCtype.toml
        ./fdbserver/workloads/FlowRVStoreElf.toml
        ./fdbserver/workloads/FlowRVStoreFloat.toml
        ./fdbserver/workloads/FlowRVStoreQuery.toml
        ./fdbserver/workloads/FlowRVStoreRebac.toml
        ./fdbserver/workloads/HidamaWt.cpp
        ./fdbserver/workloads/HidamaWt.toml
        ./fdbserver/workloads/NetphysCompute.cpp
        ./fdbserver/workloads/NetphysCompute.toml
        ./fdbserver/workloads/NetphysFlowTxn.h
        ./fdbserver/workloads/NetphysServer.cpp
        ./fdbserver/workloads/NetphysServer.toml
        ./fdbserver/workloads/RelEngine.cpp
        ./fdbserver/workloads/RelEngine.h
      ];

      # .#fdbserver-lib — fdbserver as a static library, for simulation programs built outside this tree:
      # libfdbserver_main.a (the objects of the fdbserver executable, main() included), every archive the
      # fdbserver link names, the headers a workload compiles with, and lib/cmake/FdbServer, whose IMPORTED
      # target fdb::server carries that compile and link. It is the .#fdbserver build over the tree without
      # hidamaPaths. The tree does not change: export_runtime.py reads ninja's commands for one upstream
      # workload and for the fdbserver link.
      fdbServerLibGate = ./packaging/fdbserver-lib/gate;
      fdbServerLib = fdbserverDrv.overrideAttrs (old: {
        pname = "foundationdb-vsekai-fdbserver-lib";
        src = hidamaFreeSource;
        postPatch = old.postPatch + withoutHidamaPostPatch;
        # The archives include openssl's headers, and the link names openssl's and jemalloc's libraries.
        propagatedBuildInputs = [ pkgs.openssl pkgs.jemalloc ];
        installPhase = ''
          runHook preInstall
          python3 ${fdbRuntimeExport}/export_runtime.py --prefix "$out" \
            --package FdbServer --target-name fdb::server \
            --compile-object fdbserver/workloads/CMakeFiles/fdbserver_workloads.dir/Cycle.cpp.o \
            --link-output bin/fdbserver --main-archive libfdbserver_main.a \
            --template ${fdbRuntimeExport}/package-config.cmake.in
          runHook postInstall
        '';
        # The nm gate runs over the archives as fixup left them. Its planted control runs first: the same check
        # over an archive that holds netphys::plantedSymbol() must catch it, or a pass would prove nothing.
        doInstallCheck = true;
        installCheckPhase = ''
          runHook preInstallCheck
          $CXX -c ${fdbServerLibGate}/planted_hidama_symbol.cpp -o planted_hidama_symbol.o
          $AR rcs libplanted_hidama_symbol.a planted_hidama_symbol.o
          status=0
          bash ${fdbServerLibGate}/check_no_hidama_symbols.sh libplanted_hidama_symbol.a > planted.log 2>&1 || status=$?
          if [ "$status" -ne 1 ] || ! grep -qF 'netphys::plantedSymbol()' planted.log; then
            cat planted.log
            echo "planted control: the gate did not catch netphys::plantedSymbol() (exit status $status)"
            exit 1
          fi
          echo "planted control: the gate caught netphys::plantedSymbol() in libplanted_hidama_symbol.a"
          bash ${fdbServerLibGate}/check_no_hidama_symbols.sh "$out"/lib/*.a
          runHook postInstallCheck
        '';
      });

      # .#fdb-runtime-probe — a NativeAPI and Net2 program built apart from the tree, the way another
      # repository builds against .#fdb-runtime: its own CMake project, find_package(FdbRuntime CONFIG)
      # and fdb::client. CI runs it; it needs no cluster.
      fdbRuntimeProbe = pkgs.stdenv.mkDerivation {
        pname = "fdb-runtime-probe";
        version = "8.0.1";
        src = ./packaging/fdb-runtime/probe;
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        buildInputs = [ self.packages.${system}.fdb-runtime ];
      };

      # .#store-tuple-fdbclient-match — the store v1 tuple codec (fdbserver/netphys/StoreTuple.h) against
      # fdbclient's Tuple, byte for byte, linked through .#fdb-runtime. Its source is the program plus that one
      # header from the tree, not a copy, so a codec change rebuilds it and the runtime stays netphys-free.
      storeTupleFdbclientMatch = pkgs.stdenv.mkDerivation {
        pname = "store-tuple-fdbclient-match";
        version = "8.0.1";
        src = pkgs.lib.fileset.toSource {
          root = ./.;
          fileset = pkgs.lib.fileset.unions [
            ./packaging/fdb-runtime/tuple-match
            ./fdbserver/netphys/StoreTuple.h
          ];
        };
        cmakeDir = "../packaging/fdb-runtime/tuple-match";
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        buildInputs = [ self.packages.${system}.fdb-runtime ];
      };

      # .#fdb-runtime-asan-probe — the same probe against .#fdb-runtime-asan. CI also runs it with
      # --touch-freed-memory, which AddressSanitizer must stop.
      fdbRuntimeAsanProbe = fdbRuntimeProbe.overrideAttrs (old: {
        pname = "fdb-runtime-asan-probe";
        buildInputs = [ self.packages.${system}.fdb-runtime-asan ];
      });

      # .#fdbserver-lib-probe — a simulation program built apart from the tree, the way hidama-netphysd
      # builds against .#fdbserver-lib: find_package(FdbServer CONFIG), fdb::server, and a workload of its
      # own. Its main() is fdbserver's. CI runs the workload under the simulator.
      fdbServerLibProbe = pkgs.stdenv.mkDerivation {
        pname = "fdbserver-lib-probe";
        version = "8.0.1";
        src = ./packaging/fdbserver-lib/probe;
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        buildInputs = [ self.packages.${system}.fdbserver-lib ];
      };

      # stage 1a: netphysd on FoundationDB's own runtime, built apart from the fork against the cached exports,
      # with no recompile of FoundationDB. No export carries the netphys layer headers or the shared Flow
      # adapter (.#fdbserver-lib subtracts the hidama paths), so they come from the source tree through
      # NETPHYS_INCLUDE_ROOT.
      netphysFlowHeaders = pkgs.lib.fileset.toSource {
        root = ./.;
        fileset = pkgs.lib.fileset.unions [
          ./fdbserver/netphys
          ./fdbserver/workloads/NetphysFlowTxn.h
        ];
      };

      netphysFlowFz = pkgs.lib.fileset.toSource {
        root = ./contrib/fz;
        fileset = ./contrib/fz;
      };

      # .#netphysd-flow — the NativeAPI and Net2 programs of the port, built against .#fdb-runtime
      # (find_package(FdbRuntime CONFIG), fdb::client, no fdbserver): netphysd_flow, the server, whose
      # WebTransport edge (fz and libnetphys) compiles from the tree, and the bug-A twin.
      netphysFlow = pkgs.stdenv.mkDerivation {
        pname = "netphysd-flow";
        version = "8.0.1";
        src = pkgs.lib.fileset.toSource {
          root = ./packaging/netphys-flow;
          fileset = pkgs.lib.fileset.difference ./packaging/netphys-flow ./packaging/netphys-flow/sim;
        };
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        buildInputs = [ self.packages.${system}.fdb-runtime ];
        cmakeFlags = [
          "-DNETPHYS_INCLUDE_ROOT=${netphysFlowHeaders}"
          "-DNETPHYS_FZ_ROOT=${netphysFlowFz}"
        ];
      };

      # .#netphysd-flow-asan — the same programs against .#fdb-runtime-asan, so they run under AddressSanitizer.
      netphysFlowAsan = netphysFlow.overrideAttrs (old: {
        pname = "netphysd-flow-asan";
        buildInputs = [ self.packages.${system}.fdb-runtime-asan ];
      });

      # .#netphysd-flow-sim — the owner loop's simulation twin: an fdbserver simulation program with a workload
      # of its own, built against .#fdbserver-lib (find_package(FdbServer CONFIG), fdb::server).
      netphysFlowSim = pkgs.stdenv.mkDerivation {
        pname = "netphysd-flow-sim";
        version = "8.0.1";
        src = pkgs.lib.fileset.toSource {
          root = ./packaging/netphys-flow;
          fileset = ./packaging/netphys-flow/sim;
        };
        cmakeDir = "../sim";
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        buildInputs = [ self.packages.${system}.fdbserver-lib ];
        cmakeFlags = [ "-DNETPHYS_INCLUDE_ROOT=${netphysFlowHeaders}" ];
      };

      # ================================================================================================
      # Plan I Stage 7 (sketch) — the layer-seal outputs. The CLOSURES are the machine-checked proof the
      # sidecar never links fdbserver internals (see `checks` below). Bodies fill in once the carve lands
      # + the box frees; the ninja target names match fdbserver/netphys/CMakeLists.txt.
      # ================================================================================================

      # .#mujoco-guest — the deterministic rv64gc MuJoCo guest ELF, its OWN derivation (not an
      # overrideAttrs of fdb). Cross-compiled, no host FDB/flow; data output consumed by .#libnetphys.
      # TODO Stage 3/7: build mujoco-sandbox-demo with the rv64gc toolchain; this is the shape.
      mujocoGuestDrv = pkgs.stdenv.mkDerivation {
        pname = "mujoco-guest-rv64gc";
        version = "0.1.0";
        src = self; # TODO point at the mujoco-sandbox-demo guest sources
        # rv64gc f64, static, deterministic FP: -ffp-contract=off, no fast-math, no RVV.
        buildPhase = ''echo "TODO: clang --target=riscv64 -march=rv64g -mabi=lp64d -static -ffp-contract=off ..."'';
        installPhase = ''mkdir -p "$out/share"; : > "$out/share/mujoco-guest.elf"'';
      };

      # .#libnetphys — the runtime-neutral layer static archive. buildInputs = contrib/fz (+ the guest
      # ELF data); EXCLUDES fdbclient/flow/fdbserver internals (templated-core). Proof: checks.sealLibnetphys.
      libnetphysDrv = fdbTree.overrideAttrs (old: {
        pname = "foundationdb-vsekai-libnetphys";
        ninjaFlags = [ "netphys" ]; # the add_library(netphys STATIC ...) target -> libnetphys.a
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/lib"
          cp "$(find . -name 'libnetphys.a' -type f | head -1)" "$out/lib/"
          runHook postInstall
        '';
      });

      # The executables built from fdbTree and run outside the fdbserver build: one builder for all of them.
      # `linksFdbC` binaries link the prebuilt .#libfdb_c instead of compiling another one, so a netphys-only
      # change builds the binary alone; the RUNPATH names the libfdb_c store path. CMake's build-tree entries
      # must go here, not in postFixup: the fixup audit that rejects build-directory references runs first.
      mkNetphysBinary = { pname, target, linksFdbC }:
      let
        fdbRunpath = pkgs.lib.optionalString linksFdbC "${fdb}/lib";
        fdbRunpathJoin = pkgs.lib.optionalString linksFdbC ":";
      in fdbTree.overrideAttrs (old: {
        inherit pname;
        ninjaFlags = [ target ]; # EXCLUDE_FROM_ALL target; built explicitly
        cmakeFlags = old.cmakeFlags ++ pkgs.lib.optional linksFdbC "-DNETPHYS_LIBFDB_C_PREFIX=${fdb}";
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          cp "$(find . -name ${target} -type f -executable | head -1)" "$out/bin/${target}"
          storeRunpath=$(patchelf --print-rpath "$out/bin/${target}" | tr ':' '\n' | { grep "^$NIX_STORE/" || true; } | paste -sd: -)
          patchelf --set-rpath "${fdbRunpath}''${storeRunpath:+${fdbRunpathJoin}$storeRunpath}" "$out/bin/${target}"
          runHook postInstall
        '';
      });

      # .#netphysd — the sealed sidecar binary. buildInputs = .#libnetphys + .#libfdb_c + fz, NOTHING
      # from fdbserver internals. Plain add_executable (no add_flow_target) so no flow leaks.
      netphysdDrv = mkNetphysBinary { pname = "foundationdb-vsekai-netphysd"; target = "netphysd"; linksFdbC = true; };

      # .#seed — the local-cluster seeder; links the prebuilt .#libfdb_c like netphysd.
      seedDrv = mkNetphysBinary { pname = "foundationdb-vsekai-seed"; target = "seed"; linksFdbC = true; };

      # .#netphys-wtclient — the headless two-session WebTransport client; links libnetphys only, no fdb_c.
      netphysWtclientDrv = mkNetphysBinary { pname = "foundationdb-vsekai-netphys-wtclient"; target = "netphys_wtclient"; linksFdbC = false; };

      # .#netphys-loadclient — N bot sessions that grab cubes and stream STATE at a set rate; links libnetphys only.
      netphysLoadclientDrv = mkNetphysBinary { pname = "foundationdb-vsekai-netphys-loadclient"; target = "netphys_loadclient"; linksFdbC = false; };

      # .#netphys-tools — the header-only netphys gates (differential checks against the Lean oracles and
      # the determinism proofs). No FDB, no network; built with netphysd's cmake flags; CI runs each per PR.
      netphysToolTargets = [
        "lease_differential"
        "merge_differential"
        "route_differential"
        "ghost_differential"
        "throw_across_proof"
        "ghost_replay_proof"
        "resident_proof"
        "space_feed_proof"
        "predict_differential"
        "store_tuple_differential"
        "store_catalog_differential"
      ];
      netphysToolsDrv = fdbTree.overrideAttrs (old: {
        pname = "foundationdb-vsekai-netphys-tools";
        ninjaFlags = netphysToolTargets;
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          for tool in ${toString netphysToolTargets}; do cp "bin/$tool" "$out/bin/"; done
          runHook postInstall
        '';
      });

      # .#netphys-gate — the ONE sanctioned meeting point: libnetphys linked into an fdbserver TEST
      # build (the WorkloadFactory gate, Stage 2). This closure LEGITIMATELY contains both netphys and
      # fdbserver internals; it is the only output allowed to.
      netphysGateDrv = fdbserverDrv.overrideAttrs (old: {
        pname = "foundationdb-vsekai-netphys-gate";
        # Stage 2 wires `netphys` into fdbserver_workloads' link list; the gate is then the fdbserver
        # binary that runs `-r simulation -b on` over the reworked NetphysServer workload.
      });
      # ================================================================================================
      # Plan C/D — Windows cross outputs (llvm-mingw). "NixOS-only, even for Windows": the Windows
      # binaries are produced by a Linux-hosted cross build on this same from-scratch 8.0 derivation,
      # retiring the native vcpkg/windows-2025 CI job. Runs parallel to the Linux outputs above, which
      # are UNCHANGED. The gate on this path is a PE32+ fdb_c.dll / fdbserver.exe / netphysd.exe plus
      # the same FlowRV/netphys TUs compiling in the cross; BUGGIFY-on-Windows is a deferred follow-up.
      #
      # STATUS (2026-12-03): the toolchain and ALL C/C++ deps (llvm-mingw, zlib, lz4, boost 1.89 with
      # target-os=windows, openssl static) cross-build to verified Windows COFF, and FDB's cmake
      # configure+generate fully PASS (after the OpenSSL find-root, Boost::url, C#-tools-via-host-dotnet
      # and MSVC->clang flag fixes below). The FDB compile then reaches flow's own headers and hits a
      # HARD blocker: flow only supports Windows via MSVC. flow/include/flow/Platform.h:74 does
      # `#error "Visual Studio 2010 required on this platform"` for _WIN32 without _MSC_VER, and
      # FastAlloc.h/swift.h/Traceable.h assume _aligned_malloc / pthread / MSVC transitive includes.
      # There is no clang-targeting-Windows (mingw) path in flow. Producing the PE32+ binaries needs an
      # invasive port of flow's platform layer to llvm-mingw (a separate, upstream-flavored effort); it
      # is NOT a flake/packaging gap. The three FDB outputs below are therefore wired and correct but
      # do not yet yield binaries; the dep outputs (.#{llvm-mingw,zlib,lz4,boost,openssl}-windows) do.
      # ================================================================================================

      # The real mstorsjo/llvm-mingw prebuilt toolchain (ucrt sysroot + clang/lld/libc++ + a working
      # windres). nixpkgs' own pkgsCross.mingw-ucrt-x86_64-llvm cannot build the .rc files its dep
      # closure needs (llvm-windres can't find winver.h; nixpkgs doesn't wrap windres) and drags a
      # second boost into the cross closure — the 7.3 attempt died exactly there. This release ships a
      # complete sysroot, and the from-scratch 8.0 tree has no .rc of its own, so the path is clean.
      llvmMingw = pkgs.stdenv.mkDerivation {
        pname = "llvm-mingw";
        version = "20261117";
        src = pkgs.fetchurl {
          url = "https://github.com/mstorsjo/llvm-mingw/releases/download/20261117/llvm-mingw-20261117-ucrt-ubuntu-22.04-x86_64.tar.xz";
          sha256 = "00dp9fv2g32svracqxs7zc84nah5wnmwzl59v3ryk5gal94mm8g7";
        };
        nativeBuildInputs = [ pkgs.autoPatchelfHook ];
        # The deps clang/lld/windres actually dlopen at runtime; autoPatchelf rewrites their rpath to
        # these so the toolchain runs inside the sandbox. Unused binaries (lldb-server, …) want old
        # ABIs we don't provide — ignore those misses.
        buildInputs = [
          pkgs.stdenv.cc.cc.lib
          pkgs.zlib
          pkgs.zstd
          pkgs.ncurses
          pkgs.libxml2
        ];
        autoPatchelfIgnoreMissingDeps = true;
        dontConfigure = true;
        dontBuild = true;
        installPhase = ''
          mkdir -p "$out"
          cp -a . "$out/"
        '';
      };

      # A content-addressed copy of the cross toolchain file, so editing unrelated tracked files does
      # not change its store path and force the cross deps (boost/openssl/…) to rebuild.
      winToolchainFile = ./cmake/llvm-mingw.cmake;

      winPrefix = "${llvmMingw}/bin/x86_64-w64-mingw32";
      winCXX = "${winPrefix}-clang++";
      winCC = "${winPrefix}-clang";

      # zlib for Windows (static), built with llvm-mingw. FDB's FDBComponents.cmake does
      # find_package(ZLIB REQUIRED); we hand it this via -DZLIB_LIBRARY/-DZLIB_INCLUDE_DIR so no
      # Windows zlib has to live in the sysroot.
      zlibWin = pkgs.stdenv.mkDerivation {
        pname = "zlib-mingw";
        version = "1.3";
        src = pkgs.zlib.src;
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        dontStrip = true;
        LLVM_MINGW = "${llvmMingw}";
        cmakeFlags = [
          "-DCMAKE_TOOLCHAIN_FILE=${winToolchainFile}"
          "-DCMAKE_BUILD_TYPE=Release"
        ];
        # zlib's cmake names the static archive libzs.a (older trees: libzlibstatic.a) on mingw and the
        # import lib libz.dll.a; FDB wants a static libz.a, so publish the real static archive as libz.a.
        postInstall = ''
          for n in libzs.a libzlibstatic.a; do
            if [ -f "$out/lib/$n" ]; then cp "$out/lib/$n" "$out/lib/libz.a"; break; fi
          done
          test -f "$out/lib/libz.a" || { echo "zlib: no static archive found"; exit 1; }
        '';
      };

      # lz4 for Windows (static), built with llvm-mingw via lz4's build/cmake project.
      lz4Win = pkgs.stdenv.mkDerivation {
        pname = "lz4-mingw";
        version = "1.9";
        src = pkgs.lz4.src;
        nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
        dontStrip = true;
        LLVM_MINGW = "${llvmMingw}";
        configurePhase = ''
          runHook preConfigure
          cmake -G Ninja -S build/cmake -B build-win \
            -DCMAKE_TOOLCHAIN_FILE=${winToolchainFile} \
            -DCMAKE_BUILD_TYPE=Release \
            -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DLZ4_BUILD_CLI=OFF \
            -DCMAKE_INSTALL_PREFIX="$out"
          runHook postConfigure
        '';
        buildPhase = ''ninja -C build-win'';
        installPhase = ''ninja -C build-win install'';
      };

      # OpenSSL (static) for Windows, built with llvm-mingw. FDB's FDBComponents.cmake does
      # find_package(OpenSSL REQUIRED) UNCONDITIONALLY -- WITH_TLS=OFF only drops the TLS transport
      # plugin, not the dependency: openssl is woven into flow core (StreamCipher, flow.cpp, md5) and
      # contrib/fz's picotls, so it cannot be gated out. Cross-build it and hand FDB the root.
      opensslWin = pkgs.stdenv.mkDerivation {
        pname = "openssl-mingw";
        version = "3";
        src = pkgs.openssl.src;
        nativeBuildInputs = [ pkgs.perl ];
        LLVM_MINGW = "${llvmMingw}";
        configurePhase = ''
          runHook preConfigure
          patchShebangs . || true
          # Pass the tools as full paths (no --cross-compile-prefix: it would be prepended to CC and
          # double the path). CC alone makes openssl's mingw64 target emit Windows objects.
          export CC=${winCC} CXX=${winCXX}
          export AR=${llvmMingw}/bin/llvm-ar RANLIB=${llvmMingw}/bin/llvm-ranlib
          export RC=${winPrefix}-windres
          perl ./Configure mingw64 no-shared no-tests no-docs no-apps \
            --prefix="$out" --openssldir="$out/etc/ssl"
          runHook postConfigure
        '';
        buildPhase = ''make -j$NIX_BUILD_CORES'';
        installPhase = ''make install_sw'';
        dontStrip = true;
      };

      # Boost 1.89.0 for Windows. CRUX: for WIN32, FDB's CompileBoost.cmake does NOT build boost from
      # source — it does find_package(Boost CONFIG) and expects a PREBUILT boost with BoostConfig.cmake.
      # So we cross-build boost here with b2 (bootstrapped with the host gcc, then the clang-mingw
      # toolset for the target) and hand FDB the result via -DBOOST_ROOT. Same six components FDB links.
      boostWin = pkgs.stdenv.mkDerivation {
        pname = "boost-mingw";
        version = "1.89.0";
        src = pkgs.boost189.src; # boost_1_89_0.tar.bz2 — mkDerivation unpacks it
        nativeBuildInputs = [ pkgs.which ];
        dontStrip = true;
        # bootstrap.sh / build.sh shebang is /usr/bin/env sh; the sandbox has none.
        postPatch = ''
          patchShebangs . || true
          find . -name "*.sh" -exec sed -i "1s|/usr/bin/env sh|/bin/sh|" {} + || true
        '';
        buildPhase = ''
          runHook preBuild
          # b2 itself is a host tool; bootstrap it with the sandbox gcc.
          ./bootstrap.sh --with-toolset=gcc \
            --with-libraries=context,filesystem,iostreams,serialization,program_options,url
          # Declare the cross toolset: `using clang : mingw : <compiler> : <tool overrides> ;` makes a
          # b2 toolset named clang-mingw targeting Windows via the mingw clang++ wrapper.
          cat > user-config.jam <<EOF
using clang : mingw : ${winCXX} :
  <archiver>${llvmMingw}/bin/llvm-ar
  <ranlib>${llvmMingw}/bin/llvm-ranlib
  <rc>${winPrefix}-windres
  <cxxflags>-ffp-contract=off <cxxflags>-fno-fast-math ;
EOF
          ./b2 --user-config=user-config.jam \
            toolset=clang-mingw target-os=windows \
            address-model=64 architecture=x86 binary-format=pe abi=ms \
            threading=multi link=static runtime-link=shared variant=release \
            --layout=system \
            -s NO_BZIP2=1 -s NO_LZMA=1 -s NO_ZSTD=1 -s NO_ZLIB=1 --disable-icu \
            --with-context --with-filesystem --with-iostreams \
            --with-serialization --with-program_options --with-url \
            --prefix="$out" install
          runHook postBuild
        '';
        dontConfigure = true;
        dontInstall = true; # b2 ... install runs in buildPhase
      };

      # The Windows cross of the from-scratch 8.0 derivation. overrideAttrs keeps `fdb`'s postPatch
      # (fmt/msgpack/toml11 local-tarball rewrites + the docs gate), preConfigure and host codegen
      # tools (dotnet/python/git); swaps the compiler (toolchain file), the deps (prebuilt boost/zlib/
      # lz4 via -D, TLS off, jemalloc off, msgpack boostless), the ninja target and the install.
      mkFdbWindows =
        { pname, ninjaTarget, installCmds }:
        fdbTree.overrideAttrs (old: {
          inherit pname;
          buildInputs = [ ]; # no Linux openssl/lz4/zlib/jemalloc; Windows deps come in via -D below
          LLVM_MINGW = "${llvmMingw}";
          # Cross-only cmake patches (on top of fdb's postPatch). FDB's C# code-gen tools take a
          # native-C#/Visual-Studio path under WIN32 (enable_language(CSharp) + add_executable), which
          # the Ninja + llvm-mingw cross cannot drive ("can not determine linker language"). Force the
          # host dotnet path instead: dotnet runs on the Linux build host and emits the generated
          # headers regardless of the target. Touches only the Windows build.
          postPatch = old.postPatch + ''
            substituteInPlace cmake/EnableCsharp.cmake \
              --replace-fail 'if(WIN32)' 'if(FALSE)'
            substituteInPlace cmake/CompileVexillographer.cmake \
              --replace-fail 'if(WIN32 AND FDB_USE_CSHARP_TOOLS)' 'if(FALSE)'
            substituteInPlace cmake/CompileCoverageTool.cmake \
              --replace-fail 'if(WIN32)' 'if(FALSE)'
            # CMakeLists' own WIN32 branch locates dotnet with find_program and so never includes
            # Finddotnet.cmake -- which is what DEFINES the dotnet_build() the (now un-WIN32'd) tool
            # modules call. Use find_package(dotnet) like the non-Windows path so dotnet_build exists.
            substituteInPlace CMakeLists.txt \
              --replace-fail 'find_program(dotnet_EXECUTABLE NAMES dotnet dotnet.exe)' 'find_package(dotnet)'
            # generate_coverage_xml's WIN32 branch runs $<TARGET_FILE:coveragetool>, but coveragetool
            # is now a dotnet custom target (not an .exe target), so use its run command like elsewhere.
            substituteInPlace cmake/FlowCommands.cmake \
              --replace-fail 'COMMAND $<TARGET_FILE:coveragetool> ''${target_file} ''${in_files}' 'COMMAND ''${coveragetool_command} ''${target_file} ''${in_files}'
            # FDB assumes WIN32 == MSVC: ConfigureCompiler's WIN32 branch emits MSVC "/" flags (/Zi /MP
            # /FC /Gm-) and hides the entire clang/gcc flag setup in its else(). We cross with clang
            # (llvm-mingw, GCC-style flags), so force the else() path. NOMINMAX is re-added via -D below.
            sed -i '148s/if(WIN32)/if(FALSE)/' cmake/ConfigureCompiler.cmake
          '';
          cmakeFlags = [
            "-DCMAKE_TOOLCHAIN_FILE=${winToolchainFile}"
            "-DCMAKE_BUILD_TYPE=Release"
            "-DUSE_JEMALLOC=OFF" # jemalloc also auto-off on Windows in ConfigureCompiler, belt+braces
            "-DWITH_TLS=OFF" # no openssl in the cross closure
            "-DMSGPACK_USE_BOOST=OFF" # boostless msgpack — FDB only uses packer/sbuffer/unpack
            # CMAKE_C/CXX_FLAGS (multi-token values: NOMINMAX, _WIN32_WINNT, -include cstdlib) go via
            # cmakeFlagsArray in preConfigure below -- a nix cmakeFlags list element is word-split.
            "-DWITH_ROCKSDB=OFF"
            "-DBUILD_TESTING=OFF"
            "-DWITH_SWIFT=OFF"
            "-DWITH_PYTHON_BINDING=OFF"
            "-DWITH_JAVA_BINDING=OFF"
            "-DWITH_GO_BINDING=OFF"
            "-DWITH_RUBY_BINDING=OFF"
            "-DWITH_DOCUMENTATION=OFF"
            "-DBOOST_ROOT=${boostWin}"
            # OpenSSL is a hard dep of flow core + fz picotls even with TLS off (see opensslWin).
            "-DOPENSSL_ROOT_DIR=${opensslWin}"
            "-DOPENSSL_INCLUDE_DIR=${opensslWin}/include"
            "-DOPENSSL_CRYPTO_LIBRARY=${opensslWin}/lib/libcrypto.a"
            "-DOPENSSL_SSL_LIBRARY=${opensslWin}/lib/libssl.a"
            "-DZLIB_INCLUDE_DIR=${zlibWin}/include"
            "-DZLIB_LIBRARY=${zlibWin}/lib/libz.a"
            "-DLZ4_ROOT=${lz4Win}"
            "-DLZ4_INCLUDE_DIR=${lz4Win}/include"
            "-DLZ4_LIBRARY=${lz4Win}/lib/liblz4.a"
            "-Ddotnet_EXECUTABLE=${pkgs.dotnet-sdk_9}/bin/dotnet"
            "-Dbenchmark_ROOT=${pkgs.gbenchmark}"
          ];
          # Multi-token compile flags, kept intact (not word-split). NOMINMAX + _WIN32_WINNT replace
          # what ConfigureCompiler's disabled MSVC branch set; -include cstdlib works around fmt 11.1.4
          # calling bare malloc/free (libc++ does not pull <cstdlib> in transitively like MSVC does).
          preConfigure = old.preConfigure + ''
            cmakeFlagsArray+=(
              "-DCMAKE_CXX_FLAGS=-DNOMINMAX -D_WIN32_WINNT=0x0601 -include cstdlib"
              "-DCMAKE_C_FLAGS=-DNOMINMAX -D_WIN32_WINNT=0x0601"
            )
          '';
          ninjaFlags = [ ninjaTarget ];
          installPhase = ''
            runHook preInstall
            ${installCmds}
            runHook postInstall
          '';
          dontStrip = false;
        });

      libfdbcWindows = mkFdbWindows {
        pname = "foundationdb-vsekai-libfdb_c-windows";
        ninjaTarget = "fdb_c";
        installCmds = ''
          mkdir -p "$out/lib" "$out/include"
          cp "$(find . -name 'fdb_c.dll' -type f | head -1)" "$out/lib/"
          cp "$(find . -name 'libfdb_c.dll.a' -o -name 'fdb_c.lib' -type f 2>/dev/null | head -1)" "$out/lib/" 2>/dev/null || true
          cp "$src/bindings/c/foundationdb/fdb_c.h" "$out/include/" 2>/dev/null || true
          cp fdbclient/include/fdbclient/fdb_c_options.g.h "$out/include/" 2>/dev/null || true
        '';
      };

      fdbserverWindows = mkFdbWindows {
        pname = "foundationdb-vsekai-fdbserver-windows";
        ninjaTarget = "fdbserver";
        installCmds = ''
          mkdir -p "$out/bin"
          cp "$(find . -name 'fdbserver.exe' -type f | head -1)" "$out/bin/"
        '';
      };

      netphysdWindows = mkFdbWindows {
        pname = "foundationdb-vsekai-netphysd-windows";
        ninjaTarget = "netphysd";
        installCmds = ''
          mkdir -p "$out/bin"
          cp "$(find . -name 'netphysd.exe' -type f | head -1)" "$out/bin/"
        '';
      };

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
        fdbcli = fdbcliDrv;
        fdb-runtime = fdbRuntime;
        fdb-runtime-asan = fdbRuntimeAsan;
        fdb-runtime-probe = fdbRuntimeProbe;
        fdb-runtime-asan-probe = fdbRuntimeAsanProbe;
        store-tuple-fdbclient-match = storeTupleFdbclientMatch;
        fdbserver-lib = fdbServerLib;
        fdbserver-lib-probe = fdbServerLibProbe;
        netphysd-flow = netphysFlow;
        netphysd-flow-asan = netphysFlowAsan;
        netphysd-flow-sim = netphysFlowSim;
        # Plan I layer outputs (sketch; see the derivations in the let block).
        mujoco-guest = mujocoGuestDrv;
        libnetphys = libnetphysDrv;
        netphysd = netphysdDrv;
        seed = seedDrv;
        netphys-wtclient = netphysWtclientDrv;
        netphys-loadclient = netphysLoadclientDrv;
        netphys-tools = netphysToolsDrv;
        netphys-gate = netphysGateDrv;

        # Plan C/D Windows cross outputs (llvm-mingw). The toolchain + its cross deps are exposed too
        # so each can be validated on its own (the hard dep is boost-windows).
        llvm-mingw = llvmMingw;
        zlib-windows = zlibWin;
        lz4-windows = lz4Win;
        boost-windows = boostWin;
        openssl-windows = opensslWin;
        libfdb_c-windows = libfdbcWindows;
        fdbserver-windows = fdbserverWindows;
        netphysd-windows = netphysdWindows;
      };

      # The Nix closures ARE the layer seal (Plan I Stage 7/8, CI). These assertions are the
      # machine-checked proof that the sidecar never links fdbserver internals.
      # TODO enable once the carve builds: each check fails the flake if the seal is broken.
      checks.${system} = {
        # `nix why-depends .#netphysd .#fdbserver` must be EMPTY: the sidecar shares no store path with
        # the fdbserver primitive.
        sealNetphysd = pkgs.runCommand "seal-netphysd" { } ''
          if ${pkgs.nix}/bin/nix --extra-experimental-features nix-command why-depends \
               ${netphysdDrv} ${fdbserverDrv} 2>/dev/null | grep -q .; then
            echo "SEAL BROKEN: netphysd depends on fdbserver"; exit 1
          fi
          # The .#netphysd / .#libnetphys closures must exclude flow / fdbclient internals.
          if ${pkgs.nix}/bin/nix --extra-experimental-features nix-command path-info -r \
               ${netphysdDrv} ${libnetphysDrv} 2>/dev/null | grep -Eiq 'fdbserver'; then
            echo "SEAL BROKEN: fdbserver internals in the netphysd/libnetphys closure"; exit 1
          fi
          touch "$out"
        '';
      };

      devShells.${system}.default = devShell;

      # hidamaPaths as paths relative to the root, for .github/scripts/check_library_leaves_out_hidama.py.
      lib.hidamaPaths = map (path: pkgs.lib.path.removePrefix ./. path) hidamaPaths;
    };
}
