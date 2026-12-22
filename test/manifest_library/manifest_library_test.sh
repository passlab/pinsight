#!/bin/bash
# The library list of the manifest: every burst has one manifest_library
# record per loaded object (the executable, the shared libraries, the vDSO),
# with the address range, the load base and the build-id, so that a reader
# can turn an address of a record into a file and an address in that file.
# `[Manifest] libraries = off` leaves the list out.
# (design: pinsight-eval/docs/design/s2_cct_impl_plan.md, section 3.9, D91;
# user guide: doc/user/manifest.md)
#
#   L1  C: every burst has the list; the executable is its first object,
#       with the build-id of the file; the address of main minus the base is
#       main's address in the file (nm); an address of libc is found in libc;
#       libpinsight.so is listed; no two objects overlap
#   L2  C: a library loaded while the program runs is in the bursts after
#       the load and not in those before it nor in those after it was
#       unloaded; its function's address minus the base is the function's
#       address in the file; asked for at the time of the last burst before
#       the load, the address is found in the first burst after
#   L3  libraries = off: no library record, the rest of the burst is there;
#       a value that is not on or off: a warning, and the list is written
#   L4  libraries = off at the start, a reload sets it to on: lists from the
#       reload on
#   L5  Python: the extension module of PInsight and a module imported while
#       the program runs are listed, the second only after its import
#
# Usage: ./manifest_library_test.sh [L1 L3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        PYTHON        default python3 (3.12 or newer, for L5)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
PYTHON=${PYTHON:-python3}
BT=$(command -v babeltrace2 || command -v babeltrace)
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null || { echo "manifest_library test: SKIPPED (no lttng)"; exit 77; }
[ -n "$BT" ] || { echo "manifest_library test: SKIPPED (no babeltrace2 or babeltrace)"; exit 77; }
command -v python3 >/dev/null || { echo "manifest_library test: SKIPPED (no python3, which reads the trace)"; exit 77; }
S=mlibtest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-L1 L2 L3 L4 L5}
PASS=0; FAIL=0; SKIP=0
MAN=pinsight_manifest_lttng_ust

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
like() { if [[ "$2" =~ $3 ]]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected to match $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL+1)); }
session() {
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=4M >/dev/null || return 1
  lttng enable-event -u -c ch -s $S '*pinsight*:*' >/dev/null; lttng start $S >/dev/null
}
finish() { lttng destroy $S >/dev/null; "$BT" "$W/tr" 2>/dev/null > "$W/t.txt"; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
count() { grep -c " $MAN:$1: " "$W/t.txt"; }
st() { python3 "$HERE/ml_stats.py" "$W/t.txt" "$@"; }
run() { timeout -k 2 60 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$@" >"$W/out" 2>"$W/err"; RC=$?; }
addr() { sed -n "s/^$1 //p" "$W/out"; }                       # an address the program printed
sym() { nm "$2" | awk -v s="$1" '$3 == s { sub(/^0+/, "", $1); print $1 }'; }   # a symbol's address in a file, hex
handles_usr1() { local i m; for i in $(seq 200); do
    m=$(sed -n 's/^SigCgt:[[:space:]]*//p' "/proc/$1/status" 2>/dev/null) || return 1
    [ -n "$m" ] && [ $(( 0x$m & 0x200 )) -ne 0 ] && return 0; sleep 0.05
  done; return 1; }
have_python() { command -v "$PYTHON" >/dev/null && ls "$(dirname "$PINSIGHT_LIB")"/_pinsight_python*.so >/dev/null 2>&1 &&
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))'; }
build() {
  [ -e "$W/ml_prog" ] && [ -e "$W/libml_late.so" ] && return 0
  cc -O1 -g -o "$W/ml_prog" "$HERE/ml_prog.c" -ldl && cc -O1 -g -shared -fPIC -o "$W/libml_late.so" "$HERE/ml_late.c"
}
ON='[Manifest]'; MPI='[MPI.tracing]'   # a domain that is not OFF: the periodic burst runs

for C in $CASES; do
case $C in
L1)
  echo "== L1: the list of a C program =="
  command -v cc >/dev/null || { skip "no cc"; continue; }
  build || { fail "compile of ml_prog.c or ml_late.c failed"; continue; }
  cfg "$ON" '    interval = 1' "$MPI" '    trace_mode = TRACING'; session
  run "$W/ml_prog" 2.5; finish
  ok "program ended" "$RC" 0
  atleast "bursts" "$(count manifest_process)" 3
  ok "bursts with a library list" "$(st bursts)" "$(count manifest_process)"
  ok "first object of the first burst" "$(st first)" "$(readlink -f "$W/ml_prog")"
  ok "its build-id is the file's" "$(st first_build_id)" "$(readelf -n "$W/ml_prog" | sed -n 's/.*Build ID: //p')"
  ok "and the manifest's host.exe_build_id" "$(st first_build_id)" "$(grep " $MAN:manifest_kv: " "$W/t.txt" | sed -n 's/.*key = "host.exe_build_id", value = "\([0-9a-f]*\)".*/\1/p' | head -1)"
  ok "main: file and address in the file" "$(st offset "$(addr main)")" "ml_prog $(sym main "$W/ml_prog")"
  like "an address of libc is found in libc" "$(st offset "$(addr getpid)")" '^libc\.so'
  like "libpinsight.so is listed in every burst" "$(st has libpinsight)" '^1+$'
  ok "objects of a burst that overlap" "$(st overlap)" 0
  ok "objects without a range or a path" "$(st empty)" 0
  ;;
L2)
  echo "== L2: a library loaded and unloaded while the program runs =="
  command -v cc >/dev/null || { skip "no cc"; continue; }
  build || { fail "compile of ml_prog.c or ml_late.c failed"; continue; }
  cfg "$ON" '    interval = 1' "$MPI" '    trace_mode = TRACING'; session
  run "$W/ml_prog" 2.5 "$W/libml_late.so"; finish
  ok "program ended" "$RC" 0
  like "listed after the load, not before, not after the unload" "$(st has libml_late)" '^0+1+0+$'
  ok "its function: file and address in the file" "$(st offset "$(addr late)")" "libml_late.so $(sym ml_late_fn "$W/libml_late.so")"
  ok "asked for at the last burst before the load: found in the first after" "$(st before "$(addr late)" libml_late)" 1
  ok "objects of a burst that overlap" "$(st overlap)" 0
  ;;
L3)
  echo "== L3: libraries = off =="
  command -v cc >/dev/null || { skip "no cc"; continue; }
  build || { fail "compile of ml_prog.c or ml_late.c failed"; continue; }
  cfg "$ON" '    interval = 1' '    libraries = off' "$MPI" '    trace_mode = TRACING'; session
  run "$W/ml_prog" 2.5; finish
  ok "program ended" "$RC" 0
  ok "library records" "$(count manifest_library)" 0
  atleast "bursts" "$(count manifest_process)" 3
  atleast "the other facts of a burst" "$(count manifest_kv)" 10
  cfg "$ON" '    interval = 1' '    libraries = sometimes' "$MPI" '    trace_mode = TRACING'; session
  run "$W/ml_prog" 1.2; finish
  ok "a value that is not on or off: one warning" "$(grep -c "of 'libraries' in \[Manifest\] is not on/off" "$W/err")" 1
  atleast "and the list is written" "$(st bursts)" 2
  ;;
L4)
  echo "== L4: a reload turns the list on =="
  command -v cc >/dev/null || { skip "no cc"; continue; }
  build || { fail "compile of ml_prog.c or ml_late.c failed"; continue; }
  cfg "$ON" '    interval = 1' '    libraries = off' "$MPI" '    trace_mode = TRACING'; session
  PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" "$W/ml_prog" 4.5 >"$W/out" 2>"$W/err" & P=$!
  handles_usr1 $P; sleep 2.2
  cfg "$ON" '    interval = 1' '    libraries = on' "$MPI" '    trace_mode = TRACING'
  kill -USR1 $P; wait $P; RC=$?; finish
  ok "program ended" "$RC" 0
  NB=$(count manifest_process); NL=$(st bursts)
  atleast "bursts with a list (those from the reload on)" "$NL" 2
  atleast "bursts without one (those before the reload)" "$((NB - NL))" 2
  ok "the first burst has no list (1 = yes)" "$(grep " $MAN:manifest_library: " "$W/t.txt" | grep -c ' seq = 0,' | awk '{print ($1 == 0)}')" 1
  ;;
L5)
  echo "== L5: Python, a module imported while the program runs =="
  have_python || { skip "no Python 3.12+ or no extension"; continue; }
  cfg "$ON" '    interval = 1' '[Python.tracing]' '    trace_mode = MONITORING'; session
  timeout -k 2 60 env PINSIGHT_CONFIG_FILE="$W/cfg" LD_PRELOAD="$PINSIGHT_LIB" PYTHONPATH="$(dirname "$PINSIGHT_LIB")" \
    "$PYTHON" -W ignore::DeprecationWarning -m pinsight "$HERE/ml_late.py" 2.5 >"$W/out" 2>"$W/err"; RC=$?; finish
  ok "program ended" "$RC" 0
  ok "program output" "$(grep -c '^decimal 2$' "$W/out")" 1
  like "PInsight's extension module is listed once it is loaded" "$(st has _pinsight_python)" '^0*1+$'
  like "the interpreter's library or executable is listed in every burst" "$(st has python)" '^1+$'
  like "the module imported later: listed after its import only" "$(st has _decimal)" '^0+1+$'
  ok "objects of a burst that overlap" "$(st overlap)" 0
  ;;
*) echo "unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
