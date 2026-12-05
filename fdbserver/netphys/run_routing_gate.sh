#!/usr/bin/env bash
# run_routing_gate.sh -- Stage F routing/placement gate: >=2 islands on >=2 nodes against ONE local
# fork-8.0 FoundationDB, proving Morton placement + direct-or-forward routing. It brings up a fresh
# single-node cluster (port 4802, NOT 4700 = weftspun), seeds three islands at spaced centroids, then
# starts TWO netphysd nodes that share the lease directory and partition the islands by Z-order code:
#
#   node 0 (index 0 of 2): candidate zones 7777,7778,7801 -> Morton places the two ADJACENT islands here
#   node 1 (index 1 of 2): candidate zones 7777,7778,7801 -> Morton places the one FAR island here
#
# The gate then asserts: each island is claimed by its placed node, the /owner discovery endpoints
# resolve to those nodes, and both nodes use the same local cluster. netphysd + seed binaries come from
# $BUILD/bin (ninja), fdbserver/fdbcli from the fork's 8.0 build. Env: BUILD (default ../../build),
# FDB_PORT (4802), FDB_BIN (~/fdb-fork),
# FDB_SERVER and FDB_CLI (binary overrides for a matching 8.0 build), SEED_ONLY=1 (seed tests only).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
BUILD="${BUILD:-$REPO/build}"
FDB_BIN="${FDB_BIN:-$HOME/fdb-fork}"
FDB_SERVER="${FDB_SERVER:-$FDB_BIN/fdbserver.linux.x86_64}"
FDB_CLI="${FDB_CLI:-$FDB_BIN/fdbcli.linux.x86_64}"
DATA_DIR="${DATA_DIR:-$PWD/routing-gate-run}"
FDB_PORT="${FDB_PORT:-4802}"
GUEST_ELF="${GUEST_ELF:-/mnt/fire/5-repository/netphys-guests/mjc_world_guest.elf}"
SEED_ONLY="${SEED_ONLY:-0}"
case "$SEED_ONLY" in 0|1) ;; *) echo "SEED_ONLY must be 0 or 1" >&2; exit 2 ;; esac
ZONES="7777,7778,7801"
# Centroids (metres): 7777 and 7778 are 5 m apart near one corner (Morton-adjacent -> same node); 7801 is
# at the far corner (-> the other node). z held at -800 so the vertical axis does not dominate the code.
ORIGINS="7777:-800,-800,-800;7778:-795,-800,-800;7801:800,800,-800"
CLUSTER="$DATA_DIR/fdb.cluster"
FDB_PID=""
NODE_PIDS=()
unset NETPHYSD_ADVERTISE_PORT NETPHYSD_ADVERTISE_HASH_PORT
server_version=$("$FDB_SERVER" --version)
case "$server_version" in
  *"FoundationDB 8.0"*) ;;
  *)
    echo "Expected an 8.0 fdbserver; got: $server_version" >&2
    exit 1
    ;;
esac
cli_version=$("$FDB_CLI" --version)
case "$cli_version" in
  *"FoundationDB CLI 8.0"*) ;;
  *)
    echo "Expected an 8.0 fdbcli; got: $cli_version" >&2
    exit 1
    ;;
esac

mkdir -p "$DATA_DIR/data" "$DATA_DIR/logs"

cleanup() {
  local status=$?
  local pid
  trap - EXIT INT TERM
  for pid in "${NODE_PIDS[@]}"; do
    if kill -0 "$pid" 2>/dev/null; then
      kill "$pid" || { echo "failed to stop netphysd PID $pid" >&2; status=1; }
    fi
  done
  if [ -n "$FDB_PID" ] && kill -0 "$FDB_PID" 2>/dev/null; then
    kill "$FDB_PID" || { echo "failed to stop fdbserver PID $FDB_PID" >&2; status=1; }
  fi
  for pid in "${NODE_PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
  if [ -n "$FDB_PID" ]; then wait "$FDB_PID" 2>/dev/null || true; fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# 1. a fresh single-node fork-8.0 cluster on a NON-weftspun port.
[ -f "$CLUSTER" ] || echo "cube:cubeworld@127.0.0.1:$FDB_PORT" > "$CLUSTER"
"$FDB_SERVER" -p "127.0.0.1:$FDB_PORT" -C "$CLUSTER" -d "$DATA_DIR/data" -L "$DATA_DIR/logs" \
    > "$DATA_DIR/fdbserver.out" 2>&1 &
FDB_PID=$!
sleep 3
if [ ! -f "$DATA_DIR/.configured" ]; then
  "$FDB_CLI" -C "$CLUSTER" --exec 'configure new single ssd' --timeout 30
  touch "$DATA_DIR/.configured"
fi
sleep 2

# Verify repeated and concurrent seeding preserves modified and deleted world state.
test_zone=8888
test_key='\x0a\x00\x00\x22\xb8\x00\x00\x00\x01'
deleted_key='\x0a\x00\x00\x22\xb8\x00\x00\x00\x02'
centroid_key='\x11\x00\x00\x22\xb8\x00\x00\x00\x00'
marker_key='\x02netphys\x00\x02seed-v1\x00\x028888\x00'
member_key='\x02edb\x00\x02member\x00\x02101\x00\x028888\x00'
run_test_seed() {
  SEED_ZONES="$test_zone" LD_LIBRARY_PATH="$BUILD/lib:$FDB_BIN${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$BUILD/bin/seed" "$CLUSTER" "$GUEST_ELF"
}
run_concurrent_seeds() {
  local seed_pid_1 seed_pid_2 seed_status=0
  run_test_seed > "$DATA_DIR/seed-test-1.out" 2>&1 &
  seed_pid_1=$!
  run_test_seed > "$DATA_DIR/seed-test-2.out" 2>&1 &
  seed_pid_2=$!
  wait "$seed_pid_1" || seed_status=1
  wait "$seed_pid_2" || seed_status=1
  if [ "$seed_status" -ne 0 ]; then
    echo "Concurrent seeding failed; see seed-test output in $DATA_DIR" >&2
    exit 1
  fi
}
for key in "$test_key" "$centroid_key" "$marker_key"; do
  existing=$("$FDB_CLI" -C "$CLUSTER" --exec "get $key" --timeout 30)
  if [[ "$existing" != *"not found"* ]]; then
    echo "Seed test zone is not fresh; use a new DATA_DIR" >&2
    exit 1
  fi
done
run_concurrent_seeds
initial=$("$FDB_CLI" -C "$CLUSTER" --exec "get $test_key" --timeout 30)
if [[ "$initial" == *"not found"* ]]; then
  echo "Fresh seed did not create its first transform" >&2
  exit 1
fi
"$FDB_CLI" -C "$CLUSTER" --exec "writemode on; set $test_key preserved; clear $deleted_key; clear $member_key" --timeout 30
run_concurrent_seeds
preserved=$("$FDB_CLI" -C "$CLUSTER" --exec "get $test_key" --timeout 30)
deleted=$("$FDB_CLI" -C "$CLUSTER" --exec "get $deleted_key" --timeout 30)
member=$("$FDB_CLI" -C "$CLUSTER" --exec "get $member_key" --timeout 30)
if [[ "$preserved" != *" is \`preserved'"* ]] ||
   [[ "$deleted" != *"not found"* ]] ||
   [[ "$member" != *"not found"* ]]; then
  echo "Repeated seeding changed existing world state or permissions" >&2
  exit 1
fi

test_zone=8890
legacy_key='\x0a\x00\x00\x22\xba\x00\x00\x00\x01'
legacy_centroid='\x11\x00\x00\x22\xba\x00\x00\x00\x00'
legacy_marker='\x02netphys\x00\x02seed-v1\x00\x028890\x00'
for key in "$legacy_key" "$legacy_centroid" "$legacy_marker"; do
  existing=$("$FDB_CLI" -C "$CLUSTER" --exec "get $key" --timeout 30)
  if [[ "$existing" != *"not found"* ]]; then
    echo "Legacy seed test zone is not fresh; use a new DATA_DIR" >&2
    exit 1
  fi
done
"$FDB_CLI" -C "$CLUSTER" --exec "writemode on; set $legacy_key legacy; set $legacy_centroid centroid" --timeout 30
run_test_seed
legacy=$("$FDB_CLI" -C "$CLUSTER" --exec "get $legacy_key" --timeout 30)
if [[ "$legacy" != *" is \`legacy'"* ]]; then
  echo "Legacy seeding overwrote existing world state" >&2
  exit 1
fi

test_zone=8891
incomplete_key='\x0a\x00\x00\x22\xbb\x00\x00\x00\x01'
incomplete_centroid='\x11\x00\x00\x22\xbb\x00\x00\x00\x00'
incomplete_marker='\x02netphys\x00\x02seed-v1\x00\x028891\x00'
for key in "$incomplete_key" "$incomplete_centroid" "$incomplete_marker"; do
  existing=$("$FDB_CLI" -C "$CLUSTER" --exec "get $key" --timeout 30)
  if [[ "$existing" != *"not found"* ]]; then
    echo "Incomplete legacy test zone is not fresh; use a new DATA_DIR" >&2
    exit 1
  fi
done
"$FDB_CLI" -C "$CLUSTER" --exec "writemode on; set $incomplete_key legacy" --timeout 30
if run_test_seed > "$DATA_DIR/seed-test-incomplete.out" 2>&1; then
  echo "Incomplete legacy seed unexpectedly succeeded" >&2
  exit 1
fi
if ! grep -Fq 'manual migration required' "$DATA_DIR/seed-test-incomplete.out"; then
  echo "Incomplete legacy seed did not report the migration error" >&2
  exit 1
fi
legacy=$("$FDB_CLI" -C "$CLUSTER" --exec "get $incomplete_key" --timeout 30)
if [[ "$legacy" != *" is \`legacy'"* ]]; then
  echo "Incomplete legacy seed changed existing world state" >&2
  exit 1
fi

if [ "$SEED_ONLY" = 1 ]; then
  echo "SEED TESTS PASS"
  exit 0
fi

# 2. seed three islands at spaced centroids (writes the per-island Morton placement code).
SEED_ZONES="$ZONES" SEED_ORIGINS="$ORIGINS" \
    LD_LIBRARY_PATH="$BUILD/lib:$FDB_BIN${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$BUILD/bin/seed" "$CLUSTER" "$GUEST_ELF"

# 3. two netphysd nodes, same candidate set, different index of 2 -> Morton partitions the islands.
head -c32 /dev/urandom | base64 -w0 > "$DATA_DIR/ca-seed.b64"
start_node() { # index port hash_port node_id
  local idx="$1" port="$2" hp="$3" id="$4"
  mkdir -p "$DATA_DIR/certs$idx"; chmod 700 "$DATA_DIR/certs$idx"
  cp "$DATA_DIR/ca-seed.b64" "$DATA_DIR/certs$idx/ca-seed.b64"
  NETPHYSD_CLUSTER_FILE="$CLUSTER" NETPHYSD_GUEST_SHA="$(sha256sum "$GUEST_ELF" | cut -d' ' -f1)" \
  NETPHYSD_CERT_DIR="$DATA_DIR/certs$idx" NETPHYSD_CA_SEED_FILE="$DATA_DIR/certs$idx/ca-seed.b64" \
  NETPHYSD_ZONES="$ZONES" NETPHYSD_LEASE=1 NETPHYSD_NODE_ID="$id" \
  NETPHYSD_NODE_INDEX="$idx" NETPHYSD_NODE_COUNT=2 \
  NETPHYSD_PORT="$port" NETPHYSD_HASH_PORT="$hp" NETPHYSD_MTLS=0 \
  LD_LIBRARY_PATH="$BUILD/lib:$FDB_BIN${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$BUILD/bin/netphysd" > "$DATA_DIR/node$idx.out" 2>&1 &
  NODE_PIDS+=("$!")
}
start_node 0 7443 7444 1
NETPHYSD_ADVERTISE_PORT=18543 NETPHYSD_ADVERTISE_HASH_PORT=18544 start_node 1 7543 7544 2
for attempt in {1..30}; do
  if grep -Fq 'node 1 CLAIMED island zone=7777' "$DATA_DIR/node0.out" &&
     grep -Fq 'node 1 CLAIMED island zone=7778' "$DATA_DIR/node0.out" &&
     grep -Fq 'node 2 CLAIMED island zone=7801' "$DATA_DIR/node1.out"; then
    break
  fi
  if [ "$attempt" -eq 30 ]; then
    echo "Timed out waiting for expected island claims" >&2
    cat "$DATA_DIR/node0.out" "$DATA_DIR/node1.out" >&2
    exit 1
  fi
  sleep 1
done
if grep -Fq 'node 1 CLAIMED island zone=7801' "$DATA_DIR/node0.out" ||
   grep -Fq 'node 2 CLAIMED island zone=7777' "$DATA_DIR/node1.out" ||
   grep -Fq 'node 2 CLAIMED island zone=7778' "$DATA_DIR/node1.out"; then
  echo "A node claimed an island placed on the other node" >&2
  exit 1
fi

# 4. assert the placement and routing directory through both discovery listeners.
echo "=== node 0 claims ==="; grep -E 'CLAIMED|REDIRECT|placement|published' "$DATA_DIR/node0.out" || true
echo "=== node 1 claims ==="; grep -E 'CLAIMED|REDIRECT|placement|published' "$DATA_DIR/node1.out" || true
echo "=== discovery /owner?zone=7777 (adjacent, expect owner node 1 endpoint :7443) ==="
owner_adjacent=$(curl -fsS --max-time 3 "http://127.0.0.1:7444/owner?zone=7777")
echo "$owner_adjacent"
python3 - "$owner_adjacent" 1 127.0.0.1:7443:7444 <<'PY'
import base64
import json
import re
import sys

body = json.loads(sys.argv[1])
assert body["owner"] == int(sys.argv[2])
host, udp_port, discovery_port, pin = body["endpoint"].rsplit(":", 3)
assert f"{host}:{udp_port}:{discovery_port}" == sys.argv[3]
assert re.fullmatch(r"[A-Za-z0-9_-]{43}", pin)
assert len(base64.urlsafe_b64decode(pin + "=")) == 32
PY
echo "=== discovery /owner?zone=7801 (far, expect owner node 2 advertised endpoint :18543) ==="
owner_far=$(curl -fsS --max-time 3 "http://127.0.0.1:7544/owner?zone=7801")
echo "$owner_far"
python3 - "$owner_far" 2 127.0.0.1:18543:18544 <<'PY'
import base64
import json
import re
import sys

body = json.loads(sys.argv[1])
assert body["owner"] == int(sys.argv[2])
host, udp_port, discovery_port, pin = body["endpoint"].rsplit(":", 3)
assert f"{host}:{udp_port}:{discovery_port}" == sys.argv[3]
assert re.fullmatch(r"[A-Za-z0-9_-]{43}", pin)
assert len(base64.urlsafe_b64decode(pin + "=")) == 32
PY
echo "Routing gate passed; cleanup stops only PIDs started by this run."
