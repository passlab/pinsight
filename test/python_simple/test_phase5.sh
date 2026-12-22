#!/bin/bash
# Phase 5 — Thread/Punit Filtering for Python tracing.
#
# Verifies that [Lexgion(Python:funcname)] : Python.thread(N)
# config entries restrict tracing to the specified thread IDs, that non-matching
# threads are suppressed, and that function_begin/end counts are paired.
#
# Thread-ID semantics: a thread's number is CPython's own id of the thread
# (PyThreadState_GetID), in the order the interpreter creates the threads:
#   Thread 1 = main Python thread
#   Threads 2-(NWORKERS+1) = worker threads, in the order they are started
#
# The Python domain starts in STANDBY mode inside libpinsight.so so that stdlib
# imports do not consume per-thread lexgion cache slots.  The launcher calls
# _pinsight_python.begin_tracing() after activate() to switch to TRACING
# before running the user script.  No special two-config workaround is needed.
#
# max_num_traces with several threads: the quota is counted per thread, and
# the first thread that uses it up switches the function off in the
# interpreter for every thread, until the events are restarted (a reload, a
# mode change, a window action, the first use-up of a config section's
# quota). So of T threads with quota M, one records exactly M, the others up
# to M each, and the total is between M and T*M; which, depends on how the
# threads interleave. The checks below are those bounds.
#
# Usage: ./test_phase5.sh [PINSIGHT_BUILD_DIR]
#   PINSIGHT_BUILD_DIR defaults to ../../build

set -euo pipefail

BUILD=${1:-../../build}
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PINSIGHT="$BUILD/libpinsight.so"
PYTHONPATH_VAL="$BUILD"
N=30          # iterations per function per thread
NWORKERS=4    # worker threads (IDs 1-4)
PASS=0
FAIL=0

run_cmd() {
    LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
        python3 -m pinsight "$@" 2>/dev/null
}

# ── LTTng session helpers ──────────────────────────────────────────────────
SESSION="pinsight-phase5"
trap 'lttng destroy "$SESSION" >/dev/null 2>&1 || true' EXIT

session_start() {
    lttng destroy "$SESSION" 2>/dev/null || true
    lttng create "$SESSION" --output="/tmp/pinsight-phase5-trace" >/dev/null
    lttng enable-event -s "$SESSION" --userspace "pysysmon_pinsight_lttng_ust:*" >/dev/null
    lttng start "$SESSION" >/dev/null
}

count_begin() {
    local qualname="$1"
    lttng view "$SESSION" 2>/dev/null \
        | grep "function_begin" \
        | grep -c "qualname = \"${qualname}\"" || true
}

count_end() {
    local qualname="$1"
    lttng view "$SESSION" 2>/dev/null \
        | grep "function_end" \
        | grep -c "qualname = \"${qualname}\"" || true
}

# Count function_begin events for qualname on a specific python_thread_id
count_begin_thread() {
    local qualname="$1"
    local tid="$2"
    lttng view "$SESSION" 2>/dev/null \
        | grep "function_begin" \
        | grep "qualname = \"${qualname}\"" \
        | grep -c "python_thread_id = ${tid}" || true
}

session_stop() {
    lttng stop "$SESSION" >/dev/null 2>&1
}

session_destroy() {
    lttng destroy "$SESSION" >/dev/null 2>&1 || true
    rm -rf /tmp/pinsight-phase5-trace
}

check() {
    local label="$1" result="$2" expected="$3" op="${4:-eq}"
    case "$op" in
      eq)
        if [[ "$result" -eq "$expected" ]]; then
            echo "[PASS] $label: got $result (expected $expected)"
            PASS=$(( PASS + 1 ))
        else
            echo "[FAIL] $label: got $result (expected $expected)"
            FAIL=$(( FAIL + 1 ))
        fi
        ;;
      range)
        local lo="${expected%%:*}" hi="${expected##*:}"
        if [[ "$result" -ge "$lo" && "$result" -le "$hi" ]]; then
            echo "[PASS] $label: got $result (expected ${lo}-${hi})"
            PASS=$(( PASS + 1 ))
        else
            echo "[FAIL] $label: got $result (expected ${lo}-${hi})"
            FAIL=$(( FAIL + 1 ))
        fi
        ;;
    esac
}

cd "$SCRIPT_DIR"

# ── Prerequisites (after the cd: a relative build directory is taken from
# here, as by the runs below); missing library 1, missing tool 77 (skipped) ──
[[ -e "$PINSIGHT" ]] || { echo "test_phase5: missing $PINSIGHT"; exit 1; }
command -v lttng >/dev/null || { echo "test_phase5: SKIPPED (no lttng)"; exit 77; }
command -v babeltrace2 >/dev/null || command -v babeltrace >/dev/null ||
    { echo "test_phase5: SKIPPED (no babeltrace2 or babeltrace for lttng view)"; exit 77; }
if ! command -v python3 >/dev/null || ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 12))'; then
    echo "test_phase5: SKIPPED (no python3 3.12 or newer)"; exit 77
fi
ls "$BUILD"/_pinsight_python*.so >/dev/null 2>&1 ||
    { echo "test_phase5: SKIPPED (no Python extension _pinsight_python in $BUILD)"; exit 77; }

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 5.1: Thread filter — only threads 2-3 trace worker ====="
echo ""
# ═══════════════════════════════════════════════════════════════════════════
# 4 worker threads (IDs 2-5).  Filter to threads 2 and 3, max=8 each.
# Expected worker traces: 8 on one of the two threads, up to 8 on the other.
# Threads 3 and 4 are excluded by the punit filter.
# main_work (thread 1) has its own named config with thread 1 filter (max=5).

cat > /tmp/pinsight_trace_config.txt <<'EOF'
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(2-3)
    max_num_traces = 8

[Lexgion(Python:main_work)] : Python.thread(1)
    max_num_traces = 5
EOF

session_start
PINSIGHT_CONFIG_FILE=/tmp/pinsight_trace_config.txt \
    run_cmd "$SCRIPT_DIR/test_thread_filter.py" $N $NWORKERS
session_stop
WORKER=$(count_begin "worker")
MAINWORK=$(count_begin "main_work")
THREAD1=$(count_begin_thread "worker" 2)
THREAD2=$(count_begin_thread "worker" 3)
THREAD3=$(count_begin_thread "worker" 4)
THREAD4=$(count_begin_thread "worker" 5)
session_destroy

check "5.1a worker total traces (threads 2-3, max=8 each)" "$WORKER" 8:16 range
check "5.1b thread 2 traced (at most 8)" "$THREAD1" 0:8 range
check "5.1c thread 3 traced (at most 8)" "$THREAD2" 0:8 range
check "5.1g one of the two threads used up the quota" "$(( THREAD1 > THREAD2 ? THREAD1 : THREAD2 ))" 8 eq
check "5.1d thread 4 suppressed (punit filter)" "$THREAD3" 0 eq
check "5.1e thread 5 suppressed (punit filter)" "$THREAD4" 0 eq
check "5.1f main_work traced on thread 1 (max=5)" "$MAINWORK" 5 eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 5.2: Thread filter — threads 4-5 only ====="
echo ""
# ═══════════════════════════════════════════════════════════════════════════
# Filter worker to threads 4-5.  max=6 per thread: 6 to 12 in total.
# Threads 1-2 are excluded.

cat > /tmp/pinsight_trace_config.txt <<'EOF'
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(4-5)
    max_num_traces = 6
EOF

session_start
PINSIGHT_CONFIG_FILE=/tmp/pinsight_trace_config.txt \
    run_cmd "$SCRIPT_DIR/test_thread_filter.py" $N $NWORKERS
session_stop
WORKER=$(count_begin "worker")
THREAD1=$(count_begin_thread "worker" 2)
THREAD2=$(count_begin_thread "worker" 3)
THREAD3=$(count_begin_thread "worker" 4)
THREAD4=$(count_begin_thread "worker" 5)
session_destroy

check "5.2a worker total traces (threads 4-5, max=6 each)" "$WORKER" 6:12 range
check "5.2b thread 2 suppressed" "$THREAD1" 0 eq
check "5.2c thread 3 suppressed" "$THREAD2" 0 eq
check "5.2d thread 4 traced (at most 6)" "$THREAD3" 0:6 range
check "5.2e thread 5 traced (at most 6)" "$THREAD4" 0:6 range
check "5.2f one of the two threads used up the quota" "$(( THREAD3 > THREAD4 ? THREAD3 : THREAD4 ))" 6 eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 5.3: function_begin / function_end pairing with thread filter ====="
echo ""
# ═══════════════════════════════════════════════════════════════════════════
# Threads 1-2 trace worker with max=9.  Verify begin==end (paired).

cat > /tmp/pinsight_trace_config.txt <<'EOF'
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(2-3)
    max_num_traces = 9
EOF

session_start
PINSIGHT_CONFIG_FILE=/tmp/pinsight_trace_config.txt \
    run_cmd "$SCRIPT_DIR/test_thread_filter.py" $N $NWORKERS
session_stop
BEGIN=$(count_begin "worker")
END=$(count_end "worker")
session_destroy

check "5.3a worker function_begin count (9 to 9*2)" "$BEGIN" 9:18 range
check "5.3b worker function_end count matches begin (pairing)" "$END" "$BEGIN" eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 5.4: Domain default fallback alongside thread filter ====="
echo ""
# ═══════════════════════════════════════════════════════════════════════════
# worker on threads 2-3: named + thread filter (max=7 each → 14 total).
# main_work on thread 1: named config, thread filter to thread 1 (max=5).
# Lexgion.default max=0 → worker on threads 4-5 suppressed.

cat > /tmp/pinsight_trace_config.txt <<'EOF'
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(2-3)
    max_num_traces = 7

[Lexgion(Python:main_work)] : Python.thread(1)
    max_num_traces = 5
EOF

session_start
PINSIGHT_CONFIG_FILE=/tmp/pinsight_trace_config.txt \
    run_cmd "$SCRIPT_DIR/test_thread_filter.py" $N $NWORKERS
session_stop
WORKER=$(count_begin "worker")
MAINWORK=$(count_begin "main_work")
session_destroy

check "5.4a worker named+thread filter (max=7 each, threads 2-3)" "$WORKER" 7:14 range
check "5.4b main_work thread-filtered to thread 1 (max=5)" "$MAINWORK" 5 eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 5.5: All workers traced when thread range covers all ====="
echo ""
# ═══════════════════════════════════════════════════════════════════════════
# Thread filter Python.thread(2-5) covers all 4 worker threads.
# max=5 → each worker thread traces 5 → total 20.

cat > /tmp/pinsight_trace_config.txt <<'EOF'
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(2-5)
    max_num_traces = 5
EOF

session_start
PINSIGHT_CONFIG_FILE=/tmp/pinsight_trace_config.txt \
    run_cmd "$SCRIPT_DIR/test_thread_filter.py" $N $NWORKERS
session_stop
WORKER=$(count_begin "worker")
session_destroy

check "5.5 worker all 4 threads (2-5), max=5 each" "$WORKER" 5:20 range

# ── Cleanup ──────────────────────────────────────────────────────────────
rm -f /tmp/pinsight_trace_config.txt

echo ""
echo "=========================================="
echo "Phase 5 Results: $PASS passed, $FAIL failed"
echo "=========================================="
[[ $FAIL -eq 0 ]] || exit 1
[[ $PASS -gt 0 ]] || exit 77     # no check ran
exit 0
