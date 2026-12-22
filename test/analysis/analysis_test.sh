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
#   A6  analysis/calling_context.py on MPI + OpenMP, two ranks: the paths of
#       each event with calls and time, added up over the two processes
#       (whose node ids are the same numbers for different nodes); a path
#       has the program's functions only, --raw has every frame
#   A7  ... its other outputs: the call tree, folded stacks, one node frame
#       by frame, JSON; the messages for an event and a node that are not
#       there; no name is taken from a program file that is not the build
#       that ran, or that is gone
#   A8  ... on a trace of a run without calling_context = on
#   A9  ... on a Python program that calls an OpenMP library: the path of a
#       region has the Python functions in place of the interpreter's frames
#       (every function recorded; one function recorded; none, MONITORING)
#   A10 the same program with Python sampling on as well: no record lost,
#       the samples agree with the function records (the recorded functions
#       in a sample's stack are those open on its thread), the paths of the
#       regions as in A9; and with one function recorded, the samples still
#       have the whole stack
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
# every case: a session, a reader (Python, which runs babeltrace2), and a
# program built with $CLANG (directly or under $MPICC)
command -v lttng >/dev/null || { echo "analysis test: SKIPPED (no lttng)"; exit 77; }
command -v babeltrace2 >/dev/null || { echo "analysis test: SKIPPED (no babeltrace2, which the readers run)"; exit 77; }
command -v "$PYTHON" >/dev/null || { echo "analysis test: SKIPPED (no $PYTHON)"; exit 77; }
command -v "${CLANG%% *}" >/dev/null || { echo "analysis test: SKIPPED (no $CLANG)"; exit 77; }
PROBE=$(mktemp /tmp/antest_probe.XXXXXX)
printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
  $CLANG -fopenmp -x c -o "$PROBE" - 2>/dev/null; PROBE_RC=$?; rm -f "$PROBE"
[ $PROBE_RC -eq 0 ] || { echo "analysis test: SKIPPED ($CLANG has no OpenMP runtime)"; exit 77; }
LIBDIR=$(cd "$(dirname "$PINSIGHT_LIB")" && pwd)
TI=$ROOT/test/thread_identity; AN=$ROOT/analysis
S=antest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-A1 A2 A3 A4 A5 A6 A7 A8 A9 A10}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
atleast() { if [ "$2" -ge "$3" ] 2>/dev/null; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
session() { # $@ = event patterns to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch -s $S "$p" >/dev/null; done
  lttng start $S >/dev/null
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

# calling_context.py: a traced run of test/domain_calling_context/dcc_mpi.c
# on two ranks (cc_run on|off), and a number from its CSV output
DCC=$ROOT/test/domain_calling_context
CC="$AN/calling_context.py"
cc_run() {
  [ -e "$W/dcc_mpi" ] || $MPICC -fopenmp -g -O1 -fno-optimize-sibling-calls -o "$W/dcc_mpi" "$DCC/dcc_mpi.c" 2>"$W/err" || return 1
  cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  [ "$1" = on ] && cfg '[Tracing.default]' '    calling_context = on' '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/dcc_mpi" 5 >"$W/out" 2>"$W/err"
  finish
}
cx() { "$PYTHON" - "$W/cc.csv" "$@" <<'PY'
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1])))
q = sys.argv[2]
if q == "calls":       # calls <event> <path>
    print(sum(int(r["calls"]) for r in rows if r["event"] == sys.argv[3] and r["path"] == sys.argv[4]))
elif q == "records":   # records <event>
    print(sum(int(r["records"]) for r in rows if r["event"] == sys.argv[3]))
elif q == "paths":     # paths <event>
    print(sum(1 for r in rows if r["event"] == sys.argv[3]))
elif q == "timed":     # rows of the event whose time is above 0
    print(sum(1 for r in rows if r["event"] == sys.argv[3] and float(r["time_s"]) > 0))
elif q == "having":    # rows whose path has the text
    print(sum(1 for r in rows if sys.argv[3] in r["path"]))
elif q == "calls_ending":   # calls of the event on paths that end with the text
    print(sum(int(r["calls"]) for r in rows if r["event"] == sys.argv[3] and r["path"].endswith(sys.argv[4])))
elif q == "events":
    print(len({r["event"] for r in rows}))
PY
}

for c in $CASES; do case $c in
A1)
  echo "== A1: the XML analyses read only fields their records have =="
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  build_ompwork || { ok "compile" failed ok; continue; }
  $CLANG -g -O1 -o "$W/loadomp" -x c - -ldl 2>/dev/null <<'C' || { ok "compile" failed ok; continue; }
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
A6)
  echo "== A6: calling_context.py, MPI + OpenMP, two ranks =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  cc_run on || { ok "compile" failed ok; continue; }
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>"$W/cc.err"; ok "exit status" "$?" 0
  ok "MPI_Sendrecv: paths" "$(cx paths MPI_Sendrecv)" "$(grep -q '^threads 1' "$W/out" && echo 4 || echo 3)"
  ok "its calls through solve(), both ranks" "$(cx calls MPI_Sendrecv 'main > solve > exchange > halo')" 60
  ok "through precondition()" "$(cx calls MPI_Sendrecv 'main > precondition > exchange > halo')" 20
  ok "through burst()" "$(cx calls MPI_Sendrecv 'main > burst > halo')" 40
  ok "its paths with a time" "$(cx timed MPI_Sendrecv)" "$(cx paths MPI_Sendrecv)"
  ok "MPI_Allreduce" "$(cx calls MPI_Allreduce 'main > solve > norm')" 30
  if grep -q '^threads 1' "$W/out"; then
    ok "MPI_Sendrecv in the OpenMP region, 2 threads of 2 ranks" \
       "$(cx calls MPI_Sendrecv 'main > threaded > threaded.omp_outlined > halo')" 4
    ok "the region itself" "$(cx calls 'OpenMP parallel' 'main > threaded')" 2
  else
    skip "the MPI library does not allow MPI calls on other threads"
  fi
  ok "paths with the start of a thread or the OpenMP runtime in them" \
     "$(( $(cx having start_thread) + $(cx having libomp) + $(cx having __libc_start) + $(cx having __kmp) ))" 0
  "$PYTHON" "$CC" --raw --csv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  ok "--raw: the paths of the main thread start at _start (1 = there are such)" \
     "$([ "$(cx having '_start > __libc_start_main')" -ge 4 ] && echo 1 || echo 0)" 1
  ok "text output: one block per event (1 = yes)" \
     "$([ "$("$PYTHON" "$CC" "$W/tr" 2>/dev/null | grep -c '^== ')" -ge 4 ] && echo 1 || echo 0)" 1
  ok "--thread: only that thread's records" \
     "$("$PYTHON" "$CC" --csv --event MPI_Allreduce --thread 1 "$W/tr" 2>/dev/null | grep -c 'MPI_Allreduce')" 0
  ;;
A7)
  echo "== A7: calling_context.py, the tree, folded stacks, one node =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  cc_run on || { ok "compile" failed ok; continue; }
  "$PYTHON" "$CC" --tree --event MPI_Sendrecv "$W/tr" > "$W/tree" 2>"$W/cc.err"; ok "--tree: exit status" "$?" 0
  ok "the root is main with all of it" "$(grep -c '100.0% .* main$' "$W/tree")" 1
  ok "halo is under exchange under solve (1 = yes)" \
     "$(awk '/ solve$/ {s=1} s && / exchange$/ {e=1} e && / halo$/ {print 1; exit}' "$W/tree")" 1
  "$PYTHON" "$CC" --folded "$W/folded" --by count --event MPI_Sendrecv "$W/tr" >/dev/null 2>>"$W/cc.err"
  "$PYTHON" "$CC" --csv --event MPI_Sendrecv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  ok "--folded --by count: one line per path" "$(grep -c . "$W/folded")" "$(cx paths MPI_Sendrecv)"
  ok "the counts add up to the records" "$(awk '{n += $NF} END {print n}' "$W/folded")" "$(cx records MPI_Sendrecv)"
  ok "a line is functions joined by ';'" "$(grep -c '^main;solve;exchange;halo [0-9]*$' "$W/folded")" 1
  # a node that both ranks have: the first MPI_Allreduce_begin of each
  LINE=$(babeltrace2 "$W/tr" 2>/dev/null | grep -m1 'MPI_Allreduce_begin')
  NODE=$(echo "$LINE" | sed -E 's/.*calling_context = ([0-9]+).*/\1/'); P=$(echo "$LINE" | sed -E 's/.* pid = ([0-9]+),.*/\1/')
  "$PYTHON" "$CC" --node "$NODE" --pid "$P" "$W/tr" > "$W/node" 2>>"$W/cc.err"; ok "--node --pid: exit status" "$?" 0
  ok "its innermost frame is norm(), with the line" "$(sed -n 3p "$W/node" | grep -c ' norm  dcc_mpi.c:[0-9]')" 1
  ok "its outermost is _start" "$(tail -1 "$W/node" | grep -c ' _start ')" 1
  "$PYTHON" "$CC" --node "$NODE" "$W/tr" > "$W/node" 2>>"$W/cc.err"
  ok "--node without --pid, the id is in both ranks: status and message" "$?,$(grep -c 'give one with --pid' "$W/node")" "1,1"
  "$PYTHON" "$CC" --node 999999 "$W/tr" > "$W/node" 2>>"$W/cc.err"
  ok "--node of an id that is not there: status" "$?" 1
  "$PYTHON" "$CC" --event NoSuchEvent "$W/tr" > /dev/null 2>"$W/node"
  ok "--event that no record has: status and message" "$?,$(grep -c "no record of an event 'NoSuchEvent'" "$W/node")" "1,1"
  # the program built again in another way: its names are not the run's
  cp "$W/dcc_mpi" "$W/dcc_mpi.ran"
  $MPICC -fopenmp -g -O2 -o "$W/dcc_mpi" "$DCC/dcc_mpi.c" 2>>"$W/err"
  "$PYTHON" "$CC" --event MPI_Allreduce "$W/tr" > "$W/cc.out" 2>>"$W/cc.err"
  ok "another build of the program: said so, and no function of it named" \
     "$(grep -c 'another build than the one that ran' "$W/cc.out"),$(grep -c 'solve > norm' "$W/cc.out")" "1,0"
  ok "its frames are file+address" "$(grep -c 'dcc_mpi+0x[0-9a-f]* > dcc_mpi+0x' "$W/cc.out")" 1
  rm -f "$W/dcc_mpi"
  "$PYTHON" "$CC" --event MPI_Allreduce "$W/tr" > "$W/cc.out" 2>>"$W/cc.err"
  ok "the program file is gone: said so" "$(grep -c 'dcc_mpi: not on this machine' "$W/cc.out")" 1
  mv "$W/dcc_mpi.ran" "$W/dcc_mpi"
  ok "--json is JSON with the table (1 = yes)" \
     "$("$PYTHON" "$CC" --json "$W/tr" 2>/dev/null | "$PYTHON" -c 'import json,sys; t=json.load(sys.stdin); print(int(t["tables"][0]["name"]=="paths" and len(t["tables"][0]["rows"])>5))')" 1
  ;;
A8)
  echo "== A8: calling_context.py on a run without calling_context = on =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  cc_run off || { ok "compile" failed ok; continue; }
  "$PYTHON" "$CC" "$W/tr" > "$W/cc.out" 2>"$W/cc.err"
  ok "status and message" "$?,$(grep -c 'did not have calling_context = on' "$W/cc.out")" "1,1"
  # a session without the manifest provider: no library list, no names
  cfg '[Tracing.default]' '    calling_context = on' '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session 'pmpi_pinsight_lttng_ust:*' 'pinsight_cct_lttng_ust:*'
  $MPIRUN -np 1 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/dcc_mpi" 5 >"$W/out" 2>"$W/err"
  finish
  "$PYTHON" "$CC" "$W/tr" > "$W/cc.out" 2>"$W/cc.err"
  ok "a trace without the library list: status, and the note that says what to record" \
     "$?,$(grep -c 'the trace has no library list' "$W/cc.out")" "0,1"
  ;;
A9)
  echo "== A9: calling_context.py, Python calls an OpenMP library =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  build_ompwork || { ok "compile" failed ok; continue; }
  # py_omp.py: <module> -> run -> outer -> compute calls the library 5 times;
  # a second thread: outer -> compute, 3 times. The library has one region.
  ON='[Tracing.default]
    calling_context = on
[OpenMP.tracing]
    trace_mode = TRACING'
  cfg "$ON" '[Python.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'; pyrun "$TI/py_omp.py" "$W/libompwork.so"; finish
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>"$W/cc.err"; ok "exit status" "$?" 0
  ok "the region on the main thread: the Python functions, then the library's" \
     "$(cx calls 'OpenMP parallel' 'py:<module> > py:run > py:outer > py:compute > ompwork')" 5
  ok "on both threads, by the end of the path" \
     "$(cx calls_ending 'OpenMP parallel' 'py:outer > py:compute > ompwork')" 8
  ok "paths with a function of the interpreter" "$(( $(cx having _PyEval) + $(cx having ffi_call) ))" 0
  "$PYTHON" "$CC" --raw --csv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  ok "--raw: the interpreter's frames, no Python function (1 = so)" \
     "$([ "$(cx having _PyEval)" -ge 1 ] && [ "$(cx having 'py:')" = 0 ] && echo 1 || echo 0)" 1
  ok "no message that the key has no effect: it is on for the program" \
     "$(grep -c 'has no effect on the Python records' "$W/err")" 0
  # one Python function recorded
  cfg "$ON" '[Python.tracing]' '    trace_mode = TRACING' '[Lexgion(Python).default]' \
      '    pysysmon_py_func = off' '    pysysmon_c_func = off' \
      '[Lexgion(Python:compute)]' '    pysysmon_py_func = on'
  session '*pinsight*'; pyrun "$TI/py_omp.py" "$W/libompwork.so"; finish
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  ok "only compute() recorded: the path has that one" "$(cx calls 'OpenMP parallel' 'py:compute > ompwork')" 8
  # no Python function record
  cfg "$ON" '[Python.tracing]' '    trace_mode = MONITORING'
  session '*pinsight*'; pyrun "$TI/py_omp.py" "$W/libompwork.so"; finish
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  ok "Python in MONITORING: (python) stands for the interpreter" "$(cx calls 'OpenMP parallel' '(python) > ompwork')" 8
  ;;
A10)
  echo "== A10: calling context and Python sampling together =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  build_ompwork || { ok "compile" failed ok; continue; }
  SS="$ROOT/test/sampler/sampler_stats.py"
  BASE='[Tracing.default]
    calling_context = on
[OpenMP.tracing]
    trace_mode = TRACING
[Python.sampling]
    interval_us = 10000'
  cfg "$BASE" '[Python.tracing]' '    trace_mode = TRACING'
  session '*pinsight*'; pyrun "$HERE/cc_py_sampled.py" "$W/libompwork.so" 2; finish
  ok "program ended" "$(grep -c '^True' "$W/out")" 1
  ok "records lost" "$(babeltrace2 "$W/tr" --component=sink.utils.counter 2>/dev/null |
       awk '/Discarded (event|packet) messages/ {n += $1} END {print n + 0}')" 0
  babeltrace2 "$W/tr" > "$W/t.txt" 2>/dev/null
  read -r N BAD ENTERING < <("$PYTHON" "$SS" "$W/t.txt" nesting)
  # Two busy Python threads leave the sampler few chances at the GIL: from 11
  # to about 280 samples in 2 s were seen (python_sampling_and_selective_
  # tracing.md, "What it costs, and its limits"); what is checked is that
  # there are some and that they agree with the records.
  atleast "samples of threads with function records" "$N" 5
  ok "samples whose recorded functions are not the open ones" $((BAD - ENTERING)) 0
  ok "samples with a function whose begin is not yet reported, at most a tenth" \
     "$([ "$ENTERING" -le $((N / 10)) ] && echo yes || echo "$ENTERING of $N")" yes
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>"$W/cc.err"
  NR=$(cx records 'OpenMP parallel')
  atleast "regions with a calling context" "$NR" 100
  ok "of their records, those on a path through py:outer > py:compute" \
     "$("$PYTHON" - "$W/cc.csv" <<'PY'
import csv, sys
print(sum(int(r["records"]) for r in csv.DictReader(open(sys.argv[1]))
          if r["event"] == "OpenMP parallel" and r["path"].endswith("py:outer > py:compute > ompwork")))
PY
)" "$NR"
  # one Python function recorded: its path has that one, the samples have
  # the whole stack
  cfg "$BASE" '[Python.tracing]' '    trace_mode = TRACING' '[Lexgion(Python).default]' \
      '    pysysmon_py_func = off' '    pysysmon_c_func = off' \
      '[Lexgion(Python:compute)]' '    pysysmon_py_func = on'
  session '*pinsight*'; pyrun "$HERE/cc_py_sampled.py" "$W/libompwork.so" 2; finish
  "$PYTHON" "$CC" --csv "$W/tr" > "$W/cc.csv" 2>>"$W/cc.err"
  babeltrace2 "$W/tr" > "$W/t.txt" 2>/dev/null
  ok "only compute() recorded: every region's path is py:compute > ompwork" \
     "$(cx calls 'OpenMP parallel' 'py:compute > ompwork')" "$(( $(cx records 'OpenMP parallel') / 2 ))"
  atleast "samples whose stack has outer(), which has no record" "$("$PYTHON" - "$W/t.txt" <<'PY'
import re, sys
names, n = {}, 0
for line in open(sys.argv[1]):
    m = re.search(r'code_manifest: .*code_id = (0x[0-9A-Fa-f]+), qualname = "([^"]*)"', line)
    if m:
        names[int(m.group(1), 16)] = m.group(2)
    elif ':stack_sample: ' in line:
        ids = [int(x) for x in re.findall(r'\] = (\d+)', line.split('code_ids =')[1])]
        n += any(names.get(i) == "outer" for i in ids)
print(n)
PY
)" 3
  ;;
*) echo "unknown case $c"; FAIL=$((FAIL+1));;
esac; done

echo
echo "$PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
