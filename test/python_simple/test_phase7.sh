#!/bin/bash
# test_phase7.sh — the sys.monitoring event mask follows the trace mode and
# the event switches; the domain switch is the master switch.
#
#   7.1 start in STANDBY: callbacks registered, mask empty, nothing recorded;
#       a reload to TRACING turns events on
#   7.2 pysysmon_c_func = off drops CALL; MONITORING keeps function events
#       only and writes no record; STANDBY and "both off" clear the mask
#   7.3 OFF tears down for good: a later reload cannot bring tracing back
#   7.4 a Lexgion section cannot turn on an event the domain has off
#
# Usage: ./test_phase7.sh [PINSIGHT_BUILD_DIR]
#   PINSIGHT_BUILD_DIR defaults to ../../build
set -e

BUILD=${1:-../../build}
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PINSIGHT="$BUILD/libpinsight.so"
PYTHONPATH_VAL="$BUILD"
PASS=0
FAIL=0

# ── Prerequisites: missing library 1, missing tool 77 (skipped) ──
[[ -e "$PINSIGHT" ]] || { echo "test_phase7: missing $PINSIGHT"; exit 1; }
command -v lttng >/dev/null || { echo "test_phase7: SKIPPED (no lttng)"; exit 77; }
command -v babeltrace2 >/dev/null || command -v babeltrace >/dev/null ||
    { echo "test_phase7: SKIPPED (no babeltrace2 or babeltrace for lttng view)"; exit 77; }
if ! command -v python3 >/dev/null || ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 12))'; then
    echo "test_phase7: SKIPPED (no python3 3.12 or newer)"; exit 77
fi
ls "$BUILD"/_pinsight_python*.so >/dev/null 2>&1 ||
    { echo "test_phase7: SKIPPED (no Python extension _pinsight_python in $BUILD)"; exit 77; }

SESSION="pinsight-phase7"
TRACE_DIR=$(mktemp -d /tmp/pinsight-phase7-XXXXXX)
trap 'lttng destroy "$SESSION" >/dev/null 2>&1 || true; rm -rf "$TRACE_DIR" || true' EXIT
CFG="$TRACE_DIR/config.txt"
ERR="$TRACE_DIR/stderr.txt"
OUT="$TRACE_DIR/stdout.txt"
TXT="$TRACE_DIR/trace.txt"

check() {
    local label="$1" actual="$2" expected="$3" op="${4:-eq}"
    local ok=0
    case "$op" in
        eq) [[ "$actual" == "$expected" ]] && ok=1 ;;
        gt) [[ "$actual" -gt "$expected" ]] && ok=1 ;;
    esac
    if [[ $ok -eq 1 ]]; then
        echo "[PASS] $label (got $actual)"; PASS=$((PASS + 1))
    else
        echo "[FAIL] $label (got $actual, expected $op $expected)"; FAIL=$((FAIL + 1))
    fi
}

session_start() {
    lttng destroy "$SESSION" >/dev/null 2>&1 || true
    rm -rf "$TRACE_DIR/trace"
    lttng create "$SESSION" --output="$TRACE_DIR/trace" >/dev/null
    lttng enable-channel -u ch -s "$SESSION" --subbuf-size=4M >/dev/null
    lttng enable-event -u -c ch -s "$SESSION" "pysysmon_pinsight_lttng_ust:*" >/dev/null
    lttng start "$SESSION" >/dev/null
}

session_stop() {   # leaves the text dump in $TXT
    lttng stop "$SESSION" >/dev/null 2>&1
    lttng view "$SESSION" > "$TXT" 2>/dev/null || true
    lttng destroy "$SESSION" >/dev/null 2>&1 || true
}

count() {          # count <record> <qualname>
    grep "ust:$1:" "$TXT" | grep -c "qualname = \"$2\"" || true
}
state() {          # state <step>: "<function-events> <CALL> <tool>"
    grep "^STATE $1 " "$OUT" | cut -d' ' -f3-
}

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 7.1–7.3: mode and event-switch changes by config reload ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = STANDBY
CFGEOF

session_start
set +e
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_modes.py" "$CFG" >"$OUT" 2>"$ERR"
RC=$?
set -e
session_stop
check "7.0 script exits 0" "$RC" 0

check "7.1a start in STANDBY: callbacks registered, mask empty" "$(state start)" "0 0 1"
check "7.1b nothing recorded in STANDBY at start" "$(count function_begin work_start)" 0
check "7.1c reload to TRACING: function events and CALL on" "$(state tracing)" "1 1 1"
check "7.1d functions recorded after the reload" "$(count function_begin work_tracing)" 5
check "7.1e C calls recorded after the reload" "$(count c_call_begin work_tracing)" 5

check "7.2a pysysmon_c_func = off drops CALL from the mask" "$(state noc)" "1 0 1"
check "7.2b functions still recorded" "$(count function_begin work_noc)" 5
check "7.2c no C-call records" "$(count c_call_begin work_noc)" 0
check "7.2d MONITORING: function events only" "$(state monitor)" "1 0 1"
check "7.2e MONITORING writes no record" "$(count function_begin work_monitor)" 0
check "7.2f STANDBY clears the mask" "$(state standby)" "0 0 1"
check "7.2g nothing recorded in STANDBY" "$(count function_begin work_standby)" 0
check "7.2h both event types off clears the mask" "$(state bothoff)" "0 0 1"
check "7.2i nothing recorded with both off" "$(count function_begin work_bothoff)" 0
check "7.2j back to TRACING" "$(state again)" "1 1 1"
check "7.2k functions recorded again" "$(count function_begin work_again)" 5
check "7.2l begin == end for the recorded steps" \
      "$(( $(count function_begin work_tracing) + $(count function_begin work_noc) + $(count function_begin work_again) ))" \
      "$(( $(count function_end work_tracing) + $(count function_end work_noc) + $(count function_end work_again) ))"

check "7.3a OFF frees the tool" "$(state off)" "0 0 0"
check "7.3b nothing recorded in OFF" "$(count function_begin work_off)" 0
check "7.3c OFF is permanent: a reload to TRACING has no effect" "$(state after)" "0 0 0"
check "7.3d nothing recorded after it" "$(count function_begin work_after)" 0

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 7.4: the domain switch is the master switch ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
    pysysmon_c_func = off
[Lexgion(Python:c_raiser)]
    pysysmon_c_func = on
CFGEOF

session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" 10 >/dev/null 2>"$ERR"
session_stop

check "7.4a warning: the Lexgion 'on' has no effect" \
      "$(grep -c "'pysysmon_c_func = on' in a Lexgion section has no effect" "$ERR" || true)" 1
check "7.4b no C-call record anywhere" "$(grep -c "ust:c_call_begin:" "$TXT" || true)" 0
check "7.4c function records are still written" "$(count function_begin c_raiser)" 0 gt

# Function records: the event stays in the mask (C-call records need the
# function callbacks), so here the rule is enforced by the run-time check.
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
    pysysmon_py_func = off
[Lexgion(Python:c_raiser)]
    pysysmon_py_func = on
CFGEOF

session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" 10 >/dev/null 2>"$ERR"
session_stop

check "7.4g warning for pysysmon_py_func = on in the Lexgion section" \
      "$(grep -c "'pysysmon_py_func = on' in a Lexgion section has no effect" "$ERR" || true)" 1
check "7.4h no function record anywhere (domain switch off)" \
      "$(grep -c "ust:function_begin:" "$TXT" || true)" 0
check "7.4i C-call records are still written" \
      "$(grep -c "ust:c_call_begin:" "$TXT" || true)" 0 gt

# The documented way to trace an event in one function only: allowed by the
# domain, off by default for regions, on for the one region.
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
[Lexgion(Python).default]
    pysysmon_c_func = off
[Lexgion(Python:c_raiser)]
    pysysmon_c_func = on
CFGEOF

session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" 10 >/dev/null 2>"$ERR"
session_stop

ALLC=$(grep -c "ust:c_call_begin:" "$TXT" || true)
INC=$(grep "ust:c_call_begin:" "$TXT" | grep -c 'caller_qualname = "c_raiser"' || true)
check "7.4d one-function-only pattern: C calls recorded" "$ALLC" 0 gt
check "7.4e ... and only in that function" "$ALLC" "$INC"
check "7.4f no master-switch warning for it" "$(grep -c "has no effect" "$ERR" || true)" 0

# ── Cleanup ──────────────────────────────────────────────────────────────
rm -rf "$TRACE_DIR"

echo ""
echo "=========================================="
echo "Phase 7 Results: $PASS passed, $FAIL failed"
echo "=========================================="
[[ $FAIL -eq 0 ]] || exit 1
[[ $PASS -gt 0 ]] || exit 77     # no check ran
exit 0
