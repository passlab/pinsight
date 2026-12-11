#!/bin/bash
# The readers of a trace that know about threads, and the check of the
# TraceCompass XML analyses against the records the library writes
# (design: pinsight-eval/docs/design/thread_management_step6_design.md).
#
#   A1  analysis/tc/check_xml.py: every field an XML analysis reads is a field
#       of the event's record; a field that is not is reported
#   A2  analysis/thread_table.py on Python threads that call OpenMP
#   A3  ... on MPI + OpenMP, two ranks: threads numbered per process
#   A4  ... on a trace without the thread provider
#   A5  analysis/phase_detect.py reads a trace of two processes
#
# Usage: ./analysis_test.sh [A1 A2 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so);
#                      the Python cases need the pinsight package next to it
#        CLANG, MPICC, MPIRUN, PYTHON   as in test/thread_identity
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}; PYTHON=${PYTHON:-python3}
MPICC=${MPICC:-mpicc}; MPIRUN=${MPIRUN:-mpirun}
export OMPI_CC=$CLANG MPICH_CC=$CLANG
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
LIBDIR=$(cd "$(dirname "$PINSIGHT_LIB")" && pwd)
TI=$ROOT/test/thread_identity; AN=$ROOT/analysis
S=antest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-A1 A2 A3 A4 A5}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() { # $@ = event patterns to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch "$p" >/dev/null; done
  lttng start >/dev/null
}
finish() { lttng destroy $S >/dev/null; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
have_python() { [ -e "$LIBDIR/_pinsight_python.so" ] && "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null; }
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
build_ompwork() { [ -e "$W/libompwork.so" ] || $CLANG -fopenmp -g -O1 -shared -fPIC -o "$W/libompwork.so" "$TI/ompwork.c"; }
pyrun() { PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$@" >"$W/out" 2>"$W/err"; }
# the thread table of the trace as JSON, and a number computed from its rows
table() { "$PYTHON" "$AN/thread_table.py" --json "$W/tr" > "$W/tt.json" 2>"$W/tt.err"; }
tt() { "$PYTHON" - "$W/tt.json" "$@" <<'PY'
import json, sys, collections
t = json.load(open(sys.argv[1]))["tables"][0]
names = [c["name"] for c in t["columns"]]
rows = [dict(zip(names, r)) for r in t["rows"]]
q = sys.argv[2]
if q == "labels":            # label=count, sorted
    c = collections.Counter(r["label"] for r in rows)
    print(",".join(f"{k}={v}" for k, v in sorted(c.items())))
elif q == "processes":
    print(len({(r["host"], r["pid"]) for r in rows}))
elif q == "nums_bad":        # processes whose threads are not numbered 0..n-1
    by = collections.defaultdict(list)
    for r in rows: by[(r["host"], r["pid"])].append(r["num"])
    print(sum(1 for v in by.values() if sorted(v) != list(range(len(v)))))
elif q == "roles":
    c = collections.Counter(r["role"] for r in rows)
    print(",".join(f"{k}={v}" for k, v in sorted(c.items())))
elif q == "silent_app":      # application threads without a record of their own
    print(sum(1 for r in rows if r["role"] == "application" and r["records"] == 0))
elif q == "domains_of":      # the domains text of the threads with this label
    print(";".join(sorted(r["domains"] for r in rows if r["label"] == sys.argv[3])))
PY
}

for c in $CASES; do case $c in
A1)
  echo "== A1: the XML analyses read only fields their records have =="
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  build_ompwork || { ok "compile" failed ok; continue; }
  $CLANG -g -O1 -o "$W/loadomp" -x c - -ldl 2>/dev/null <<'C' || true
#include <dlfcn.h>
int main(int c, char **v) { void *h = dlopen(v[1], RTLD_NOW); long (*f)(int) = dlsym(h, "ompwork"); return f(10) < 0; }
C
  session '*pinsight*'
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/loadomp" "$W/libompwork.so" >/dev/null 2>&1
  finish
  TR=$(dirname "$(find "$W/tr" -name metadata | head -1)")
  "$PYTHON" "$AN/tc/check_xml.py" --trace "$TR" "$AN"/tc/*.xml > "$W/chk" 2>&1; RC=$?
  ok "check_xml.py on analysis/tc/*.xml: exit status" "$RC" 0
  ok "... analyses checked" "$(grep -c 'event handlers and transitions' "$W/chk")" "$(ls "$AN"/tc/*.xml | wc -l)"
  ok "... handlers that read a field their record lacks" "$(grep -c ': no field ' "$W/chk")" 0
  # the checker must see a field that is not there: one field renamed in a copy
  sed 's/value="parallel_codeptr"/value="parallel_codeptr_gone"/' "$AN/tc/pinsight_omp_pattern_analysis.xml" > "$W/bad_pattern.xml"
  sed '0,/<stateAttribute type="eventField" value="mpirank" \/>/s//<stateAttribute type="eventField" value="mpirank_gone" \/>/' "$AN/tc/pinsight_analysis.xml" > "$W/bad_handler.xml"
  "$PYTHON" "$AN/tc/check_xml.py" --trace "$TR" "$W/bad_pattern.xml" > "$W/chk2" 2>&1; RC=$?
  ok "a pattern that reads a field that does not exist: exit status" "$RC" 1
  ok "... the field is named (1 = yes)" "$(grep -c 'no field parallel_codeptr_gone' "$W/chk2" | awk '{print ($1 > 0)}')" 1
  "$PYTHON" "$AN/tc/check_xml.py" --trace "$TR" "$W/bad_handler.xml" > "$W/chk3" 2>&1; RC=$?
  ok "a location that reads a field that does not exist: exit status" "$RC" 1
  ok "... the field is named (1 = yes)" "$(grep -c 'no field mpirank_gone' "$W/chk3" | awk '{print ($1 > 0)}')" 1
  ;;
A2)
  echo "== A2: thread table, Python threads that call OpenMP =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  build_ompwork || { ok "compile" failed ok; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'; pyrun "$TI/py_omp.py" "$W/libompwork.so"; finish
  table
  ok "threads by label" "$(tt labels)" "OpenMP 1=2,PInsight=1,Python 2=1,main=1"
  ok "threads by role" "$(tt roles)" "application=4,utility=1"
  ok "domains of the main thread" "$(tt domains_of main)" "OpenMP:0,Python:1"
  ok "domains of the second Python thread" "$(tt domains_of 'Python 2')" "OpenMP:0,Python:2"
  ok "processes whose threads are not numbered 0, 1, 2, ..." "$(tt nums_bad)" 0
  ok "application threads without a record" "$(tt silent_app)" 0
  ok "text output: lines of threads" "$("$PYTHON" "$AN/thread_table.py" "$W/tr" 2>/dev/null | grep -c ' application \| utility ')" 5
  ok "CSV output: rows" "$("$PYTHON" "$AN/thread_table.py" --csv "$W/tr" 2>/dev/null | tail -n +2 | grep -c .)" 5
  ;;
A3)
  echo "== A3: thread table, MPI + OpenMP, two ranks =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  $MPICC -fopenmp -g -O1 -o "$W/mpi_omp" "$TI/mpi_omp.c" -lpthread 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
  table
  ok "processes" "$(tt processes)" 2
  # per rank: the main thread, the OpenMP worker, the program's own pthread
  # (MPI is the only domain that used it), PInsight's control thread
  ok "threads by label" "$(tt labels)" "MPI=2,OpenMP 1=2,PInsight=2,main=2"
  ok "domains of the main threads" "$(tt domains_of main)" "MPI,OpenMP:0;MPI,OpenMP:0"
  ok "processes whose threads are not numbered 0, 1, 2, ..." "$(tt nums_bad)" 0
  ok "application threads without a record" "$(tt silent_app)" 0
  ;;
A4)
  echo "== A4: thread table of a trace without the thread provider =="
  $CLANG -fopenmp -g -O1 -o "$W/omp_threads" "$TI/omp_threads.c" || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session 'ompt_pinsight_lttng_ust:*'
  PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/omp_threads" >"$W/out" 2>"$W/err"; finish
  table
  ok "threads listed from their records" "$(tt labels)" "thread=4"
  ok "their role is not known" "$(tt roles)" "?=4"
  ok "text output says how to get the thread records (1 = yes)" "$("$PYTHON" "$AN/thread_table.py" "$W/tr" 2>/dev/null | grep -c 'enable pinsight_thread_lttng_ust')" 1
  ;;
A5)
  echo "== A5: phase_detect.py on a trace of two processes =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  $MPICC -fopenmp -g -O1 -o "$W/mpi_omp" "$TI/mpi_omp.c" -lpthread 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
  "$PYTHON" "$AN/phase_detect.py" "$W/tr" > "$W/pd" 2>"$W/pd.err"; RC=$?
  ok "exit status" "$RC" 0
  ok "it printed a result (1 = yes)" "$([ -s "$W/pd" ] && echo 1 || echo 0)" 1
  ;;
*) echo "unknown case $c"; FAIL=$((FAIL+1));;
esac; done

echo
echo "$PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
