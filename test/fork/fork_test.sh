#!/bin/bash
# A fork: PInsight is off in the child, which writes no record of PInsight's,
# and LTTng is carried over the fork with its own fork functions, so the child
# ends cleanly; the parent goes on as before. (Until 2026-12 a child that left
# through exit() never ended: the library's destructor joined the control
# thread, which a forked child does not have.)
# (design: pinsight-eval/docs/design/hybrid_review_2026-12.md, F1, D81, D84)
#
#   K1  C: 20 forks, each child returns from main; and 20 that call _exit()
#   K2  OpenMP: regions before the fork, in the child and after it; the child
#       ends with status 0 (without LTTng's fork handling LTTng's destructor
#       crashed in it: status 139)
#   K3  Python, TRACING: calls before the fork, in the child (which ends with
#       sys.exit) and after it
#   K4  Python, sampling only: the same program, spinning 0.3 s per phase
#   K5  Python, TRACING and sampling: multiprocessing pools with the start
#       methods fork and forkserver
#   K6  Python, TRACING and sampling every 1 ms: 40 forks while a second
#       thread runs Python code
#   K7  K1's and K2's programs with LTTng's own liblttng-ust-fork.so
#       preloaded as well: PInsight leaves LTTng's fork handling to it (done
#       twice, a fork took 300 ms; the 20 forks must take less than 3 s)
#   K8  OpenMP: the child forks again, and the grandchild runs regions
#
# Usage: ./fork_test.sh [K1 K3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        CLANG         default clang (a clang whose OpenMP runtime has OMPT)
#        PYTHON        default python3 (3.12 or newer)
#        LIMIT         seconds a program may take, default 60
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}; PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null || { echo "fork test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "fork test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
S=forktest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-K1 K2 K3 K4 K5 K6 K7 K8}
PASS=0; FAIL=0; SKIP=0
LIMIT=${LIMIT:-60}   # seconds a program may take; a child that does not end is killed
PRELOAD=$PINSIGHT_LIB

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); [ -z "${2:-}" ] || sed 's/^/      /' "$2" | head -20; }   # $2: a file to show
session() {
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  lttng enable-event -u -c ch -s $S '*pinsight*:*' >/dev/null; lttng start $S >/dev/null
  : > "$W/kids"
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
count() { grep -c " $1:$2: " "$W/t.txt"; }
OMP=ompt_pinsight_lttng_ust; PY=pysysmon_pinsight_lttng_ust; EE=pinsight_enter_exit_lttng_ust
have_python() { command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))'; }
# clang, an OpenMP runtime it can link (probed once), and OpenMP in the library
have_openmp() {
  if [ -z "${HAVE_OMP:-}" ]; then
    HAVE_OMP=no
    command -v "$CLANG" >/dev/null && nm -D "$PINSIGHT_LIB" | grep -q ompt_start_tool &&
      printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
      "$CLANG" -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null && HAVE_OMP=yes
  fi
  [ "$HAVE_OMP" = yes ]; }
# run: the program with PInsight, stdout in $W/out, stderr in $W/err; RC is
# its exit status (124: it did not end in $LIMIT seconds)
run() { timeout -k 2 $LIMIT env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PRELOAD" "$@" >"$W/out" 2>"$W/err"; RC=$?; kids; }
py() { timeout -k 2 $LIMIT env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
  "$PYTHON" -W ignore::DeprecationWarning -m pinsight "$@" >"$W/out" 2>"$W/err"; RC=$?; kids; }
# records that carry the process id of a child: the ids the programs printed
# since the session began
kids() { sed -n 's/^child \([0-9]*\) status.*/\1/p' "$W/out" >> "$W/kids"; }
child_records() { local n=0 p; for p in $(cat "$W/kids"); do
  n=$((n + $(grep -c -E " (pid|tid) = $p[,} ]" "$W/t.txt"))); done; echo $n; }
children() { grep -c '^child [0-9]* status 0$' "$W/out"; }

for C in $CASES; do
case $C in
K1)
  echo "== K1: C, 20 children return from main, 20 call _exit() =="
  command -v cc >/dev/null || { skip "no cc"; continue; }
  cc -O1 -o "$W/fork_exit" "$HERE/fork_exit.c" || { fail "compile of fork_exit.c failed"; continue; }
  cfg '[MPI.tracing]' '    trace_mode = TRACING'; session
  run "$W/fork_exit" 20
  ok "children that left through exit(): program ended" "$RC" 0
  ok "children with status 0" "$(children)" 20
  run "$W/fork_exit" 20 x
  ok "children that left through _exit(): program ended" "$RC" 0
  ok "children with status 0" "$(children)" 20
  finish
  ok "exit markers (one per run of the program, none of a child)" "$(count $EE exit_pinsight)" 2
  ok "records of a child" "$(child_records)" 0
  ;;
K2)
  echo "== K2: OpenMP regions before the fork, in the child, after it =="
  have_openmp || { skip "no clang or no OpenMP in the library"; continue; }
  "$CLANG" -fopenmp -g -O1 -o "$W/fork_omp" "$HERE/fork_omp.c" 2>"$W/cc.err" || { fail "compile of fork_omp.c failed" "$W/cc.err"; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'; session
  run "$W/fork_omp"; finish
  ok "program ended" "$RC" 0
  ok "child ran its regions" "$(grep -c '^child sum 9$' "$W/out")" 1
  ok "children with status 0" "$(children)" 1
  ok "parallel_begin records of a team of two (the parent's two regions)" "$(grep " $OMP:parallel_begin: " "$W/t.txt" | grep -c 'team_size = 2,')" 2
  ok "parallel_begin and parallel_end records differ by" "$(( $(count $OMP parallel_begin) - $(count $OMP parallel_end) ))" 0
  ok "records of the child" "$(child_records)" 0
  ;;
K3)
  echo "== K3: Python, TRACING: calls before the fork, in the child, after it =="
  have_python || { skip "no Python 3.12+ or no extension"; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING'; session
  py "$HERE/py_fork.py"; finish
  ok "program ended" "$RC" 0
  ok "child ended through sys.exit" "$(grep -c '^child done$' "$W/out")" 1
  ok "children with status 0" "$(children)" 1
  ok "function_begin of work (the parent's 40 calls)" "$(grep " $PY:function_begin: " "$W/t.txt" | grep -c 'qualname = "work"')" 40
  ok "function_end of work" "$(grep " $PY:function_end: " "$W/t.txt" | grep -c 'qualname = "work"')" 40
  ok "records of the child" "$(child_records)" 0
  ;;
K4)
  echo "== K4: Python, sampling only: 0.3 s before the fork, in the child, after it =="
  have_python || { skip "no Python 3.12+ or no extension"; continue; }
  cfg '[Python.tracing]' '    trace_mode = OFF' '[Python.sampling]' '    interval_us = 10000'; session
  py "$HERE/py_fork.py" 0.3; finish
  ok "program ended" "$RC" 0
  ok "children with status 0" "$(children)" 1
  # 0.9 s in the parent (it waits 0.3 s for the child) at 10 ms
  atleast "samples of the parent" "$(count $PY stack_sample)" 60
  ok "records of the child" "$(child_records)" 0
  ok "sampler summaries on stderr (the parent's only)" "$(grep -c "probe 'python_stack' summary" "$W/err")" 1
  ;;
K5)
  echo "== K5: Python, TRACING and sampling: multiprocessing pools =="
  have_python || { skip "no Python 3.12+ or no extension"; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[Python.sampling]' '    interval_us = 10000'
  for m in fork forkserver; do
    py "$HERE/py_pool.py" $m
    ok "pool with start method $m: program ended" "$RC" 0
    ok "its result" "$(grep -c '^py_pool done 328350$' "$W/out")" 1
  done
  ;;
K6)
  echo "== K6: Python, TRACING and sampling every 1 ms: 40 forks, a second thread running =="
  have_python || { skip "no Python 3.12+ or no extension"; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[Python.sampling]' '    interval_us = 1000'
  py "$HERE/py_fork_many.py" 40
  ok "program ended" "$RC" 0
  ok "all children ended with status 0" "$(grep -c '^py_fork_many done forks 40 bad 0$' "$W/out")" 1
  ;;
K7)
  echo "== K7: with liblttng-ust-fork.so preloaded as well (LTTng's rule for a program that forks) =="
  FORKLIB=$(ldconfig -p | sed -n 's/.*=> \(.*liblttng-ust-fork\.so[.0-9]*\)$/\1/p' | head -1)
  [ -n "$FORKLIB" ] || { skip "liblttng-ust-fork.so not found"; continue; }
  command -v cc >/dev/null || { skip "no cc"; continue; }
  cc -O1 -o "$W/fork_exit" "$HERE/fork_exit.c" || { fail "compile of fork_exit.c failed"; continue; }
  PRELOAD="$FORKLIB $PINSIGHT_LIB"
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'; session
  T0=$(date +%s%N); run "$W/fork_exit" 20; T1=$(date +%s%N)
  ok "children that left through exit(): program ended" "$RC" 0
  ok "children with status 0" "$(children)" 20
  MS=$(( (T1 - T0) / 1000000 ))
  if [ $MS -lt 3000 ]; then echo "  [PASS] the 20 forks took $MS ms (less than 3000)"; PASS=$((PASS+1))
  else echo "  [FAIL] the 20 forks took $MS ms: LTTng's fork handling done twice?"; FAIL=$((FAIL+1)); fi
  if ! have_openmp; then skip "no clang or no OpenMP in the library"
  elif ! "$CLANG" -fopenmp -g -O1 -o "$W/fork_omp" "$HERE/fork_omp.c" 2>"$W/cc.err"; then
    fail "compile of fork_omp.c failed" "$W/cc.err"
  else
    run "$W/fork_omp"
    ok "OpenMP: program ended" "$RC" 0
    ok "OpenMP: child ran its regions" "$(grep -c '^child sum 9$' "$W/out")" 1
    ok "OpenMP: children with status 0" "$(children)" 1
  fi
  finish; PRELOAD=$PINSIGHT_LIB
  ok "records of a child" "$(child_records)" 0
  ;;
K8)
  echo "== K8: OpenMP, the child forks again and the grandchild runs regions =="
  have_openmp || { skip "no clang or no OpenMP in the library"; continue; }
  "$CLANG" -fopenmp -g -O1 -o "$W/fork_omp" "$HERE/fork_omp.c" 2>"$W/cc.err" || { fail "compile of fork_omp.c failed" "$W/cc.err"; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'; session
  run "$W/fork_omp" 2; finish
  ok "program ended" "$RC" 0
  ok "child and grandchild ran their regions" "$(grep -c '^child sum 9$' "$W/out")" 2
  ok "child and grandchild with status 0" "$(children)" 2
  ok "parallel_begin records of a team of two (the parent's two regions)" "$(grep " $OMP:parallel_begin: " "$W/t.txt" | grep -c 'team_size = 2,')" 2
  ok "records of the child and the grandchild" "$(child_records)" 0
  ;;
*) echo "unknown case $C"; FAIL=$((FAIL+1)) ;;
esac
done
echo "fork test: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
