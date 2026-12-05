#!/usr/bin/env bash
# check_no_hidama_symbols.sh ARCHIVE... — exits 1 when an archive defines or references a symbol of the hidama code
# that .#fdbserver-lib leaves out (its workloads, contrib/fz and fdbserver/netphys), 0 when none does, and 2 when
# it cannot read the archives. The programs built on the library register those workloads themselves, so a
# second registration from the library would clash with theirs.
set -uo pipefail

if [ "$#" -eq 0 ]; then
  echo "usage: $0 ARCHIVE..." >&2
  exit 2
fi
pattern='NetphysServer|NetphysCompute|HidamaWt|FlowQuicUdp|FlowRVStore|RelEngine|(^|[^[:alnum:]_])fz_|fz::|netphys::'

symbols=$(mktemp)
trap 'rm -f "$symbols"' EXIT
if ! nm -A -C "$@" > "$symbols"; then
  echo "nm could not read $*" >&2
  exit 2
fi
if [ ! -s "$symbols" ]; then
  echo "nm listed no symbols in $*" >&2
  exit 2
fi
found=$(grep -E "$pattern" "$symbols")
if [ -n "$found" ]; then
  echo "hidama symbols in the archives:"
  echo "$found" | head -40
  exit 1
fi
echo "no hidama symbols among $(wc -l < "$symbols") symbols in $# archives"
