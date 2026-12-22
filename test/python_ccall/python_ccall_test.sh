#!/bin/bash
# The name of the callee in the C-call records (c_call_begin, c_call_end).
# It is what the callable's __qualname__ gives: "len" for a function of a
# module, "list.append" for a method. PInsight takes it from the method
# definition and the type, without a call into the interpreter (until 2026-12
# it read __qualname__ for every record, 1,590 of a record's 3,990
# instructions). The program calls C callables of every kind in work() and
# prints their __qualname__ in the order of the calls; the records of work()
# have to carry the same names.
# (design: pinsight-eval/docs/design/hybrid_review_2026-12.md, F5, section 15)
#
#   C1  functions of modules, methods called on an object, on the type and
#       through a bound method, a class method, a static method, a method of a
#       base type on an object of a nested subclass, a call that leaves by an
#       exception: the names of the begin records and of the end records
#   C2  the same with numpy (skipped if it cannot be imported)
#
# Usage: ./python_ccall_test.sh [C1 C2]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        PYTHON        default python3 (3.12 or newer)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
S=ccalltest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-C1 C2}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
run() {
  printf '%s\n' '[Python.tracing]' '    trace_mode = TRACING' > "$W/cfg"
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null
  lttng enable-event -u -c ch -s $S '*pinsight*:*' >/dev/null; lttng start $S >/dev/null
  timeout -k 2 60 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
    "$PYTHON" -W ignore::DeprecationWarning -m pinsight "$HERE/cc_names.py" "$@" >"$W/out" 2>"$W/err"; RC=$?
  lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
}
# names EVENT CALLER: the callee names of the records of that event whose
# calling function is CALLER, in the order of the trace
names() { grep " pysysmon_pinsight_lttng_ust:$1: " "$W/t.txt" | grep "caller_qualname = \"$2\"" |
  sed -E 's/.*callee_name = "([^"]*)".*/\1/' | tr '\n' ' ' | sed 's/ $//'; }

command -v lttng >/dev/null || { echo "python_ccall test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "python_ccall test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' ||
  { echo "python_ccall test: SKIPPED (no Python 3.12+ or no extension next to $PINSIGHT_LIB)"; exit 77; }
for C in $CASES; do
case $C in
C1)
  echo "== C1: the callee names of C calls of every kind =="
  run
  ok "program ended" "$RC" 0
  EXPECT=$(sed -n 's/^expect //p' "$W/out")
  ok "number of names the program printed" "$(echo $EXPECT | wc -w)" 17
  ok "callee names of the c_call_begin records" "$(names c_call_begin work)" "$EXPECT"
  ok "callee names of the c_call_end records" "$(names c_call_end work)" "$EXPECT"
  ok "the end record of the call that left by an exception" \
     "$(grep ' pysysmon_pinsight_lttng_ust:c_call_end: ' "$W/t.txt" | grep 'callee_name = "list.index"' | grep -c '"exception"')" 1
  ;;
C2)
  echo "== C2: the same with numpy =="
  run numpy
  ok "program ended" "$RC" 0
  if grep -q '^no numpy' "$W/out"; then skip "numpy cannot be imported"; continue; fi
  EXPECT=$(sed -n 's/^expect_numpy //p' "$W/out")
  ok "callee names of the c_call_begin records" "$(names c_call_begin work_numpy)" "$EXPECT"
  ok "callee names of the c_call_end records" "$(names c_call_end work_numpy)" "$EXPECT"
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
