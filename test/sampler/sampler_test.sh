#!/bin/bash
# The Python sampler: every sampled code object has its name in the trace.
# A sample (stack_sample) holds the addresses of the code objects of a stack;
# the name, file and line of an address are in a code_manifest record, and
# the one that holds for a sample is the last one written before it. The
# sampler writes a code object's code_manifest at its first samples in a
# session and once more after every manifest burst; it keeps what it wrote in
# the code object's own record, which is freed with the code object. The
# samples of the one tick in which a session begins can come before their
# names (LTTng reports an event as recorded a little before the session
# records): the checks count the samples after the trace's first
# code_manifest, and at most one sample may come before it.
# (design: pinsight-eval/docs/design/hybrid_review_2026-12.md, F2, section 5
# and section 12; until 2026-12 the sampler kept a set of addresses, marked a
# code object as written with or without a session, and never forgot an
# address)
#
#   N1  a session that starts 1 s into a run that only samples (Python OFF):
#       every sample has the names of all its addresses before it
#   N2  the same with Python in MONITORING (the callbacks and the sampler use
#       the same record of a code object)
#   N3  a session ends 1 s into the run and a new one begins at once: the new
#       one has the names too (no manifest burst in between)
#   N4  a second session begins while the first one records, bursts every
#       second: the second one has the names after its first periodic burst;
#       the first one has a function's code_manifest once per burst, not once
#       per sample
#   N5  a run that only samples (every domain OFF) has the periodic manifest
#       burst
#   N6  a function made by exec is sampled and freed, and another one is
#       created at the same address: the address has both names, and every
#       sample takes the right one
#
# Usage: ./sampler_test.sh [N1 N4 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        PYTHON        default python3 (3.12 or newer)
#        LIMIT         seconds a program may take, default 60
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
S=samplertest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; lttng destroy ${S}b >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-N1 N2 N3 N4 N5 N6}
PASS=0; FAIL=0; SKIP=0
LIMIT=${LIMIT:-60}

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ] 2>/dev/null; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
between() { if [ "$2" -ge "$3" ] 2>/dev/null && [ "$2" -le "$4" ]; then echo "  [PASS] $1 ($2, between $3 and $4)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected between $3 and $4"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
# session NAME DIR: a session that records every event of PInsight
session() {
  rm -rf "$2"; lttng destroy "$1" >/dev/null 2>&1
  lttng create "$1" --output="$2" >/dev/null && lttng enable-channel -u ch -s "$1" --subbuf-size=4M >/dev/null || return 1
  lttng enable-event -u -c ch -s "$1" '*pinsight*:*' >/dev/null; lttng start "$1" >/dev/null
}
# finish NAME DIR FILE: end the session, the text of its trace in FILE
finish() { lttng destroy "$1" >/dev/null; "$BT" "$2" 2>/dev/null > "$3"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
stat() { "$PYTHON" "$HERE/sampler_stats.py" "$@"; }
have_python() { command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))'; }
# py: the program with PInsight, in the background; stdout in $W/out, stderr
# in $W/err. done_py waits for it: RC is its exit status
py() { timeout -k 2 $LIMIT env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
  "$PYTHON" -W ignore::DeprecationWarning -m pinsight "$@" >"$W/out" 2>"$W/err" & PID=$!; }
done_py() { wait $PID; RC=$?; }
SAMPLING='[Python.sampling]'; EVERY10='    interval_us = 10000'
ALLOFF='[Tracing.default]'; OFF='    trace_mode = OFF'

have_python || { echo "no Python 3.12+ or no extension next to $PINSIGHT_LIB"; exit 1; }
for C in $CASES; do
case $C in
N1|N2)
  if [ $C = N1 ]; then
    echo "== N1: a session that starts 1 s into a run that only samples =="
    cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10"
  else
    echo "== N2: the same with Python in MONITORING =="
    cfg '[Python.tracing]' '    trace_mode = MONITORING' "$SAMPLING" "$EVERY10"
  fi
  py "$HERE/sm_cases.py" spin 3; sleep 1; session $S "$W/tr"; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  # 2 s of the run at 10 ms; a busy machine gives fewer
  atleast "samples" "$(stat "$W/t.txt" samples)" 80
  ok "samples that hold an address with no name before them" "$(stat "$W/t.txt" unnamed)" 0
  between "samples before the first name" "$(stat "$W/t.txt" before_names)" 0 1
  ok "addresses with no name in the trace" "$(stat "$W/t.txt" unnamed_ids)" 0
  # written at every tick of the session's first 100 ms, then no more
  between "code_manifest of inner" "$(stat "$W/t.txt" manifests inner)" 1 25
  ;;
N3)
  echo "== N3: a session ends 1 s into the run and a new one begins at once =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10"
  session $S "$W/tr"
  py "$HERE/sm_cases.py" spin 3; sleep 1; finish $S "$W/tr" "$W/t1.txt"; session $S "$W/tr2"; done_py; finish $S "$W/tr2" "$W/t.txt"
  ok "program ended" "$RC" 0
  atleast "samples of the first session" "$(stat "$W/t1.txt" samples)" 30
  ok "first session: samples that hold an address with no name before them" "$(stat "$W/t1.txt" unnamed)" 0
  atleast "samples of the second session" "$(stat "$W/t.txt" samples)" 80
  ok "second session: samples that hold an address with no name before them" "$(stat "$W/t.txt" unnamed)" 0
  between "second session: samples before the first name" "$(stat "$W/t.txt" before_names)" 0 1
  ok "second session: addresses with no name in the trace" "$(stat "$W/t.txt" unnamed_ids)" 0
  ok "second session: periodic bursts (the names do not wait for one)" "$(stat "$W/t.txt" bursts periodic)" 0
  ;;
N4)
  echo "== N4: a second session begins while the first one records, bursts every second =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '[Manifest]' '    interval = 1'
  session $S "$W/tr"
  py "$HERE/sm_cases.py" spin 4; sleep 1; session ${S}b "$W/trb"; done_py
  finish $S "$W/tr" "$W/t.txt"; finish ${S}b "$W/trb" "$W/tb.txt"
  ok "program ended" "$RC" 0
  ok "first session: samples that hold an address with no name before them" "$(stat "$W/t.txt" unnamed)" 0
  # written at the ticks of the first 100 ms and once after each burst
  # (three or four periodic ones), not at each of the 400 samples
  between "first session: code_manifest of inner" "$(stat "$W/t.txt" manifests inner)" 3 30
  atleast "second session: samples" "$(stat "$W/tb.txt" samples)" 80
  ok "second session: samples later than 0.2 s after its first periodic burst that hold an address with no name before them" "$(stat "$W/tb.txt" unnamed 0.2)" 0
  ok "second session: addresses with no name in the trace" "$(stat "$W/tb.txt" unnamed_ids)" 0
  ;;
N5)
  echo "== N5: a run that only samples has the periodic manifest burst =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '[Manifest]' '    interval = 1'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 3.5; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  between "periodic bursts in 3.5 s" "$(stat "$W/t.txt" bursts periodic)" 2 4
  # no sampling and every domain OFF: nothing is collected, no periodic burst
  cfg "$ALLOFF" "$OFF" '[Manifest]' '    interval = 1'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 2.5; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "without sampling: periodic bursts" "$(stat "$W/t.txt" bursts periodic)" 0
  ;;
N6)
  echo "== N6: a code object is freed and another one is created at its address =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" '    interval_us = 5000'
  session $S "$W/tr"; py "$HERE/sm_cases.py" reuse; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  read -r WORD ADDR FIRST SECOND < <(grep '^reused ' "$W/out")
  [ "${WORD:-}" = reused ] || { skip "no address was reused"; continue; }
  ok "names written for the address $ADDR" "$(stat "$W/t.txt" names $ADDR)" "$FIRST,$SECOND"
  read -r BAD N1 N2 < <(stat "$W/t.txt" mismatch $ADDR run_first $FIRST run_second $SECOND)
  ok "samples that take the wrong name for the address" "$BAD" 0
  atleast "samples of the first function" "$N1" 10
  atleast "samples of the second function" "$N2" 10
  ;;
*) echo "unknown case $C";;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ $FAIL -eq 0 ]
