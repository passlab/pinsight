#!/bin/bash
# The calling context of MPI and CUDA records: the field calling_context of
# a record is the id of a node, and the path the cct_node records give for
# it is where the program was (src/pmpi_mpi.c, src/cupti_callback.c: "THE
# CALLING CONTEXT OF ..."; the key calling_context of the configuration).
# The OpenMP records have a test of their own, test/openmp_calling_context.
#
#   M1  MPI, calling_context = on for the program: the one MPI_Sendrecv of
#       dcc_mpi.c has three paths (30, 10 and 20 calls), MPI_Allreduce one;
#       an end record has its begin record's node; an MPI call on a worker
#       thread of an OpenMP region has a path that leads to main through the
#       region; a call made again from the same place takes no walk
#   M2  MPI, no key: every record has 0
#   M3  MPI, on for one function by its name ([Lexgion(MPI:MPI_Allreduce)])
#   M4  on for the program, off for MPI: the OpenMP records have a node, the
#       MPI records have none
#   U1  CUDA, calling_context = on: the cudaMemcpy of dcc_cuda.cu has three
#       paths, the kernel launch and the synchronization one each; an end
#       record has its begin record's node; the frames of the CUDA libraries
#       are not in a path
#   U2  CUDA, no key: every record has 0
#   U3  CUDA, off for the domain, on for the domain's regions
#
# Usage: ./domain_calling_context_test.sh [M1 U1 ...]     default: all cases
#   env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so)
#        CLANG         C compiler with OpenMP that uses libomp (default clang)
#        MPICC         default mpicc; it is made to use $CLANG
#        NVCC          default nvcc
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
PINSIGHT_LIB=${PINSIGHT_LIB:-$ROOT/build/libpinsight.so}
CLANG=${CLANG:-clang}; MPICC=${MPICC:-mpicc}; NVCC=${NVCC:-nvcc}
export OMPI_CC=$CLANG MPICH_CC=$CLANG
# A prerequisite of the whole test that this machine or build does not have:
# exit 77, the code of a skipped test.  MPI and CUDA are prerequisites of
# their own cases (a SKIP each); if every case is skipped, the test ends
# with 77 too.
skip_all() { echo "domain_calling_context: SKIPPED ($1)"; exit 77; }
[ -e "$PINSIGHT_LIB" ] || { echo "missing $PINSIGHT_LIB"; exit 1; }
command -v lttng >/dev/null 2>&1 || skip_all "no lttng"
command -v babeltrace2 >/dev/null 2>&1 || skip_all "no babeltrace2 (dcc_paths.py reads the trace with it)"
command -v python3 >/dev/null 2>&1 || skip_all "no python3"
nm -D "$PINSIGHT_LIB" | grep -q ' T pinsight_calling_context$' || skip_all "the library is built without calling context"
S=dcctest
W=$(mktemp -d); trap 'lttng destroy $S >/dev/null 2>&1; rm -rf "$W"' EXIT
CASES=${*:-M1 M2 M3 M4 U1 U2 U3}
PASS=0; FAIL=0; SKIP=0

ok() { if [ "$2" = "$3" ]; then echo "  [PASS] $1 ($2)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected $3"; FAIL=$((FAIL+1)); fi; }
atleast() { if [ "$2" -ge "$3" ]; then echo "  [PASS] $1 ($2, at least $3)"; PASS=$((PASS+1)); else echo "  [FAIL] $1: got $2, expected at least $3"; FAIL=$((FAIL+1)); fi; }
skip() { echo "  [SKIP] $1"; SKIP=$((SKIP+1)); }
# unavailable <what mpi_prog or cuda_prog returned> <reason>: 1 is a SKIP (a
# prerequisite is missing), 2 a FAIL (the test's program does not compile
# with the compiler there)
unavailable() { if [ "$1" = 2 ]; then echo "  [FAIL] $2"; FAIL=$((FAIL+1)); else skip "$2"; fi; }
cfg() { printf '%s\n' "$@" > "$W/cfg"; }
# run <program> <arguments>: one traced run; the records with their paths go
# to $W/p.txt, what the program and the library print to $W/out and $W/err
run() {
  rm -rf "$W/tr"; lttng destroy $S >/dev/null 2>&1
  lttng create $S --output="$W/tr" >/dev/null && lttng enable-channel -u ch -s $S --subbuf-size=8M >/dev/null || return 1
  for p in pmpi_pinsight cupti_pinsight ompt_pinsight pinsight_manifest pinsight_cct; do
    lttng enable-event -u -c ch -s $S "${p}_lttng_ust:*" >/dev/null
  done
  lttng add-context -u -c ch -s $S -t vtid >/dev/null
  lttng start $S >/dev/null
  PINSIGHT_CONFIG_FILE="$W/cfg" PINSIGHT_CALLING_CONTEXT_STATS=1 LD_PRELOAD="$PINSIGHT_LIB" \
    OMP_TOOL_LIBRARIES="$PINSIGHT_LIB" timeout -k 2 120 "$@" >"$W/out" 2>"$W/err"; RC=$?
  lttng destroy $S >/dev/null 2>&1
  python3 "$HERE/dcc_paths.py" "$W/tr" > "$W/p.txt" 2>"$W/p.err"
}
st() { python3 "$HERE/dcc_check.py" "$W/p.txt" "$@"; }
nowalk() { sed -n 's/.* \([0-9]*\) record(s) without a walk.*/\1/p' "$W/err" | tail -1; }

HAVE_MPI=""; HAVE_CUDA=""
mpi_prog() {   # builds dcc_mpi once; 1 if a prerequisite is missing, 2 if dcc_mpi.c does not compile
  [ -n "$HAVE_MPI" ] && return "$HAVE_MPI"
  HAVE_MPI=1
  nm -D "$PINSIGHT_LIB" | grep -q ' T MPI_Sendrecv$' || { WHY_MPI="the library is built without MPI"; return 1; }
  command -v "$MPICC" >/dev/null || { WHY_MPI="no $MPICC"; return 1; }
  command -v "${CLANG%% *}" >/dev/null || { WHY_MPI="no $CLANG (CLANG), the compiler $MPICC is made to use"; return 1; }
  printf '#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n' |
    $CLANG -fopenmp -x c -o "$W/omp_probe" - 2>/dev/null || { WHY_MPI="$CLANG has no OpenMP runtime (omp.h, libomp)"; return 1; }
  "$MPICC" -fopenmp -g -O1 -fno-optimize-sibling-calls -o "$W/dcc_mpi" "$HERE/dcc_mpi.c" 2>"$W/cc.err" || {
    WHY_MPI="dcc_mpi.c does not compile"; sed 's/^/      /' "$W/cc.err" | head -20; HAVE_MPI=2; return 2; }
  HAVE_MPI=0
}
cuda_prog() {  # builds dcc_cuda once; 1 if a prerequisite is missing, 2 if dcc_cuda.cu does not compile
  [ -n "$HAVE_CUDA" ] && return "$HAVE_CUDA"
  HAVE_CUDA=1
  ldd "$PINSIGHT_LIB" | grep -q libcupti || { WHY_CUDA="the library is built without CUDA"; return 1; }
  command -v "$NVCC" >/dev/null || { WHY_CUDA="no $NVCC"; return 1; }
  "$NVCC" -g -O1 -o "$W/dcc_cuda" "$HERE/dcc_cuda.cu" 2>"$W/cc.err" || {
    WHY_CUDA="dcc_cuda.cu does not compile"; sed 's/^/      /' "$W/cc.err" | head -20; HAVE_CUDA=2; return 2; }
  "$W/dcc_cuda" 1 >/dev/null 2>&1 || { WHY_CUDA="dcc_cuda does not run (no GPU?)"; return 1; }
  HAVE_CUDA=0
}
MPI_ON='[MPI.tracing]
    trace_mode = TRACING
[OpenMP.tracing]
    trace_mode = TRACING'
CUDA_ON='[CUDA.tracing]
    trace_mode = TRACING'

for C in $CASES; do
case $C in
M1)
  echo "== M1: MPI, calling_context = on for the program =="
  mpi_prog || { unavailable $? "$WHY_MPI"; continue; }
  cfg "[Tracing.default]" "    calling_context = on" "$MPI_ON"
  run "$W/dcc_mpi" 5
  ok "program ended" "$RC" 0
  ok "MPI_Sendrecv through solve()" "$(st count MPI_Sendrecv_begin 'main>solve>exchange>halo')" 30
  ok "MPI_Sendrecv through precondition()" "$(st count MPI_Sendrecv_begin 'main>precondition>exchange>halo')" 10
  ok "MPI_Sendrecv through burst()" "$(st count MPI_Sendrecv_begin 'main>burst>halo')" 20
  ok "MPI_Allreduce" "$(st count MPI_Allreduce_begin 'main>solve>norm')" 15
  ok "MPI_Init_thread and MPI_Finalize, in main" \
     "$(( $(st count MPI_Init_thread_begin main) + $(st count MPI_Finalize_begin main) ))" 2
  if grep -q '^threads 1' "$W/out"; then
    ok "MPI_Sendrecv on the two threads of an OpenMP region: main, the region, halo" \
       "$(st count MPI_Sendrecv_begin 'main>threaded>threaded.omp_outlined>halo')" 2
  else
    skip "the MPI library does not allow MPI calls on other threads"
  fi
  ok "end records with another node than their begin record" "$(st end_other pmpi)" 0
  ok "MPI records whose path does not lead to main" "$(st not_from pmpi main)" 0
  ok "records whose node has no path" "$(st bad)" 0
  ok "nodes with two cct_node records that differ" "$(st node_conflicts)" 0
  if [ "$(uname -m)" = x86_64 ]; then   # elsewhere every record walks its whole stack
    atleast "calls without a walk (the 19 that follow the first in burst())" "$(nowalk)" 15
  else skip "calls without a walk: x86-64 only"; fi
  ;;
M2)
  echo "== M2: MPI, no key =="
  mpi_prog || { unavailable $? "$WHY_MPI"; continue; }
  cfg "$MPI_ON"; run "$W/dcc_mpi" 5
  ok "program ended" "$RC" 0
  atleast "MPI records" "$(st records pmpi)" 150
  ok "MPI records with a node" "$(st with pmpi)" 0
  ok "records with 0" "$(st zero all)" "$(st records all)"
  ;;
M3)
  echo "== M3: MPI, on for MPI_Allreduce by its name =="
  mpi_prog || { unavailable $? "$WHY_MPI"; continue; }
  cfg "$MPI_ON" "[Lexgion(MPI:MPI_Allreduce)]" "    calling_context = on"
  run "$W/dcc_mpi" 5
  ok "MPI_Allreduce records with a node" "$(st with_event MPI_Allreduce_begin)" 15
  ok "their path" "$(st count MPI_Allreduce_begin 'main>solve>norm')" 15
  ok "other MPI records with a node" "$(st with_not_event pmpi MPI_Allreduce)" 0
  ok "OpenMP records with a node" "$(st with ompt)" 0
  ;;
M4)
  echo "== M4: on for the program, off for MPI =="
  mpi_prog || { unavailable $? "$WHY_MPI"; continue; }
  cfg "[Tracing.default]" "    calling_context = on" "$MPI_ON" "[MPI.tracing]" "    calling_context = off"
  run "$W/dcc_mpi" 5
  ok "MPI records with a node" "$(st with pmpi)" 0
  if grep -q '^threads 1' "$W/out"; then
    atleast "OpenMP records with a node" "$(st with ompt)" 10
  else
    skip "no OpenMP region in this run"
  fi
  ;;
U1)
  echo "== U1: CUDA, calling_context = on =="
  cuda_prog || { unavailable $? "$WHY_CUDA"; continue; }
  cfg "$CUDA_ON" "    calling_context = on"
  run "$W/dcc_cuda" 5
  ok "program ended" "$RC" 0
  ok "cudaMemcpy in upload()" "$(st count cudaMemcpy_begin 'main>solve>upload')" 10
  ok "cudaMemcpy in download(), through solve()" "$(st count cudaMemcpy_begin 'main>solve>download')" 10
  ok "cudaMemcpy in download(), through checkpoint()" "$(st count cudaMemcpy_begin 'main>checkpoint>download')" 5
  ok "cudaDeviceSynchronize" "$(st count cudaDeviceSync_begin 'main>solve>kernel_step')" 10
  ok "the kernel launch: kernel_step(), then the kernel's stub" \
     "$(st count_prefix cudaKernelLaunch_begin 'main>solve>kernel_step>__device_stub__')" 10
  ok "cudaMalloc and cudaFree, in main" "$(( $(st count cudaMalloc_begin main) + $(st count cudaFree_begin main) ))" 2
  ok "records with a frame of a CUDA library in their path" "$(grep -c 'libcupti\|libcuda\.' "$W/p.txt")" 0
  ok "end records with another node than their begin record" "$(st end_other cupti)" 0
  ok "CUDA records whose path does not lead to main" "$(st not_from cupti main)" 0
  ok "records whose node has no path" "$(st bad)" 0
  ;;
U2)
  echo "== U2: CUDA, no key =="
  cuda_prog || { unavailable $? "$WHY_CUDA"; continue; }
  cfg "$CUDA_ON"; run "$W/dcc_cuda" 5
  ok "program ended" "$RC" 0
  atleast "CUDA records with the field" "$(st records cupti)" 90
  ok "CUDA records with a node" "$(st with cupti)" 0
  ;;
U3)
  echo "== U3: CUDA, off for the domain, on for the domain's regions =="
  cuda_prog || { unavailable $? "$WHY_CUDA"; continue; }
  cfg "$CUDA_ON" "    calling_context = off" "[Lexgion(CUDA).default]" "    calling_context = on"
  run "$W/dcc_cuda" 5
  ok "CUDA records with a node" "$(st with cupti)" "$(st records cupti)"
  ok "cudaMemcpy in upload()" "$(st count cudaMemcpy_begin 'main>solve>upload')" 10
  ;;
*) echo "  [FAIL] unknown case $C"; FAIL=$((FAIL+1));;
esac
done
echo "== $PASS passed, $FAIL failed, $SKIP skipped =="
[ "$FAIL" -eq 0 ] || exit 1
[ "$PASS" -gt 0 ] || exit 77     # every case was skipped, or none ran
exit 0
