#!/bin/bash
# The calling context of a record (src/calling_context.c): the library gives
# the id of a node of the calling thread's tree of call paths, and the trace
# has a cct_node record (id, parent, ip) for every node. The programs of
# cc_paths.c ask for the calling context at many places and print, with each
# id, the stack as a walk of all of it sees it. The path a reader builds from
# the cct_node records must be that stack.
# (design: pinsight-eval/docs/design/s2_cct_impl_plan.md, sections 3.9, 3.10)
#
#   C1  one thread: deepen and regrow, recursion, two functions in the same
#       stack slot, the same chain of calls from three places of a function,
#       a random call tree called from two places; every node is written once
#   C2  8 threads at once and 8 one after the other: no id is defined twice
#   C3  a stack deeper than the library keeps (700 frames, 512 kept): the
#       path is the outermost 512 frames and a marker
#   C4  records in a signal handler that runs on a stack of its own
#   C5  the limit of nodes (set to 100): records past it carry the id 1, one
#       message at the end, no record has a wrong path
#   C6  no session, and a session that does not record cct_node: no calling
#       context is computed, every id is 0
#   C7  a session that begins while the program runs: id 0 before it, and
#       every id after it has its path
#   C8  manifest bursts every second: a node in use is written again after
#       each burst, with the same values
#   C9  the caller's frame given to the library, as by a wrapper that the
#       program calls directly: a record at a place whose callers are as at
#       the last record takes no walk, and every path is still the stack
#       (the same places again and again, two places in one frame, the same
#       callee from two callers, frames of changing size); then C1 to C4 in
#       that way
#
# Usage: ./calling_context_test.sh [C1 C3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
nm -D "$PINSIGHT_LIB" | grep -q ' T pinsight_calling_context_test$' || { echo "the library is built without calling context"; exit 1; }
S=cctxtest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-C1 C2 C3 C4 C5 C6 C7 C8 C9}
PASS=0; FAIL=0; SKIP=0
CCT=pinsight_cct_lttng_ust

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
atmost() { if [ "$2" -le "$3" ]; then echo "  [PASS] $1 ($2, at most $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at most $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() {   # session [event pattern]
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch --subbuf-size=16M >/dev/null || return 1
  lttng enable-event -u -c ch "${1:-*pinsight*:*}" >/dev/null; lttng start >/dev/null
}
finish() { lttng destroy $S >/dev/null 2>&1; : > "$W/t.txt"; [ -d "$W/tr" ] && "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
st() { python3 "$HERE/cc_check.py" "$W/out" "$W/t.txt" "$1"; }
run() { timeout -k 2 120 env PINSIGHT_CONFIG_FILE="$W/cfg" "$@" >"$W/out" 2>"$W/err"; RC=$?; }
all_right() {   # every record has a node, and its path is the stack
  ok "program ended" "$RC" 0
  ok "records with a path that is the stack: all" "$(st right)" "$(st records)"
  ok "records with another path" "$(st wrong)" 0
  ok "records whose node has no cct_node record" "$(st unknown)" 0
  ok "ids with two cct_node records that differ" "$(st conflicts)" 0
}
cc -O2 -g -fno-optimize-sibling-calls -o "$W/cc_paths" "$HERE/cc_paths.c" "$PINSIGHT_LIB" -Wl,-rpath,"$(dirname "$PINSIGHT_LIB")" -lpthread ||
  { echo "compile failed"; exit 1; }
cfg '[MPI.tracing]' '    trace_mode = TRACING'

for C in $CASES; do
case $C in
C1)
  echo "== C1: one thread =="
  session; run "$W/cc_paths" basic; finish
  atleast "records" "$(st records)" 1000
  all_right
  ok "cct_node records per node, at most" "$(st repeats)" 1
  ;;
C2)
  echo "== C2: 8 threads at once, 8 one after the other =="
  session; run "$W/cc_paths" threads 8; finish
  atleast "records" "$(st records)" 1000
  ok "threads" "$(st threads)" 17
  all_right
  ;;
C3)
  echo "== C3: a stack of 700 frames =="
  session; run "$W/cc_paths" deep 700; finish
  ok "records" "$(st records)" 6
  atleast "deepest stack" "$(st depth)" 700
  all_right
  ok "paths that are the outermost 512 frames and a marker" "$(st cut)" 4
  ;;
C4)
  echo "== C4: a signal handler on a stack of its own =="
  session; run "$W/cc_paths" signal; finish
  ok "records" "$(st records)" 160
  all_right
  ;;
C5)
  echo "== C5: the limit of nodes =="
  session; PINSIGHT_CALLING_CONTEXT_MAX_NODES=100 run "$W/cc_paths" basic; finish
  ok "program ended" "$RC" 0
  atleast "records with the id 1 (tree full)" "$(st full)" 500
  atleast "records with a path that is the stack" "$(st right)" 100
  ok "records with another path" "$(st wrong)" 0
  ok "records whose node has no cct_node record" "$(st unknown)" 0
  atmost "nodes" "$(st nodes)" 100
  ok "the message at the end" "$(grep -c 'reached its limit of 100 nodes' "$W/err")" 1
  ;;
C6)
  echo "== C6: no session; a session without the cct_node event =="
  lttng destroy $S >/dev/null 2>&1; rm -rf "$W/tr"
  run "$W/cc_paths" basic; finish
  ok "program ended" "$RC" 0
  ok "no session: records without calling context: all" "$(st none)" "$(st records)"
  session 'pinsight_manifest_lttng_ust:*'; run "$W/cc_paths" basic; finish
  ok "session without the event: records without calling context: all" "$(st none)" "$(st records)"
  ok "cct_node records" "$(grep -c " $CCT:cct_node: " "$W/t.txt")" 0
  ;;
C7)
  echo "== C7: a session that begins while the program runs =="
  lttng destroy $S >/dev/null 2>&1; rm -rf "$W/tr"
  PINSIGHT_CONFIG_FILE="$W/cfg" "$W/cc_paths" run 4 >"$W/out" 2>"$W/err" & P=$!
  sleep 1.5; session; wait $P; RC=$?; finish
  ok "program ended" "$RC" 0
  atleast "records before the session, without calling context" "$(st none)" 100
  atleast "records in the session, with a path that is the stack" "$(st right)" 100
  ok "records with another path" "$(st wrong)" 0
  ok "records whose node has no cct_node record" "$(st unknown)" 0
  ok "ids with two cct_node records that differ" "$(st conflicts)" 0
  ;;
C8)
  echo "== C8: manifest bursts every second =="
  cfg '[Manifest]' '    interval = 1' '[MPI.tracing]' '    trace_mode = TRACING'
  session; run "$W/cc_paths" run 3.6; finish
  cfg '[MPI.tracing]' '    trace_mode = TRACING'
  NB=$(grep -c ' pinsight_manifest_lttng_ust:manifest_process: ' "$W/t.txt")
  atleast "bursts" "$NB" 4
  all_right
  atleast "cct_node records of the node written most often" "$(st repeats)" 3
  atmost "and not more than once per burst" "$(st repeats)" "$NB"
  ;;
C9)
  echo "== C9: the caller's frame is given: records without a walk =="
  nowalk() { sed -n 's/.* \([0-9]*\) record(s) without a walk.*/\1/p' "$W/err" | tail -1; }
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths" repeat; finish
  atleast "records" "$(st records)" 4000
  all_right
  ok "records without a walk, when the frame is not given" "$(nowalk)" 0
  export PINSIGHT_CALLING_CONTEXT_TEST_AT=1
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths" repeat; finish
  all_right
  atleast "records without a walk, when it is given" "$(nowalk)" 1500
  session; run "$W/cc_paths" basic; finish
  echo "  one thread (the program of C1):"; all_right
  session; run "$W/cc_paths" threads 8; finish
  echo "  8 threads (C2):"; all_right
  session; run "$W/cc_paths" deep 700; finish
  ok "700 frames (C3): records with another path" "$(st wrong)" 0
  session; run "$W/cc_paths" signal; finish
  ok "a signal handler (C4): records with another path" "$(st wrong)" 0
  unset PINSIGHT_CALLING_CONTEXT_TEST_AT
  ;;
*) echo "unknown case $C";;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ]
