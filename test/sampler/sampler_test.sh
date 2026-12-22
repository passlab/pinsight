#!/bin/bash
# The Python sampler (pysysmon_sampler.c, pinsight_sampler.c).
#
# The cases N1 to N6: every sampled code object has its name in the trace.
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
# The cases T1 to T12: what the sampler does (the list of section 5 of the
# review; its T3 and T4 are N1 to N6, its T10 is test/fork K4 and K5). A
# busy machine gives fewer samples than the interval says, so the numbers of
# samples are lower bounds, and T1 counts the samples together with the ticks
# the sampler itself reports as missed.
#
#   T1  one thread, sampled every 10 ms for 2 s: one sample per tick of the
#       sampler; the samples and the missed ticks together are the intervals
#       between the first and the last sample; the median time between two
#       samples is 10 ms; PInsight has two threads of its own (the control
#       thread and the sampler)
#   T2  two threads in different functions, with function records: a sample
#       has the python_thread_id of its thread's function records, no
#       function of the other thread, and its innermost function is one of
#       its own thread
#   T5  interval_us = 0: no sample, no sampler thread
#   T6  a reload sets the interval from 0 to 10 ms after 1 s, another one back
#       to 0 after 1.5 s more: samples in that time only
#   T7  Python OFF with sampling: samples, no function or C-call record, no
#       tool registered with sys.monitoring
#   T8  max_depth = 3 on a stack 46 deep: every sample has truncated = 1 and
#       the three innermost functions; without max_depth the whole stack and
#       truncated = 0
#   T9  TRACING with sampling, two threads: the recorded functions in a
#       sample's stack are the functions that are open on its thread by the
#       begin and end records before it (a sample is written while the
#       sampler holds the GIL, so no record of the thread can come between).
#       One exception, counted apart: the interpreter lets another thread
#       run at a function's entry, when the frame is on the stack and the
#       begin is not yet reported; such a sample holds one function more,
#       and its function_begin is the thread's next record
#   T13 the same at more than a million function records per second (not in
#       the default list: the session takes 64 MB sub-buffers). Until
#       2026-12 the samples were written after the GIL was released, and at
#       this rate 1 to 2 in 100 came after records of their thread that
#       they do not show
#   T11 sampler_thread = own: samples; a reload that sets it to shared prints
#       that the key is taken at the start, and the samples go on
#   T12 process_fraction = 0.000001: the process is left out, with a message
#       (one run in a million is not)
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
CASES=${*:-N1 N2 N3 N4 N5 N6 T1 T2 T5 T6 T7 T8 T9 T11 T12}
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
# in $W/err, its process id in $W/pid once it runs. done_py waits for it: RC
# is its exit status
py() { rm -f "$W/pid"; timeout -k 2 $LIMIT env SM_PIDFILE="$W/pid" PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
  "$PYTHON" -W ignore::DeprecationWarning -m pinsight "$@" >"$W/out" 2>"$W/err" & PID=$!; }
done_py() { wait $PID; RC=$?; }
waitfor() { local i; for i in $(seq 500); do [ -e "$1" ] && return 0; sleep 0.02; done; return 1; }
# reload: the configuration in $W/cfg is read again by the program
reload() { kill -USR1 "$(cat "$W/pid")"; }
# the ticks and the missed ticks the sampler reports when it ends
ticks() { sed -n 's/.*summary: ticks=\([0-9]*\) missed=\([0-9]*\).*/\1 \2/p' "$W/err"; }
count() { grep -c -E " pysysmon_pinsight_lttng_ust:($1): " "$2"; }
SAMPLING='[Python.sampling]'; EVERY10='    interval_us = 10000'
ALLOFF='[Tracing.default]'; OFF='    trace_mode = OFF'

command -v lttng >/dev/null || { echo "sampler test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "sampler test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
have_python || { echo "sampler test: SKIPPED (no Python 3.12+ or no extension next to $PINSIGHT_LIB)"; exit 77; }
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
T1)
  echo "== T1: one thread, sampled every 10 ms for 2 s =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10"
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 2; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  read -r N EXPECTED MEDIAN < <(stat "$W/t.txt" timing 10000)
  read -r TICKS MISSED < <(ticks)
  atleast "samples" "$N" 100
  between "samples, against the $TICKS ticks the sampler counted" "$N" $((TICKS-1)) "$TICKS"
  # a tick that comes late by more than an interval is counted as missed and
  # the next one is set an interval from then: up to one interval is lost
  # each time
  between "samples and $MISSED missed ticks, against the $EXPECTED intervals from the first to the last sample" $((N+MISSED)) $((EXPECTED-1-MISSED)) $((EXPECTED+1))
  between "median time between two samples (us)" "$MEDIAN" 9000 11000
  ok "threads of PInsight itself" "$(stat "$W/t.txt" utility)" 2
  ;;
T2)
  echo "== T2: two threads in different functions =="
  cfg '[Python.tracing]' '    trace_mode = TRACING' '    pysysmon_c_func = off' "$SAMPLING" "$EVERY10" \
      '[Lexgion(Python).default]' '    max_num_traces = 20'
  session $S "$W/tr"; py "$HERE/sm_cases.py" two 3; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  read -r BAD NA NB < <(stat "$W/t.txt" threads work_a leaf_a work_b leaf_b)
  ok "samples with a wrong python_thread_id, a function of the other thread or a wrong innermost function" "$BAD" 0
  atleast "samples of the thread in work_a" "${NA:-0}" 15
  atleast "samples of the thread in work_b" "${NB:-0}" 15
  ;;
T5)
  echo "== T5: interval_us = 0 =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" '    interval_us = 0'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 1; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  ok "samples" "$(stat "$W/t.txt" samples)" 0
  ok "threads of PInsight itself (no sampler thread)" "$(stat "$W/t.txt" utility)" 1
  ok "lines of the sampler's summary" "$(grep -c 'PInsight sampler' "$W/err")" 0
  ;;
T6)
  echo "== T6: a reload sets the interval from 0 to 10 ms, and back to 0 =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" '    interval_us = 0'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 4.5
  waitfor "$W/pid" || { echo "  [FAIL] the program did not start"; FAIL=$((FAIL+1)); done_py; finish $S "$W/tr" "$W/t.txt"; continue; }
  sleep 1; cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10"; reload
  sleep 1.5; cfg "$ALLOFF" "$OFF" "$SAMPLING" '    interval_us = 0'; reload
  done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  atleast "samples" "$(stat "$W/t.txt" samples)" 50
  read -r BEFORE SPAN AFTER < <(stat "$W/t.txt" window)
  atleast "ms from the trace's first record to the first sample" "${BEFORE:-0}" 800
  between "ms from the first sample to the last" "${SPAN:-0}" 1000 2100
  atleast "ms from the last sample to the trace's last record" "${AFTER:-0}" 1000
  ok "threads of PInsight itself" "$(stat "$W/t.txt" utility)" 2
  ;;
T7)
  echo "== T7: Python OFF with sampling =="
  cfg '[Python.tracing]' '    trace_mode = OFF' "$SAMPLING" "$EVERY10"
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 2; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  atleast "samples" "$(stat "$W/t.txt" samples)" 80
  ok "function and C-call records" "$(count 'function_begin|function_end|c_call_begin|c_call_end' "$W/t.txt")" 0
  ok "PInsight registered as a tool with sys.monitoring" "$(grep '^tools ' "$W/out" | grep -c pinsight)" 0
  ;;
T8)
  echo "== T8: max_depth below the depth of the stack =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '    max_depth = 3'
  session $S "$W/tr"; py "$HERE/sm_cases.py" deep 40 2; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  read -r N TRUNC MIN MAX GOOD < <(stat "$W/t.txt" trunc bottom down)
  atleast "samples" "$N" 80
  ok "samples with truncated = 1" "$TRUNC" "$N"
  ok "shortest and longest stack" "$MIN-$MAX" "3-3"
  # all but the samples before down() is called and after it returned
  atleast "samples that are bottom, down, down (innermost first)" "$GOOD" $((N-3))
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10"
  session $S "$W/tr"; py "$HERE/sm_cases.py" deep 40 2; done_py; finish $S "$W/tr" "$W/t.txt"
  read -r N TRUNC MIN MAX GOOD < <(stat "$W/t.txt" trunc bottom down)
  atleast "without max_depth: samples" "$N" 80
  ok "without max_depth: samples with truncated = 1" "$TRUNC" 0
  # 40 of down, bottom, the program's module, the launcher's four
  ok "without max_depth: longest stack" "$MAX" 46
  ;;
T9)
  echo "== T9: TRACING with sampling: a sample against the function records =="
  cfg '[Python.tracing]' '    trace_mode = TRACING' '    pysysmon_c_func = off' "$SAMPLING" "$EVERY10"
  session $S "$W/tr"; py "$HERE/sm_cases.py" nest 3; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  ok "PInsight registered as a tool with sys.monitoring" "$(grep '^tools ' "$W/out" | grep -c pinsight)" 1
  atleast "function_begin records" "$(count function_begin "$W/t.txt")" 5000
  read -r N BAD ENTERING < <(stat "$W/t.txt" nesting)
  atleast "samples of threads with function records" "$N" 40
  ok "samples whose recorded functions are not the open ones" $((BAD-ENTERING)) 0
  between "samples with a function whose begin is not yet reported" "$ENTERING" 0 $((N/10))
  ;;
T13)
  echo "== T13: the same at more than a million function records per second =="
  cfg '[Python.tracing]' '    trace_mode = TRACING' '    pysysmon_c_func = off' "$SAMPLING" "$EVERY10"
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=64M >/dev/null
  lttng enable-event -u -c ch -s $S '*pinsight*:*' >/dev/null; lttng start $S >/dev/null
  py "$HERE/sm_cases.py" two 2; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  atleast "function_begin records" "$(count function_begin "$W/t.txt")" 500000
  read -r N BAD ENTERING < <(stat "$W/t.txt" nesting)
  atleast "samples of threads with function records" "$N" 40
  ok "samples whose recorded functions are not the open ones" $((BAD-ENTERING)) 0
  between "samples with a function whose begin is not yet reported" "$ENTERING" 0 $((N/5))
  ;;
T11)
  echo "== T11: sampler_thread = own, and a reload that sets it to shared =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '    sampler_thread = own'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 3
  waitfor "$W/pid" || { echo "  [FAIL] the program did not start"; FAIL=$((FAIL+1)); done_py; finish $S "$W/tr" "$W/t.txt"; continue; }
  sleep 1; cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '    sampler_thread = shared'; reload
  done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  atleast "samples" "$(stat "$W/t.txt" samples)" 150
  read -r BEFORE SPAN AFTER < <(stat "$W/t.txt" window)
  atleast "ms from the first sample to the last (the samples go on after the reload)" "${SPAN:-0}" 2500
  ok "threads of PInsight itself" "$(stat "$W/t.txt" utility)" 2
  ok "messages that sampler_thread is taken at the start" "$(grep -c 'latched at start' "$W/err")" 1
  ;;
T12)
  echo "== T12: process_fraction = 0.000001 =="
  cfg "$ALLOFF" "$OFF" "$SAMPLING" "$EVERY10" '    process_fraction = 0.000001'
  session $S "$W/tr"; py "$HERE/sm_cases.py" spin 1; done_py; finish $S "$W/tr" "$W/t.txt"
  ok "program ended" "$RC" 0
  ok "samples" "$(stat "$W/t.txt" samples)" 0
  ok "messages that the process is left out" "$(grep -c 'excluded by process_fraction' "$W/err")" 1
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
