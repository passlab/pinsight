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
#   C10 the library's own unwinder (frame rules instead of libgcc): frames of
#       each kind, a stack realigned two ways and alloca in the middle of a
#       path, programs built with gcc -O2, gcc -O0 and clang: every path is
#       the stack and no walk is libgcc's; records in a signal handler on a
#       stack of its own are walked by libgcc, one walk per record; a handler
#       that returns through a signal-return stub without CFI (musl) has the
#       path through the signal frame that libgcc gives
#   C11 a library unloaded and another one loaded at its addresses, with the
#       same code and frames of another size (cc_unload.S): the paths through
#       the second are right (PInsight's dlclose saw the unload and the rules
#       were made again), one unload seen
#
# Usage: ./calling_context_test.sh [C1 C3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
# a prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test
skip_all() { echo "calling_context: SKIPPED ($1)"; exit 77; }
# cc_paths.c has x86-64 assembly, and the checks of stopping a walk early and
# of records taken without a walk are of x86-64 (elsewhere every record walks
# its whole stack with libgcc)
[ "$(uname -m)" = x86_64 ] || skip_all "x86-64 only; this machine is $(uname -m)"
command -v lttng >/dev/null || skip_all "no lttng"
[ -n "$BT" ] || skip_all "no babeltrace2 or babeltrace"
command -v python3 >/dev/null || skip_all "no python3"
command -v cc >/dev/null || skip_all "no C compiler cc"
nm -D "$PINSIGHT_LIB" | grep -q ' T pinsight_calling_context_test$' || skip_all "the library is built without calling context"
S=cctxtest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-C1 C2 C3 C4 C5 C6 C7 C8 C9 C10 C11}
PASS=0; FAIL=0; SKIP=0
CCT=pinsight_cct_lttng_ust

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
atmost() { if [ "$2" -le "$3" ]; then echo "  [PASS] $1 ($2, at most $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at most $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() {   # session [event pattern]
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=16M >/dev/null || return 1
  lttng enable-event -u -c ch -s $S "${1:-*pinsight*:*}" >/dev/null; lttng start $S >/dev/null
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
C10)
  echo "== C10: the unwinder of the library: frames of each kind without libgcc =="
  bygcc() { sed -n 's/.* \([0-9]*\) walk(s) by libgcc.*/\1/p' "$W/err" | tail -1; }
  rules() { sed -n 's/.* \([0-9]*\) frame rule(s) made.*/\1/p' "$W/err" | tail -1; }
  unwound() {   # unwound <program> <mode> <label>
    session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$1" "$2"; finish
    echo "  $3:"; all_right; ok "walks by libgcc" "$(bygcc)" 0
  }
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths" frames; finish
  if [ "$(rules)" = 0 ]; then
    skip "the library unwinds with libgcc alone (-DPINSIGHT_CCT_UNWIND_LIBGCC)"; continue
  fi
  echo "  gcc -O2, frames:"
  atleast "records" "$(st records)" 100
  all_right; ok "walks by libgcc" "$(bygcc)" 0
  if readelf --debug-dump=frames "$W/cc_paths" 2>/dev/null | grep -q DW_CFA_def_cfa_expression; then
    echo "  (the program has a frame whose cfa is the word at rbp - 8)"
  else
    skip "the compiler made no frame whose cfa is an expression"
  fi
  cc -O0 -g -o "$W/cc_paths_O0" "$HERE/cc_paths.c" "$PINSIGHT_LIB" -Wl,-rpath,"$(dirname "$PINSIGHT_LIB")" -lpthread
  unwound "$W/cc_paths_O0" basic "gcc -O0 (every frame with rbp), basic"
  unwound "$W/cc_paths_O0" frames "gcc -O0, frames"
  CL=${CLANG:-clang}
  if ! command -v "$CL" >/dev/null; then
    skip "no compiler $CL (CLANG)"
  elif "$CL" -O2 -g -fno-optimize-sibling-calls -o "$W/cc_paths_clang" "$HERE/cc_paths.c" "$PINSIGHT_LIB" -Wl,-rpath,"$(dirname "$PINSIGHT_LIB")" -lpthread 2>"$W/cc.err"; then
    unwound "$W/cc_paths_clang" basic "$CL -O2, basic"
    unwound "$W/cc_paths_clang" frames "$CL -O2, frames"
  else
    ok "$CL -O2: compile cc_paths.c" failed ok; sed 's/^/    /' "$W/cc.err" | head -20
  fi
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths" signal; finish
  ok "a signal handler on a stack of its own: walks by libgcc, one per record in it" "$(bygcc)" 80
  ok "records with another path" "$(st wrong)" 0
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths" sigstub; finish
  echo "  a signal handler that returns through a stub without CFI (libgcc knows it by its bytes):"
  ok "records" "$(st records)" 160
  all_right
  atleast "walks by libgcc (through the stub)" "$(bygcc)" 1
  ;;
C11)
  echo "== C11: a library unloaded and another one loaded at its addresses =="
  unl() { sed -n 's/.* \([0-9]*\) unload(s) seen.*/\1/p' "$W/err" | tail -1; }
  if ! nm -D "$PINSIGHT_LIB" | grep -qw 'T dlclose'; then
    skip "the library unwinds with libgcc alone (no rules, no dlclose of its own)"; continue
  fi
  cc -shared -fPIC -DFRAME=0x18 -DSLOT=0x10 -o "$W/libunl_a.so" "$HERE/cc_unload.S" &&
  cc -shared -fPIC -DFRAME=0x118 -DSLOT=0x18 -o "$W/libunl_b.so" "$HERE/cc_unload.S" &&
  cc -O2 -g -fno-optimize-sibling-calls -fno-omit-frame-pointer -o "$W/cc_paths_fp" "$HERE/cc_paths.c" \
     "$PINSIGHT_LIB" -Wl,-rpath,"$(dirname "$PINSIGHT_LIB")" -lpthread -ldl || { echo "compile failed"; exit 1; }
  session; PINSIGHT_CALLING_CONTEXT_STATS=1 run "$W/cc_paths_fp" unload "$W/libunl_a.so" "$W/libunl_b.so"; finish
  if ! grep -q '^SAME_ADDRESS 1' "$W/err"; then
    skip "the second library was not loaded at the first one's address"; continue
  fi
  ok "records (3 through each library)" "$(st records)" 6
  all_right
  atleast "unloads seen by PInsight's dlclose (the program's two)" "$(unl)" 2
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77   # every case was skipped, or none ran
exit 0
