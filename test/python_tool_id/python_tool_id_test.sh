#!/bin/bash
# The sys.monitoring tool id of PInsight. The interpreter has six tool ids,
# and a tool has to take one to get events. PInsight takes the first free one
# of 3, 4 and 2 (until 2026-12 it took 3 and the program ended with a
# ValueError in the launcher if another tool held it). If another tool holds
# all three, PInsight registers nothing and says so; the program runs, and
# sampling, which does not use sys.monitoring, is not affected.
# (design: pinsight-eval/docs/design/hybrid_review_2026-12.md, F5, section 15)
#
#   I1  no other tool: PInsight has id 3; the calls of work() are recorded;
#       the id is free again after the run
#   I2  another tool holds 3: PInsight has 4; the calls are recorded, and the
#       other tool's own callback sees the same calls
#   I3  another tool holds 3 and 4: PInsight has 2
#   I4  another tool holds 3, 4 and 2: a message, no function record, the
#       program ends normally
#   I5  the same with sampling: samples
#
# Usage: ./python_tool_id_test.sh [I1 I3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        PYTHON        default python3 (3.12 or newer)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
S=toolidtest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-I1 I2 I3 I4 I5}
PASS=0; FAIL=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ] 2>/dev/null; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
# run IDS [ARG]: ti_prog.py under PInsight while another tool holds IDS; the
# text of the trace in $W/t.txt, RC the exit status
run() {
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null
  lttng enable-event -u -c ch -s $S '*pinsight*:*' >/dev/null; lttng start $S >/dev/null
  local ids=$1; shift
  timeout -k 2 60 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
    "$PYTHON" -W ignore::DeprecationWarning "$HERE/ti_run.py" "$ids" "$HERE/ti_prog.py" "$@" >"$W/out" 2>"$W/err"; RC=$?
  lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
}
# the id under which a tool is registered while the program runs / after it
id_of() { "$PYTHON" -c 'import ast, sys
if not sys.argv[2]:
    sys.exit(print("no line"))
tools = ast.literal_eval(sys.argv[2])
print(tools.index(sys.argv[1]) if sys.argv[1] in tools else "none")' "$2" "$(sed -n "s/^$1 //p" "$W/out")"; }
work_records() { grep ' pysysmon_pinsight_lttng_ust:function_begin: ' "$W/t.txt" | grep -c 'qualname = "work"'; }
TRACING='[Python.tracing]'; MODE='    trace_mode = TRACING'

command -v lttng >/dev/null || { echo "python_tool_id test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "python_tool_id test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' ||
  { echo "python_tool_id test: SKIPPED (no Python 3.12+ or no extension next to $PINSIGHT_LIB)"; exit 77; }
for C in $CASES; do
case $C in
I1)
  echo "== I1: no other tool =="
  cfg "$TRACING" "$MODE"; run -
  ok "program ended" "$RC" 0
  ok "PInsight's tool id" "$(id_of tools pinsight)" 3
  ok "function_begin records of work()" "$(work_records)" 5
  ok "PInsight's tool id after the run" "$(id_of after pinsight)" none
  ;;
I2)
  echo "== I2: another tool holds 3 =="
  cfg "$TRACING" "$MODE"; run 3
  ok "program ended" "$RC" 0
  ok "PInsight's tool id" "$(id_of tools pinsight)" 4
  ok "the other tool's id" "$(id_of tools other3)" 3
  ok "function_begin records of work()" "$(work_records)" 5
  ok "calls of work() the other tool saw" "$(sed -n 's/^other_count //p' "$W/out")" 5
  ok "PInsight's tool id after the run" "$(id_of after pinsight)" none
  ok "the other tool's id after the run" "$(id_of after other3)" 3
  ;;
I3)
  echo "== I3: another tool holds 3 and 4 =="
  cfg "$TRACING" "$MODE"; run 3,4
  ok "program ended" "$RC" 0
  ok "PInsight's tool id" "$(id_of tools pinsight)" 2
  ok "function_begin records of work()" "$(work_records)" 5
  ok "calls of work() the other tool saw" "$(sed -n 's/^other_count //p' "$W/out")" 5
  ;;
I4)
  echo "== I4: another tool holds 3, 4 and 2 =="
  cfg "$TRACING" "$MODE"; run 3,4,2
  ok "program ended" "$RC" 0
  ok "the program's last line" "$(grep -c '^done 5$' "$W/out")" 1
  ok "PInsight's tool id" "$(id_of tools pinsight)" none
  ok "messages that no tool id is free" "$(grep -c 'no free sys.monitoring tool id' "$W/err")" 1
  ok "function and C-call records" "$(grep -c -E ' pysysmon_pinsight_lttng_ust:(function|c_call)_(begin|end): ' "$W/t.txt")" 0
  ok "calls of work() the other tool saw" "$(sed -n 's/^other_count //p' "$W/out")" 5
  ;;
I5)
  echo "== I5: another tool holds 3, 4 and 2, with sampling =="
  cfg "$TRACING" "$MODE" '[Python.sampling]' '    interval_us = 10000'; run 3,4,2 1.5
  ok "program ended" "$RC" 0
  ok "messages that no tool id is free" "$(grep -c 'no free sys.monitoring tool id' "$W/err")" 1
  atleast "samples" "$(grep -c ' pysysmon_pinsight_lttng_ust:stack_sample: ' "$W/t.txt")" 50
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # no case ran
exit 0
