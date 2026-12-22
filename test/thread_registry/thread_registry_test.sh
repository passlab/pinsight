#!/bin/bash
# Test of the thread registry (src/pinsight_thread.c) on its own.
#
# registry_test.c is compiled together with src/pinsight_thread.c only: no
# LTTng session, no domain, no libpinsight.so. It checks that a thread's
# object carries its OS thread id, concurrent registration (6 threads, then 8
# waves of 32), binding, thread exit (exit hook, emptied arrays, another
# library's exit function, a call after the exit work), that the object of an
# exited thread is taken over by a later thread, that all live threads are on
# the list, and fork.
#
# Builds:
#   G1  default
#   G2  the thread-local pointer in the initial-exec model
#   G3  the address and undefined-behaviour sanitizers
#   G4  the thread sanitizer
# G3 and G4 are skipped if the compiler cannot build them.
#
# Usage: ./thread_registry_test.sh
#   env: CC (default gcc), PINSIGHT_BUILD (a configured build directory, for
#        src/pinsight_config.h; default <repo>/build), REPEAT (default 50)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
CC=${CC:-gcc}
BUILD=${PINSIGHT_BUILD:-$ROOT/build}
REPEAT=${REPEAT:-50}
[ -e "$BUILD/src/pinsight_config.h" ] || { echo "missing $BUILD/src/pinsight_config.h (set PINSIGHT_BUILD to a configured build directory)"; exit 1; }
command -v "${CC%% *}" >/dev/null || { echo "thread_registry test: SKIPPED (no compiler $CC)"; exit 77; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
SRC="$HERE/registry_test.c $ROOT/src/pinsight_thread.c"
INC="-I$ROOT/src -I$BUILD/src"
PASS=0; FAIL=0; SKIP=0
pass() { echo "  [PASS] $1"; PASS=$((PASS+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }

# $1 = name, $2 = how often to run, $3 = command prefix, rest = compiler flags
check() {
  local name=$1 times=$2 prefix=$3; shift 3
  if ! $CC -std=gnu11 -g -Wall -Wextra $INC "$@" $SRC -o "$W/t" -lpthread 2>"$W/cc.err"; then
    case " $* " in *" -fsanitize="*) skip "$name: $CC cannot build it"; return;; esac
    fail "$name: compile failed"; sed 's/^/      /' "$W/cc.err" | head -20; return
  fi
  if [ -s "$W/cc.err" ]; then fail "$name: compiler warnings"; sed 's/^/      /' "$W/cc.err" | head -20; return; fi
  local i
  for i in $(seq 1 "$times"); do
    if ! $prefix "$W/t" >"$W/out" 2>"$W/err"; then
      fail "$name: run $i of $times"
      grep -v "PInsight WARNING" "$W/out" "$W/err" | sed 's/^/      /' | head -30
      return
    fi
  done
  pass "$name: $(tail -1 "$W/out"), $times run(s)"
}

echo "== G1: default =="
check "default" "$REPEAT" "" -O2
echo "== G2: initial-exec thread-local pointer =="
check "initial-exec" "$REPEAT" "" -O2 -DPINSIGHT_THREAD_TLS_INITIAL_EXEC
echo "== G3: address and undefined-behaviour sanitizers =="
check "sanitizers" 5 "" -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
echo "== G4: thread sanitizer =="
# setarch -R: the thread sanitizer does not start with this kernel's address
# randomisation. halt_on_error: a reported race fails the run.
export TSAN_OPTIONS="halt_on_error=1 die_after_fork=0"
check "thread sanitizer" 5 "setarch -R" -O1 -fsanitize=thread

echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
