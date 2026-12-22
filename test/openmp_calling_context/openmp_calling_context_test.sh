#!/bin/bash
# The calling context of OpenMP records: the field calling_context of a
# record is the id of a node, and the path the cct_node records give for it
# is where the program was (src/ompt_callback.c, "THE CALLING CONTEXT OF AN
# OPENMP RECORD"; the key calling_context of the configuration).
#
# occ_prog.c, `basic 5`: setup() has a region with an orphaned loop in
# fill(), a masked construct and a barrier; relax() has one `parallel for`
# region, reached 5 times through precondition() and 15 times through
# solve(). Every region has 3 threads.
#
#   O1  calling_context = on for the domain: the region in relax() has two
#       paths, 5 and 15 instances; a region's end, its implicit tasks and its
#       join barrier carry the region's node on every thread; a loop's path
#       ends in the outlined function, or in fill() for the orphaned one,
#       and leads to main on every thread: on a worker it is the region's
#       path, then the worker's own frames; an end record has its begin
#       record's node; the four records of a barrier have one node; the
#       records of a thread and of its initial region have none; a thread
#       writes a node once and before the first record that uses it, and two
#       threads that write the same node write the same; a region begun again
#       from the same place takes no walk
#   O2  no key: every record has 0, no cct_node record
#   O3  off for the domain, on for one region (by its address), and the
#       reverse; on for the program ([Tracing.default])
#   O4  a session that does not record cct_node: every record has 0
#   O5  a reload turns it on while the program runs
#   O6  a region nested in itself through the runtime, 6 deep, 20 times: the
#       path of the region at depth k has k frames of the function, and so
#       has the path of the loop in it, on the thread that began the region
#       and on its worker
#   O7  the same program at 40 levels: every record has its path
#   O8  a trace read from a later manifest burst on, of a program whose
#       outer region was begun long before by a thread that writes nothing
#       since: every record has its path, to main (a worker writes the nodes
#       of the region's path itself)
#   O9  the thread that began the regions has exited, a manifest burst has
#       passed, and its workers work for another thread: every record has
#       its path (a worker keeps nothing of the thread that is gone); run
#       with freed memory overwritten (MALLOC_PERTURB_)
#
# Usage: ./openmp_calling_context_test.sh [O1 O3 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        CLANG         C compiler with OpenMP that uses libomp (default clang)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB (build with PINSIGHT_OPENMP=TRUE)"; exit 1; }
# a prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test
skip_all() { echo "openmp_calling_context: SKIPPED ($1)"; exit 77; }
command -v lttng >/dev/null || skip_all "no lttng"
command -v babeltrace2 >/dev/null || skip_all "no babeltrace2 (occ_paths.py reads the trace with it)"
command -v python3 >/dev/null || skip_all "no python3"
command -v "${CLANG%% *}" >/dev/null || skip_all "no compiler $CLANG (CLANG)"
nm -D "$PINSIGHT_LIB" | grep -q ' T ompt_start_tool$' || skip_all "the library is built without OpenMP"
nm -D "$PINSIGHT_LIB" | grep -q ' T pinsight_calling_context$' || skip_all "the library is built without calling context"
S=occtest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-O1 O2 O3 O4 O5 O6 O7 O8 O9}
PASS=0; FAIL=0; SKIP=0
printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
  $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null || skip_all "$CLANG has no OpenMP runtime (omp.h, libomp)"
$CLANG -fopenmp -g -O1 -fno-optimize-sibling-calls -o "$W/occ_prog" "$HERE/occ_prog.c" || { echo "compile failed"; exit 1; }

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
# run [-nocct] <program arguments>: one traced run; the records with their
# paths go to $W/p.txt, read from manifest burst $AFTER on if that is set
AFTER=""
run() {
  local cct=1; [ "$1" = "-nocct" ] && { cct=0; shift; }
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=8M >/dev/null || return 1
  lttng enable-event -u -c ch -s $S 'ompt_pinsight_lttng_ust:*' >/dev/null
  lttng enable-event -u -c ch -s $S 'pinsight_manifest_lttng_ust:*' >/dev/null
  [ $cct = 1 ] && lttng enable-event -u -c ch -s $S 'pinsight_cct_lttng_ust:*' >/dev/null
  lttng add-context -u -c ch -s $S -t vtid >/dev/null   # which thread wrote a cct_node record
  lttng start $S >/dev/null
  # setarch -R: the same addresses in every run, so that a region's address
  # of one run can go into the configuration of the next
  PINSIGHT_CONFIG_FILE="$W/cfg" PINSIGHT_CALLING_CONTEXT_STATS=1 OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" timeout -k 2 120 \
    setarch -R "$W/occ_prog" "$@" >"$W/out" 2>"$W/err"; RC=$?
  lttng destroy $S >/dev/null 2>&1
  python3 "$HERE/occ_paths.py" ${AFTER:+--after-burst $AFTER} "$W/tr" > "$W/p.txt" 2>"$W/p.err"
}
st() { python3 "$HERE/occ_check.py" "$W/p.txt" "$@"; }
nowalk() { sed -n 's/.* \([0-9]*\) record(s) without a walk.*/\1/p' "$W/err" | tail -1; }
ON='[OpenMP.tracing]
    trace_mode = TRACING
    calling_context = on'
OFF='[OpenMP.tracing]
    trace_mode = TRACING'

REGION=""   # the address of the region in relax(), from the first run that has it
region() { [ -n "$REGION" ] || { cfg "$ON"; run basic 5; REGION=$(st top_region); }; }

for C in $CASES; do
case $C in
O1)
  echo "== O1: calling_context = on for the domain =="
  cfg "$ON"; run basic 5; REGION=$(st top_region)
  ok "program ended" "$RC" 0
  ok "regions with a node" "$(st begin_with)" 21
  ok "the region in relax() through precondition()" "$(st begin 'main>basic>precondition>relax')" 5
  ok "the region in relax() through solve()" "$(st begin 'main>basic>solve>relax')" 15
  ok "the region in setup()" "$(st begin 'main>basic>setup')" 1
  # per region: its end, 3 threads x (2 task records + 4 join barrier records)
  ok "records of a region's end, tasks and join barrier" "$(st region_records)" $((21 * 19))
  ok "of them with another node than the region's" "$(st region_other)" 0
  ok "loops in relax() on the first thread: main ... relax, the outlined function" \
     "$(st work_master 'relax>relax.omp_outlined')" 20
  ok "the orphaned loop on the first thread: ... setup, its outlined function, fill" \
     "$(st work_master 'setup>setup.omp_outlined>fill')" 1
  ok "loops on the workers, the region through solve()" \
     "$(st work_worker 'main>basic>solve>relax>relax.omp_outlined')" 30
  ok "loops on the workers, the region through precondition()" \
     "$(st work_worker 'main>basic>precondition>relax>relax.omp_outlined')" 10
  ok "the orphaned loop on the workers" "$(st work_worker 'main>basic>setup>setup.omp_outlined>fill')" 2
  ok "worker paths with the start of the worker's thread after the region's path" "$(st worker_start)" 42
  ok "paths that do not lead to main" "$(st not_from main)" 0
  ok "end records with another node than their begin record" "$(st end_other)" 0
  ok "records of barriers" "$(st barrier_records)" 24
  ok "of them without a node, or with another than the barrier's first" "$(st barrier_other)" 0
  ok "records of threads and their initial regions with a node" "$(st thread_nonzero)" 0
  ok "records whose node has no path" "$(st bad)" 0
  ok "nodes with two cct_node records that differ" "$(st node_conflicts)" 0
  ok "cct_node records of one node by one thread, at most" "$(st node_writes)" 1
  # solve() begins the region in relax() three times from one place: the
  # second and the third time the frame OMPT reports is the remembered one
  if [ "$(uname -m)" = x86_64 ]; then   # elsewhere every record walks its whole stack
    ok "regions begun again from the same place, without a walk" "$(nowalk)" 10
  else skip "regions begun again from the same place, without a walk: x86-64 only"; fi
  ;;
O2)
  echo "== O2: no key =="
  cfg "$OFF"; run basic 5
  ok "program ended" "$RC" 0
  atleast "records" "$(st records)" 500
  ok "records with a node" "$(st with)" 0
  ok "records with 0" "$(st zero)" "$(st records)"
  ok "cct_node records" "$(st node_records)" 0
  ;;
O3)
  echo "== O3: the more specific section wins =="
  region
  cfg "$OFF" "    calling_context = off" "[Lexgion($REGION)]" "    calling_context = on"
  run basic 5
  ok "off for the domain, on for the region in relax(): its instances with a node" "$(st begin_with_at "$REGION")" 20
  ok "records of other regions with a node" "$(st with_not_at "$REGION")" 0
  ok "its loops have their paths" "$(st work 'relax.omp_outlined')" 60
  ok "records whose node has no path" "$(st bad)" 0
  cfg "$ON" "[Lexgion($REGION)]" "    calling_context = off"
  run basic 5
  ok "on for the domain, off for that region: its instances with a node" "$(st begin_with_at "$REGION")" 0
  ok "the region in setup() has one" "$(st begin 'main>basic>setup')" 1
  ok "and its loop" "$(st work 'setup.omp_outlined>fill')" 3
  cfg "[Tracing.default]" "    calling_context = on" "$OFF"
  run basic 5
  ok "on for the program: regions with a node" "$(st begin_with)" 21
  cfg "[Tracing.default]" "    calling_context = on" "$OFF" "[Lexgion(OpenMP).default]" "    calling_context = off"
  run basic 5
  ok "on for the program, off for the regions of OpenMP" "$(st with)" 0
  ;;
O4)
  echo "== O4: a session that does not record cct_node =="
  cfg "$ON"; run -nocct basic 5
  ok "program ended" "$RC" 0
  atleast "records" "$(st records)" 500
  ok "records with 0" "$(st zero)" "$(st records)"
  ;;
O5)
  echo "== O5: a reload turns it on =="
  printf '%s\n' "$ON" > "$W/second.cfg"
  cfg "$OFF"; run reload "$W/second.cfg" 5
  ok "program ended" "$RC" 0
  ok "regions" "$(grep -c '^parallel_begin ' "$W/p.txt")" 43
  ok "regions with a node: those of the second half" "$(st begin_with)" 21
  ok "through solve()" "$(st begin 'main>basic>solve>relax')" 15
  ok "records whose node has no path" "$(st bad)" 0
  ;;
O6)
  echo "== O6: a region nested in itself, 6 deep, 20 times =="
  cfg "$ON"; run recur 5 20
  ok "program ended" "$RC" 0
  ok "regions by the number of frames of descend() in their path" "$(st recur descend)" "1:20 2:20 3:20 4:20 5:20 6:20"
  ok "the loops in them, on both threads" "$(st recur_work descend)" "1:40 2:40 3:40 4:40 5:40 6:40"
  ok "the loops on the workers" "$(st recur_work_worker descend)" "1:20 2:20 3:20 4:20 5:20 6:20"
  ok "paths that do not lead to main" "$(st not_from main)" 0
  ok "records of a region's end, tasks and join barrier with another node" "$(st region_other)" 0
  ok "records whose node has no path" "$(st bad)" 0
  ok "nodes with two cct_node records that differ" "$(st node_conflicts)" 0
  ok "cct_node records of one node by one thread, at most" "$(st node_writes)" 1
  ;;
O7)
  echo "== O7: 40 levels =="
  cfg "$ON"; run recur 39 2
  ok "program ended" "$RC" 0
  ok "regions with a node" "$(st begin_with)" 80
  ok "the deepest has 40 frames of descend()" "$(st recur descend | tr ' ' '\n' | tail -1)" "40:2"
  ok "the loop in it on its worker too" "$(st recur_work_worker descend | tr ' ' '\n' | tail -1)" "40:2"
  ok "records whose node has no path" "$(st bad)" 0
  ;;
O8)
  echo "== O8: a trace read from its third manifest burst on =="
  # outer() is begun at the start; its thread 1 runs inner() 170 times in
  # 3.4 s; the bursts come every second
  cfg "$ON" "[Manifest]" "    interval = 1"
  AFTER=2; run nested 170; AFTER=""
  ok "program ended" "$RC" 0
  atleast "records after the burst" "$(st records)" 400
  atleast "regions of inner() after it, begun by a worker of outer()" \
     "$(st begin 'main>outer>outer.omp_outlined>inner')" 20
  ok "regions with another path" "$(( $(st begin_with) - $(st begin 'main>outer>outer.omp_outlined>inner') ))" 0
  atleast "the loops of inner() on its two threads" \
     "$(st work_worker 'main>outer>outer.omp_outlined>inner>inner.omp_outlined')" 20
  ok "paths that do not lead to main" "$(st not_from main)" 0
  ok "records whose node has no path" "$(st bad)" 0
  ok "the end of outer() has its node" "$(grep -c '^parallel_end .* [0-9]* _start>.*>main>outer$' "$W/p.txt")" 1
  ok "nodes with two cct_node records that differ" "$(st node_conflicts)" 0
  ;;
O9)
  echo "== O9: the thread that began the regions has exited =="
  cfg "$ON" "[Manifest]" "    interval = 1"
  MALLOC_PERTURB_=165 run exiting 3
  ok "program ended" "$RC" 0
  ok "regions with a node: 13 of the thread, 13 of the main thread" "$(st begin_with)" 26
  ok "regions of the thread that exited" "$(st begin 'thread_fn>basic>solve>relax')" 9
  ok "regions of the main thread, after it" "$(st begin 'main>basic>solve>relax')" 9
  ok "loops of its regions, on the thread itself and its two workers" "$(st work_worker 'thread_fn>basic>solve>relax>relax.omp_outlined')" 27
  ok "loops on workers for the main thread" "$(st work_worker 'main>basic>solve>relax>relax.omp_outlined')" 18
  ok "records whose node has no path" "$(st bad)" 0
  ok "nodes with two cct_node records that differ" "$(st node_conflicts)" 0
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77   # no check ran
exit 0
