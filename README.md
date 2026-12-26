# PInsight: In-Situ Performance Analysis for HPC Applications

PInsight is a lightweight, dynamic tracing and in-situ performance analysis framework for parallel applications using **OpenMP**, **MPI**, **CUDA**, **AMD HIP/ROCm**, and **Python**. It intercepts runtime events via standard APIs (OMPT, PMPI, CUPTI, ROCTracer, and Python's [`sys.monitoring`][sysmon]), redirects them to [LTTng UST][lttng] for high-performance asynchronous trace collection, and provides a closed-loop **introspection** mechanism that lets applications analyze their own performance and adapt at runtime — without stopping the program.

   [lttng]: https://lttng.org
   [ompt]: https://www.openmp.org/wp-content/uploads/ompt-tr.pdf
   [pmpi]: https://www.open-mpi.org/faq/?category=perftools#PMPI
   [cupti]: https://docs.nvidia.com/cuda/cupti/index.html
   [roctracer]: https://rocm.docs.amd.com/projects/roctracer/en/latest/
   [sysmon]: https://docs.python.org/3/library/sys.monitoring.html

## Key Features

- **Multi-domain tracing** — Unified tracing of OpenMP ([OMPT][ompt]), MPI ([PMPI][pmpi]), CUDA ([CUPTI][cupti]), AMD HIP/ROCm ([ROCTracer][roctracer]), and Python ([`sys.monitoring`][sysmon]) events on a single LTTng timeline
- **Asynchronous trace collection** — LTTng UST ring buffers decouple trace emission from disk I/O; near-zero overhead when no session is active
- **4-mode trace hierarchy** — OFF → STANDBY → MONITORING → TRACING, each adding a layer of cost (in MPI, and in OpenMP switched OFF while running, OFF costs what STANDBY costs)
- **Statistical sampling (second instrument)** — Per-domain periodic stack sampling, independent of the trace-mode ladder (`[Domain.sampling] interval_us` or `PINSIGHT_SAMPLING_<DOMAIN>`); Python interpreter stacks today, more domains planned. Run PInsight as a pure sampler with `trace_mode = OFF` + a sampling interval
- **Rate-limited tracing** — Per-region rate control (trace N-of-M executions) to reduce redundant data by orders of magnitude
- **Automatic mode switching** — Transition domains to lower-overhead modes after sufficient traces are collected
- **In-situ introspection (INTROSPECT)** — Automatically launch an analysis script, pause execution, and resume with optimized configuration — all without human intervention
- **Cyclic introspection** — Repeat the trace→analyze→tune cycle throughout a long-running application; every region's trace count restarts in each cycle
- **Runtime reconfiguration** — Edit the config file and send `SIGUSR1` to hot-reload tracing parameters, domain modes, and event filters; an unchanged file is ignored, a changed one starts a new tracing window

## Architecture

```
┌──────────────────────────────────────────────────────────────────────┐
│                       HPC / Python Application                          │
│   OpenMP regions   MPI calls   CUDA kernels   HIP kernels   Python     │
├──────────┬─────────┬───────────┬─────────────┬─────────────────────────┤
│   OMPT   │  PMPI   │   CUPTI   │  ROCTracer  │  sys.monitoring (PEP669) │
│ callbacks│ wrappers│subscribers│  callbacks  │  + Callback/Wrapper APIs │
├──────────┴─────────┴───────────┴─────────────┴─────────────────────────┤
│  PInsight Library (libpinsight.so)                                     │
│  ┌─────────────────────────────────────────────────────────────────┐  │
│  │ Lexgion directory  │ Rate control │ 4-mode domain config        │  │
│  │ (per-thread LRU)   │ (per-region) │ (OFF/STANDBY/MON/TRC)       │  │
│  ├────────────────────┴──────────────┴─────────────────────────────┤  │
│  │ Control Thread                                                  │  │
│  │ • SIGUSR1 config reload  • INTROSPECT (pause/script/tune)       │  │
│  │ • Automatic mode switch  • Cyclic tracing windows               │  │
│  └─────────────────────────────────────────────────────────────────┘  │
├──────────────────────────────────────────────────────────────────────┤
│  LTTng UST → per-CPU ring buffers → CTF trace files                   │
└──────────────────────────────────────────────────────────────────────┘
```

---

## Build

### Prerequisites

```bash
# Ubuntu/Debian
sudo apt-get install build-essential cmake git
sudo apt-get install lttng-tools liblttng-ust-dev babeltrace2
```

- **OpenMP**: Clang/LLVM with OMPT support (provides `omp.h`, `omp-tools.h`, `libomp.so`)
- **CUDA**: NVIDIA CUDA SDK with CUPTI (default: `/usr/local/cuda`)
- **MPI**: Any MPI implementation supporting PMPI (OpenMPI, MPICH, etc.)
- **AMD HIP/ROCm**: ROCm with ROCTracer (`libroctracer64.so`, default: `/opt/rocm`); set `ROCM_PATH` for a non-default install
- **Python**: CPython 3.12+ (uses [`sys.monitoring`][sysmon], PEP 669)

### Build the PInsight Library

```bash
git clone https://github.com/passlab/pinsight.git
cd pinsight && mkdir build && cd build
cmake ..
make -j$(nproc)
```

This produces `build/libpinsight.so`. The default build type is `RelWithDebInfo` (`-O2 -g`); pass `-DCMAKE_BUILD_TYPE=Debug` for an unoptimized build when debugging PInsight itself. Measure overhead only with an optimized build.

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `PINSIGHT_OPENMP` | TRUE | OpenMP tracing through OMPT callbacks. Uses the `omp.h` and `omp-tools.h` in `OPENMP_INCLUDE_PATH` (default `src/`) |
| `PINSIGHT_MPI` | TRUE | MPI tracing through PMPI wrappers. cmake stops if it finds no MPI |
| `PINSIGHT_CUDA` | TRUE | CUDA tracing through CUPTI; links `cudart` and `cupti`. cmake stops if it finds no CUDA toolkit. At run time the domain is registered only if `libcuda.so` loads (a warning otherwise) |
| `PINSIGHT_HIP` | FALSE | AMD HIP/ROCm tracing through ROCTracer; needs HIP and `libroctracer64` under `ROCM_PATH` (default `/opt/rocm`). At run time the domain is registered only if `libroctracer64.so` loads (a warning otherwise) |
| `PINSIGHT_PYTHON` | FALSE | Python tracing through `sys.monitoring` and stack sampling by a sampler thread (CPython 3.12+): the extension `_pinsight_python` and the launcher package `pinsight/` in the build directory |
| `PINSIGHT_CALLING_CONTEXT` | TRUE | Records can carry their calling context (field `calling_context`, call tree in `cct_node` records). Off at run time unless the configuration says `calling_context = on`; see [doc/user/trace_config_format.md](doc/user/trace_config_format.md), "Calling Context" |
| `PINSIGHT_ENERGY` | FALSE | Energy records (provider `energy_pinsight_lttng_ust`) from the CPU package counters in sysfs (`powercap` `intel-rapl`, `amd_energy`), which are often readable by root only. Off at run time unless `[Energy] measure` or `PINSIGHT_MEASURE_ENERGY` turns it on (default `off`) |
| `PINSIGHT_ENERGY_AMD_GPU` | FALSE | Adds AMD GPU/APU energy through AMD-SMI, and turns on `PINSIGHT_ENERGY`. The build needs `ROCM_PATH/include/amd_smi/amdsmi.h`; `libamd_smi` is loaded at run time |
| `PINSIGHT_ENERGY_VARIORUM` | FALSE | Adds a node-energy backend through Variorum, and turns on `PINSIGHT_ENERGY`. A stub: it reports itself unavailable and the other backends are used |
| `PINSIGHT_THREAD_TLS_INITIAL_EXEC` | FALSE | PInsight's per-thread pointer in the initial-exec TLS model: read with two loads and no call. Off by default because that model needs room in the static TLS area when `libpinsight.so` is loaded with `dlopen` (`OMP_TOOL_LIBRARIES`, the Python extension) |

Pass options to cmake, e.g.:
```bash
# Default: OpenMP, MPI, CUDA, calling context
cmake ..

# A machine without MPI or without CUDA: turn those off, or cmake stops
cmake -DPINSIGHT_MPI=FALSE -DPINSIGHT_CUDA=FALSE ..

# CUDA toolkit in a place cmake does not search
cmake -DCUDAToolkit_ROOT=/usr/local/cuda-12.4 ..

# AMD HIP/ROCm
cmake -DPINSIGHT_CUDA=FALSE -DPINSIGHT_HIP=TRUE -DROCM_PATH=/opt/rocm ..

# Python
cmake -DPINSIGHT_PYTHON=TRUE ..

# Energy of AMD GPUs/APUs (e.g. MI300A)
cmake -DPINSIGHT_CUDA=FALSE -DPINSIGHT_HIP=TRUE -DPINSIGHT_ENERGY_AMD_GPU=TRUE ..
```

For OpenMP tracing, the PInsight `src/` folder contains copies of `omp.h` and `omp-tools.h`
from Clang/LLVM. To use headers from a different location:
```bash
cmake -DOPENMP_INCLUDE_PATH=/path/to/llvm-install/include ..
```

---

## Usage

### Quick Start with `trace.sh`

The `scripts/trace.sh` script automates LTTng session setup:

```bash
Usage: trace.sh TRACEFILE_DEST TRACE_NAME PINSIGHT_LIB LD_LIBRARY_PATH_PREPEND PROG_AND_ARGS...
```

It creates a session named `<TRACE_NAME>-tracing-session`, enables every
PInsight provider, runs the program with the library preloaded, and
destroys the session when it ends, also when the script is interrupted.
Every `lttng` command it runs names that session, so it leaves your other
sessions alone; if a session of that name exists already, it stops without
touching it. With fewer than five arguments it prints its usage, with the
optional variables `TRACE_SUBBUF_SIZE` and `TRACE_DUMP_TXT`.

**Examples:**

```bash
# Trace an OpenMP application
OMP_NUM_THREADS=8 bash scripts/trace.sh \
    ./traces/jacobi jacobi \
    ./build/libpinsight.so : \
    ./test/jacobi/jacobi 512

# Trace an MPI+OpenMP application
OMP_NUM_THREADS=4 bash scripts/trace.sh \
    ./traces/lulesh LULESH \
    ./build/libpinsight.so : \
    mpirun -np 8 ./test/LULESH/build/lulesh2.0 -s 20

# Trace an MPI+CUDA application
bash scripts/trace.sh \
    ./traces/castro Castro \
    ./build/libpinsight.so : \
    mpirun -np 4 /path/to/Castro/Exec/hydro_tests/Sedov/Castro3d.gnu.MPI.CUDA.ex inputs.3d.e2eval
```

### Manual LTTng Session

```bash
# 1. Create session
lttng create my-session --output=./my-traces

# 2. Enable PInsight events (enable only the providers you built)
lttng enable-event --userspace 'ompt_pinsight_lttng_ust:*'       # OpenMP
lttng enable-event --userspace 'pmpi_pinsight_lttng_ust:*'       # MPI
lttng enable-event --userspace 'cupti_pinsight_lttng_ust:*'      # CUDA
lttng enable-event --userspace 'roctracer_pinsight_lttng_ust:*'  # AMD HIP/ROCm
lttng enable-event --userspace 'pysysmon_pinsight_lttng_ust:*'   # Python
lttng enable-event --userspace 'pinsight_enter_exit_lttng_ust:*' # process enter/exit
lttng enable-event --userspace 'pinsight_manifest_lttng_ust:*'   # trace manifest (provenance)
lttng enable-event --userspace 'pinsight_thread_lttng_ust:*'     # thread records (the thread table)

# 3. Start tracing
lttng start

# 4. Run application with PInsight
LD_PRELOAD=./build/libpinsight.so ./your_application

# 5. Stop and collect
lttng stop && lttng destroy
```

### Running under a Job Scheduler (Flux, Slurm)

Batch/multi-node launches change *where the LTTng session daemon lives and
how long it survives* — getting this wrong is the most common cause of
"job ran fine, trace is empty". The four invariants:

1. **One LTTng session per node** (`--output=$OUT/$(hostname)`); traces are grouped per node afterwards.
2. **`LTTNG_HOME` must be node-local** (e.g. `/tmp/$USER/lttng-$JOBID`) — NFS-shared `$HOME` makes concurrent nodes' daemons collide — and set for both the `lttng` CLI and the traced app.
3. **The sessiond must live in the same job step as the app** — a daemon started in its own `flux run`/`srun` invocation is killed with that step's cgroup before the app starts. Multi-node: fold session start → app → session stop into the single launched task each rank runs.
4. **Session setup is idempotent, not coordinated** — every local rank attempts `lttng create/start/stop/destroy`; the fastest wins, the rest fail harmlessly.

See [`doc/user/scheduler_launching.md`](doc/user/scheduler_launching.md) for
complete recipes (plain `mpirun`, Slurm single-node, Flux/Slurm multi-node),
GPU-binding caveats (`--gpus-per-task` devId collapse), manifest wiring, and
troubleshooting.

### View Traces

```bash
# Text dump
babeltrace2 ./my-traces

# Event count
babeltrace2 ./my-traces | wc -l
```

---

## Runtime Configuration

### Domain Trace Modes

Each domain can operate in one of four modes:

| Mode | Hooks into the runtime | Lexgion tracking | LTTng output | Reversible |
|------|-----------|-----------------|-------------|------------|
| **OFF** | Taken out as far as the runtime allows (below) | ❌ | ❌ | No (final) |
| **STANDBY** | Kept where a later switch needs them (none in HIP, below); no event is looked at | ❌ | ❌ | Yes |
| **MONITORING** | Active | ✅ Count + LRU | ❌ | Yes |
| **TRACING** | Active | ✅ Full | ✅ | Yes |

What OFF and STANDBY are in each domain:

- **OpenMP**: a callback, once registered, is never removed. OFF at start:
  PInsight does not attach to the OpenMP runtime (the tool's initializer
  returns 0). OFF set while the program runs: as STANDBY, because the
  runtime cannot detach a tool then. STANDBY from the start: only
  `parallel_begin` and the two thread callbacks are registered; a parallel
  region that begins in a higher mode registers the callbacks that mode
  needs, and they stay registered after a switch back to STANDBY
- **CUDA**: OFF at start: no CUPTI subscription. OFF set later: every
  callback disabled, then `cuptiUnsubscribe`. STANDBY: subscribed, every
  callback disabled
- **HIP**: OFF and STANDBY: the ROCTracer callbacks of the HIP calls are
  disabled (not enabled at all when the program starts in one of them), and
  there is no activity pool
- **MPI**: the PMPI wrappers cannot be taken out; a wrapper tests the mode
  and calls the PMPI function, so OFF costs what STANDBY costs
- **Python**: OFF at start: nothing registered with `sys.monitoring`. OFF
  set later: event mask cleared, callbacks unregistered, tool id freed.
  STANDBY: callbacks registered, event mask empty, so the interpreter does
  not call PInsight

A domain that is OFF stays OFF for the rest of the run, whatever asks for
another mode (a reload or a window end action); start a domain that is to be
switched on later in STANDBY.

What each mode costs per event, in each domain, is measured in
[doc/user/overhead.md](doc/user/overhead.md). From it: OFF costs nothing in
Python and CUDA's runtime calls, nothing in OpenMP when it is OFF from the
start, and a few instructions in MPI; a record costs 150 to 200 ns in OpenMP, MPI and CUDA, and about 210 to 250 ns
in Python (Intel Xeon W-2133).

### Environment Variables

**To configure a run.** "At start" means read once, when PInsight starts.
`PINSIGHT_TRACE_<DOMAIN>` and `PINSIGHT_SAMPLING_<DOMAIN>` are read after
the configuration file and override it. `PINSIGHT_WINDOW` takes full effect
at the start only when no configuration file is read. When one is read, only
its `window_timeout` and the action at that timeout take effect at the start,
and its other fields after the first reload of a changed file, for the keys
that `[Lexgion.default]` in the file does not write. A
SIGUSR1 reload reads the file only, and only if it has changed: to change
such a value while the program runs, write its key in the file. After a
start with `PINSIGHT_TRACE_<DOMAIN>=STANDBY`, for example, a signal starts
tracing if the domain's section has `trace_mode = TRACING` and the file has
been changed since the start (`touch` is enough).

| Variable | What it does | Default | Read |
|---|---|---|---|
| `PINSIGHT_CONFIG_FILE` | Path of the configuration file | `pinsight_trace_config.txt` in the current directory, if there is one | at start and at each reload; also given to an INTROSPECT script as its third argument |
| `PINSIGHT_TRACE_<DOMAIN>` | Trace mode of one domain (`OPENMP`, `MPI`, `CUDA`, `HIP`, `PYTHON`): `OFF` (also `FALSE`, `0`), `STANDBY`, `MONITORING` (also `MONITOR`); any other value is `TRACING` | the file's value, else `TRACING` | at start |
| `PINSIGHT_SAMPLING_<DOMAIN>` | Sampling interval of one domain in µs; `0` = off | the file's value, else `0` | at start |
| `PINSIGHT_WINDOW` | Tracing window, `start:max_num_traces:tracing_rate:window_timeout[:window_end_action]`: the keys of `[Lexgion.default]`; `window_timeout` in wall-clock seconds, `0` = none. Examples below. With a configuration file: only `window_timeout` and its action | `0:-1:1:0` (record everything) | at start |
| `PINSIGHT_MEASURE_ENERGY` | Which ranks measure energy: `off`, `on`, `anyone_per_node`, `leader_per_node`. Overrides `[Energy] measure`, also after a reload. Needs a build with `PINSIGHT_ENERGY` | `[Energy] measure`, else `off` | at start and at each reload |
| `PINSIGHT_NODE_LEADER` | `1` on the rank that is the node leader for `leader_per_node`, any other value on the other ranks | the launcher's local rank (last table), then MPI, then a lock file | once, when a `leader_per_node` policy is first resolved |
| `PINSIGHT_RUN_ID` | Run id written in the manifest (normally exported by `scripts/pinsight-manifest.sh`) | a random id; in an MPI run every rank takes rank 0's at `MPI_Init` | at start |
| `PINSIGHT_MANIFEST_DIR` | Directory where the effective configuration is written, as `pinsight_config.<hash>.txt` | unset: no file is written | at start and at each reload |

The names `PINSIGHT_TRACE_CONFIG_FILE`, `PINSIGHT_TRACE_WINDOW` and
`PINSIGHT_TRACE_RATE` are no longer read (removed 2026-10), and nothing
warns about them.

**Debug and diagnostics.**

| Variable | What it does | Default | Read |
|---|---|---|---|
| `PINSIGHT_CALLING_CONTEXT_MAX_NODES` | Limit of the nodes of one thread's call tree (40 bytes a node). Records past it carry calling context 1, and a message at the end of the run says how many | `65536` | at start |
| `PINSIGHT_CALLING_CONTEXT_STATS` | Set (any value): at the end of the run, print to stderr the counts of records with calling context, nodes, frames walked per record and records without a walk | unset | at exit |
| `PINSIGHT_DEBUG_ACTIVITY` | Set, not `0`: CUDA and HIP log every step of the GPU activity collection to stderr with a time stamp and the CUPTI or ROCTracer return codes (for CUDA also every buffer delivered) | unset | at first use |
| `PINSIGHT_DEBUG_ENABLE` | A nonzero number: debug lines of the OpenMP domain on stdout. Today this is one line at OpenMP start; the callbacks that print more are not registered | `0` | once, when the OpenMP runtime starts PInsight |
| `PINSIGHT_NO_MPI_NODE_INFO` | Set, not `0`: at `MPI_Init`, skip the `MPI_Comm_split_type` that finds the rank's local rank and the ranks per node. The node leader then comes from `PINSIGHT_NODE_LEADER` or the launcher's variables, else a lock file | unset | at `MPI_Init` |
| `PINSIGHT_HIP_NO_KERNELNAME` | Set (any value, also `0`): HIP kernel-launch records carry no kernel name (the ROCTracer name lookup is skipped) | unset | at the first kernel launch |
| `PINSIGHT_CALLING_CONTEXT_TEST_AT` | For `test/calling_context` only | unset | at first use |

**Set by the launcher or the system.** PInsight reads these; you do not set
them for PInsight.

| Variable | Used for |
|---|---|
| `PMI_RANK`, else `OMPI_COMM_WORLD_RANK` | `mpirank` of the records before `MPI_Init` |
| `FLUX_TASK_LOCAL_ID`, `SLURM_LOCALID`, `OMPI_COMM_WORLD_LOCAL_RANK`, `MPI_LOCALRANKID`; `SLURM_NTASKS_PER_NODE`, `OMPI_COMM_WORLD_LOCAL_SIZE`, `MPI_LOCALNRANKS` | local rank and ranks per node, for the node policies (`device_activity`, `[Energy] measure`) |
| `CUDA_VISIBLE_DEVICES` | maps a CUDA device number to the physical device (`devId`), read once at CUDA start |
| `ROCR_VISIBLE_DEVICES`, else `HIP_VISIBLE_DEVICES` | offset added to the HIP device number (`devId`) |
| `FLUX_JOB_ID`, `SLURM_JOB_ID`, `FLUX_TASK_RANK`, `SLURM_PROCID`, `PMI_SIZE`, `FLUX_JOB_SIZE`, `SLURM_NTASKS`, `OMPI_COMM_WORLD_SIZE`, `OMP_NUM_THREADS` and the `*_VISIBLE_DEVICES` above | facts of the manifest (job id, rank, number of processes, binding) |
| `USER` | directory of the node lock file, `/tmp/$USER/pinsight_<name>_singleton.lock` |
| `LTTNG_HOME`, else `HOME` | `$LTTNG_HOME/lttng-traces` is the first argument of an INTROSPECT script |
| `PEAM_PAR` | `analysis/pinsight_reader.py`: number of `babeltrace2` processes that decode trace directories at once; default the smaller of the number of directories and half the CPUs |
| `ROCM_PATH` | `analysis/mpi_gpu_energy_report.py`: looks for `$ROCM_PATH/llvm/bin/llvm-cxxfilt` (default `/opt/rocm`) |

**Tracing-window examples** (`start:max:rate:window_timeout[:window_end_action]`; with no configuration file):

| Setting | Meaning |
|---------|---------|
| `0:-1:1:0` | Record all traces (default) |
| `0:100:1:0` | Record first 100 executions per region |
| `10:20:100:0` | Skip first 10, then 1-in-100 for 20 traces |
| `0:100:1:0:MONITORING` | First 100 traces, then switch to MONITORING |
| `0:-1:1:30:MONITORING` | Trace for 30 wall-clock seconds, then MONITORING |
| `0:50:1:60:INTROSPECT:10:analyze.sh:TRACING` | First 50 traces *or* 60 s, then introspect and resume |

### Config File

PInsight supports an INI-style config file for fine-grained, per-domain and per-region control.
The file is searched in this order:

1. `PINSIGHT_CONFIG_FILE` environment variable
2. `pinsight_trace_config.txt` in the current working directory

```ini
# Example: rate-limited tracing with automatic mode switch
[OpenMP.tracing]
    trace_mode = TRACING

[Lexgion.default]
    max_num_traces = 100
    tracing_rate = 1
    window_end_action = MONITORING
```

See [`doc/user/trace_config_format.md`](doc/user/trace_config_format.md) for the full config format specification.

A `[Knob]` section holds named values that the program itself reads with `pinsight_get_knob_int()`, `_double()` or `_string()`, and that a SIGUSR1 reload changes while it runs (e.g. the number of threads of a parallel region); see "`[Knob]` Section" in [`doc/user/trace_config_format.md`](doc/user/trace_config_format.md).

### Trace Manifest (provenance)

PInsight traces can be made **self-describing**: with the manifest provider
enabled (`lttng enable-event -u 'pinsight_manifest_lttng_ust:*'`), every
process periodically emits its provenance — run id, rank, binding as seen,
binary build-id, effective-config hash — directly into the trace, and the
launcher-side [`scripts/pinsight-manifest.sh`](scripts/pinsight-manifest.sh)
assembles the run-level sidecar (`run_manifest.json`: job metadata, per-node
hardware inventory, user-provided facts, trace integrity hashes), with or
without a job scheduler.

The periodic burst cadence is set in the config file (SIGUSR1-reloadable);
there is deliberately no on/off key — enabling the LTTng provider is the switch:

```ini
[Manifest]
    # seconds between periodic bursts; 0 = startup/transition bursts only (default: 10)
    interval = 10
```

A comment goes on a line of its own: text after a value is part of the
value.

See the user guide: [`doc/user/manifest.md`](doc/user/manifest.md).

### Runtime Reconfiguration via SIGUSR1

Domain modes and tracing options can be changed at runtime without restarting:

1. Edit the config file
2. Send `kill -USR1 <pid>` to the running application
3. PInsight's control thread re-reads the config and applies the modes:
   it turns the CUDA and HIP callbacks on or off, and has Python's event
   mask changed on the main thread at its next safe point; an MPI wrapper reads the new mode at its next call, and OpenMP at
   the next parallel region, where it registers the callbacks a higher mode
   needs (see "Domain Trace Modes" above)

**An unchanged file is ignored.** A file with the name and the modification
time of the last one is not read, and nothing changes in the running program.
`touch` is enough to have it read again.

**A changed file starts a new tracing window.** The window that is running
ends there, without its `window_end_action`. In the new one every region has
its full `max_num_traces` again, and every window end action can be carried
out again. So a window never mixes two configurations. The rules in detail:
[`doc/user/domain_trace_modes.md`](doc/user/domain_trace_modes.md), "A reload
of the configuration file".

---

## In-Situ Introspection (INTROSPECT)

PInsight's most distinctive feature is the **INTROSPECT** mechanism — a closed-loop workflow where the application can analyze its own performance and adapt at runtime.

### How It Works

```
Application running (TRACING mode)
  │
  ├─ Lexgion reaches max_num_traces ──→ Control thread triggered
  │                                      │
  │                                      ├─ posix_spawn(analysis_script)
  │                                      ├─ Application PAUSED
  │                                      │
  │                                      │  Script analyzes traces,
  │                                      │  writes new config,
  │                                      │  sends SIGUSR1 to resume
  │                                      │
  │                                      ├─ Config read, if a SIGUSR1 came and it has changed
  │                                      ├─ Resume modes set
  │                                      └─ Application RESUMED
  │
  └─ If resume_mode = TRACING: cycle repeats (cyclic introspection)
```

The script is run as `bash <script> <traces> <pid> <config>`: `<traces>` is
`$LTTNG_HOME/lttng-traces` (else `$HOME/lttng-traces`), `<pid>` the process
id of the application, `<config>` the path of the configuration file. A
SIGUSR1 during the pause ends it, and a changed file is read before the
application goes on: one signal is enough. The resume modes, those of the
action that started the pause, are set after the file is read, so for the
domains they name they win over the file's `trace_mode` (except OFF, which is
final). For a script that chooses the modes itself, leave the resume mode out
and write `trace_mode` in the domains' own sections (`[OpenMP.tracing]`, ...):
the changed file then sets the modes and starts the next window.

### Configuration

```ini
[Lexgion.default]
    max_num_traces = 100
    window_end_action = INTROSPECT:10:analyze.sh:TRACING
    #                  ^^^^^^^^^^  ^^  ^^^^^^^^^^  ^^^^^^^
    #                  action    timeout  script  resume_mode
```

| Field | Description |
|-------|-------------|
| `INTROSPECT` | Action keyword |
| Timeout | Seconds to wait (0 = no pause, -1 = wait indefinitely for SIGUSR1) |
| Script | Analysis script path (`-` = none) |
| Resume mode | `TRACING` (cyclic), `MONITORING`, `STANDBY`, or `OFF` |

### Cyclic Introspection

When `resume_mode = TRACING`, the introspection cycle repeats automatically. The process has
one tracing window at a time: when a new one starts, every lexgion (on every thread)
restarts its trace counter at its next execution, whichever lexgion ended the last window.
This gives evenly spaced analysis windows:

```
Cycle 1: Trace 100 events → INTROSPECT → analyze → resume
Cycle 2: Trace 100 events → INTROSPECT → analyze → resume
Cycle 3: ...
```

---

## Multi-Domain Tracing

### OpenMP Events (via OMPT)
- Thread begin/end, parallel begin/end, implicit task begin/end
- Worksharing constructs (loop, sections, single, workshare, distribute, taskloop, scope), masked/master
- Barriers: the join barrier, explicit barriers, the implicit barrier of a
  worksharing construct (taskwait, taskgroup and reduction write no record)

The other OpenMP events (tasks, target, locks, ...) are declared for the
configuration and write no record (the full list is in
[doc/user/pinsight_feature_summary.md](doc/user/pinsight_feature_summary.md),
section 1).

### MPI Events (via PMPI)
27 MPI functions, each with a begin and an end record (full list in
[doc/user/pinsight_feature_summary.md](doc/user/pinsight_feature_summary.md), section 1):

- Init (3): `MPI_Init`, `MPI_Init_thread`, `MPI_Finalize`
- Point-to-point (3): `MPI_Send`, `MPI_Recv`, `MPI_Sendrecv`
- Non-blocking point-to-point (4): `MPI_Isend`, `MPI_Irecv`, `MPI_Wait`, `MPI_Waitall`
- Collectives (17): `MPI_Barrier`, `MPI_Bcast`, and the reduce, scan, gather, scatter and all-to-all calls with their `All`, `v` and `w` forms (`MPI_Allreduce`, `MPI_Reduce_scatter`, `MPI_Exscan`, `MPI_Allgatherv`, `MPI_Alltoallw`, ...)

### CUDA Events (via CUPTI)
- Kernel launch/complete/enqueue
- Memory: malloc, free, memcpy (HtoD, DtoH, DtoD), memset
- Streams, events, context, device, synchronization

### AMD HIP/ROCm Events (via ROCTracer)
- Kernel launch (Callback API) + actual GPU execution timing (Activity API)
- Memory: memcpy (HtoD, DtoH, DtoD, HtoH) sync/async + GPU-side transfer timing
- Device/stream synchronization, device reset
- Callback and Activity records linked by `correlation_id`; CPU↔GPU clocks aligned via a one-shot calibration anchor

### Python Events (via `sys.monitoring`, PEP 669)
- Function call/return (PyFunction), named-lexgion filtering by qualified name
- Per-thread tracing with rate control, integrating into the same lexgion/mode hierarchy

### Thread Records (provider `pinsight_thread_lttng_ust`)
- Every record of every domain carries `pid` and `tid`, the OS thread id: one thread has one id in its OpenMP, MPI, CUDA, HIP and Python records
- `thread_info` — one thread's role (application, or one of PInsight's own), whether it is the main thread, and the domains that have used it with their own number of the thread (`Python:1,OpenMP:0,CUDA`); written when the thread starts, when a domain first uses it, when it ends, and for every live thread in each manifest burst
- `python3 analysis/thread_table.py <trace>` lists the threads of a trace; see [doc/user/trace_records.md](doc/user/trace_records.md)

### Calling Context (provider `pinsight_cct_lttng_ust`)
- With `calling_context = on` (for the program, a domain or one region) the OpenMP, MPI and CUDA records carry the chain of calls that led to them, as the id of a node of a call tree that is written into the trace (`cct_node` records): the same parallel region or MPI call reached on two paths is told apart
- One stack walk where a construct or a call begins (about 600 instructions, 40 to 80 ns, whatever the depth: PInsight unwinds with rules it keeps per code address); none for an MPI call or a parallel region made again from the same place; nothing while the key is off
- `python3 analysis/calling_context.py <trace>` lists the paths of every event with calls and time, as a call tree, or as folded stacks for a flame graph; on a Python thread the Python functions stand in place of the interpreter's frames; see [doc/user/calling_context.md](doc/user/calling_context.md)

### Manifest Events (provenance, provider `pinsight_manifest_lttng_ust`)
- `manifest_process` — per-process provenance burst: sequence number, reason (`init`, `mpi_init`, periodic, window/config transitions), MPI rank, executable path, window generation
- `manifest_kv` — generic `(key, value)` facts (run id, binding as seen, binary build-id, effective-config hash, launcher/GPU/host facts); new facts need no schema change
- `manifest_library` — one per loaded object (executable, shared library, vDSO) in every burst: address range, load base, build-id, path, so that an address of a record can be turned into a file, a function and a line after the run; `[Manifest] libraries = off` leaves it out; `python3 analysis/library_table.py <trace>` lists the objects and resolves addresses

---

## Analysis and Visualization

Trace-analysis artifacts live in the [`analysis/`](analysis/) folder — a Python toolkit for
PInsight CTF traces built on a common reader (`analysis/pinsight_reader.py`, requires
`babeltrace2`). It includes app-agnostic analysis scripts (load imbalance, MPI latency,
GPU data movement, halo exchange, MPI/GPU/energy reports) and all TraceCompass GUI
integration under [`analysis/tc/`](analysis/tc/) (LAMI external analyses + XML data-driven
analyses, with a one-shot `tc-setup.sh` installer). See [`analysis/README.md`](analysis/README.md)
for the full script list and usage.

| Tool | Purpose |
|------|---------|
| **[`analysis/`](analysis/)** | Python analysis scripts for PInsight traces (load imbalance, MPI latency, GPU data movement, halo exchange, energy) |
| **[`analysis/tc/`](analysis/tc/)** | TraceCompass integration: LAMI external analyses and XML analyses |
| **babeltrace2** | CLI text dump and filtering of CTF traces |
| **[Trace Compass](https://eclipse.dev/tracecompass/)** | Eclipse-based GUI for trace analysis — timeline, statistics, call graph |
| **trace.sh** | Helper script for automated LTTng session management |

---

## Documentation

User documentation lives in [`doc/user/`](doc/user/) — the PInsight user
guide; see [`doc/README.md`](doc/README.md) for the index.

| Document | Description |
|----------|-------------|
| [`doc/user/trace_config_format.md`](doc/user/trace_config_format.md) | Config file format specification |
| [`doc/user/python_sampling_and_selective_tracing.md`](doc/user/python_sampling_and_selective_tracing.md) | Python at low cost: stack sampling, tracing only the functions you name, and both together |
| [`doc/user/calling_context.md`](doc/user/calling_context.md) | Calling context: the chain of calls that led to a record; how to turn it on, read it and what it costs |
| [`doc/user/manifest.md`](doc/user/manifest.md) | Trace manifest: self-describing traces + run sidecar (`pinsight-manifest.sh`) |
| [`doc/user/trace_records.md`](doc/user/trace_records.md) | Fields of every record, thread identity (`tid`), the thread record and the thread table |
| [`doc/user/scheduler_launching.md`](doc/user/scheduler_launching.md) | Running under Flux/Slurm: per-node sessions, multi-node recipes, GPU binding |
| [`doc/user/domain_trace_modes.md`](doc/user/domain_trace_modes.md) | Domain trace modes and benchmark results |
| [`doc/user/rate-limit-tracing.md`](doc/user/rate-limit-tracing.md) | Rate-controlled tracing |
| [`doc/user/python_trace_config.md`](doc/user/python_trace_config.md) | Python tracing configuration reference |

---

## License

See [LICENSE](LICENSE) for details.
