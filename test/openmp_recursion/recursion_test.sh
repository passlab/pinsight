#!/bin/bash
# Rate control and begin/end balance when a parallel region nests in itself on
# one thread (recursion), plus the end-of-run records of the OpenMP runtime.
#
# omp_recur.c: descend(4) called 30 times; every level opens the same parallel
# region with 2 threads and thread 0 recurses. The compiler gives the region
# two return addresses: one for the call from main (30 instances) and one for
# the recursive calls (90 instances).
#
# Checks:
#   R1  no limit: 120 regions (+1 initial region), every begin has its end,
#       every thread has thread_begin and thread_end
#   R2  max_num_traces = 10 on the recursive region: exactly 10 of its 90
#       instances traced (not 10 + nesting depth), all pairs balanced
#   R3  tracing_rate = 3 on the recursive region: exactly 30 of 90
#   R4  descend(40) twice: 80 regions nested 40 deep on one thread. Every
#       record of the recursive region names it, at its begin and at its end
#       (the thread's context is right at every depth and after every return)
#
# Usage: ./recursion_test.sh   (env: PINSIGHT_LIB, CLANG)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB (build with PINSIGHT_OPENMP=TRUE)"; exit 1; }
# a prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test
skip_all() { echo "openmp_recursion: SKIPPED ($1)"; exit 77; }
command -v lttng >/dev/null || skip_all "no lttng"
[ -n "$BT" ] || skip_all "no babeltrace2 or babeltrace"
command -v "${CLANG%% *}" >/dev/null || skip_all "no compiler $CLANG (CLANG)"
nm -D "$PINSIGHT_LIB" | grep -q ' T ompt_start_tool$' || skip_all "$PINSIGHT_LIB is built without OpenMP"
S=omprec
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
  $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null || skip_all "$CLANG has no OpenMP runtime (omp.h, libomp)"
$CLANG -fopenmp -g -O1 -o "$W/omp_recur" "$HERE/omp_recur.c" || { echo "compile failed"; exit 1; }
PASS=0; FAIL=0
ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
run() { # $1 = config file, then the program's arguments; trace text goes to $W/t.txt
  local cfg=$1; shift
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null &&
    lttng enable-event -u -c ch -s $S 'ompt_pinsight_lttng_ust:*' >/dev/null && lttng start $S >/dev/null
  # setarch -R: fixed load address, so the region's address can go in a config
  PINSIGHT_CONFIG_FILE="$cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" setarch -R "$W/omp_recur" "$@" >"$W/out" 2>"$W/err"
  lttng destroy $S >/dev/null
  "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
}
n() { grep -c "ompt_pinsight_lttng_ust:$1:" "$W/t.txt"; }
unbalanced() { # number of event kinds whose begin and end counts differ
  sed -E 's/.*lttng_ust:([A-Za-z_0-9]+):.*/\1/' "$W/t.txt" | sort | uniq -c |
    awk '{b[$2]=$1} END{bad=0; for(k in b) if(k ~ /_begin$/){e=k; sub(/_begin$/,"_end",e); if(b[e]!=b[k]) bad++} print bad}'
}
printf '[OpenMP.tracing]\n    trace_mode = TRACING\n' > "$W/all.cfg"
echo "== R1: no limit =="
run "$W/all.cfg"
ok "parallel_begin" "$(n parallel_begin)" 121
ok "begin/end kinds that differ" "$(unbalanced)" 0
ok "thread_end == thread_begin" "$(n thread_end)" "$(n thread_begin)"
# the recursive region = the parallel_codeptr with the most parallel_begin records
CP=$(grep "parallel_begin:" "$W/t.txt" | grep -o "parallel_codeptr = 0x[0-9A-F]*" | sort | uniq -c | sort -rn | head -1 | awk '{print $4}')
rec() { grep "parallel_$1:" "$W/t.txt" | grep -c "parallel_codeptr = $CP,"; }
ok "recursive region instances" "$(rec begin)" 90
echo "== R2: max_num_traces = 10 on the recursive region =="
printf '[OpenMP.tracing]\n    trace_mode = TRACING\n[Lexgion(%s)]\n    max_num_traces = 10\n' "$CP" > "$W/max.cfg"
run "$W/max.cfg"
ok "recursive region traced" "$(rec begin)" 10
ok "its ends" "$(rec end)" 10
ok "begin/end kinds that differ" "$(unbalanced)" 0
echo "== R3: tracing_rate = 3 on the recursive region =="
printf '[OpenMP.tracing]\n    trace_mode = TRACING\n[Lexgion(%s)]\n    tracing_rate = 3\n' "$CP" > "$W/rate.cfg"
run "$W/rate.cfg"
ok "recursive region traced" "$(rec begin)" 30
ok "its ends" "$(rec end)" 30
ok "begin/end kinds that differ" "$(unbalanced)" 0
echo "== R4: 40 levels deep =="
run "$W/all.cfg" 40 2
ok "program output" "$(cat "$W/out")" "omp_recur depth 40 calls 2 work 160"
ok "parallel_begin" "$(n parallel_begin)" 81
CP=$(grep "parallel_begin:" "$W/t.txt" | grep -o "parallel_codeptr = 0x[0-9A-F]*" | sort | uniq -c | sort -rn | head -1 | awk '{print $4}')
ok "recursive region begins, ends" "$(rec begin),$(rec end)" "78,78"
ok "begin/end kinds that differ" "$(unbalanced)" 0
echo; [ $FAIL -eq 0 ] && echo "ALL PASS ($PASS)" || echo "$FAIL FAILED, $PASS passed"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77   # no check ran
exit 0
