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
#
# Usage: ./mode_switch_test.sh [S1 S2 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        MPICC, MPIRUN default mpicc, mpirun
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
MPICC=${MPICC:-mpicc}; MPIRUN=${MPIRUN:-mpirun}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
S=modesw
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-S1 S2 S3 S4 S5}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
session() { # $@ = providers to record
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch --subbuf-size=4M >/dev/null || return 1
  for p in "$@"; do lttng enable-event -u -c ch "$p:*" >/dev/null; done
  lttng start >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
count() { grep -c " $1:$2: " "$W/t.txt"; }   # records of provider $1, event $2
MPI=pmpi_pinsight_lttng_ust
have_mpi() { command -v "$MPICC" >/dev/null && command -v "$MPIRUN" >/dev/null && ldd "$PINSIGHT_LIB" | grep -q libmpi; }
waitfor() { local i; for i in $(seq 500); do [ -e "$1" ] && return 0; sleep 0.02; done; return 1; }
# switch: write the config, signal the processes, give the control thread time
# to read it. $1 = mode of MPI, rest = process ids
switch_mpi() { local m=$1; shift; cfg '[MPI.tracing]' "    trace_mode = $m"; kill -USR1 "$@"; sleep 0.5; }
build() { [ -x "$W/$1" ] || "$MPICC" -g -O1 -o "$W/$1" "$HERE/$1.c" 2>"$W/cc.err"; }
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
  if ! have_mpi; then skip "$c: no MPI, or $PINSIGHT_LIB built without MPI"; continue; fi
  case $c in
  S1|S2|S3) build mpi_phases || { ok "$c compile" failed ok; continue; } ;;
  S4|S5) build mpi_open_recv || { ok "$c compile" failed ok; continue; } ;;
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
*) echo "unknown case $c"; FAIL=$((FAIL+1)) ;;
  esac
done
echo "mode switch: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" -eq 0 ]
