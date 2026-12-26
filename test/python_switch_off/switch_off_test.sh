#!/bin/bash
# A Python function PInsight has no use for is switched off in the
# interpreter (its callbacks return sys.monitoring.DISABLE): the
# configuration turns it off, or a thread has used up its max_num_traces.
# It then runs as without a tool until the events are restarted (a reload, a
# mode change, a window action). Every begin record keeps its end record.
# (design: pinsight-eval/docs/design/hybrid_review_2026-12.md, sections 3
# and 10; code: "A function PInsight has no use for" in pysysmon_callback.c)
#
#   D1  a quota is used up: 3 records pairs, the function is off, and 200,000
#       more calls switch nothing off again (no callback asks)
#   D2  2,000 functions that the configuration turns off (both record types
#       off; and max_num_traces = 0) take no entry of the lexgion table
#       (512 per thread): a function seen after them is recorded
#   D3  recursion: the quota is used up in the first descent, where the
#       function is not off while instances are open; off afterwards
#   D4  two threads: a thread uses up the quota while another is inside the
#       function; the function is off only after that one has left, and its
#       end record is written
#   D5  generators: a generator that is suspended when its function is
#       switched off is resumed, thrown into and exhausted
#   D6  a function that leaves by an exception
#   D7  a reload: a function whose quota was used up and one that the
#       configuration had off are recorded again
#   D8  C calls: with C-call records off for a function its call
#       instructions are switched off, once each; with a quota the C-call
#       records stay paired
#   D9  a call chain deeper than the lexgion stack, and a restart of the
#       events while a function that is off runs at its bottom: every begin
#       of the chain has its end
#
# MONITORING counts the executions and records nothing: a begin counts and
# pushes no record, the end places are switched off (the function then costs
# one callback per call).
#   M1  MONITORING from the start: every execution is counted, the ends are
#       off after the first call, 200,000 more calls switch nothing off
#       again; a chain of 401 calls uses no entry of the lexgion stack (256)
#   M2  generators (one of them suspended over the switch) and a function
#       that leaves by an exception, in MONITORING and then in TRACING
#   M3  MONITORING to TRACING while six instances of a recursive function are
#       open and a second thread is inside a function: what begins after the
#       switch is recorded in pairs, on both threads, also three instances of
#       the recursive function inside the six; the six have no record
#   M4  TRACING to MONITORING while an instance is open on another thread:
#       the ends of the function are not off until it has left, and its end
#       record is written
#   M5  two threads run calls (recursion, generators, C calls) while the mode
#       changes eight times: every function_begin has its function_end
#   M6  a chain of 301 calls begins in MONITORING and the mode is raised at
#       its bottom; the next chain is recorded in pairs
#
# Usage: ./switch_off_test.sh [D1 D4 M2 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        PYTHON        default python3 (3.12 or newer)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null || { echo "switch-off test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "switch-off test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' ||
  { echo "switch-off test: SKIPPED (no Python 3.12+ or no extension next to $PINSIGHT_LIB)"; exit 77; }
S=switchofftest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-D1 D2 D3 D4 D5 D6 D7 D8 D9 M1 M2 M3 M4 M5 M6}
PASS=0; FAIL=0
PY=pysysmon_pinsight_lttng_ust

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
between() { if [ "$2" -ge "$3" ] && [ "$2" -le "$4" ]; then echo "  [PASS] $1 ($2, in $3 to $4)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3 to $4"; FAIL=$((FAIL+1)); fi; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
# run CASE: the program with a session; trace text in $W/t.txt, stdout in
# $W/out, stderr in $W/err, RC its exit status
run() {
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=8M >/dev/null
  lttng enable-event -u -c ch -s $S "$PY:*" >/dev/null; lttng start $S >/dev/null
  timeout -k 2 120 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
    "$PYTHON" -m pinsight "$HERE/so_cases.py" "$1" >"$W/out" 2>"$W/err"; RC=$?
  lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
  ok "program ended" "$RC" 0
  ok "no discarded records" "$(grep -c 'discarded' "$W/t.txt")" 0
}
# records of a type for a function (the calling function, for C calls)
n() { grep " $PY:$1: " "$W/t.txt" | grep -c "qualname = \"$2\""; }
val() { sed -n "s/^$1=//p" "$W/out" | tail -1; }
pairs() { ok "$1: function_begin" "$(n function_begin "$1")" "$2"; ok "$1: function_end" "$(n function_end "$1")" "$2"; }

for C in $CASES; do
case $C in
D1)
  echo "== D1: a quota is used up =="
  cfg '[Lexgion(Python:f1)]' '    max_num_traces = 3'
  run quota; pairs f1 3
  ok "off after the quota" "$(val off_after_quota)" True
  ok "still off after 200,000 more calls" "$(val off_at_end)" True
  ok "functions switched off during those calls" "$(val switched_off_again)" 0
  ok "places switched off during those calls" "$(val places_off_again)" 0
  ;;
D2)
  for how in "both record types off" "max_num_traces = 0"; do
    echo "== D2: 2,000 functions that the configuration turns off ($how) =="
    if [ "$how" = "max_num_traces = 0" ]; then
      cfg '[Lexgion(Python).default]' '    max_num_traces = 0' '[Lexgion(Python:keep)]' '    max_num_traces = 100'
    else
      cfg '[Lexgion(Python).default]' '    pysysmon_py_func = off' '    pysysmon_c_func = off' \
          '[Lexgion(Python:keep)]' '    pysysmon_py_func = on' '    pysysmon_c_func = on'
    fi
    run config_off; pairs keep 5
    ok "result of the 4,000 calls" "$(val sum)" 3998000
    ok "c_call_begin in keep" "$(n c_call_begin keep)" 5
    ok "function_begin records of other functions" "$(( $(grep -c " $PY:function_begin: " "$W/t.txt") - 5 ))" 0
    ok "first of the 2,000 is off" "$(val off_first)" True
    ok "last of the 2,000 is off" "$(val off_last)" True
    ok "keep is not off" "$(val off_keep)" False
    ok "warnings that the lexgion table is full" "$(grep -c 'max number of lexgions' "$W/err")" 0
  done
  ;;
D3)
  echo "== D3: recursion, 3 descents of 11 calls, quota 3 =="
  cfg '[Lexgion(Python:rec)]' '    max_num_traces = 3'
  run recursion; pairs rec 3
  ok "off while instances were open (first descent)" "$(val off_inside)" False
  ok "descents that ran to the bottom" "$(val descents_seen)" 3
  ok "off afterwards" "$(val off_after)" True
  ;;
D4)
  echo "== D4: a thread uses up the quota while another thread is inside the function =="
  cfg '[Lexgion(Python:g4)]' '    max_num_traces = 2'
  run threads; pairs g4 3
  ok "off while the other thread was inside" "$(val off_while_open)" False
  ok "off after it left" "$(val off_after)" True
  ;;
D5)
  echo "== D5: generators, quota 3 activations =="
  cfg '[Lexgion(Python:gen5)]' '    max_num_traces = 3'
  run generator; pairs gen5 3
  ok "values" "$(val values)" "0,1,0,1,2,3,2,-1,3,4,5"
  ok "off after the quota" "$(val off_after_quota)" True
  ok "off at the end" "$(val off_at_end)" True
  ;;
D6)
  echo "== D6: a function that leaves by an exception, quota 2 =="
  cfg '[Lexgion(Python:boom6)]' '    max_num_traces = 2'
  run exception; pairs boom6 2
  ok "exceptions caught" "$(val caught)" 9
  ok "off" "$(val off)" True
  ;;
D7)
  echo "== D7: a reload turns functions on again =="
  cfg '[Lexgion(Python:f7)]' '    max_num_traces = 2' '[Lexgion(Python:h7)]' '    pysysmon_py_func = off' '    pysysmon_c_func = off'
  run reload
  ok "both off before the reload" "$(val off_before)" True,True
  ok "neither off after the reload" "$(val off_after_reload)" False,False
  ok "both off at the end" "$(val off_at_end)" True,True
  # f7: 2 before; after the reload its quota is 5 (3 more, or 5 if the
  # reload began a new count)
  between "f7: function_begin" "$(n function_begin f7)" 5 7
  ok "f7: function_end as many" "$(n function_end f7)" "$(n function_begin f7)"
  pairs h7 4
  ;;
D8)
  echo "== D8: C calls =="
  cfg '[Lexgion(Python:c8)]' '    pysysmon_c_func = off' '[Lexgion(Python:q8)]' '    max_num_traces = 2'
  run ccall; pairs c8 50; pairs q8 2
  ok "c8: c_call_begin" "$(n c_call_begin c8)" 0
  ok "c8: call instructions switched off in its first call" "$(val call_places_off_first)" 3
  ok "c8: switched off in the 49 calls after" "$(val call_places_off_later)" 0
  ok "c8 itself is not off" "$(val off_c8)" False
  ok "q8: c_call_begin" "$(n c_call_begin q8)" 4
  ok "q8: c_call_end" "$(n c_call_end q8)" 4
  ok "q8 is off" "$(val off_q8)" True
  ;;
D9)
  echo "== D9: 301 calls deep, a restart while a function that is off runs at the bottom =="
  cfg '[Lexgion(Python:leaf9)]' '    max_num_traces = 1'
  run deep; pairs deep9 602
  ok "leaf9 off before the descent" "$(val off_leaf)" True
  ok "depth" "$(val depth)" 300
  pairs leaf9 2      # its max_num_traces = 1, before and after the reload
  ;;
M1)
  echo "== M1: MONITORING from the start =="
  cfg '[Python.tracing]' '    trace_mode = MONITORING'
  run m_count
  ok "executions counted after 1,000 calls" "$(val executions)" 1000
  ok "the ends are off" "$(val ends_off)" True
  ok "the function is not off" "$(val off)" False
  ok "executions counted after 200,000 more" "$(val executions_at_end)" 201000
  ok "places switched off during those calls" "$(val places_off_again)" 0
  ok "functions set to ends-off during those calls" "$(val ends_off_again)" 0
  ok "depth of the chain" "$(val depth)" 400
  ok "executions counted in the chain" "$(val executions_deep)" 401
  ok "warnings that the lexgion stack is full" "$(grep -c 'exceeds the lexgion stack' "$W/err")" 0
  ok "records" "$(grep -c " $PY:" "$W/t.txt")" 0
  ;;
M2)
  echo "== M2: generators and exceptions in MONITORING, then TRACING =="
  cfg '[Python.tracing]' '    trace_mode = MONITORING'
  run m_generator
  ok "activations counted in MONITORING" "$(val executions_gen)" 6
  ok "calls that raise counted in MONITORING" "$(val executions_boom)" 6
  ok "ends off in MONITORING" "$(val ends_off)" True,True
  ok "ends off after the switch" "$(val ends_off_after)" False,False
  pairs gen_m2 9; pairs boom_m2 2
  ok "values" "$(val values)" "0,1,2,3,0,1,2,3,0,1,2,3"
  ok "exceptions caught" "$(val caught)" 8
  ;;
M3)
  echo "== M3: MONITORING to TRACING while functions are open =="
  cfg '[Python.tracing]' '    trace_mode = MONITORING'
  run m_raise; pairs rec_m3 5; pairs leaf_m3 15; pairs wait_m3 0
  ok "leaf_m3: c_call_begin" "$(n c_call_begin leaf_m3)" 15
  ok "leaf_m3: c_call_end" "$(n c_call_end leaf_m3)" 15
  ok "executions of rec_m3 counted" "$(val executions_rec)" 11
  ;;
M4)
  echo "== M4: TRACING to MONITORING while an instance is open on another thread =="
  cfg '[Python.tracing]' '    trace_mode = TRACING'
  run m_lower; pairs g_m4 4
  ok "ends off while the other thread was inside" "$(val ends_off_while_open)" False
  ok "ends off after it left" "$(val ends_off_after)" True
  ok "executions counted on the main thread" "$(val executions)" 13
  ;;
M5)
  echo "== M5: two threads run calls while the mode changes eight times =="
  cfg '[Python.tracing]' '    trace_mode = MONITORING'
  run m_stress
  ok "mode changes" "$(val switches)" 8
  for f in a_m5 b_m5 gen_m5 worker_m5; do
    ok "$f: function_end as many as function_begin" "$(n function_end $f)" "$(n function_begin $f)"
  done
  between "a_m5: function_begin" "$(n function_begin a_m5)" 100 100000000
  ;;
M6)
  echo "== M6: 301 calls deep in MONITORING, the mode is raised at the bottom =="
  cfg '[Python.tracing]' '    trace_mode = MONITORING'
  run m_deep; pairs deep_m6 301; pairs leaf_m6 1
  ok "depth" "$(val depth)" 300
  ;;
*) echo "unknown case $C"; FAIL=$((FAIL+1)) ;;
esac
done
echo "switch-off test: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # no case ran
exit 0
