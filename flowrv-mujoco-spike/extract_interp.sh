#!/usr/bin/env bash
# Regenerate the interpreter .inc slices from the canonical FlowRVStore.cpp (verbatim; keeps the
# standalone harness bit-identical to the fdbserver workload's decode/execute core).
set -e
SRC="${1:-../fdbserver/workloads/FlowRVStore.cpp}"
S1=$(grep -n 'StepR step() {' "$SRC" | head -1 | cut -d: -f1)
S2=$(grep -n 'StepR stepCompressed' "$SRC" | head -1 | cut -d: -f1)
sed -n '84,150p'  "$SRC" > _mem.inc
sed -n '233,508p' "$SRC" > _fp.inc
sed -n "${S1},$((S2-2))p" "$SRC" > _step.inc
sed -n "${S2},\$p" "$SRC" | sed -n '1,231p' > _stepc.inc
echo "extracted _mem/_fp/_step/_stepc .inc from $SRC"
