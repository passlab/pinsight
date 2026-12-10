#!/bin/bash
# OpenMP callbacks whose other half PInsight does not see, or cannot record:
# the mode is switched while a parallel region is open, or more regions are
# open than the lexgion stack holds. (mode_switch.c describes the six runs.)
#
# Checks:
#   M1  TRACING is switched on inside a region: no crash; the region and its
#       constructs, whose begin was not seen, are left out; the 4 regions
#       seen from begin to end are complete
#   M2  STANDBY is switched on inside a nested region, 70 times: the records
#       of the regions whose end is not seen (4 on the encountering thread
#       each time) do not pile up on the lexgion stack (256 deep); the region
#       that follows each switch back to TRACING is complete
#   M3  140 parallel regions nested in each other (2 records each): the
#       stack fills, the deeper regions are not tracked, no crash, and
#       tracing goes on afterwards
#   M4  TRACING is switched on inside a taskloop that is inside a single: the
#       end record of the taskloop, whose begin was not seen, does not report
#       the single's begin address as its own, and the single's end record
#       reports the single's; without a switch, a parallel region nested in a
#       single leaves the single's begin address in place
#   M5  STANDBY is switched on inside a masked construct, 20 times: the begin
#       addresses of the constructs whose end is not seen do not pile up (the
#       thread keeps 16), and the end records of a later region report where
#       their constructs began
#
# Usage: ./mode_switch_test.sh   (env: PINSIGHT_LIB, CLANG)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB (build with PINSIGHT_OPENMP=TRUE)"; exit 1; }
W=$(mktemp -d); trap 'lttng destroy ompsw >/dev/null 2>&1; rm -rf "$W"' EXIT
$CLANG -fopenmp -g -O1 -o "$W/mode_switch" "$HERE/mode_switch.c" || { echo "compile failed"; exit 1; }
PASS=0; FAIL=0
ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
run() { # $@ = arguments of mode_switch; trace text in $W/t.txt, exit status in $RC
  rm -rf "$W/tr"; lttng destroy ompsw >/dev/null 2>&1
  printf '[OpenMP.tracing]\n    trace_mode = TRACING\n' > "$W/cfg"
  lttng create ompsw --output="$W/tr" >/dev/null && lttng enable-channel -u ch --subbuf-size=4M >/dev/null &&
    lttng enable-event -u -c ch 'ompt_pinsight_lttng_ust:*' >/dev/null && lttng start >/dev/null
  # in a subshell, so that the shell's own report of a crash stays out of the log
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/mode_switch" "$@" >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  lttng destroy ompsw >/dev/null
  "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
}
n() { grep -c "ompt_pinsight_lttng_ust:$1:" "$W/t.txt"; }
# end records of work and masked constructs by their begin address: right,null,wrong
addr() { python3 "$HERE/begin_address.py" "$W/t.txt"; }
overflow() { grep -c "lexgion stack overflow" "$W/err"; }

echo "== M1: TRACING switched on inside a parallel region =="
run late
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 399002"
# the implicit region + the first region + the 3 last ones; not the region
# whose begin was not seen
ok "parallel_begin, parallel_end" "$(n parallel_begin),$(n parallel_end)" "5,5"
# the for construct of 4 regions on 4 threads; none of the constructs of the
# region whose begin was not seen
ok "work_begin, work_end" "$(n work_begin),$(n work_end)" "16,16"
ok "masked_begin, masked_end" "$(n masked_begin),$(n masked_end)" "0,0"

echo "== M2: STANDBY switched on inside a nested region, 70 times =="
run early 70
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 5586280"
ok "lexgion stack overflow warnings" "$(overflow)" 0
# the for construct of the region after each switch back, on 4 threads
ok "work_begin, work_end" "$(n work_begin),$(n work_end)" "280,280"

echo "== M3: 140 nested parallel regions =="
run deep 140
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79807"
ok "lexgion stack overflow warnings" "$(overflow)" 1
ok "parallel_begin == parallel_end" "$(n parallel_begin)" "$(n parallel_end)"
# the last region, after the nest: its for construct on 4 threads
ok "work_begin, work_end" "$(n work_begin),$(n work_end)" "4,4"

echo "== M4: TRACING switched on inside a taskloop inside a single =="
run inside
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79806"
# right: the single on 2 threads and the for construct of the last region on 4;
# null: the taskloop, whose begin was not seen
ok "begin address in end records: right, unknown, wrong" "$(addr)" "6,1,0"

run nested
ok "no switch, parallel region in a single: exit status" "$RC" 0
# right: the single on 2 threads, the for construct of the nested region on 2
# and of the last region on 4
ok "no switch: begin address in end records: right, unknown, wrong" "$(addr)" "8,0,0"

echo "== M5: STANDBY switched on inside a masked construct, 20 times =="
run stale 20
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79840"
# the for construct of the last region on 4 threads
ok "begin address in end records: right, unknown, wrong" "$(addr)" "4,0,0"

echo; [ $FAIL -eq 0 ] && echo "ALL PASS ($PASS)" || echo "$FAIL FAILED, $PASS passed"
exit $FAIL
