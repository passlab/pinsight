#!/bin/bash
# A mode is switched while the program runs: the switch takes effect at a
# consistent point, a unit that is open keeps the mode it began with, and a
# domain that is OFF stays OFF.
# (design: pinsight-eval/docs/design/mode_switch_design.md, D67-D74)
#
#   S1  MPI starts OFF; a reload asks for TRACING: ignored, with one message
#   S2  MPI starts STANDBY; a reload asks for TRACING: the next calls are traced
#   S3  MPI starts TRACING, is switched to OFF, then asked for TRACING again:
#       the calls after the OFF are not traced; one message
#   S4  the mode is lowered (TRACING -> MONITORING) while a rank is blocked in
#       MPI_Recv: the call that began traced gets its end record
#   S5  the mode is raised (MONITORING -> TRACING) while a rank is blocked in
#       MPI_Recv: the call that began untraced gets no end record
#   C1  CUDA starts OFF; a reload asks for TRACING: ignored, with one message
#   C2  CUDA starts STANDBY; a reload asks for TRACING: the next calls are traced
#   C3  CUDA starts TRACING, is switched to OFF, then asked for TRACING again
#   C4  TRACING -> MONITORING while a thread is blocked in
#       cudaDeviceSynchronize: the call that began traced gets its end record
#   C5  MONITORING -> TRACING while a thread is blocked: no end record for
#       the call that began untraced; the calls after it are traced
#   C6  STANDBY -> TRACING while a thread is blocked: the callbacks are
#       enabled inside the call, its exit arrives without an enter and is
#       left out; the calls after it are traced
#   C7  TRACING -> STANDBY while a thread is blocked, then back to TRACING:
#       the callbacks are disabled inside the call, so its exit is never
#       delivered and its begin record has no end record (the one loss the
#       design accepts); the calls after it are traced, begin and end
#   P1  Python starts OFF; a reload asks for TRACING: ignored, with one message
#   P2  Python starts STANDBY; a reload asks for TRACING: the next calls are
#       traced
#   P3  Python starts TRACING, is switched to OFF, then asked for TRACING again
#   P4  TRACING -> MONITORING while functions are open on two threads: function
#       events stay on, so the ends are delivered, and every function that
#       began traced gets its end record
#   P5  MONITORING -> TRACING while functions are open: no end record for a
#       function that began untraced; the calls after it are traced
#   P6  TRACING -> STANDBY while functions are open, then back to TRACING: the
#       interpreter delivers no end for a function that is open while function
#       events are off, so the functions open at the switch have a begin
#       record and no end record (the loss the design accepts for Python);
#       the calls after it are traced, begin and end, on both threads
# OpenMP has a test of its own: test/openmp_mode_switch.
#
# Usage: ./mode_switch_test.sh [S1 C2 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        MPICC, MPIRUN default mpicc, mpirun
#        NVCC          default nvcc
#        PYTHON        default python3 (3.12 or newer)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
MPICC=${MPICC:-mpicc}; MPIRUN=${MPIRUN:-mpirun}; NVCC=${NVCC:-nvcc}; PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
# a prerequisite of the whole test that this machine does not have: exit 77,
# the code of a skipped test (MPI, CUDA and Python are checked per case)
skip_all() { echo "mode_switch: SKIPPED ($1)"; exit 77; }
command -v lttng >/dev/null || skip_all "no lttng"
[ -n "$BT" ] || skip_all "no babeltrace2 or babeltrace"
S=modesw
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-S1 S2 S3 S4 S5 C1 C2 C3 C4 C5 C6 C7 P1 P2 P3 P4 P5 P6}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() { # $@ = providers to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch -s $S "$p:*" >/dev/null; done
  lttng start $S >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
count() { grep -c " $1:$2: " "$W/t.txt"; }   # records of provider $1, event $2
MPI=pmpi_pinsight_lttng_ust; CUDA=cupti_pinsight_lttng_ust; PY=pysysmon_pinsight_lttng_ust
have_cuda() { command -v "$NVCC" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libcupti && nvidia-smi -L >/dev/null 2>&1; }
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
have_python() { command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))'; }
waitfor() { local i; for i in $(seq 500); do [ -e "$1" ] && return 0; sleep 0.02; done; return 1; }
# switch: write the config, signal the processes, give the control thread time
# to read it. $1 = domain, $2 = its mode, rest = process ids
switch() { local d=$1 m=$2; shift 2; cfg "[$d.tracing]" "    trace_mode = $m"; kill -USR1 "$@"; sleep 0.5; }
switch_mpi() { switch MPI "$@"; }
build() { [ -x "$W/$1" ] || "$MPICC" -g -O1 -o "$W/$1" "$HERE/$1.c" 2>"$W/cc.err"; }
build_cuda() { [ -x "$W/$1" ] || "$NVCC" -g -O1 -o "$W/$1" "$HERE/$1.cu" 2>"$W/cc.err"; }
cupti_path() { local c; for c in /usr/lib/x86_64-linux-gnu "${CUDA_PATH:-/usr/local/cuda}/extras/CUPTI/lib64" "${CUDA_PATH:-/usr/local/cuda}/targets/x86_64-linux/lib"; do
  [ -e "$c/libcupti.so" ] && { echo "$c"; return; }; done; }
# CUDA phases: $1 = starting mode, then the mode before each later phase;
# 50 calls of cudaDeviceSynchronize per phase
cuda_phases() {
  local start=$1; shift; rm -rf "$W/d"; mkdir "$W/d"
  cfg '[CUDA.tracing]' "    trace_mode = $start"; session $CUDA
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" LD_LIBRARY_PATH="$(cupti_path):${LD_LIBRARY_PATH:-}" \
    "$W/cuda_phases" "$W/d" $(( $# + 1 )) 50 >"$W/out" 2>"$W/err" &
  local app=$! n=2 m
  waitfor "$W/d/pid" || { kill $app 2>/dev/null; return 1; }
  sleep 0.3
  for m in "$@"; do switch CUDA "$m" "$(cat "$W/d/pid")"; touch "$W/d/go$n"; n=$((n+1)); sleep 0.3; done
  wait $app; finish
}
# CUDA open call: $1 = starting mode, $2 = mode switched to while the thread is
# blocked in cudaDeviceSynchronize, $3 = mode switched to after the call
# returned (- = none); then 20 more calls
cuda_open_sync() {
  rm -rf "$W/d"; mkdir "$W/d"
  cfg '[CUDA.tracing]' "    trace_mode = $1"; session $CUDA
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" LD_LIBRARY_PATH="$(cupti_path):${LD_LIBRARY_PATH:-}" \
    "$W/cuda_open_sync" "$W/d" 20 >"$W/out" 2>"$W/err" &
  local app=$! i
  waitfor "$W/d/pid" && waitfor "$W/d/in_sync" || { kill $app 2>/dev/null; return 1; }
  sleep 0.3   # the thread is inside cudaDeviceSynchronize
  switch CUDA "$2" "$(cat "$W/d/pid")"
  if [ "$3" != - ]; then
    for i in $(seq 500); do grep -q '^blocked' "$W/out" 2>/dev/null && break; sleep 0.02; done
    switch CUDA "$3" "$(cat "$W/d/pid")"
  fi
  touch "$W/d/go2"; wait $app; finish
}
sync_begin() { count $CUDA cudaDeviceSync_begin; }
sync_end() { count $CUDA cudaDeviceSync_end; }
# Python: $1 = program, rest = its arguments; runs in the background, $APP
py_start() {
  local prog=$1; shift
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
    "$PYTHON" -m pinsight "$HERE/$prog" "$@" >"$W/out" 2>"$W/err" &
  APP=$!
}
# Python phases: $1 = starting mode, then the mode before each later phase;
# 50 calls of work() per phase
py_phases() {
  local start=$1; shift; rm -rf "$W/d"; mkdir "$W/d"
  cfg '[Python.tracing]' "    trace_mode = $start"; session $PY
  py_start py_phases.py "$W/d" $(( $# + 1 )) 50
  local n=2 m
  waitfor "$W/d/pid" || { kill $APP 2>/dev/null; return 1; }
  sleep 0.3
  for m in "$@"; do switch Python "$m" "$(cat "$W/d/pid")"; touch "$W/d/go$n"; n=$((n+1)); sleep 0.3; done
  wait $APP; finish
}
# Python open functions: $1 = starting mode, then the modes switched to, one
# after the other, while hold() and thold() are open; then 20 calls of work()
# on each of the two threads
py_open() {
  local start=$1 m; shift; rm -rf "$W/d"; mkdir "$W/d"
  cfg '[Python.tracing]' "    trace_mode = $start"; session $PY
  py_start py_open.py "$W/d" 20
  waitfor "$W/d/pid" && waitfor "$W/d/in_hold" || { kill $APP 2>/dev/null; return 1; }
  sleep 0.3   # both threads are inside their hold function
  for m in "$@"; do switch Python "$m" "$(cat "$W/d/pid")"; done
  touch "$W/d/go2"; wait $APP; finish
}
# begin,end records of the Python function $1; of the calls of the C function
# $1 made by work()
fn() { echo "$(grep " $PY:function_begin: " "$W/t.txt" | grep -c "qualname = \"$1\""),$(grep " $PY:function_end: " "$W/t.txt" | grep -c "qualname = \"$1\"")"; }
ccall() { echo "$(grep " $PY:c_call_begin: " "$W/t.txt" | grep "caller_qualname = \"work\"" | grep -c "callee_name = \"$1\""),$(grep " $PY:c_call_end: " "$W/t.txt" | grep "caller_qualname = \"work\"" | grep -c "callee_name = \"$1\"")"; }
# the functions that are open at the switch of py_open: begin,end of each
held() { local f r=; for f in '<module>' outer hold tmain thold; do r="$r $(fn "$f")"; done; echo "${r# }"; }
# begin and end records of every MPI call kind: the number of kinds that differ
unbalanced() {
  sed -n "s/.* $MPI:\([A-Za-z_0-9]*\)_\(begin\|end\): .*/\1 \2/p" "$W/t.txt" | sort | uniq -c |
    awk '{n[$2 " " $3] = $1; k[$2] = 1} END {bad = 0; for (x in k) if (n[x " begin"] != n[x " end"]) bad++; print bad}'
}
# phases: $1 = starting mode, then the mode before each later phase
phases() {
  local start=$1; shift; rm -rf "$W/d"; mkdir "$W/d"
  cfg '[MPI.tracing]' "    trace_mode = $start"; session $MPI
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_phases" "$W/d" $(( $# + 1 )) 50 >"$W/out" 2>"$W/err" &
  local app=$! n=2 m
  waitfor "$W/d/pid" || { kill $app 2>/dev/null; return 1; }
  sleep 0.3
  for m in "$@"; do switch_mpi "$m" "$(cat "$W/d/pid")"; touch "$W/d/go$n"; n=$((n+1)); sleep 0.3; done
  wait $app; finish
}
# open call: $1 = starting mode, $2 = mode switched to while rank 1 is in MPI_Recv
open_recv() {
  rm -rf "$W/d"; mkdir "$W/d"
  cfg '[MPI.tracing]' "    trace_mode = $1"; session $MPI
  "$MPIRUN" -np 2 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/mpi_open_recv" "$W/d" >"$W/out" 2>"$W/err" &
  local app=$!
  waitfor "$W/d/pid.0" && waitfor "$W/d/pid.1" && waitfor "$W/d/in_recv" || { kill $app 2>/dev/null; return 1; }
  sleep 0.5   # rank 1 is inside MPI_Recv
  switch_mpi "$2" "$(cat "$W/d/pid.0")" "$(cat "$W/d/pid.1")"
  touch "$W/d/go"; wait $app; finish
}

for c in $CASES; do
  case $c in
  S*) if ! have_mpi; then skip "$c: no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi ;;
  C*) if ! have_cuda; then skip "$c: no CUDA compiler or GPU, or $PINSIGHT_LIB built without CUDA"; continue; fi ;;
  P*) if ! have_python; then skip "$c: no $PYTHON 3.12 or newer, or no Python support next to $PINSIGHT_LIB"; continue; fi ;;
  esac
  case $c in
  S1|S2|S3) build mpi_phases || { ok "$c compile" failed ok; continue; } ;;
  S4|S5) build mpi_open_recv || { ok "$c compile" failed ok; continue; } ;;
  C1|C2|C3) build_cuda cuda_phases || { ok "$c compile" failed ok; continue; } ;;
  C4|C5|C6|C7) build_cuda cuda_open_sync || { ok "$c compile" failed ok; continue; } ;;
  esac
  case $c in
S1)
  echo "== S1: MPI starts OFF, a reload asks for TRACING =="
  phases OFF TRACING
  ok "program finished" "$(grep -c 'mpi_phases done' "$W/out")" 1
  ok "MPI records" "$(grep -c " $MPI:" "$W/t.txt")" 0
  ok "message that the request is ignored" "$(grep -c 'MPI domain is OFF for the rest of the run' "$W/err")" 1
  ;;
S2)
  echo "== S2: MPI starts STANDBY, a reload asks for TRACING =="
  phases STANDBY TRACING
  ok "program finished" "$(grep -c 'mpi_phases done' "$W/out")" 1
  ok "MPI_Sendrecv begin records (phase 2 only)" "$(count $MPI MPI_Sendrecv_begin)" 50
  ok "MPI_Sendrecv end records" "$(count $MPI MPI_Sendrecv_end)" 50
  ok "message that a request is ignored" "$(grep -c 'OFF for the rest of the run' "$W/err")" 0
  ;;
S3)
  echo "== S3: MPI starts TRACING, switched to OFF, then asked for TRACING =="
  phases TRACING OFF TRACING
  ok "program finished" "$(grep -c 'mpi_phases done' "$W/out")" 1
  ok "MPI_Sendrecv begin records (phase 1 only)" "$(count $MPI MPI_Sendrecv_begin)" 50
  ok "MPI_Sendrecv end records" "$(count $MPI MPI_Sendrecv_end)" 50
  ok "message that the request is ignored" "$(grep -c 'MPI domain is OFF for the rest of the run' "$W/err")" 1
  ;;
S4)
  echo "== S4: TRACING -> MONITORING while a rank is inside MPI_Recv =="
  open_recv TRACING MONITORING
  ok "ranks that finished" "$(grep -c 'mpi_open_recv rank [01] done' "$W/out")" 2
  ok "MPI_Recv begin records" "$(count $MPI MPI_Recv_begin)" 1
  ok "MPI_Recv end records (the call began traced)" "$(count $MPI MPI_Recv_end)" 1
  ok "MPI_Send records (the call began in MONITORING)" "$(grep -c " $MPI:MPI_Send_" "$W/t.txt")" 0
  ok "call kinds whose begin and end counts differ" "$(unbalanced)" 0
  ;;
S5)
  echo "== S5: MONITORING -> TRACING while a rank is inside MPI_Recv =="
  open_recv MONITORING TRACING
  ok "ranks that finished" "$(grep -c 'mpi_open_recv rank [01] done' "$W/out")" 2
  ok "MPI_Recv records (the call began untraced)" "$(grep -c " $MPI:MPI_Recv_" "$W/t.txt")" 0
  ok "MPI_Send begin records (the call began in TRACING)" "$(count $MPI MPI_Send_begin)" 1
  ok "MPI_Send end records" "$(count $MPI MPI_Send_end)" 1
  ok "call kinds whose begin and end counts differ" "$(unbalanced)" 0
  ;;
C1)
  echo "== C1: CUDA starts OFF, a reload asks for TRACING =="
  cuda_phases OFF TRACING
  ok "program finished" "$(grep -c 'cuda_phases done' "$W/out")" 1
  ok "CUDA records" "$(grep -c " $CUDA:" "$W/t.txt")" 0
  ok "message that the request is ignored" "$(grep -c 'CUDA domain is OFF for the rest of the run' "$W/err")" 1
  ;;
C2)
  echo "== C2: CUDA starts STANDBY, a reload asks for TRACING =="
  cuda_phases STANDBY TRACING
  ok "program finished" "$(grep -c 'cuda_phases done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (phase 2 only)" "$(sync_begin)" 50
  ok "cudaDeviceSynchronize end records" "$(sync_end)" 50
  ;;
C3)
  echo "== C3: CUDA starts TRACING, switched to OFF, then asked for TRACING =="
  cuda_phases TRACING OFF TRACING
  ok "program finished" "$(grep -c 'cuda_phases done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (phase 1 only)" "$(sync_begin)" 50
  ok "cudaDeviceSynchronize end records" "$(sync_end)" 50
  ok "message that the request is ignored" "$(grep -c 'CUDA domain is OFF for the rest of the run' "$W/err")" 1
  ;;
C4)
  echo "== C4: TRACING -> MONITORING while a thread is inside cudaDeviceSynchronize =="
  cuda_open_sync TRACING MONITORING -
  ok "program finished" "$(grep -c 'cuda_open_sync done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (the two calls before the switch)" "$(sync_begin)" 2
  ok "cudaDeviceSynchronize end records (the open call began traced)" "$(sync_end)" 2
  ;;
C5)
  echo "== C5: MONITORING -> TRACING while a thread is inside cudaDeviceSynchronize =="
  cuda_open_sync MONITORING TRACING -
  ok "program finished" "$(grep -c 'cuda_open_sync done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (the 20 calls after the switch)" "$(sync_begin)" 20
  ok "cudaDeviceSynchronize end records (none for the open call)" "$(sync_end)" 20
  ;;
C6)
  echo "== C6: STANDBY -> TRACING while a thread is inside cudaDeviceSynchronize =="
  cuda_open_sync STANDBY TRACING -
  ok "program finished" "$(grep -c 'cuda_open_sync done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (the 20 calls after the switch)" "$(sync_begin)" 20
  ok "cudaDeviceSynchronize end records (none for the open call)" "$(sync_end)" 20
  ;;
C7)
  echo "== C7: TRACING -> STANDBY while a thread is inside cudaDeviceSynchronize, then TRACING =="
  cuda_open_sync TRACING STANDBY TRACING
  ok "program finished" "$(grep -c 'cuda_open_sync done' "$W/out")" 1
  ok "cudaDeviceSynchronize begin records (2 before, 20 after)" "$(sync_begin)" 22
  ok "cudaDeviceSynchronize end records (the open call lost its exit)" "$(sync_end)" 21
  ok "kernel launch begin and end records" "$(count $CUDA cudaKernelLaunch_begin) $(count $CUDA cudaKernelLaunch_end)" "2 2"
  ;;
P1)
  echo "== P1: Python starts OFF, a reload asks for TRACING =="
  py_phases OFF TRACING
  ok "program finished" "$(grep -c 'py_phases done 300' "$W/out")" 1
  ok "Python records" "$(grep -c " $PY:" "$W/t.txt")" 0
  ok "message that the request is ignored" "$(grep -c 'Python domain is OFF for the rest of the run' "$W/err")" 1
  ;;
P2)
  echo "== P2: Python starts STANDBY, a reload asks for TRACING =="
  py_phases STANDBY TRACING
  ok "program finished" "$(grep -c 'py_phases done 300' "$W/out")" 1
  ok "work(): begin,end records (phase 2 only)" "$(fn work)" "50,50"
  ok "len(): begin,end records" "$(ccall len)" "50,50"
  ;;
P3)
  echo "== P3: Python starts TRACING, switched to OFF, then asked for TRACING =="
  py_phases TRACING OFF TRACING
  ok "program finished" "$(grep -c 'py_phases done 450' "$W/out")" 1
  ok "work(): begin,end records (phase 1 only)" "$(fn work)" "50,50"
  ok "len(): begin,end records" "$(ccall len)" "50,50"
  ok "message that the request is ignored" "$(grep -c 'Python domain is OFF for the rest of the run' "$W/err")" 1
  ;;
P4)
  echo "== P4: TRACING -> MONITORING while functions are open =="
  py_open TRACING MONITORING
  ok "program finished" "$(grep -c 'py_open done 126' "$W/out")" 1
  ok "the 5 functions open at the switch: begin,end" "$(held)" "1,1 1,1 1,1 1,1 1,1"
  ok "work(): begin,end (the 2 calls before the switch)" "$(fn work)" "2,2"
  ;;
P5)
  echo "== P5: MONITORING -> TRACING while functions are open =="
  py_open MONITORING TRACING
  ok "program finished" "$(grep -c 'py_open done 126' "$W/out")" 1
  ok "the 5 functions open at the switch: begin,end" "$(held)" "0,0 0,0 0,0 0,0 0,0"
  ok "work(): begin,end (the 40 calls after the switch)" "$(fn work)" "40,40"
  ok "len(): begin,end" "$(ccall len)" "40,40"
  ;;
P6)
  echo "== P6: TRACING -> STANDBY while functions are open, then TRACING =="
  py_open TRACING STANDBY TRACING
  ok "program finished" "$(grep -c 'py_open done 126' "$W/out")" 1
  ok "the 5 functions open at the switch: begin,end (no end is delivered)" "$(held)" "1,0 1,0 1,0 1,0 1,0"
  ok "work(): begin,end (2 before, 40 after)" "$(fn work)" "42,42"
  ok "len(): begin,end" "$(ccall len)" "42,42"
  ;;
*) echo "unknown case $c"; FAIL=$((FAIL+1)) ;;
  esac
done
echo "mode switch: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77   # every case was skipped, or none ran
exit 0
