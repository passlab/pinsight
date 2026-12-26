#!/bin/bash
# GPU-free end-to-end test for window_timeout + window_end_trigger (first/all).
# Exercises the domain-agnostic core (control-thread window timer + the 'all'
# count-policy gate) via OpenMP/OMPT — no GPU, no flux, no lttng session needed
# (the auto-trigger logic runs off trace counters regardless of any trace sink;
# we assert on PInsight's stderr control messages).
#
# Build + run:  ./window_all_test.sh   (env: PINSIGHT_LIB, OMP_LIB, CLANG)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build_omp/libpinsight.so}
CLANG=${CLANG:-clang-22}
# Resolve libomp from the compiler's own prefix, not -print-file-name: the
# latter returns the DISTRO libomp (package libomp5), not the one shipped with
# this clang.  Both export ompt_start_tool, so the mismatch is silent.
_pfx=$(dirname "$(dirname "$(readlink -f "$(command -v "$CLANG" 2>/dev/null)" 2>/dev/null)")" 2>/dev/null)
OMP_LIB=${OMP_LIB:-$_pfx/lib/libomp.so}
[ -e "$OMP_LIB" ] || OMP_LIB=$($CLANG -print-file-name=libomp.so 2>/dev/null)
[ -e "$OMP_LIB" ] || OMP_LIB=/lib64/libomp.so
BIN=$(dirname "$0")/mode_test
PRE="$OMP_LIB:$PINSIGHT_LIB"
fails=0

# A prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test.  A compiler with an OpenMP runtime that
# then fails on mode_test.c is a failure (exit 1).
skip_all() { echo "mode_window: SKIPPED ($1)"; exit 77; }
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB (build with PINSIGHT_OPENMP=TRUE)"; exit 1; }
command -v "${CLANG%% *}" >/dev/null 2>&1 || skip_all "no compiler $CLANG (CLANG)"
PROBE=$(mktemp /tmp/win_all_probe.XXXXXX)
printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
  $CLANG -fopenmp -x c -o "$PROBE" - 2>/dev/null; PROBE_RC=$?; rm -f "$PROBE"
[ $PROBE_RC -eq 0 ] || skip_all "$CLANG has no OpenMP runtime (omp.h, libomp)"
nm -D "$PINSIGHT_LIB" | grep -q ' T ompt_start_tool$' || skip_all "$PINSIGHT_LIB is built without OpenMP"
$CLANG -fopenmp -g "$(dirname "$0")/mode_test.c" -o "$BIN" -lm || { echo "compile failed"; exit 1; }
CFG=$(mktemp /tmp/win_all.XXXX.txt)

run(){ env LD_PRELOAD="$PRE" PINSIGHT_CONFIG_FILE="$CFG" "$BIN" "$@" 2>&1; }
# iteration after which the synchronous immediate (count) auto-trigger printed
fired_iter(){ echo "$1" | awk '/Auto-trigger \(immediate\)/{print p; exit} /iter [0-9]+ done/{p=$2}'; }
check(){ if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; else echo "  [FAIL] $1: got '$2' expected '$3'"; fails=$((fails+1)); fi; }

cfg_count(){ cat > "$CFG" <<EOF
[OpenMP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    max_num_traces = 3
    window_end_trigger = $1
    window_end_action = OpenMP:MONITORING
EOF
}

# fired_iter reports the last COMPLETED iter before the trigger line, i.e. the
# trigger fired during iter (N+1): 'first' caps region A on its 3rd call (iter 2,
# after "iter 1 done" -> 1); 'all' caps the slow region C on its 3rd call (iter
# 20, after "iter 19 done" -> 19). The gap (1 vs 19) is the whole point.
echo "== T1: window_end_trigger=first fires on the FAST region (early) =="
cfg_count first; o=$(run 30 0 10)
check "first fires during iter 2 (fast region A caps)" "$(fired_iter "$o")" "1"
check "exactly one switch" "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T2: window_end_trigger=all waits for the SLOW region (late) =="
cfg_count all; o=$(run 30 0 10)
check "all fires during iter 20 (slow region C caps)" "$(fired_iter "$o")" "19"
check "exactly one switch" "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T3: window_timeout standalone (no count cap) ends the window by time =="
cat > "$CFG" <<EOF
[OpenMP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    window_timeout = 2
    window_end_action = OpenMP:MONITORING
EOF
o=$(run 100 50 10)
check "window_timeout fired once"   "$(echo "$o"|grep -c 'window_timeout (')" "1"
check "no count trigger (standalone)" "$(echo "$o"|grep -c 'Auto-trigger (immediate)')" "0"
check "exactly one switch"          "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T4: 'all' backstop — slow region NEVER caps, window_timeout closes it =="
cat > "$CFG" <<EOF
[OpenMP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    max_num_traces = 3
    window_end_trigger = all
    window_timeout = 2
    window_end_action = OpenMP:MONITORING
EOF
o=$(run 60 50 1000)   # C called only at iter 0 -> never reaches 3
check "all never fires (never-caps)"   "$(echo "$o"|grep -c 'Auto-trigger (immediate)')" "0"
check "window_timeout backstop fired"  "$(echo "$o"|grep -c 'window_timeout (')" "1"

echo "== T5: count wins the race -> timer must NO-OP (no double fire) =="
cat > "$CFG" <<EOF
[OpenMP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    max_num_traces = 3
    window_end_trigger = first
    window_timeout = 3
    window_end_action = OpenMP:MONITORING
EOF
o=$(run 100 50 10)    # count fires ~iter2 (<<3s); timer wakes at 3s and must no-op
check "count fired"                 "$(echo "$o"|grep -c 'Auto-trigger (immediate)')" "1"
check "window_timeout did NOT fire" "$(echo "$o"|grep -c 'window_timeout (')" "0"
check "exactly one switch"          "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T6: 'all' without window_timeout -> startup never-fires WARNING =="
cat > "$CFG" <<EOF
[Lexgion.default]
    max_num_traces = 3
    window_end_trigger = all
    window_end_action = OpenMP:MONITORING
EOF
o=$(run 2 0 10)
check "warning printed" "$(echo "$o"|grep -c "window_end_trigger='all' with no window_timeout")" "1"

# A window end action follows the rules of every mode switch: a domain that is
# OFF stays OFF (T7, T8), and the mode it sets is the domain's own value, which
# a reload keeps (T9).
if ldd "$PINSIGHT_LIB" | grep -q libmpi; then
echo "== T7: the count ends the window, MPI is OFF -> MPI stays OFF =="
cat > "$CFG" <<EOF
[MPI.tracing]
    trace_mode = OFF
[Lexgion.default]
    max_num_traces = 3
    window_end_action = MONITORING
EOF
o=$(run 30 0 10)
check "OpenMP switched once"      "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"
check "MPI not switched"          "$(echo "$o"|grep -c 'MPI mode ->')" "0"
check "the request for MPI is ignored, one message" "$(echo "$o"|grep -c 'MPI domain is OFF for the rest of the run')" "1"

echo "== T8: the same with a window_timeout -> the timer must NO-OP =="
echo "    window_timeout = 2" >> "$CFG"
o=$(run 60 50 10)     # the count ends the window at iter 2, the timer wakes at 2 s
check "count fired"                 "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"
check "window_timeout did NOT fire" "$(echo "$o"|grep -c 'window_timeout (')" "0"
check "the request for MPI is ignored, one message" "$(echo "$o"|grep -c 'MPI domain is OFF for the rest of the run')" "1"
else
echo "== T7, T8: not run ($PINSIGHT_LIB is built without MPI) =="
fi

echo "== T9: a reload keeps the mode the window end action set =="
cat > "$CFG" <<EOF
[Lexgion.default]
    max_num_traces = 3
    window_end_action = OpenMP:MONITORING
EOF
OUT=$(mktemp /tmp/win_all_out.XXXXXX)
env LD_PRELOAD="$PRE" PINSIGHT_CONFIG_FILE="$CFG" "$BIN" 60 50 10 >"$OUT" 2>&1 &
app=$!
for i in $(seq 100); do grep -q 'iter 10 done' "$OUT" && break; sleep 0.05; done
echo "    tracing_rate = 1" >> "$CFG"    # a changed file, the same settings
kill -USR1 $app; wait $app; o=$(cat "$OUT"); rm -f "$OUT"
check "the file was read again"   "$(echo "$o"|grep -c 'reloading config')" "1"
check "exactly one switch: OpenMP stayed in MONITORING" "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

# The reload rules (T10 to T17): a file with the name and the time of the last
# one is ignored; a changed one ends the window, without its action, and begins
# the next one: the counts restart and the actions are armed.
start(){ OUT=$(mktemp /tmp/win_all_out.XXXXXX); env LD_PRELOAD="$PRE" PINSIGHT_CONFIG_FILE="$CFG" "$@" >"$OUT" 2>&1 & app=$!; }
at_iter(){ for i in $(seq 200); do grep -q "iter $1 done" "$OUT" && return; sleep 0.05; done; }
finish(){ wait $app; o=$(cat "$OUT"); rm -f "$OUT"; }
cycles(){ echo "$1" | sed -n 's/.*cycle \([0-9]*\) complete.*/\1/p' | tr '\n' ' '; }
# iterations from the begin of window 2 to the action
second(){ echo "$1" | sed -n '/tracing window 2 begins/,/OpenMP mode/p' | grep -c 'iter .* done'; }

echo "== T10: after the window, an unchanged file: nothing happens =="
cfg_count first; start "$BIN" 40 50 10
at_iter 10; kill -USR1 $app; finish
check "the reload is ignored"      "$(echo "$o"|grep -c 'nothing reloaded')" "1"
check "exactly one switch"         "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T11: after the window, a changed file: a second, full window =="
cfg_count first; start "$BIN" 40 50 10
at_iter 10; touch "$CFG"; kill -USR1 $app; finish
check "window 2 begins"            "$(echo "$o"|grep -c 'tracing window 2 begins')" "1"
check "the action is carried out again" "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "2"
n=$(second "$o")      # 2, or 3 if the signal cut the sleep of an iteration short
check "after 3 more traces, not at once ($n iterations before it)" "$((n == 2 || n == 3))" "1"

echo "== T12: during the window, a higher limit: a new window with a full count =="
cfg_count first; sed -i 's/max_num_traces = 3/max_num_traces = 20/' "$CFG"; start "$BIN" 50 50 10
at_iter 5; sed -i 's/max_num_traces = 20/max_num_traces = 30/' "$CFG"; kill -USR1 $app; finish
check "window 2 begins"            "$(echo "$o"|grep -c 'tracing window 2 begins')" "1"
n=$(second "$o"); check "its action comes after 30 traces ($n iterations before it)" "$((n == 29 || n == 30))" "1"
check "the window cut short had no action: one switch" "$(echo "$o"|grep -c 'OpenMP mode -> MONITORING')" "1"

echo "== T13: during the window, a limit below the count: the action still comes =="
cfg_count first; sed -i 's/max_num_traces = 3/max_num_traces = 20/' "$CFG"; start "$BIN" 40 50 10
at_iter 10; sed -i 's/max_num_traces = 20/max_num_traces = 5/' "$CFG"; kill -USR1 $app; finish
n=$(second "$o"); check "after 5 traces ($n iterations before it)" "$((n == 4 || n == 5))" "1"

SCRIPT=$(mktemp /tmp/win_all_script.XXXXXX)
cfg_cyclic(){ cat > "$CFG" <<EOF
[OpenMP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    max_num_traces = 3
    window_end_action = INTROSPECT:10:$SCRIPT:TRACING
EOF
}
echo "== T14: cyclic, the script ends every pause, the file is unchanged: the cycles go on =="
echo 'kill -USR1 $2' > "$SCRIPT"
cfg_cyclic; start "$BIN" 30 20 10; finish
check "cycles are numbered 1 to 8 and on" "$(cycles "$o"|cut -d' ' -f1-8)" "1 2 3 4 5 6 7 8"
check "no pause ran to its end"    "$(echo "$o"|grep -c 'INTROSPECT timeout')" "0"

echo "== T15: cyclic, the script changes the file in every pause =="
echo 'sed -i "s/max_num_traces = .*/max_num_traces = 6/" $3; kill -USR1 $2' > "$SCRIPT"
cfg_cyclic; start "$BIN" 30 20 10; finish
check "one signal a cycle: cycles are numbered 1 to 4 and on" "$(cycles "$o"|cut -d' ' -f1-4)" "1 2 3 4"
check "the file is read in the pause" \
  "$(echo "$o"|sed -n '/paused for/,/Application resumed/p'|grep -c 'config reloaded')" "$(echo "$o"|grep -c 'Application paused')"
n=$(echo "$o"|sed -n '/cycle 1 complete/,/Application paused/p'|grep -c 'iter .* done')
check "the second window has the new limit, 6 ($n iterations before its pause)" "$((n == 5 || n == 6))" "1"

echo "== T16: resume mode STANDBY, the script changes something else: it stays STANDBY =="
echo 'printf "[Knob]\n    threads = 4\n" >> $3; kill -USR1 $2' > "$SCRIPT"
cfg_cyclic; sed -i 's/:TRACING$/:STANDBY/' "$CFG"; start "$BIN" 40 20 10; finish
check "the program paused once"    "$(echo "$o"|grep -c 'Application paused')" "1"
check "the file was read"          "$(echo "$o"|grep -c 'config reloaded')" "1"
check "OpenMP is in STANDBY"       "$(echo "$o"|grep -c 'OpenMP mode -> STANDBY')" "1"
rm -f "$SCRIPT"

echo "== T17: started in STANDBY by the environment: touch and a signal begin the window =="
cfg_count first; start PINSIGHT_TRACE_OPENMP=STANDBY "$BIN" 40 50 10
at_iter 5; kill -USR1 $app; at_iter 10; touch "$CFG"; kill -USR1 $app; finish
check "the signal alone is ignored" "$(echo "$o"|grep -c 'nothing reloaded')" "1"
n=$(second "$o"); check "3 traces after the touched file ($n iterations before the action)" "$((n == 2 || n == 3))" "1"

rm -f "$CFG"
echo ""
if [ "$fails" = 0 ]; then echo "ALL PASS"; else echo "$fails CHECK(S) FAILED"; fi
[ "$fails" -eq 0 ] || exit 1
exit 0      # T1 to T6 and T9 to T17 always run their checks, so a check ran
