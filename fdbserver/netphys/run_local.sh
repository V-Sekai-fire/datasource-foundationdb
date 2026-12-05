#!/usr/bin/env bash
# run_local.sh — bring up netphysd against a fresh LOCAL single-node FoundationDB 8.0 cluster running
# the REAL MuJoCo cube world, the way a hosted deploy will (immutable binary; certs + config injected at
# runtime; the CA signing seed sourced from OpenBao; the content-addressed guest ELF loaded from FDB).
#
# This is the Plan I Stage 5/6 local bring-up. Env (all overridable):
#   DATA_DIR   scratch dir for the cluster + certs           (default: ./netphysd-run)
#   FDB_PORT   loopback port for the cube-world fdbserver     (default: 4801; NOT 4700 = weftspun)
#   GUEST_ELF  the durable MuJoCo guest ELF                   (default: /mnt/fire/5-repository/netphys-guests/mjc_world_guest.elf)
#   BUILD      the warm build dir with the 8.0 binaries       (default: ../../build relative to this repo)
#   MTLS       1 = mutual TLS (server-to-server), 0 = browser-facing pin-only (default: 1)
#   BAO        1 = source the CA seed from OpenBao, 0 = local urandom seed (default: 1)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
BUILD="${BUILD:-$REPO/build}"
DATA_DIR="${DATA_DIR:-$PWD/netphysd-run}"
FDB_PORT="${FDB_PORT:-4801}"
GUEST_ELF="${GUEST_ELF:-/mnt/fire/5-repository/netphys-guests/mjc_world_guest.elf}"
MTLS="${MTLS:-1}"
BAO="${BAO:-1}"
# ZONES: comma-separated island zones this node hosts (Stage B). Default single zone 7777 == the prior
# single-world bring-up. Set e.g. ZONES=7777,7778 for the >=2-island demo; the seeder seeds each zone.
ZONES="${ZONES:-7777}"
mkdir -p "$DATA_DIR/data" "$DATA_DIR/logs" "$DATA_DIR/certs"
chmod 700 "$DATA_DIR/certs"
CLUSTER="$DATA_DIR/fdb.cluster"

# 1. fresh single-node 8.0 cluster (its own data dir + loopback port + cluster file).
[ -f "$CLUSTER" ] || echo "cube:cubeworld@127.0.0.1:$FDB_PORT" > "$CLUSTER"
"$BUILD/bin/fdbserver" -p "127.0.0.1:$FDB_PORT" -C "$CLUSTER" -d "$DATA_DIR/data" -L "$DATA_DIR/logs" \
    > "$DATA_DIR/fdbserver.out" 2>&1 &
sleep 3
"$BUILD/bin/fdbcli" -C "$CLUSTER" --exec 'configure new single ssd' --timeout 30 || true
sleep 2

# 2. CA signing seed: from OpenBao (audited, least-privilege agent prefix) -> injected into the cert dir
#    as a mounted secret. netphysd NEVER talks to Bao; the platform injects it (as a host's secrets or volume would).
if [ "$BAO" = "1" ]; then
  CC=/mnt/c/Users/ernest.lee/.bao-creds/windows-c793aa
  export BAO_ADDR=https://127.0.0.1:8200 BAO_SKIP_VERIFY=1 BAO_CLIENT_CERT=$CC/cert-fullchain.pem BAO_CLIENT_KEY=$CC/client-key.pem
  TOK=$("$REPO/../fdb-fork/bao-fdb" login -method=cert -no-store -token-only 2>/dev/null || true)
  BAO_TOKEN=$TOK "$REPO/../fdb-fork/bao-fdb" kv get -mount=secret -field=seed_b64 \
      agents-own/windows-c793aa.agents.weftspun/netphys-ca-seed > "$DATA_DIR/certs/ca-seed.b64" 2>/dev/null \
      || head -c32 /dev/urandom | base64 -w0 > "$DATA_DIR/certs/ca-seed.b64"
else
  head -c32 /dev/urandom | base64 -w0 > "$DATA_DIR/certs/ca-seed.b64"
fi
chmod 600 "$DATA_DIR/certs/ca-seed.b64"

# 3. seed the cube-world cluster: guest ELF as the content-addressed asset relation, the cube world, and
#    the REBAC relations (see seed.cpp). SHA printed; reused as NETPHYSD_GUEST_SHA.
SHA=$(sha256sum "$GUEST_ELF" | cut -d' ' -f1)
# the seeder is an in-tree target (fdbserver/netphys/CMakeLists.txt); build it on demand.
[ -x "$BUILD/bin/seed" ] || ninja -C "$BUILD" seed
SEED_ZONES="$ZONES" LD_LIBRARY_PATH="$BUILD/lib" "$BUILD/bin/seed" "$CLUSTER" "$GUEST_ELF" || {
  echo "seed failed: build it with 'ninja -C $BUILD seed' in the dev shell"; }

# 4. netphysd: immutable binary; everything injected via env/mount. Loads+steps the real MuJoCo world
#    from FDB, serves WebTransport on :$((FDB_PORT_UDP)) with the discovery endpoint on +1.
NETPHYSD_CLUSTER_FILE="$CLUSTER" \
NETPHYSD_GUEST_SHA="$SHA" \
NETPHYSD_CERT_DIR="$DATA_DIR/certs" \
NETPHYSD_CA_SEED_FILE="$DATA_DIR/certs/ca-seed.b64" \
NETPHYSD_ZONES="$ZONES" NETPHYSD_PORT=7443 NETPHYSD_HASH_PORT=7444 NETPHYSD_MTLS="$MTLS" \
LD_LIBRARY_PATH="$BUILD/lib" \
exec "$BUILD/bin/netphysd"
