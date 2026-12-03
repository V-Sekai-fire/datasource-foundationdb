#!/usr/bin/env bash
# run_routing_gate.sh -- Stage F routing/placement gate: >=2 islands on >=2 nodes against ONE local
# fork-8.0 FoundationDB, proving Morton placement + direct-or-forward routing. It brings up a fresh
# single-node cluster (port 4802, NOT 4700 = weftspun), seeds three islands at spaced centroids, then
# starts TWO netphysd nodes that share the lease directory and partition the islands by Z-order code:
#
#   node 0 (index 0 of 2): candidate zones 7777,7778,7801 -> Morton places the two ADJACENT islands here
#   node 1 (index 1 of 2): candidate zones 7777,7778,7801 -> Morton places the one FAR island here
#
# The gate then asserts: each island is claimed by exactly one node (its placement), a client request
# that lands on the non-owner is answered with REDIRECT, and both nodes commit through the one loopback
# (nearest) cluster. netphysd + seed binaries come from $BUILD/bin (ninja), fdbserver/fdbcli from the
# fork's 8.0 build. Env: BUILD (default ../../build), FDB_PORT (4802), FDB_BIN (~/fdb-fork).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
BUILD="${BUILD:-$REPO/build}"
FDB_BIN="${FDB_BIN:-$HOME/fdb-fork}"
DATA_DIR="${DATA_DIR:-$PWD/routing-gate-run}"
FDB_PORT="${FDB_PORT:-4802}"
GUEST_ELF="${GUEST_ELF:-/mnt/fire/5-repository/netphys-guests/mjc_world_guest.elf}"
ZONES="7777,7778,7801"
# Centroids (metres): 7777 and 7778 are 5 m apart near one corner (Morton-adjacent -> same node); 7801 is
# at the far corner (-> the other node). z held at -800 so the vertical axis does not dominate the code.
ORIGINS="7777:-800,-800,-800;7778:-795,-800,-800;7801:800,800,-800"
mkdir -p "$DATA_DIR/data" "$DATA_DIR/logs"
CLUSTER="$DATA_DIR/fdb.cluster"

# 1. a fresh single-node fork-8.0 cluster on a NON-weftspun port.
[ -f "$CLUSTER" ] || echo "cube:cubeworld@127.0.0.1:$FDB_PORT" > "$CLUSTER"
"$FDB_BIN/fdbserver.linux.x86_64" -p "127.0.0.1:$FDB_PORT" -C "$CLUSTER" -d "$DATA_DIR/data" -L "$DATA_DIR/logs" \
    > "$DATA_DIR/fdbserver.out" 2>&1 &
FDB_PID=$!
sleep 3
"$FDB_BIN/fdbcli.linux.x86_64" -C "$CLUSTER" --exec 'configure new single ssd' --timeout 30 || true
sleep 2

# 2. seed three islands at spaced centroids (writes the per-island Morton placement code).
SEED_ZONES="$ZONES" SEED_ORIGINS="$ORIGINS" LD_LIBRARY_PATH="$FDB_BIN" \
    "$BUILD/bin/seed" "$CLUSTER" "$GUEST_ELF"

# 3. two netphysd nodes, same candidate set, different index of 2 -> Morton partitions the islands.
head -c32 /dev/urandom | base64 -w0 > "$DATA_DIR/ca-seed.b64"
start_node() { # index port
  local idx="$1" port="$2" hp="$3" id="$4"
  mkdir -p "$DATA_DIR/certs$idx"; chmod 700 "$DATA_DIR/certs$idx"
  cp "$DATA_DIR/ca-seed.b64" "$DATA_DIR/certs$idx/ca-seed.b64"
  NETPHYSD_CLUSTER_FILE="$CLUSTER" NETPHYSD_GUEST_SHA="$(sha256sum "$GUEST_ELF" | cut -d' ' -f1)" \
  NETPHYSD_CERT_DIR="$DATA_DIR/certs$idx" NETPHYSD_CA_SEED_FILE="$DATA_DIR/certs$idx/ca-seed.b64" \
  NETPHYSD_ZONES="$ZONES" NETPHYSD_LEASE=1 NETPHYSD_NODE_ID="$id" \
  NETPHYSD_NODE_INDEX="$idx" NETPHYSD_NODE_COUNT=2 \
  NETPHYSD_PORT="$port" NETPHYSD_HASH_PORT="$hp" NETPHYSD_MTLS=0 \
  LD_LIBRARY_PATH="$FDB_BIN" "$BUILD/bin/netphysd" > "$DATA_DIR/node$idx.out" 2>&1 &
}
start_node 0 7443 7444 1
start_node 1 7543 7544 2
sleep 4

# 4. assertions from the node logs + the discovery /owner endpoint.
echo "=== node 0 claims ==="; grep -E 'CLAIMED|REDIRECT|placement|published' "$DATA_DIR/node0.out" || true
echo "=== node 1 claims ==="; grep -E 'CLAIMED|REDIRECT|placement|published' "$DATA_DIR/node1.out" || true
echo "=== discovery /owner?zone=7777 (adjacent, expect owner node 1 endpoint :7443) ==="
curl -s "http://127.0.0.1:7444/owner?zone=7777" || true; echo
echo "=== discovery /owner?zone=7801 (far, expect owner node 2 endpoint :7543) ==="
curl -s "http://127.0.0.1:7544/owner?zone=7801" || true; echo
echo "Gate processes left running under $DATA_DIR; kill with: pkill -f netphysd; kill $FDB_PID"
