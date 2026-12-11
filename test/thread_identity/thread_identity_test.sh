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
LIBDIR=$(cd "$(dirname "$PINSIGHT_LIB")" && pwd)
S=thrid
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-T1 T2 T3 T4 T5 T6 T7 T8}
PASS=0; FAIL=0; XFAIL=0; XPASS=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
xfail() { # a known failure today; $4 = why
  if [ "$2" = "$3" ]; then echo "  [XPASS] $1 ($2): passes now, remove the XFAIL mark"; XPASS=$((XPASS+1))
  else echo "  [XFAIL] $1: got $2, expected $3 -- $4"; XFAIL=$((XFAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
st() { "$PYTHON" "$HERE/trace_stats.py" "$W/t.txt" "$@"; }
session() { # $@ = providers to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch "$p:*" >/dev/null; done
  lttng add-context -u -c ch -t vpid -t vtid >/dev/null && lttng start >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
OMP=ompt_pinsight_lttng_ust; CUDA=cupti_pinsight_lttng_ust; PY=pysysmon_pinsight_lttng_ust
MPI=pmpi_pinsight_lttng_ust

have_python() { [ -e "$LIBDIR/_pinsight_python.so" ] && "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null; }
have_cuda() { command -v nvidia-smi >/dev/null && nvidia-smi -L >/dev/null 2>&1 && echo '#include <cuda_runtime_api.h>' | $CLANG -fsyntax-only -x c - 2>/dev/null; }
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
build_ompwork() { [ -e "$W/libompwork.so" ] || $CLANG -fopenmp -g -O1 -shared -fPIC -o "$W/libompwork.so" "$HERE/ompwork.c"; }
pyrun() { PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$LIBDIR" "$PYTHON" -m pinsight "$@" >"$W/out" 2>"$W/err"; }

for c in $CASES; do case $c in
T1)
  echo "== T1: Python calls an OpenMP library =="
  if ! have_python; then skip "no Python support next to $PINSIGHT_LIB"; continue; fi
  build_ompwork || { ok "compile" failed ok; continue; }
  cfg '[Python.tracing]' '    trace_mode = TRACING' '[OpenMP.tracing]' '    trace_mode = TRACING'
  session $PY $OMP; pyrun "$HERE/py_omp.py" "$W/libompwork.so"; finish
  ok "program output" "$(grep -x '[0-9]*' "$W/out" | head -1)" 4995000
  ok "OS threads that ran both Python and OpenMP" "$(st threads python openmp)" 2
  ok "function_end == function_begin" "$(st count python function_end)" "$(st count python function_begin)"
  ok "OpenMP records: OS threads without one number" "$(st threads_not_one_number openmp)" 0
  ok "OpenMP records: numbers shared by two OS threads" "$(st numbers_shared openmp)" 0
  ok "OpenMP records: tid is not the OS thread id" "$(st tid_not_vtid openmp)" 0
  xfail "Python and OpenMP records: OS threads without one number" "$(st threads_not_one_number python openmp)" 0 \
    "Python records carry no tid (plan step 3)"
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
  ;;
T5)
  echo "== T5: plain OpenMP program =="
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
  xfail "all domains: OS threads without one number" "$(st threads_not_one_number python $DOMS)" 0 \
    "Python records carry no tid (plan step 3)"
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
*) echo "unknown case $c"; FAIL=$((FAIL+1));;
esac; done

echo
echo "$PASS passed, $FAIL failed, $XFAIL expected failures, $XPASS unexpected passes, $SKIP skipped"
[ $FAIL -eq 0 ] && [ $XPASS -eq 0 ]
