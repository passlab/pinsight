#!/bin/bash
# test_phase6.sh — begin/end balance, import suppression, re-activation
#
# Verifies that
#   6.1 every function_begin has a function_end and every c_call_begin has a
#       c_call_end when frames end by exception (PY_UNWIND), generators and
#       coroutines suspend/resume (PY_YIELD/PY_RESUME/PY_THROW) and C calls
#       raise (C_RAISE);
#   6.2 activity during a module import is not traced by default, and no
#       lexgion table/stack overflow warning is printed;
#   6.3 trace_during_import = on traces import activity again;
#   6.4 activate()/deactivate() can be called repeatedly.
#
# Usage: ./test_phase6.sh [PINSIGHT_BUILD_DIR]
#   PINSIGHT_BUILD_DIR defaults to ../../build

set -euo pipefail

BUILD=${1:-../../build}
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PINSIGHT="$BUILD/libpinsight.so"
PYTHONPATH_VAL="$BUILD"
N=10
PASS=0
FAIL=0

# ── Prerequisites: missing library 1, missing tool 77 (skipped) ──
[[ -e "$PINSIGHT" ]] || { echo "test_phase6: missing $PINSIGHT"; exit 1; }
command -v lttng >/dev/null || { echo "test_phase6: SKIPPED (no lttng)"; exit 77; }
command -v babeltrace2 >/dev/null || command -v babeltrace >/dev/null ||
    { echo "test_phase6: SKIPPED (no babeltrace2 or babeltrace for lttng view)"; exit 77; }
if ! command -v python3 >/dev/null || ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 12))'; then
    echo "test_phase6: SKIPPED (no python3 3.12 or newer)"; exit 77
fi
ls "$BUILD"/_pinsight_python*.so >/dev/null 2>&1 ||
    { echo "test_phase6: SKIPPED (no Python extension _pinsight_python in $BUILD)"; exit 77; }

SESSION="pinsight-phase6"
TRACE_DIR=$(mktemp -d /tmp/pinsight-phase6-XXXXXX)
trap 'lttng destroy "$SESSION" >/dev/null 2>&1 || true; rm -rf "$TRACE_DIR" || true' EXIT
CFG="$TRACE_DIR/config.txt"
ERR="$TRACE_DIR/stderr.txt"
TXT="$TRACE_DIR/trace.txt"

check() {
    local label="$1" actual="$2" expected="$3" op="${4:-eq}"
    local ok=0
    case "$op" in
        eq) [[ "$actual" -eq "$expected" ]] && ok=1 ;;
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

count() {          # count <record> [qualname]
    if [[ $# -ge 2 ]]; then
        grep "ust:$1:" "$TXT" | grep -c "qualname = \"$2\"" || true
    else
        grep -c "ust:$1:" "$TXT" || true
    fi
}

both() {           # both <label> <qualname> <expected>: begin and end counts
    check "$1 function_begin" "$(count function_begin "$2")" "$3" eq
    check "$1 function_end"   "$(count function_end "$2")"   "$3" eq
}

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.1: begin/end balance (exceptions, generators, C raise) ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
CFGEOF

session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" $N >/dev/null 2>"$ERR"
session_stop

both "6.1a raiser (exits by exception, 4 per call)" "raiser" $((4 * N))
both "6.1b catcher" "catcher" $N
both "6.1c gen (one interval per activation, 10 per call)" "gen" $((10 * N))
both "6.1d coro" "coro" $N
FB=$(count function_begin); FE=$(count function_end)
CB=$(count c_call_begin);   CE=$(count c_call_end)
check "6.1e all function_begin == function_end" "$FB" "$FE" eq
check "6.1f all c_call_begin == c_call_end (C calls that raise included)" "$CB" "$CE" eq
LEN_B=$(grep "ust:c_call_begin:" "$TXT" | grep 'caller_qualname = "c_raiser"' | grep -c 'callee_name = "len"' || true)
LEN_E=$(grep "ust:c_call_end:" "$TXT" | grep 'caller_qualname = "c_raiser"' | grep -c 'callee_name = "len"' || true)
check "6.1g len() c_call_begin in c_raiser (4 per call, 2 raise)" "$LEN_B" $((4 * N)) eq
check "6.1h len() c_call_end in c_raiser" "$LEN_E" $((4 * N)) eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.2: import activity is not traced by default ====="
echo ""
# Same trace as 6.1.
IMP=$(count function_begin "_find_and_load")
MOD=$(count function_begin "<module>")
OVF=$(grep -c "lexgion stack overflow\|max number of lexgions" "$ERR" || true)
check "6.2a no _find_and_load frames in the trace" "$IMP" 0 eq
check "6.2e only the script's own <module> body is traced" "$MOD" 1 eq
check "6.2b no lexgion table/stack overflow warning" "$OVF" 0 eq
both "6.2c late_import itself is traced" "late_import" 1
check "6.2d code called after the import is traced (json dumps)" \
      "$(count function_begin "dumps")" 1 eq
DEFAULT_FB=$FB

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.3: trace_during_import = on traces import activity ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
    trace_during_import = on
CFGEOF

session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" $N >/dev/null 2>"$ERR"
session_stop

IMP=$(count function_begin "_find_and_load")
check "6.3a _find_and_load frames are traced" "$IMP" 0 gt
check "6.3c imported modules' <module> bodies are traced" "$(count function_begin "<module>")" 1 gt
check "6.3b more function records than the default run" "$(count function_begin)" "$DEFAULT_FB" gt

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.4: repeated activate()/deactivate() ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
CFGEOF

session_start
set +e
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 "$SCRIPT_DIR/test_reactivate.py" >/dev/null 2>"$ERR"
RC=$?
set -e
session_stop

check "6.4a script exits 0 (second deactivate() does not raise)" "$RC" 0 eq
both "6.4b work traced in both active windows only" "work" 2

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.5: call chains deeper than the lexgion stack, recursion ====="
echo ""
# depth 600 > MAX_LEXGION_STACK_DEPTH (256): frames past the stack are not
# pushed but still get function records; C calls there are not recorded.
D=600
session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_deep.py" $D >/dev/null 2>"$ERR"
session_stop

both "6.5a rec: every frame, past the stack too" "rec" $((D + 1 + 4))
both "6.5b chain_a" "chain_a" $((D / 2 + 1))
both "6.5c chain_b" "chain_b" $((D / 2 + 1))
CB=$(count c_call_begin); CE=$(count c_call_end)
check "6.5d C-call records are paired" "$CB" "$CE" eq
check "6.5e C calls are recorded again after the deep chain" \
      "$(grep "ust:c_call_begin:" "$TXT" | tail -4 | grep -c 'callee_name = "len"' || true)" 4 eq
check "6.5f one warning about the call depth" \
      "$(grep -c "call depth exceeds the lexgion stack" "$ERR" || true)" 1 eq
# for 6.6: launcher frames, from this default-config run
RUNPATH=$(count function_begin "run_path")
RUNCODE=$(count function_begin "_run_code")
FIRSTMOD=$(grep "ust:function_begin:" "$TXT" | head -1 | grep -c 'qualname = "<module>"' || true)

# Recursion with a tracing rate: the decision is per execution, so every
# traced begin has its end (was unbalanced when kept per function).
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
[Lexgion(Python).default]
    tracing_rate = 3
CFGEOF
for D in 6 600; do
    session_start
    PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
        python3 -m pinsight "$SCRIPT_DIR/test_deep.py" $D >/dev/null 2>"$ERR"
    session_stop
    for f in rec chain_a chain_b; do
        check "6.5g depth $D, tracing_rate 3: $f begin == end" \
              "$(count function_begin $f)" "$(count function_end $f)" eq
    done
    check "6.5h depth $D, tracing_rate 3: rec is rate limited" \
          "$((D + 5))" "$(count function_begin rec)" gt
done

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.6: the launcher's own frames are not traced ====="
echo ""
# From the default-config run of 6.5. The launcher compiles and exec()s the
# script itself instead of calling runpy.run_path().
check "6.6a no runpy frames (run_path)" "$RUNPATH" 0 eq
check "6.6b no runpy frames (_run_code)" "$RUNCODE" 0 eq
check "6.6c the first function record is the script's <module>" "$FIRSTMOD" 1 eq

# ═══════════════════════════════════════════════════════════════════════════
echo ""
echo "===== Phase 6.7: the kind field of begin/end records ====="
echo ""
cat > "$CFG" <<'CFGEOF'
[Python.tracing]
    trace_mode = TRACING
[Lexgion(Python:use_gen)]
    trace_during_import = on
CFGEOF
session_start
PINSIGHT_CONFIG_FILE="$CFG" LD_PRELOAD="$PINSIGHT" PYTHONPATH="$PYTHONPATH_VAL" \
    python3 -m pinsight "$SCRIPT_DIR/test_balance.py" $N >/dev/null 2>"$ERR"
session_stop

kind() {           # kind <record> <qualname> <kind>: records of that kind
    grep "ust:$1:" "$TXT" | grep "qualname = \"$2\"" | grep -c "kind = ( \"$3\"" || true
}
check "6.7a every raiser begin is a call (start)"     "$(kind function_begin raiser start)"   "$(count function_begin raiser)" eq
check "6.7b every raiser end is by an exception"      "$(kind function_end raiser exception)" "$(count function_end raiser)" eq
check "6.7c catcher ends by a normal return"          "$(kind function_end catcher return)"   "$N" eq
check "6.7d gen: starts as a call"                    "$(kind function_begin gen start)"      0 gt
check "6.7e gen: resumed after a yield"               "$(kind function_begin gen resume)"     0 gt
check "6.7f gen: suspends by yield"                   "$(kind function_end gen yield)"        0 gt
check "6.7g gen: starts + resumes == yields + returns" \
      "$(( $(kind function_begin gen start) + $(kind function_begin gen resume) + $(kind function_begin gen throw) ))" \
      "$(count function_end gen)" eq
check "6.7h a generator resumed by throw()"           "$(grep "ust:function_begin:" "$TXT" | grep -c 'kind = ( "throw"' || true)" 0 gt
check "6.7i a C call that raises ends with kind exception" \
      "$(grep "ust:c_call_end:" "$TXT" | grep 'callee_name = "len"' | grep -c 'kind = ( "exception"' || true)" 0 gt

echo ""
echo "===== Phase 6.8: trace_during_import is a domain setting only ====="
echo ""
# Same run as 6.7: the key was written in a Lexgion section.
check "6.8a unrecognized-key warning in a Lexgion section" \
      "$(grep -c "unrecognized key 'trace_during_import' in a Lexgion" "$ERR" || true)" 1 eq
check "6.8b import activity stays untraced" "$(count function_begin "_find_and_load")" 0 eq

# ── Cleanup ──────────────────────────────────────────────────────────────
rm -rf "$TRACE_DIR"

echo ""
echo "=========================================="
echo "Phase 6 Results: $PASS passed, $FAIL failed"
echo "=========================================="
[[ $FAIL -eq 0 ]] || exit 1
[[ $PASS -gt 0 ]] || exit 77     # no check ran
exit 0
