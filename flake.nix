{
  description =
    "V-Sekai-fire/datasource-foundationdb — FoundationDB 7.3.79 fork, built by overriding nixpkgs' own foundationdb derivation (base for the FlowRV/Hidama actor workloads).";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      lib = nixpkgs.lib;

      # Reuse nixpkgs' foundationdb derivation (mono actorcompiler, boost-1.78-EXACT
      # relaxation, RocksDB off, OpenSSL/zlib wiring, multi-output install) and change
      # only what the 7.3.79 fork needs vs nixpkgs' 7.3.68 base.
      fdb = pkgs.foundationdb.overrideAttrs (old: {
        pname = "foundationdb-vsekai";
        version = "7.3.79";
        src = self;

        # Two of nixpkgs' patches (cut against 7.3.68) do not fit the 7.3.79 fork:
        #  - disable-flowbench.patch: the fork already guards flowbench behind
        #    `if(WITH_FLOWBENCH)` (forced off via cmakeFlags), so the unconditional-line
        #    patch is unneeded.
        #  - the bindingtester-ordering fetchpatch (…8d04c97a…, apple PR 11859): already
        #    in 7.3.79 (rejects).
        # The other four — static-boost, cstdint, toml11-4.0, GetMsgpack (…c35a23d3…) —
        # apply cleanly and are kept.
        patches = builtins.filter (
          p:
          let
            s = builtins.toString p;
          in
          !(lib.hasInfix "disable-flowbench" s) && !(lib.hasInfix "8d04c97a" s)
        ) old.patches;

        postPatch = (old.postPatch or "") + ''
          # The fork's FDBComponents.cmake rejects a system toml11 >= 4.0.0 and then
          # ExternalProject-downloads toml11 v3.4.0 — no network in the Nix sandbox. With
          # fix-toml11-4.0.patch applied the code is v4-compatible, so raise the guard's
          # ceiling to accept nixpkgs' toml11 (4.4.0) rather than rejecting it.
          substituteInPlace cmake/FDBComponents.cmake \
            --replace-fail 'VERSION_GREATER_EQUAL 4.0.0' 'VERSION_GREATER_EQUAL 99.0.0'
        '';

        cmakeFlags = (old.cmakeFlags or [ ]) ++ [ "-DWITH_FLOWBENCH=OFF" ];
      });
    in
    {
      packages.${system} = {
        default = fdb;
        foundationdb = fdb;
      };
    };
}
