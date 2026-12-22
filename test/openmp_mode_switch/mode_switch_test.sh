#!/bin/bash
# The mode of the OpenMP domain is switched while the program runs.
# (mode_switch.c describes the runs; the rule is in
# pinsight-eval/docs/design/mode_switch_design.md, sections 4, 5.5 and 12.)
#
# A switch takes effect where a thread begins a parallel region and is not
# inside a region tree that is being traced. A tree that began in TRACING is
# recorded to its end; a region that began in STANDBY stays out of the trace.
# So every begin record has its end record.
#
# Checks:
#   M1  TRACING is switched on inside a region that began in STANDBY: the
#       region and its constructs are left out; the 4 regions seen from begin
#       to end are complete
#   M2  STANDBY is switched on inside a nested region, 70 times: the regions
#       that are open at the switch are recorded to their end
#   M3  140 parallel regions nested in each other (2 records each): the
#       stack fills, the deeper regions are not followed, no crash, and
#       tracing goes on afterwards
#   M4  STANDBY is switched on inside a single and TRACING again inside a
#       taskloop in it: single and taskloop are of one tree that is TRACING,
#       both have their begin and end records, with the right begin address;
#       without a switch, a parallel region nested in a single leaves the
#       single's begin address in place
#   M5  STANDBY is switched on inside a masked construct, 20 times: the
#       construct has its end record every time
#   M6  the program starts in STANDBY and is switched to TRACING: the regions
#       after the switch are recorded, with every kind of record (the
#       callbacks are registered at the first region that needs them)
#   M7  the same from MONITORING
#   M8  TRACING, STANDBY, TRACING: nothing of the middle phase is recorded
#   M9  TRACING, MONITORING, TRACING: the same
#   M10 the program starts with OpenMP OFF: no OpenMP record, and a request
#       for TRACING is ignored, with one message
#   M11 OFF is set while the program runs: one message that the tool stays
#       attached; nothing more is recorded; a request for TRACING is ignored
#   M12 STANDBY is switched on inside a region, then its threads begin nested
#       regions: these are inside a tree that is TRACING and are recorded;
#       the region after the tree is not
#   M13 TRACING is switched on inside a region that began in STANDBY, then
#       its threads begin nested regions: the outer region is not followed,
#       so each nested region takes the mode at its begin and is recorded
#   M14 a teams construct in TRACING, in STANDBY and in TRACING again
#   M15 4 threads of the program run parallel regions while the mode is
#       switched every 20 ms, started in TRACING and in STANDBY: no crash,
#       every begin record has its end record
#
# Usage: ./mode_switch_test.sh   (env: PINSIGHT_LIB, CLANG)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB (build with PINSIGHT_OPENMP=TRUE)"; exit 1; }
# a prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test
skip_all() { echo "openmp_mode_switch: SKIPPED ($1)"; exit 77; }
command -v lttng >/dev/null || skip_all "no lttng"
[ -n "$BT" ] || skip_all "no babeltrace2 or babeltrace"
command -v python3 >/dev/null || skip_all "no python3"
command -v "${CLANG%% *}" >/dev/null || skip_all "no compiler $CLANG (CLANG)"
nm -D "$PINSIGHT_LIB" | grep -q ' T ompt_start_tool$' || skip_all "$PINSIGHT_LIB is built without OpenMP"
S=ompsw
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
  $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null || skip_all "$CLANG has no OpenMP runtime (omp.h, libomp)"
$CLANG -fopenmp -pthread -g -O1 -o "$W/mode_switch" "$HERE/mode_switch.c" || { echo "compile failed"; exit 1; }
PASS=0; FAIL=0
ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
START=TRACING   # the mode a run starts in
run() { # $@ = arguments of mode_switch; trace text in $W/t.txt, exit status in $RC
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  printf '[OpenMP.tracing]\n    trace_mode = %s\n' "$START" > "$W/cfg"
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null &&
    lttng enable-event -u -c ch -s $S 'ompt_pinsight_lttng_ust:*' >/dev/null && lttng start $S >/dev/null
  # in a subshell, so that the shell's own report of a crash stays out of the log
  RC=$( (PINSIGHT_CONFIG_FILE="$W/cfg" OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" "$W/mode_switch" "$@" >"$W/out" 2>"$W/err"; echo $?) 2>/dev/null )
  lttng destroy $S >/dev/null
  "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"
}
n() { grep -c "ompt_pinsight_lttng_ust:$1:" "$W/t.txt"; }
# end records of work and masked constructs by their begin address: right,null,wrong
addr() { python3 "$HERE/begin_address.py" "$W/t.txt"; }
overflow() { grep -c "lexgion stack overflow" "$W/err"; }
# the kinds of record whose begin and end counts differ
unbalanced() {
  sed -n 's/.*ompt_pinsight_lttng_ust:\([a-z_]*\)_\(begin\|end\): .*/\1 \2/p' "$W/t.txt" | sort | uniq -c |
    awk '{n[$2 " " $3] = $1; k[$2] = 1} END {bad = 0; for (x in k) if (n[x " begin"] != n[x " end"]) bad++; print bad}'
}
# begin and end records of the kinds every traced region has
kinds() { echo "$(n parallel_begin),$(n parallel_end) $(n implicit_task_begin),$(n implicit_task_end) $(n work_begin),$(n work_end) $(n parallel_join_sync_begin),$(n parallel_join_sync_end)"; }
msg() { grep -c "$1" "$W/err"; }

echo "== M1: TRACING switched on inside a parallel region that began in STANDBY =="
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
# per round the outer region, the 2 nested ones and the region after the
# switch back; and the initial region of the thread
ok "parallel_begin, parallel_end" "$(n parallel_begin),$(n parallel_end)" "281,281"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M3: 140 nested parallel regions =="
run deep 140
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79807"
ok "lexgion stack overflow warnings" "$(overflow)" 1
ok "parallel_begin == parallel_end" "$(n parallel_begin)" "$(n parallel_end)"
# the last region, after the nest: its for construct on 4 threads
ok "work_begin, work_end" "$(n work_begin),$(n work_end)" "4,4"

echo "== M4: STANDBY switched on inside a single, TRACING inside a taskloop in it =="
run inside
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79806"
# the single on 2 threads, the taskloop, and the for construct of the last
# region on 4
ok "begin address in end records: right, unknown, wrong" "$(addr)" "7,0,0"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

run nested
ok "no switch, parallel region in a single: exit status" "$RC" 0
# right: the single on 2 threads, the for construct of the nested region on 2
# and of the last region on 4
ok "no switch: begin address in end records: right, unknown, wrong" "$(addr)" "8,0,0"

echo "== M5: STANDBY switched on inside a masked construct, 20 times =="
run stale 20
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79840"
# the masked construct 20 times, and the for construct of the last region on
# 4 threads
ok "masked_begin, masked_end" "$(n masked_begin),$(n masked_end)" "20,20"
ok "begin address in end records: right, unknown, wrong" "$(addr)" "24,0,0"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M6: started in STANDBY, switched to TRACING =="
START=STANDBY run phases TRACING
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 478800"
# the 3 regions after the switch, on 4 threads: parallel, implicit task, work,
# join barrier
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "3,3 12,12 12,12 12,12"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M7: started in MONITORING, switched to TRACING =="
START=MONITORING run phases TRACING
ok "exit status" "$RC" 0
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "3,3 12,12 12,12 12,12"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M8: TRACING, STANDBY, TRACING =="
run phases STANDBY TRACING
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 718200"
# 3 regions of the first and 3 of the last phase, and the thread's initial
# region; none of the phase in STANDBY
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "7,7 24,24 24,24 24,24"
ok "thread_begin, thread_end" "$(n thread_begin),$(n thread_end)" "4,4"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M9: TRACING, MONITORING, TRACING =="
run phases MONITORING TRACING
ok "exit status" "$RC" 0
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "7,7 24,24 24,24 24,24"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M10: started with OpenMP OFF, TRACING asked for =="
START=OFF run phases TRACING
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 478800"
ok "OpenMP records" "$(grep -c 'ompt_pinsight_lttng_ust:' "$W/t.txt")" 0
ok "message that the request is ignored" "$(msg 'OpenMP domain is OFF for the rest of the run')" 1
ok "message that the tool stays attached (it is not attached)" "$(msg 'cannot detach a tool')" 0

echo "== M11: TRACING, OFF set while the program runs, TRACING asked for =="
run phases OFF TRACING
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 718200"
# the 3 regions of the first phase and the thread's initial region
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "4,4 12,12 12,12 12,12"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0
ok "message that the tool stays attached" "$(msg 'cannot detach a tool')" 1
ok "message that the request is ignored" "$(msg 'OpenMP domain is OFF for the rest of the run')" 1

echo "== M12: STANDBY switched on inside a region, nested regions begin after it =="
run tree
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79812"
# the initial region, the outer region and its 2 nested regions; not the
# region after the tree, which began in STANDBY
ok "parallel_begin, parallel_end" "$(n parallel_begin),$(n parallel_end)" "4,4"
# the for construct of the 2 nested regions, on 2 threads each
ok "work_begin, work_end" "$(n work_begin),$(n work_end)" "4,4"
ok "masked_begin, masked_end" "$(n masked_begin),$(n masked_end)" "1,1"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M13: TRACING switched on inside a region that began in STANDBY, nested regions begin after it =="
START=STANDBY run inner
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 12"
# the 2 nested regions, on 2 threads each; not the outer region
ok "begin,end of parallel, implicit task, work, join barrier" "$(kinds)" "2,2 4,4 4,4 4,4"
ok "masked_begin, masked_end (of the outer region)" "$(n masked_begin),$(n masked_end)" "0,0"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M14: a teams construct in TRACING, in STANDBY, in TRACING =="
run teams
ok "exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 79806"
# the initial region, 3 per teams construct that is traced (the construct and
# the region of each of its 2 teams), the last region
ok "parallel_begin, parallel_end" "$(n parallel_begin),$(n parallel_end)" "8,8"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0

echo "== M15: 4 threads run regions while the mode is switched every 20 ms =="
run threads 4 300
ok "started in TRACING: exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 87000"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0
ok "regions were recorded" "$([ "$(n parallel_begin)" -gt 100 ] && echo yes || echo no)" yes
START=STANDBY run threads 4 300
ok "started in STANDBY: exit status" "$RC" 0
ok "program output" "$(head -1 "$W/out")" "mode_switch 87000"
ok "kinds of record whose begin and end counts differ" "$(unbalanced)" 0
ok "regions were recorded" "$([ "$(n parallel_begin)" -gt 100 ] && echo yes || echo no)" yes

echo; [ $FAIL -eq 0 ] && echo "ALL PASS ($PASS)" || echo "$FAIL FAILED, $PASS passed"
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77   # no check ran
exit 0
