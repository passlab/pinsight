#!/bin/bash
# One thread, one identity: PInsight's thread identity when more than one
# domain uses a thread, and when a domain's runtime starts late on a thread
# that another domain already uses.
#
# Every session adds the LTTng `vpid` and `vtid` contexts, so each record
# carries the process and OS thread ids. PInsight's own field for the thread,
# `tid`, is the OS thread id (design D34/D35): it must equal `vtid` in every
# record, and each OS thread must have one.
#
#   T1  Python calls an OpenMP library (the OpenMP runtime starts late)
#   T2  OpenMP first, then CUDA on the same threads
#   T3  CUDA first, then OpenMP starts late on the same thread
#   T4  Python threads: stack samples and function records name the same thread
#   T5  plain OpenMP program; a nested parallel region started by a worker
#       thread
#   T6  MPI + OpenMP, two ranks; MPI also on a plain pthread
#   T7  Python + MPI + OpenMP (+ CUDA when there is a GPU), two ranks
#   T8  native MPI + OpenMP + CUDA, two ranks
#
# The thread record, thread_info (design: thread_management_step2_design.md):
#   T9  a session that starts after the threads exist gets the thread table
#       from the next manifest burst
#   T10 a thread's life: register, bind and exit records
#   T11 manifest bursts while threads come and go: the reader's rule gives
#       the right thread table
#   T12 the domains of a thread in its record (Python, OpenMP, MPI, CUDA)
#
# Python's own thread number, python_thread_id (design:
# thread_management_step3_design.md):
#   T13 CPython's thread ids do not depend on PInsight's sampler
#   T14 a native thread that calls into Python keeps one number
#
# Punit filters across domains (design: thread_management_step4_design.md):
#   T15 a punit's getter on a thread its domain has not used matches nothing
#       and leaves the thread alone; MPI.rank holds on every thread of a rank
#
# A check marked XFAIL is a known failure of the code as it is today
# (design: pinsight-eval/docs/design/thread_management_design.md). It does not
# fail the script. When such a check starts to pass the script reports XPASS
# and exits non-zero, so that the mark is removed in the same change.
#
# Usage: ./thread_identity_test.sh [T1 T2 ...]     default: all cases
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
export OMPI_CC=$CLANG MPICH_CC=$CLANG   # the MPI compiler wrapper uses the OpenMP compiler
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null || { echo "thread_identity test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "thread_identity test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
command -v "$PYTHON" >/dev/null || { echo "thread_identity test: SKIPPED (no $PYTHON, which reads the trace)"; exit 77; }
LIBDIR=$(cd "$(dirname "$PINSIGHT_LIB")" && pwd)
S=thrid
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-T1 T2 T3 T4 T5 T6 T7 T8 T9 T10 T11 T12 T13 T14 T15}
PASS=0; FAIL=0; XFAIL=0; XPASS=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
xfail() { # a known failure today; $4 = why
  if [ "$2" = "$3" ]; then echo "  [XPASS] $1 ($2): passes now, remove the XFAIL mark"; XPASS=$((XPASS+1))
  else echo "  [XFAIL] $1: got $2, expected $3 -- $4"; XFAIL=$((XFAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
st() { "$PYTHON" "$HERE/trace_stats.py" "$W/t.txt" "$@"; }
session() { # $@ = providers to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch -s $S "$p:*" >/dev/null; done
  lttng add-context -u -c ch -s $S -t vpid -t vtid >/dev/null && lttng start $S >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
OMP=ompt_pinsight_lttng_ust; CUDA=cupti_pinsight_lttng_ust; PY=pysysmon_pinsight_lttng_ust
MPI=pmpi_pinsight_lttng_ust
THR=pinsight_thread_lttng_ust; MAN=pinsight_manifest_lttng_ust

handles_usr1() { # wait (at most 10 s) until process $1 catches SIGUSR1: PInsight has started in it
  local i m; for i in $(seq 200); do
    m=$(sed -n 's/^SigCgt:[[:space:]]*//p' "/proc/$1/status" 2>/dev/null) || return 1
    [ -n "$m" ] && [ $(( 0x$m & 0x200 )) -ne 0 ] && return 0; sleep 0.05
  done; return 1; }
have_python() { [ -e "$LIBDIR/_pinsight_python.so" ] && "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null; }
# $CLANG and an OpenMP runtime it can link (probed once); also the compiler under $MPICC
have_clang() {
  if [ -z "${HAVE_CLANG:-}" ]; then
    HAVE_CLANG=no
    command -v "${CLANG%% *}" >/dev/null &&
      printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
      $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null && HAVE_CLANG=yes
  fi
  [ "$HAVE_CLANG" = yes ]; }
have_cuda() { command -v nvidia-smi >/dev/null && nvidia-smi -L >/dev/null 2>&1 && echo '#include <cuda_runtime_api.h>' | $CLANG -fsyntax-only -x c - 2>/dev/null; }
has_getter() { nm -D "$PINSIGHT_LIB" 2>/dev/null | grep -q " T $1\$"; }   # the library has the domain whose punit getter this is
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
build_ompwork() { [ -e "$W/libompwork.so" ] || $CLANG -fopenmp -g -O1 -shared -fPIC -o "$W/libompwork.so" "$HERE/ompwork.c"; }
pyrun() { PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$@" >"$W/out" 2>"$W/err"; }

for c in $CASES; do case $c in
T1)
  echo "== T1: Python calls an OpenMP library =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  build_ompwork || { ok "compile" failed ok; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $PY $OMP; pyrun "$HERE/py_omp.py" "$W/libompwork.so"; finish
  ok "program output" "$(grep -x '[0-9]*' "$W/out" | head -1)" 4995000
  ok "OS threads that ran both Python and OpenMP" "$(st threads python openmp)" 2
  ok "function_end == function_begin" "$(st count python function_end)" "$(st count python function_begin)"
  ok "OpenMP records: OS threads without one number" "$(st threads_not_one_number openmp)" 0
  ok "OpenMP records: numbers shared by two OS threads" "$(st numbers_shared openmp)" 0
  ok "OpenMP records: tid is not the OS thread id" "$(st tid_not_vtid openmp)" 0
  ok "Python and OpenMP records: OS threads without one number" "$(st threads_not_one_number python openmp)" 0
  ok "Python records: tid is not the OS thread id" "$(st tid_not_vtid python)" 0
  ;;
T2)
  echo "== T2: OpenMP first, then CUDA on the same threads =="
  if ! have_cuda; then skip "no GPU or no CUDA headers"; continue; fi
  $CLANG -fopenmp -g -O1 -o "$W/omp_cuda" "$HERE/omp_cuda.c" -lcudart || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING'
  session $OMP $CUDA; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/omp_cuda" >"$W/out" 2>"$W/err"; finish
  ok "OS threads that ran both OpenMP and CUDA" "$(st threads openmp cuda)" 2
  ok "OpenMP and CUDA records: OS threads without one number" "$(st threads_not_one_number openmp cuda)" 0
  ok "numbers shared by two OS threads" "$(st numbers_shared openmp cuda)" 0
  ok "OpenMP and CUDA records: tid is not the OS thread id" "$(st tid_not_vtid openmp cuda)" 0
  ok "CUDA begin/end difference" "$(st begin_end_diff cuda)" 0
  ;;
T3)
  echo "== T3: CUDA first, then OpenMP starts late =="
  if ! have_cuda; then skip "no GPU or no CUDA headers"; continue; fi
  build_ompwork && $CLANG -g -O1 -o "$W/cuda_omp" "$HERE/cuda_omp.c" -lcudart -ldl || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING'
  session $OMP $CUDA; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/cuda_omp" "$W/libompwork.so" >"$W/out" 2>"$W/err"; finish
  ok "program output" "$(head -1 "$W/out")" "cuda_omp 999000"
  ok "OS threads that ran both CUDA and OpenMP" "$(st threads cuda openmp)" 1
  ok "CUDA and OpenMP records: OS threads without one number" "$(st threads_not_one_number cuda openmp)" 0
  ok "CUDA and OpenMP records: tid is not the OS thread id" "$(st tid_not_vtid cuda openmp)" 0
  ok "CUDA begin/end difference" "$(st begin_end_diff cuda)" 0
  ;;
T4)
  echo "== T4: Python threads, stack samples and function records =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  cfg '[Python.tracing]' '    trace_mode = STANDBY' '[Python.sampling]' '    interval_us = 10000'
  session $PY; pyrun "$HERE/py_threads.py" 1.5; finish
  ok "sampling only: samples recorded (1 = yes)" "$([ "$(st sample_count)" -gt 50 ] && echo 1 || echo 0)" 1
  ok "sampling only: thread states without one valid id" "$(st sample_ids_per_tstate_bad)" 0
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[Lexgion(Python).default]' '    max_num_traces = 5' \
      '[Python.sampling]' '    interval_us = 10000'
  session $PY; pyrun "$HERE/py_threads.py" 1.5; finish
  ok "tracing and sampling: thread states without one valid id" "$(st sample_ids_per_tstate_bad)" 0
  ok "tracing and sampling: functions whose sample and record thread ids differ" "$(st sample_function_id_mismatch)" 0
  ok "tracing and sampling: functions whose sample and record tid differ" "$(st sample_function_tid_mismatch)" 0
  ok "function records: tid is not the OS thread id" "$(st tid_not_vtid python)" 0
  ok "python_thread_id of the main thread's function" "$(st python_ids fm_loop)" 1
  ;;
T5)
  echo "== T5: plain OpenMP program =="
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $CLANG -fopenmp -g -O1 -o "$W/omp_threads" "$HERE/omp_threads.c" || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $OMP; PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/omp_threads" >"$W/out" 2>"$W/err"; finish
  ok "four threads: program output" "$(head -1 "$W/out")" "omp_threads 39990000"
  ok "four threads: OS threads" "$(st threads openmp)" 4
  ok "four threads: OS threads without one number" "$(st threads_not_one_number openmp)" 0
  ok "four threads: numbers shared by two OS threads" "$(st numbers_shared openmp)" 0
  ok "four threads: tid is not the OS thread id" "$(st tid_not_vtid openmp)" 0
  ok "four threads: begin/end difference" "$(st begin_end_diff openmp)" 0
  session $OMP
  # in a subshell, so that the shell's own report of a crash stays out of the log
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/omp_threads" nested >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "nested region from a worker: exit status" "$RC" 0
  if [ "$RC" = 0 ]; then
    ok "nested region from a worker: program output" "$(head -1 "$W/out")" "omp_threads 39990002"
    ok "nested region from a worker: begin/end difference" "$(st begin_end_diff openmp)" 0
    ok "nested region from a worker: OS threads without one number" "$(st threads_not_one_number openmp)" 0
  fi
  # Constructs outside any parallel region belong to the initial parallel
  # region, whose records are not on the lexgion stack.
  session $OMP
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/omp_threads" serial >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "constructs outside a parallel region: exit status" "$RC" 0
  if [ "$RC" = 0 ]; then
    ok "constructs outside a parallel region: program output" "$(head -1 "$W/out")" "omp_threads 39990020"
    ok "constructs outside a parallel region: begin/end difference" "$(st begin_end_diff openmp)" 0
  fi
  # A nested region without a config of its own takes the trace decision of
  # the instance it is nested in, on the thread that started the outer region
  # and on a worker alike: with max_num_traces = 5 the outer region is traced
  # 5 times of 20, and so is the nested region on each of the two threads.
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[Lexgion(OpenMP).default]' '    max_num_traces = 5'
  session $OMP
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" setarch -R "$W/omp_threads" nested 20 >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "nested region, rate control: exit status" "$RC" 0
  if [ "$RC" = 0 ]; then
    # the nested region = the region that more than one thread starts
    CP=$(grep "$OMP:parallel_begin:" "$W/t.txt" | grep -o 'vtid = [0-9]*.*parallel_codeptr = 0x[0-9A-F]*' | sed -E 's/vtid = ([0-9]+).*(parallel_codeptr = .*)/\2 \1/' | sort -u | awk '{print $1,$2,$3}' | uniq -c | awk '$1 > 1 {print $2,$3,$4}')
    ok "nested region, rate control: starts per thread" "$(st count_per_thread openmp parallel_begin "$CP")" "5,5"
    ok "nested region, rate control: parallel regions traced" "$(st count openmp parallel_begin)" 21   # 1 initial + the 5 four-thread regions + 5 outer + 2 x 5 nested
    ok "nested region, rate control: begin/end difference" "$(st begin_end_diff openmp)" 0
  fi
  # A work construct has a record of its own on the lexgion stack only if it
  # has an address config. Here the single has one and the taskloop inside it
  # has none, so at the taskloop's end the single's record is on top; the
  # taskloop must not take it for its own. With max_num_traces = 2 for the
  # single and 3 parallel regions, each thread traces the single twice (once
  # per region as the executing thread, wstype 3, or as another thread,
  # wstype 4), and the taskloop (wstype 7) follows its parallel region, which
  # is traced all 3 times.
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $OMP
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" setarch -R "$W/omp_threads" taskloop 3 >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "taskloop in a single: exit status" "$RC" 0
  ok "taskloop in a single: program output" "$(head -1 "$W/out")" "omp_threads 39990018"
  SINGLE=$(grep "$OMP:work_begin:" "$W/t.txt" | grep 'wstype = 3,' | grep -o 'work_begin_codeptr = 0x[0-9A-F]*' | sort -u | sed 's/.* = //')
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING' "[Lexgion($SINGLE)]" '    max_num_traces = 2'
  session $OMP
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" setarch -R "$W/omp_threads" taskloop 3 >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "taskloop in a single with its own config: exit status" "$RC" 0
  if [ "$RC" = 0 ]; then
    ok "taskloop in a single with its own config: taskloop begins, ends" "$(st count openmp work_begin 'wstype = 7'),$(st count openmp work_end 'wstype = 7')" "3,3"
    ok "taskloop in a single with its own config: single begins, ends on the executing thread" "$(st count openmp work_begin 'wstype = 3'),$(st count openmp work_end 'wstype = 3')" "2,2"
    ok "taskloop in a single with its own config: single begins, ends on the other thread" "$(st count openmp work_begin 'wstype = 4'),$(st count openmp work_end 'wstype = 4')" "2,2"
  fi
  # The OpenMP thread number after a region the thread began has ended: each
  # thread of a team of two begins a nested region, then one from inside a
  # task, and then runs a sections construct (wstype 2); its records carry the
  # thread's number in the outer team, 0 and 1.
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $OMP
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/omp_threads" threadnum >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  finish
  ok "thread number after a nested region: exit status" "$RC" 0
  if [ "$RC" = 0 ]; then
    ok "thread number after a nested region: program output" "$(head -1 "$W/out")" "omp_threads 39990010"
    ok "thread number after a nested region: omp_thread_num of the sections begins" "$(grep "$OMP:work_begin:" "$W/t.txt" | grep 'wstype = 2,' | grep -o 'omp_thread_num = [0-9-]*' | sed 's/.* = //' | sort | tr '\n' ' ')" "0 1 "
    # and the region the records name is the outer region again (the one
    # region with two threads that is begun once), also after the region
    # that was begun inside a task
    OUTER=$(grep "$OMP:parallel_begin:" "$W/t.txt" | grep 'team_size = 2,' | grep -o 'parallel_codeptr = 0x[0-9A-F]*' | sort | uniq -c | awk '$1 == 1 {print $4}')
    ok "thread number after a nested region: region named by the sections begins" "$(grep "$OMP:work_begin:" "$W/t.txt" | grep 'wstype = 2,' | grep -o 'parallel_codeptr = 0x[0-9A-F]*' | sed 's/.* = //' | sort -u | tr '\n' ' ')" "$OUTER "
    ok "thread number after a nested region: begin/end difference" "$(st begin_end_diff openmp)" 0
  fi
  ;;
T6)
  echo "== T6: MPI + OpenMP, two ranks; MPI on a plain pthread =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $MPICC -fopenmp -g -O1 -o "$W/mpi_omp" "$HERE/mpi_omp.c" -lpthread 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $MPI $OMP
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
  ok "ranks that finished" "$(grep -c '^mpi_omp rank [01]: 3 100 1$' "$W/out")" 2
  ok "processes with MPI and OpenMP records" "$(st processes mpi openmp)" 2
  ok "OS threads with MPI records (main, worker, pthread per rank)" "$(st threads mpi)" 6
  ok "OS threads that ran both MPI and OpenMP" "$(st threads mpi openmp)" 4
  ok "MPI and OpenMP records: OS threads without one number" "$(st threads_not_one_number mpi openmp)" 0
  ok "numbers shared by two OS threads of one process" "$(st numbers_shared mpi openmp)" 0
  ok "MPI and OpenMP records: tid is not the OS thread id" "$(st tid_not_vtid mpi openmp)" 0
  ok "MPI begin/end difference" "$(st begin_end_diff mpi)" 0
  ok "OpenMP begin/end difference" "$(st begin_end_diff openmp)" 0
  # the initial thread is thread 0 before its first parallel region too
  ok "omp_thread_num of MPI_Init_thread, per rank" "$(grep "$MPI:MPI_Init_thread_begin:" "$W/t.txt" | grep -o 'omp_thread_num = [0-9-]*' | sed 's/.* = //' | tr '\n' ' ')" "0 0 "
  ;;
T7)
  echo "== T7: Python + MPI + OpenMP (+ CUDA), two ranks =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  if have_cuda; then DOMS="mpi openmp cuda"; PROV="$MPI $OMP $CUDA"; CUDAOPT="-DWITH_CUDA"; CUDALIB="-lcudart"
  else DOMS="mpi openmp"; PROV="$MPI $OMP"; CUDAOPT=""; CUDALIB=""; echo "  (no GPU: built without CUDA)"; fi
  $MPICC -fopenmp -g -O1 -shared -fPIC $CUDAOPT -o "$W/libmix.so" "$HERE/mixlib.c" $CUDALIB 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[MPI.tracing]' '    trace_mode = TRACING' \
      '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING'
  session $PY $PROV
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" \
    "$PYTHON" -m pinsight "$HERE/py_mix.py" "$W/libmix.so" >"$W/out" 2>"$W/err"; finish
  ok "ranks that finished" "$(grep -c '^py_mix rank [01]: 39 46 2$' "$W/out")" 2
  ok "processes with records of every domain" "$(st processes python $DOMS)" 2
  ok "OS threads that ran every domain (two Python threads per rank)" "$(st threads python $DOMS)" 4
  ok "function_end == function_begin" "$(st count python function_end)" "$(st count python function_begin)"
  ok "$DOMS records: OS threads without one number" "$(st threads_not_one_number $DOMS)" 0
  ok "$DOMS records: tid is not the OS thread id" "$(st tid_not_vtid $DOMS)" 0
  ok "all domains: OS threads without one number" "$(st threads_not_one_number python $DOMS)" 0
  ok "Python records: tid is not the OS thread id" "$(st tid_not_vtid python)" 0
  ok "MPI begin/end difference" "$(st begin_end_diff mpi)" 0
  ;;
T8)
  echo "== T8: native MPI + OpenMP + CUDA, two ranks =="
  if ! have_mpi; then skip "no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  if ! have_cuda; then skip "no GPU or no CUDA headers"; continue; fi
  $MPICC -fopenmp -g -O1 -o "$W/mpi_omp_cuda" "$HERE/mpi_omp_cuda.c" -lcudart 2>"$W/err" || { ok "compile" failed ok; continue; }
  cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING' \
      '[CUDA.tracing]' '    trace_mode = TRACING'
  session $MPI $OMP $CUDA
  $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp_cuda" >"$W/out" 2>"$W/err"; finish
  ok "ranks that finished" "$(grep -c '^mpi_omp_cuda rank [01]: 3 1$' "$W/out")" 2
  ok "processes with MPI, OpenMP and CUDA records" "$(st processes mpi openmp cuda)" 2
  ok "OS threads that ran all three (main and worker per rank)" "$(st threads mpi openmp cuda)" 4
  ok "MPI, OpenMP and CUDA records: OS threads without one number" "$(st threads_not_one_number mpi openmp cuda)" 0
  ok "numbers shared by two OS threads of one process" "$(st numbers_shared mpi openmp cuda)" 0
  ok "MPI, OpenMP and CUDA records: tid is not the OS thread id" "$(st tid_not_vtid mpi openmp cuda)" 0
  ok "MPI begin/end difference" "$(st begin_end_diff mpi)" 0
  ok "OpenMP begin/end difference" "$(st begin_end_diff openmp)" 0
  ok "CUDA begin/end difference" "$(st begin_end_diff cuda)" 0
  ;;
T9)
  echo "== T9: thread records for a session that starts late =="
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $CLANG -fopenmp -g -O1 -o "$W/thread_late" "$HERE/thread_late.c" || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  lttng destroy $S >/dev/null 2>&1
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/thread_late" 30 >"$W/out" 2>"$W/err" & LATE=$!
  handles_usr1 $LATE; sleep 0.5          # the team of 4 exists, no session yet
  session $OMP $THR $MAN; sleep 0.3
  kill -USR1 $LATE; wait $LATE; finish   # the reload writes a manifest burst
  ok "program output" "$(grep -c '^thread_late 180$' "$W/out")" 1
  ok "register records (the threads registered before the session)" "$(st ti_count register)" 0
  ok "OS threads with OpenMP records" "$(st threads openmp)" 4
  ok "... without a thread record that names OpenMP" "$(st ti_threads_without openmp OpenMP)" 0
  ok "OpenMP numbers of the four threads" "$(st ti_numbers OpenMP)" "0,1,2,3"
  ok "threads by role" "$(st ti_roles)" "application=4,utility=1"
  ok "thread records a thread wrote about itself: tid is not the OS thread id" "$(st ti_tid_not_vtid)" 0
  ok "main thread in the last burst" "$(st ti_main_in_last_burst)" 1
  ;;
T10)
  echo "== T10: the thread records of a thread's life =="
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $CLANG -fopenmp -g -O1 -o "$W/thread_life" "$HERE/thread_life.c" -lpthread || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $OMP $THR $MAN; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/thread_life" 400 8 >"$W/out" 2>"$W/err"; finish
  ok "program output" "$(cat "$W/out")" "thread_life 1200"
  ok "OS threads with OpenMP records (400 threads and at most 8 workers), in range" \
     "$(n=$(st threads openmp); [ "$n" -ge 401 ] && [ "$n" -le 408 ] && echo 1 || echo 0)" 1
  ok "... without a thread record that names OpenMP" "$(st ti_threads_without openmp OpenMP)" 0
  ok "lives in the thread table == exit records + 1 (the main thread)" "$(st ti_lives)" "$(( $(st ti_count exit) + 1 ))"
  ok "lives without an exit record that are not the main thread" "$(st ti_lives_open_not_main)" 0
  ok "exit records of the main thread" "$(st ti_main_exits)" 0
  ok "main thread in the last burst" "$(st ti_main_in_last_burst)" 1
  ok "bind records >= OpenMP threads (1 = yes)" "$([ "$(st ti_count bind)" -ge "$(st threads openmp)" ] && echo 1 || echo 0)" 1
  ok "thread records a thread wrote about itself: tid is not the OS thread id" "$(st ti_tid_not_vtid)" 0
  ok "threads that wrote a record after their exit record" "$(st ti_exit_not_last)" 0
  ok "OpenMP begin/end difference" "$(st begin_end_diff openmp)" 0
  ;;
T11)
  echo "== T11: manifest bursts while threads come and go =="
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $CLANG -fopenmp -g -O1 -o "$W/thread_life" "$HERE/thread_life.c" -lpthread || { ok "compile" failed ok; continue; }
  cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $THR $MAN
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/thread_life" 20000 8 >"$W/out" 2>"$W/err" & LIFE=$!
  handles_usr1 $LIFE                     # PInsight's handler is installed
  # touch: a signal for an unchanged file writes no burst
  while touch "$W/cfg"; kill -USR1 $LIFE 2>/dev/null; do sleep 0.002; done; wait $LIFE; RC=$?; finish
  ok "exit status" "$RC" 0
  ok "program output" "$(cat "$W/out" | tail -1)" "thread_life 60000"
  ok "bursts during the run, more than 50 (1 = yes)" "$([ "$(grep -c "$MAN:manifest_process:" "$W/t.txt")" -gt 50 ] && echo 1 || echo 0)" 1
  ok "burst records about a thread before its register record" "$(st ti_manifest_before_register)" 0
  ok "lives in the thread table == exit records + 1 (the main thread)" "$(st ti_lives)" "$(( $(st ti_count exit) + 1 ))"
  ok "lives without an exit record that are not the main thread" "$(st ti_lives_open_not_main)" 0
  ok "thread records a thread wrote about itself: tid is not the OS thread id" "$(st ti_tid_not_vtid)" 0
  ;;
T12)
  echo "== T12: the domains of a thread in its thread record =="
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  if have_python; then
    build_ompwork || { ok "compile" failed ok; continue; }
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
    session $PY $OMP $THR $MAN; pyrun "$HERE/py_omp.py" "$W/libompwork.so"; finish
    ok "Python + OpenMP: program output" "$(grep -x '[0-9]*' "$W/out" | head -1)" 4995000
    ok "Python + OpenMP: threads named by both, each with a number" "$(st ti_threads_with numbered Python OpenMP)" 2
    ok "Python + OpenMP: Python numbers" "$(st ti_numbers Python)" "1,2"
    ok "Python + OpenMP: OpenMP threads without a thread record that names OpenMP" "$(st ti_threads_without openmp OpenMP)" 0
  else skip "Python + OpenMP: no Python support next to $PINSIGHT_LIB"; fi
  if have_mpi; then
    $MPICC -fopenmp -g -O1 -o "$W/mpi_omp" "$HERE/mpi_omp.c" -lpthread 2>"$W/err" || { ok "compile" failed ok; continue; }
    cfg '[MPI.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
    session $MPI $OMP $THR $MAN
    $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_omp" >"$W/out" 2>"$W/err"; finish
    ok "MPI + OpenMP: ranks that finished" "$(grep -c '^mpi_omp rank [01]: 3 100 1$' "$W/out")" 2
    ok "MPI + OpenMP: threads named by MPI (main, worker, pthread per rank)" "$(st ti_threads_with MPI)" 6
    ok "MPI + OpenMP: threads named by both" "$(st ti_threads_with MPI OpenMP)" 4
    ok "MPI + OpenMP: MPI threads without a thread record that names MPI" "$(st ti_threads_without mpi MPI)" 0
  else skip "MPI + OpenMP: no MPI, or $PINSIGHT_LIB built without MPI"; fi
  if have_cuda; then
    $CLANG -fopenmp -g -O1 -o "$W/omp_cuda" "$HERE/omp_cuda.c" -lcudart || { ok "compile" failed ok; continue; }
    cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING'
    session $OMP $CUDA $THR $MAN; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/omp_cuda" >"$W/out" 2>"$W/err"; finish
    ok "OpenMP + CUDA: threads named by both" "$(st ti_threads_with OpenMP CUDA)" 2
    ok "OpenMP + CUDA: CUDA threads without a thread record that names CUDA" "$(st ti_threads_without cuda CUDA)" 0
  else skip "OpenMP + CUDA: no GPU or no CUDA headers"; fi
  ;;
T13)
  echo "== T13: Python thread ids do not depend on the sampler =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  # py_ids.py starts two threads, sleeps 1 s, and starts a third. Without the
  # sampler the third is CPython's thread 4. A sampler that made a thread
  # state at every tick would push it past 100; the sampler thread's one
  # thread state may take one id.
  cfg '[Python.tracing]' '    trace_mode = TRACING'
  session $PY $THR; pyrun "$HERE/py_ids.py" 1.0; RC=$?; finish
  ok "no sampling: exit status" "$RC" 0
  ok "no sampling: python_thread_id of the late thread" "$(st python_ids late)" 4
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[Python.sampling]' '    interval_us = 10000'
  session $PY $THR; pyrun "$HERE/py_ids.py" 1.0; RC=$?; finish
  ok "sampling every 10 ms: exit status" "$RC" 0
  ok "sampling every 10 ms: samples recorded (1 = yes)" "$([ "$(st sample_count)" -gt 50 ] && echo 1 || echo 0)" 1
  ok "sampling every 10 ms: python_thread_id of the late thread is 4 or 5 (1 = yes)" \
     "$(n=$(st python_ids late); [ "$n" = 4 ] || [ "$n" = 5 ] && echo 1 || echo 0)" 1
  ok "sampling every 10 ms: python_thread_id of the main thread" "$(st python_ids first)" 1
  ok "sampling every 10 ms: messages from CPython at exit" "$(grep -c -i 'fatal\|Traceback\|Exception ignored' "$W/err")" 0
  ;;
T14)
  echo "== T14: a native thread that calls into Python =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  if ! have_clang; then skip "no $CLANG with an OpenMP runtime"; continue; fi
  $CLANG -g -O1 -shared -fPIC -o "$W/libnativecb.so" "$HERE/native_cb.c" -lpthread || { ok "compile" failed ok; continue; }
  # One native thread calls a Python function three times. CPython gives it
  # a new thread state, with a new id, at each call; PInsight keeps one
  # number for the OS thread, the id of its first call.
  cfg '[Python.tracing]' '    trace_mode = TRACING'
  session $PY $THR; pyrun "$HERE/py_native_cb.py" "$W/libnativecb.so"; RC=$?; finish
  ok "exit status" "$RC" 0
  ok "CPython's ids in the three calls are different (program output)" "$(grep '^callback ' "$W/out" | awk '{print $NF}' | sort -u | wc -l)" 3
  ok "function records of the callback" "$(st count python function_begin 'qualname = "from_native"')" 3
  ok "OS threads that ran the callback" "$(st python_ids_per_thread from_native | tr ',' '\n' | wc -l)" 1
  ok "python_thread_id values of that thread's records" "$(st python_ids_per_thread from_native)" 1
  ok "... and it is CPython's id of the first call" "$(st python_ids from_native)" "$(grep '^callback ' "$W/out" | head -1 | awk '{print $NF}')"
  ok "Python records: tid is not the OS thread id" "$(st tid_not_vtid python)" 0
  ok "bind records of the native thread (one Python number)" "$(grep "$THR:thread_info:" "$W/t.txt" | grep 'reason = "bind"' | grep -c "tid = $(grep '^callback ' "$W/out" | head -1 | awk '{print $2}'),")" 1
  ;;
T15)
  echo "== T15: a punit filter on a thread the punit's domain has not used =="
  # A Lexgion header may name a punit of another domain than the region's
  # own. The punit's getter is then called on a thread its domain may never
  # have used; there it returns -1, which matches no set, and it does nothing
  # to the thread (the rule is at TRACE_PUNIT in src/trace_domain_dsl.h).
  if have_python; then
    # four plain Python threads, 30 calls of worker() each: no OpenMP, CUDA or MPI
    FILTERS="OpenMP.thread(0) OpenMP.team(0) OpenMP.device(0)"
    has_getter CUDA_get_device_id && FILTERS="$FILTERS CUDA.device(0)"
    has_getter MPI_get_rank && FILTERS="$FILTERS MPI.rank(0)"
    for f in $FILTERS; do
      cfg '[Python.tracing]' '    trace_mode = TRACING' '[Lexgion(Python).default]' '    max_num_traces = 0' \
          "[Lexgion(Python:worker)] : $f" '    max_num_traces = 5'
      session $PY $THR $MAN; pyrun "$ROOT/test/python_simple/test_thread_filter.py"; RC=$?; finish
      ok "plain Python threads, $f: exit status" "$RC" 0
      ok "plain Python threads, $f: records of worker" "$(st count python function_begin 'qualname = "worker"')" 0
      ok "plain Python threads, $f: threads the filter made OpenMP threads" "$(st ti_threads_with OpenMP)" 0
    done
    # max_num_traces is above the 30 calls of a thread: the first thread that
    # uses up the quota of a Python function switches it off for all threads
    # (a quota of 5 gave 5 and 5 only if the two threads ran at the same time)
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[Lexgion(Python).default]' '    max_num_traces = 0' \
        '[Lexgion(Python:worker)] : Python.thread(2-3)' '    max_num_traces = 100'
    session $PY; pyrun "$ROOT/test/python_simple/test_thread_filter.py"; finish
    ok "plain Python threads, Python.thread(2-3): records of worker per thread" "$(st count_per_thread python function_begin 'qualname = "worker"')" "30,30"
    ok "plain Python threads, Python.thread(2-3): the threads" "$(st python_ids worker)" "2,3"
  else skip "Python cases: no Python support next to $PINSIGHT_LIB"; fi
  if have_python && have_clang; then
    # Python threads that call OpenMP (T1's program): compute() is called 5
    # times on the main thread and 3 times on a second thread. A thread is an
    # OpenMP thread from its first OpenMP callback, which comes inside its
    # first compute(): that call is entered before, and is not traced.
    build_ompwork || { ok "compile" failed ok; continue; }
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING' \
        '[Lexgion(Python).default]' '    max_num_traces = 0' \
        '[Lexgion(Python:compute)] : OpenMP.thread(0)' '    max_num_traces = 100'
    session $PY $OMP; pyrun "$HERE/py_omp.py" "$W/libompwork.so"; finish
    ok "Python threads that call OpenMP, OpenMP.thread(0): program output" "$(grep -x '[0-9]*' "$W/out" | head -1)" 4995000
    ok "Python threads that call OpenMP, OpenMP.thread(0): records of compute per thread" "$(st count_per_thread python function_begin 'qualname = "compute"')" "2,4"
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING' \
        '[Lexgion(Python).default]' '    max_num_traces = 0' \
        '[Lexgion(Python:compute)] : OpenMP.thread(1)' '    max_num_traces = 100'
    session $PY $OMP; pyrun "$HERE/py_omp.py" "$W/libompwork.so"; finish
    ok "Python threads that call OpenMP, OpenMP.thread(1): records of compute" "$(st count python function_begin 'qualname = "compute"')" 0
    # The other direction: Python.thread(1) on the OpenMP region of ompwork()
    # (its address from a first run, setarch -R). The region runs 5 times on
    # the main thread (Python thread 1) and 3 times on Python thread 2, each
    # time with a worker thread that has run no Python code.
    # The library of the region is preloaded in both runs: loaded by the
    # program, its address depends on what is mapped before it, and LTTng maps
    # the session's buffers at a time of its own (the region then had another
    # address in the second run, in about one run of five).
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
    session $OMP; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB:$W/libompwork.so" PYTHONPATH="$LIBDIR" setarch -R "$PYTHON" -m pinsight "$HERE/py_omp.py" "$W/libompwork.so" >"$W/out" 2>"$W/err"; finish
    CP=$(grep "$OMP:parallel_begin:" "$W/t.txt" | grep -o 'parallel_codeptr = 0x[0-9A-F]*' | awk '$3 != "0x0" {print $3}' | sort -u)
    ok "Python.thread on an OpenMP region: implicit tasks per thread without a filter" "$(st count_per_thread openmp implicit_task_begin "parallel_codeptr = $CP")" "3,3,5,5"
    cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING' \
        '[Lexgion(OpenMP).default]' '    max_num_traces = 0' "[Lexgion($CP)] : Python.thread(1)" '    max_num_traces = 100'
    session $OMP; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB:$W/libompwork.so" PYTHONPATH="$LIBDIR" setarch -R "$PYTHON" -m pinsight "$HERE/py_omp.py" "$W/libompwork.so" >"$W/out" 2>"$W/err"; finish
    ok "Python.thread(1) on an OpenMP region: implicit tasks per thread (the main thread only)" "$(st count_per_thread openmp implicit_task_begin "parallel_codeptr = $CP")" "5"
  elif have_python; then skip "Python threads that call OpenMP: no $CLANG"; fi
  if have_mpi && have_clang; then
    # MPI.rank is the rank of the process: it selects every thread of the
    # rank, also the OpenMP worker threads, which make no MPI call of their
    # own here. The parallel region of ompwork() is named by its address,
    # taken from a first run (no address space randomisation: setarch -R).
    $MPICC -fopenmp -g -O1 -o "$W/mpi_rank" "$HERE/mpi_rank.c" 2>"$W/err" || { ok "compile" failed ok; continue; }
    cfg '[OpenMP.tracing]' '    trace_mode = TRACING'
    session $OMP
    $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" setarch -R "$W/mpi_rank" >"$W/out" 2>"$W/err"; finish
    CP=$(grep "$OMP:parallel_begin:" "$W/t.txt" | grep -o 'parallel_codeptr = 0x[0-9A-F]*' | sort | uniq -c | awk '$1 == 6 {print $4}')
    ok "MPI.rank on an OpenMP region: the region's address found (1 = yes)" "$([ -n "$CP" ] && echo 1 || echo 0)" 1
    cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[Lexgion(OpenMP).default]' '    max_num_traces = 0' \
        "[Lexgion($CP)] : MPI.rank(0)" '    max_num_traces = 100'
    session $OMP
    $MPIRUN -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" setarch -R "$W/mpi_rank" >"$W/out" 2>"$W/err"; finish
    ok "MPI.rank(0) on an OpenMP region: ranks that finished" "$(grep -c '^mpi_rank rank [01]: 3$' "$W/out")" 2
    # The check reads the implicit task records, one per thread and region.
    # The parallel_begin/end and join records of a region are written without
    # a test of the section's punit set (ompt_callback.c), on rank 1 too.
    ok "MPI.rank(0) on an OpenMP region: implicit tasks per thread of rank 0 (master, worker)" "$(st count_per_thread openmp implicit_task_begin 'mpirank = 0')" "3,3"
    ok "MPI.rank(0) on an OpenMP region: implicit tasks on rank 1" "$(st count openmp implicit_task_begin 'mpirank = 1')" 0
  elif ! have_mpi; then skip "MPI.rank on an OpenMP region: no MPI, or $PINSIGHT_LIB built without MPI"
  else skip "MPI.rank on an OpenMP region: no $CLANG"; fi
  if have_cuda && has_getter CUDA_get_device_id; then
    # T2's program: a first parallel region before any CUDA call, CUDA on the
    # main thread, then a second region in which the worker makes its first
    # CUDA call. CUDA.device(0) on both regions: no thread has used CUDA in
    # the first; in the second the main thread has, and the worker has not
    # yet when its implicit task begins.
    $CLANG -fopenmp -g -O1 -o "$W/omp_cuda" "$HERE/omp_cuda.c" -lcudart || { ok "compile" failed ok; continue; }
    cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING'
    session $OMP; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" setarch -R "$W/omp_cuda" >"$W/out" 2>"$W/err"; finish
    set -- $(grep "$OMP:parallel_begin:" "$W/t.txt" | grep -o 'parallel_codeptr = 0x[0-9A-F]*' | awk '$3 != "0x0" {print $3}')
    CP1=${1:-}; CP2=${2:-}
    ok "CUDA.device on OpenMP regions: the two regions' addresses found (1 = yes)" "$([ -n "$CP1" ] && [ -n "$CP2" ] && [ "$CP1" != "$CP2" ] && echo 1 || echo 0)" 1
    cfg '[OpenMP.tracing]' '    trace_mode = TRACING' '[CUDA.tracing]' '    trace_mode = TRACING' \
        '[Lexgion(OpenMP).default]' '    max_num_traces = 0' \
        "[Lexgion($CP1)] : CUDA.device(0)" '    max_num_traces = 100' \
        "[Lexgion($CP2)] : CUDA.device(0)" '    max_num_traces = 100'
    session $OMP; PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" setarch -R "$W/omp_cuda" >"$W/out" 2>"$W/err"; finish
    ok "CUDA.device(0), region before any CUDA call: implicit tasks" "$(st count openmp implicit_task_begin "parallel_codeptr = $CP1")" 0
    ok "CUDA.device(0), region after CUDA on the main thread: implicit tasks (the main thread's)" "$(st count openmp implicit_task_begin "parallel_codeptr = $CP2")" 1
  else skip "CUDA.device on OpenMP regions: no GPU, no CUDA headers, or $PINSIGHT_LIB built without CUDA"; fi
  ;;
*) echo "unknown case $c"; FAIL=$((FAIL+1));;
esac; done

echo
echo "$PASS passed, $FAIL failed, $XFAIL expected failures, $XPASS unexpected passes, $SKIP skipped"
[ "$FAIL" -eq 0 ] && [ "$XPASS" -eq 0 ] || exit 1
[ $((PASS + XFAIL)) -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
