#!/bin/bash

# --------------------------------------------------------
# Shell script prelude

USAGE=$(cat <<EOF
Usage for this tracing script for use with PInsight:
    trace.sh TRACEFILE_DEST TRACE_NAME PINSIGHT_LIB LD_LIBRARY_PATH_PREPEND PROG_AND_ARGS...

Arguments:
  TRACEFILE_DEST    Where to write the LTTng traces.
  TRACE_NAME	    Give a proper name for the trace to be displayed in tracecompass.
  PINSIGHT_LIB      Full-path PInsight shared library file name to use with user application.
  LD_LIBRARY_PATH_PREPEND   A list of paths separated by :. The list is prepended to 
		    the LD_LIBRARY_PATH env. This argument can be used to provide
	            path for the libraries used by the pinsight tracing, such as
		    path for libomp.so or libmpi.so. If none is needed, e.g. the path are
		    already set in the LD_LIBRARY_PATH, : should be provided for this arg.

Examples:
    trace.sh ./traces/jacobi jacobi \\
      /opt/pinsight/lib/libpinsight.so /opt/llvm-install/lib \\
      ./test/jacobi 2048 2048

    trace.sh ./traces/LULESH LULESH \\
      /opt/pinsight/lib/libpinsight.so /opt/llvm-install/lib:/opt/openmpi-install/lib \\
      mpirun -np 8 test/LULESH/build/lulesh2.0 -s 20

    # AMD HIP/ROCm app with energy (lib built with PINSIGHT_HIP and/or
    # PINSIGHT_ENERGY_AMD_GPU): prepend the ROCm lib dir for libroctracer64/libamd_smi.
    trace.sh ./traces/vecadd vecadd \\
      \$HOME/tools/pinsight/build_hip/libpinsight.so /opt/rocm-7.2.1/lib \\
      ./test/rocm/vecadd_pinsight

    # Python app (lib built with -DPINSIGHT_PYTHON=TRUE): launch via
    # "python3 -m pinsight". PYTHONPATH is set automatically to the directory of
    # PINSIGHT_LIB when that directory holds the Python extension
    # (_pinsight_python*.so) and the pinsight/ launcher package.
    # Python traces are large: a bigger sub-buffer avoids discarded events.
    TRACE_SUBBUF_SIZE=4M TRACE_DUMP_TXT=1 trace.sh ./traces/pyapp pyapp \\
      \$HOME/tools/pinsight/build-py/libpinsight.so : \\
      python3 -m pinsight ./test/python_simple/python_simple.py

Optional environment variables:
  TRACE_SUBBUF_SIZE  LTTng sub-buffer size for the userspace channel (e.g. 4M).
                     Default: LTTng's default channel settings.
  TRACE_DUMP_TXT     If set to 1, also write a babeltrace2 text dump to
                     TRACEFILE_DEST.txt after the run.
  PInsight's own variables (PINSIGHT_CONFIG_FILE, PINSIGHT_TRACE_<DOMAIN>,
  PINSIGHT_SAMPLING_<DOMAIN>, PINSIGHT_WINDOW) are passed through unchanged.

Note: energy tracing needs no special launch — energy_enter/energy_exit are
emitted automatically when the library is built with PINSIGHT_ENERGY[_AMD_GPU].
EOF
)

# Check to make sure user provided enough args.
# If not, then exit early with usage info.
if [ $# -lt 5 ]; then
    echo "********************************************************************";
    echo "**  Error: Not enough arguments provided for the tracing script.  **";
    echo "********************************************************************";
    echo "";
    echo "${USAGE}";
    exit 1;
fi

# Read in positional parameters, then shift array.
# This leaves only the program command line in `$@`.
TRACING_OUTPUT_DEST=$1
TRACE_NAME=$2
# The LTTng session of this script: every lttng command below names it, so
# that none acts on another session (the "current" one of ~/.lttngrc).
SESSION="${TRACE_NAME}-tracing-session"
PINSIGHT_LIB=$3
LD_LIBRARY_PATH_PREPEND=$4
shift 4 

# setting LD_LIBRARY_PATH with the provided LD_LIBRARY_PATH_PREPEND
export LD_LIBRARY_PATH=${LD_LIBRARY_PATH_PREPEND}:$LD_LIBRARY_PATH

echo LD_LIBRARY_PATH=$LD_LIBRARY_PATH

# Python support: if the directory of PINSIGHT_LIB holds the Python extension,
# put it on PYTHONPATH so "python3 -m pinsight" finds the launcher package and
# the _pinsight_python extension. Harmless for non-Python applications.
PINSIGHT_LIB_DIR=$(cd "$(dirname "${PINSIGHT_LIB}")" && pwd)
if ls "${PINSIGHT_LIB_DIR}"/_pinsight_python*.so >/dev/null 2>&1; then
    export PYTHONPATH=${PINSIGHT_LIB_DIR}${PYTHONPATH:+:${PYTHONPATH}}
    echo PYTHONPATH=$PYTHONPATH
fi

# Clean the trace folder first (disabled: let caller manage trace dirs)
# rm -rf ${TRACING_OUTPUT_DEST}

# --------------------------------------------------------
# Main tracing commands

# Create a userspace session.
#lttng create "${SESSION}" --snapshot --output="${TRACING_OUTPUT_DEST}"
lttng create "${SESSION}" --output="${TRACING_OUTPUT_DEST}" || exit 1
# The session is this script's from here on (a session of the same name that
# existed before makes the create above fail, and is left alone): destroy it
# on any exit, also when the traced program or the script is interrupted.
trap 'lttng destroy "${SESSION}" >/dev/null 2>&1' EXIT

# Optional larger sub-buffers (TRACE_SUBBUF_SIZE). All event rules and contexts
# below then go to this channel; otherwise LTTng's default channel is used.
CHANNEL_OPT=""
if [ -n "${TRACE_SUBBUF_SIZE}" ]; then
    lttng enable-channel --userspace -s "${SESSION}" pinsight-channel --subbuf-size=${TRACE_SUBBUF_SIZE} || exit 1
    CHANNEL_OPT="--channel=pinsight-channel"
fi

# Create and enable event rules — one per PInsight tracepoint provider.
# (The catch-all "enable-event -u -a" below also captures these; this explicit
# list keeps every PInsight domain traced even if that catch-all is disabled.)
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pinsight_enter_exit_lttng_ust:'*'
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pinsight_manifest_lttng_ust:'*'       # Manifest
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pinsight_thread_lttng_ust:'*'         # Thread records
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pinsight_cct_lttng_ust:'*'            # Calling context: the nodes of the call tree
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} ompt_pinsight_lttng_ust:'*'
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pmpi_pinsight_lttng_ust:'*'
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} cupti_pinsight_lttng_ust:'*'
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} roctracer_pinsight_lttng_ust:'*'   # AMD HIP/ROCm
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} pysysmon_pinsight_lttng_ust:'*'    # Python sys.monitoring
lttng enable-event --userspace -s "${SESSION}" ${CHANNEL_OPT} energy_pinsight_lttng_ust:'*'      # Energy/power

# Experimental kernel trace events
#lttng enable-event --kernel -s "${SESSION}" --syscall open,write,read,close
#lttng add-context --userspace -s "${SESSION}" --type=hostname
#lttng add-context --userspace -s "${SESSION}" --type=ip
#lttng add-context --userspace -s "${SESSION}" --type=vpid
#lttng add-context --userspace -s "${SESSION}" --type=procname
#lttng add-context --userspace -s "${SESSION}" --type=pthread_id
#lttng add-context --userspace -s "${SESSION}" --type=vtid
#lttng add-context --userspace -s "${SESSION}" --type=tid
#lttng add-context --userspace -s "${SESSION}" --type=pthread_id
#lttng add-context --userspace -s "${SESSION}" --type=vtid
#lttng add-context --userspace -s "${SESSION}" --type=perf:thread:cpu-migrations
#lttng add-context --userspace -s "${SESSION}" --type=perf:thread:migrations
#lttng add-context --userspace -s "${SESSION}" --type=perf:thread:cpu-cycles
#lttng add-context --userspace -s "${SESSION}" --type=perf:thread:cycles
#lttng add-context --userspace -s "${SESSION}" --type=perf:thread:instructions


# For enabling source lookup, but only for looking up sources that have the LTTng UST tracepoint call, i.e. the ompt/pmpi/cupti callbacks
#lttng enable-event -u -s "${SESSION}" -a
#lttng add-context -u -s "${SESSION}" -t vpid -t ip

# For enabling callstack analysis
lttng enable-event -u -s "${SESSION}" ${CHANNEL_OPT} -a
lttng add-context -u -s "${SESSION}" ${CHANNEL_OPT} -t procname -t vpid -t vtid -t ip

# Experimental kernel events
#lttng add-context --kernel -s "${SESSION}" --type=callstack-user --type=callstack-kernel
# lttng enable-event --kernel -s "${SESSION}" --all

# Start LTTng tracing.
lttng start "${SESSION}"

# Run instrumented code.
# OMP_TOOL_LIBRARIES is the workaround to use the Ubuntu-distributed LLVM OpenMP runtime for OMPT
# https://bugs.launchpad.net/ubuntu/+source/llvm-defaults/+bug/1899199
#LD_PRELOAD=${PINSIGHT_LIB} "$@"
#LD_PRELOAD=/usr/lib/x86_64-linux-gnu/liblttng-ust-cyg-profile.so:/usr/lib/x86_64-linux-gnu/liblttng-ust-dl.so OMP_TOOL_LIBRARIES=${PINSIGHT_LIB} "$@"
#LD_PRELOAD=/usr/lib/x86_64-linux-gnu/liblttng-ust-cyg-profile-fast.so
LD_PRELOAD="${PINSIGHT_LIB} ${LD_PRELOAD}" OMP_TOOL_LIBRARIES=${PINSIGHT_LIB} "$@"
APP_RC=$?
echo "Traced program exit code: ${APP_RC}"

# LD_PRELOAD=/usr/lib/x86_64-linux-gnu/liblttng-ust-cyg-profile.so:${PINSIGHT_LIB} LTTNG_UST_ALLOW_BLOCKING=1 "$@"
# LD_PRELOAD=${PINSIGHT_LIB} LTTNG_UST_ALLOW_BLOCKING=1 "$@"

# Stop LTTng tracing.
lttng stop "${SESSION}"
lttng destroy "${SESSION}"
# The session is gone: the EXIT trap must not destroy a session of the same
# name that another run makes while this script moves or dumps the trace.
trap - EXIT

# change the folder name manually from 64-bit to something meaningful for tracecompass to display
mv ${TRACING_OUTPUT_DEST}/ust/uid/${UID}/64-bit ${TRACING_OUTPUT_DEST}/ust/uid/${UID}/${TRACE_NAME} 

# Optional text dump (TRACE_DUMP_TXT=1) for quick inspection with grep.
if [ "${TRACE_DUMP_TXT}" = "1" ]; then
    babeltrace2 "${TRACING_OUTPUT_DEST}" > "${TRACING_OUTPUT_DEST%/}.txt" \
        && echo "Text dump: ${TRACING_OUTPUT_DEST%/}.txt"
fi

# Simply dump using babletrace and grep of all the traces of each thread to the terminal
#for (( i=0; i < $OMP_NUM_THREADS; i++ ));
#for (( i=0; i < 56; i++ ));
#do
#   echo "=================== Thread $i events ============================================="
   # only dump the first 20 matching records
#   babeltrace ${TRACING_OUTPUT_DEST} | grep -m 20 "tid = $i,"
#done

