#!/bin/bash
# The defaults for all domains, [Tracing.default] and [Sampling.default], at
# run time (design: pinsight-eval/docs/design/thread_management_step5_design.md).
# The parsing rules are tested in test/trace_config_parse (cases DF1-DF11).
#
#   D1  [Sampling.default] alone starts the Python stack probe; a domain's own
#       interval_us = 0 keeps it off
#   D2  a reload that sets the default interval reaches a running program
#   D3  a probe's minimum interval: a default interval below it is raised, an
#       interval of the domain's own section is taken as written
#   D4  [Tracing.default] OFF with [MPI.tracing] TRACING traces MPI only; the
#       process and thread records are still written
#   D5  a reload that changes the default mode reaches a running program
#
# Usage: ./config_default_test.sh [D1 D2 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so);
#                      the Python cases need the pinsight package next to it
#        CLANG         C compiler with OpenMP that uses libomp (default clang)
#        MPICC, MPIRUN default mpicc, mpirun; mpicc is made to use $CLANG
#        PYTHON        default python3
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}; PYTHON=${PYTHON:-python3}
MPICC=${MPICC:-mpicc}; MPIRUN=${MPIRUN:-mpirun}
export OMPI_CC=$CLANG MPICH_CC=$CLANG
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null || { echo "config_default test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "config_default test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
LIBDIR=$(cd "$(dirname "$PINSIGHT_LIB")" && pwd)
TI=$ROOT/test/thread_identity   # programs shared with the thread identity test
S=cfgdef
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-D1 D2 D3 D4 D5}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() { # $@ = providers to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch -s $S "$p:*" >/dev/null; done
  lttng add-context -u -c ch -s $S -t vpid -t vtid >/dev/null && lttng start $S >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
count() { grep -c " $1:$2: " "$W/t.txt"; }   # records of provider $1, event $2
OMP=ompt_pinsight_lttng_ust; PY=pysysmon_pinsight_lttng_ust; MPI=pmpi_pinsight_lttng_ust
THR=pinsight_thread_lttng_ust; EE=pinsight_enter_exit_lttng_ust
have_python() { [ -e "$LIBDIR/_pinsight_python.so" ] && "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null; }
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
pyrun() { PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$@" >"$W/out" 2>"$W/err"; }
handles_usr1() { # wait (at most 10 s) until process $1 catches SIGUSR1: PInsight has started in it
  local i m; for i in $(seq 200); do
    m=$(sed -n 's/^SigCgt:[[:space:]]*//p' "/proc/$1/status" 2>/dev/null) || return 1
    [ -n "$m" ] && [ $(( 0x$m & 0x200 )) -ne 0 ] && return 0; sleep 0.05
  done; return 1; }
# ticks the Python stack probe was due for: taken + missed, from its summary
due() { sed -n "s/.*probe 'python_stack' summary: ticks=\([0-9]*\) missed=\([0-9]*\).*/\1 \2/p" "$W/err" | awk '{print $1 + $2}'; }

for c in $CASES; do case $c in
D1)
  echo "== D1: [Sampling.default] starts the Python stack probe =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  cfg '[Python.tracing]' '    trace_mode = STANDBY'
  session $PY; pyrun "$TI/py_threads.py" 1.5; finish
  ok "no sampling section: stack samples" "$(count $PY stack_sample)" 0
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Sampling.default]' '    interval_us = 10000'
  session $PY; pyrun "$TI/py_threads.py" 1.5; finish
  ok "[Sampling.default] interval_us = 10000: stack samples recorded (1 = yes)" "$([ "$(count $PY stack_sample)" -gt 20 ] && echo 1 || echo 0)" 1
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Python.sampling]' '    interval_us = 0' \
      '[Sampling.default]' '    interval_us = 10000'
  session $PY; pyrun "$TI/py_threads.py" 1.5; finish
  ok "... with [Python.sampling] interval_us = 0: stack samples" "$(count $PY stack_sample)" 0
  ;;
D2)
  echo "== D2: a reload of the default interval reaches a running program =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Sampling.default]' '    interval_us = 0'
  session $PY
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$TI/py_threads.py" 4 >"$W/out" 2>"$W/err" &
  PID=$!
  if handles_usr1 $PID; then
    sleep 1; lttng rotate $S >/dev/null 2>&1   # what was recorded before the reload
    BEFORE=$("$BT" "$W/tr" 2>/dev/null | grep -c " $PY:stack_sample: ")
    cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Sampling.default]' '    interval_us = 10000'
    kill -USR1 $PID
  else BEFORE=-1; fi
  wait $PID; finish
  ok "before the reload (default interval 0): stack samples" "$BEFORE" 0
  ok "after the reload (default interval 10000): stack samples recorded (1 = yes)" "$([ "$(count $PY stack_sample)" -gt 20 ] && echo 1 || echo 0)" 1
  ;;
D3)
  echo "== D3: the minimum interval of a probe =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  # 2 s. At the probe's minimum, 5000 us, about 400 ticks are due; at 100 us
  # about 20000.
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Sampling.default]' '    interval_us = 100'
  session $PY; pyrun "$TI/py_threads.py" 2; finish
  ok "default interval 100 us: notices that it was raised" "$(grep -c "runs at its minimum interval, 5000 us" "$W/err")" 1
  ok "default interval 100 us: ticks due in 2 s are those of 5000 us (1 = yes)" "$(d=$(due); [ -n "$d" ] && [ "$d" -gt 100 ] && [ "$d" -lt 1000 ] && echo 1 || echo "0 ($d)")" 1
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Python.sampling]' '    interval_us = 100'
  session $PY; pyrun "$TI/py_threads.py" 2; finish
  ok "[Python.sampling] interval_us = 100: notices" "$(grep -c "runs at its minimum interval" "$W/err")" 0
  ok "[Python.sampling] interval_us = 100: ticks due in 2 s are those of 100 us (1 = yes)" "$(d=$(due); [ -n "$d" ] && [ "$d" -gt 5000 ] && echo 1 || echo "0 ($d)")" 1
  ;;
D4)
  echo "== D4: [Tracing.default] OFF, [MPI.tracing] TRACING =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  if ! command -v "${CLANG%% *}" >/dev/null; then skip "no $CLANG (the compiler under $MPICC)"; continue; fi
  if ! { printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' | $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null; }; then
    skip "$CLANG has no OpenMP runtime"; continue; fi
  $MPICC -fopenmp -g -O1 -o "$W/mpi_omp" "$TI/mpi_omp.c" -lpthread 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[Tracing.default]' '    trace_mode = OFF' '[MPI.tracing]' '    trace_mode = TRACING'
  session $MPI $OMP $THR $EE
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
  ok "ranks that finished" "$(grep -c '^mpi_omp rank [01]: 3 100 1$' "$W/out")" 2
  ok "MPI records (1 = some)" "$([ "$(grep -c " $MPI:" "$W/t.txt")" -gt 0 ] && echo 1 || echo 0)" 1
  ok "OpenMP records" "$(grep -c " $OMP:" "$W/t.txt")" 0
  ok "enter_pinsight records (one per rank)" "$(count $EE enter_pinsight)" 2
  ok "exit_pinsight records (one per rank)" "$(count $EE exit_pinsight)" 2
  ok "thread_info records (1 = some)" "$([ "$(count $THR thread_info)" -gt 0 ] && echo 1 || echo 0)" 1
  # the same program without the default section: OpenMP is traced
  cfg '[MPI.tracing]' '    trace_mode = TRACING'
  session $MPI $OMP
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
  ok "without [Tracing.default]: OpenMP records (1 = some)" "$([ "$(grep -c " $OMP:" "$W/t.txt")" -gt 0 ] && echo 1 || echo 0)" 1
  ;;
D5)
  echo "== D5: a reload of the default mode reaches a running program =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  cfg '[Tracing.default]' '    trace_mode = STANDBY'
  session $PY
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$TI/py_threads.py" 4 >"$W/out" 2>"$W/err" &
  PID=$!
  if handles_usr1 $PID; then
    sleep 1; lttng rotate $S >/dev/null 2>&1   # what was recorded before the reload
    BEFORE=$("$BT" "$W/tr" 2>/dev/null | grep -c " $PY:function_begin: ")
    cfg '[Tracing.default]' '    trace_mode = TRACING'
    kill -USR1 $PID
  else BEFORE=-1; fi
  wait $PID; finish
  ok "before the reload (default mode STANDBY): function records" "$BEFORE" 0
  ok "after the reload (default mode TRACING): function records (1 = some)" "$([ "$(count $PY function_begin)" -gt 0 ] && echo 1 || echo 0)" 1
  ;;
*) echo "unknown case $c"; FAIL=$((FAIL+1));;
esac; done

echo
echo "$PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
