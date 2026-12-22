#!/bin/bash
# The demonstration of the calling context: builds cct_demo, records one run
# of it and shows the call tree that the trace holds.
#
# Usage: ./run_demo.sh [steps]          default: 1000 steps
#   env: PINSIGHT_LIB  libpinsight.so (default ../../../build/libpinsight.so)
#        OUT           where the trace and the outputs go (default: a new
#                      directory under /tmp)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
STEPS=${1:-1000}
OUT=${OUT:-$(mktemp -d /tmp/cct_demo.XXXXXX)}
BT=$(command -v babeltrace2 || command -v babeltrace)
S=cctdemo
trap 'lttng destroy $S >/dev/null 2>&1 || true' EXIT
mkdir -p "$OUT"; rm -rf "$OUT/trace"

cc -O2 -g -fno-optimize-sibling-calls -I"$HERE" -o "$OUT/cct_demo" "$HERE/cct_demo.c" \
   "$PINSIGHT_LIB" -Wl,-rpath,"$(dirname "$PINSIGHT_LIB")" -llttng-ust -ldl -lpthread

lttng destroy $S >/dev/null 2>&1 || true
lttng create $S --output="$OUT/trace" >/dev/null
lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null
lttng enable-event -u -c ch -s $S 'pinsight_cct_lttng_ust:*' >/dev/null       # the nodes
lttng enable-event -u -c ch -s $S 'pinsight_manifest_lttng_ust:*' >/dev/null  # the library list
lttng enable-event -u -c ch -s $S 'cct_demo_lttng_ust:*' >/dev/null           # the program's records
lttng add-context -u -c ch -s $S -t vtid >/dev/null
lttng start $S >/dev/null
"$OUT/cct_demo" "$STEPS"
lttng destroy $S >/dev/null

"$BT" "$OUT/trace" > "$OUT/trace.txt"
PID=$(grep -m1 'cct_node:' "$OUT/trace.txt" | sed -E 's/.* pid = ([0-9]+),.*/\1/')
echo "0. The records as babeltrace2 prints them (the first of the main thread)"
grep -E 'cct_node:|cct_demo_lttng_ust:work:' "$OUT/trace.txt" | grep "vtid = $PID " | head -9 |
  sed -E 's/^\[[0-9:]*([0-9]{2}\.[0-9]{6})[0-9]*\] \([^)]*\) [^ ]+ /   [\1] /; s/\{ cpu_id = [0-9]+ \}, //; s/_lttng_ust:/:/'
echo "   ..."
echo
python3 "$HERE/show_tree.py" "$OUT/trace" --folded "$OUT/cct_demo.folded" --svg "$OUT/cct_demo.svg"
echo
echo "   trace: $OUT/trace"
