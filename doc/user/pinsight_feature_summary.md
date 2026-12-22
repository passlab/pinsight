# PInsight: Feature and Capability Summary

PInsight is a dynamic, asynchronous tracing library for parallel applications using OpenMP, MPI, and CUDA. It intercepts runtime events via standard APIs, redirects them to [LTTng UST](https://lttng.org) for high-performance asynchronous trace collection, and provides flexible runtime configuration to minimize overhead.

---

## 1. Multi-Domain Tracing

PInsight traces three parallel programming domains via native interposition APIs:

| Domain | Interposition API | Mechanism | Key Source |
|--------|------------------|-----------|------------|
| **OpenMP** | [OMPT](https://www.openmp.org/wp-content/uploads/ompt-tr.pdf) | `ompt_set_callback()` — 35+ event callbacks | [ompt_callback.c](file:///home/yyan7/work/tools/pinsight/src/ompt_callback.c) (1733 lines) |
| **MPI** | [PMPI](https://www.open-mpi.org/faq/?category=perftools#PMPI) | Link-time wrapper interposition | [pmpi_mpi.c](file:///home/yyan7/work/tools/pinsight/src/pmpi_mpi.c) (8 MPI functions) |
| **CUDA** | [CUPTI](https://docs.nvidia.com/cuda/cupti/) | `cuptiSubscribe()` + callback | [cupti_callback.c](file:///home/yyan7/work/tools/pinsight/src/cupti_callback.c) |

### OpenMP Events Traced (via OMPT)
- Thread begin/end, parallel begin/end, implicit task begin/end
- Work constructs (`omp for`, `sections`, `single`, `distribute`), masked/master
- Synchronization: barriers, taskwait, taskgroup, sync_region_wait
- Tasks: task_create, task_schedule
- Target offload, device init/finalize/load/unload
- Mutex, lock, flush, cancel, reduction, dispatch

### MPI Functions Traced (via PMPI)
- `MPI_Init`, `MPI_Init_thread`, `MPI_Finalize`
- `MPI_Send`, `MPI_Recv`, `MPI_Barrier`, `MPI_Reduce`, `MPI_Allreduce`

### CUDA Operations Traced (via CUPTI)
- Kernel launch/complete/enqueue
- Memory: malloc, free, memcpy (HtoD, DtoH, DtoD, HtoH), memset, managed memory
- Streams, events, context, device, synchronization
- Graphs, modules, unified memory, NVTX markers

### Planned: HIP Support
An [HIP event config template](file:///home/yyan7/work/tools/pinsight/src/HIP_trace.config.install) exists with 50+ events defined (kernel, memory, stream, graph, etc.), but the runtime tracing backend is not yet implemented.

---

## 2. Extensible Domain Registration (DSL)

Domains are registered at initialization via a compile-time DSL macro system in [trace_domain_dsl.h](file:///home/yyan7/work/tools/pinsight/src/trace_domain_dsl.h):

```c
TRACE_DOMAIN_BEGIN("OpenMP", TRACE_EVENT_ID_NATIVE)
  TRACE_PUNIT("team", 0, MAX_TEAMS, openmp_punit_team_num)
  TRACE_PUNIT("thread", 0, MAX_THREADS, openmp_punit_thread_num)
  TRACE_SUBDOMAIN_BEGIN("parallel")
    TRACE_EVENT("omp_parallel_begin", 1, native_id, callback)
  TRACE_SUBDOMAIN_END()
TRACE_DOMAIN_END()
```

This populates `domain_info_table[]` with events, punits, and subdomains — enabling the config parser to validate event names and punit ranges at parse time.

---

## 3. Tracing Backend: LTTng UST

All trace data is emitted via [LTTng UST](https://lttng.org) tracepoints, providing:

- **Asynchronous collection**: Tracepoints write to per-CPU shared-memory ring buffers; a separate daemon writes to disk — no direct I/O in the application's hot path
- **Zero overhead when no session**: If no `lttng` session is active, tracepoint calls hit a fast-path no-op
- **CTF output format**: Traces are in Common Trace Format, compatible with babeltrace and Trace Compass

Tracepoint providers are defined in:
- [ompt_lttng_ust_tracepoint.h](file:///home/yyan7/work/tools/pinsight/src/ompt_lttng_ust_tracepoint.h) — OpenMP events
- [pmpi_lttng_ust_tracepoint.h](file:///home/yyan7/work/tools/pinsight/src/pmpi_lttng_ust_tracepoint.h) — MPI events
- [cupti_lttng_ust_tracepoint.h](file:///home/yyan7/work/tools/pinsight/src/cupti_lttng_ust_tracepoint.h) — CUDA events
- [enter_exit_lttng_ust_tracepoint.h](file:///home/yyan7/work/tools/pinsight/src/enter_exit_lttng_ust_tracepoint.h) — Library lifecycle

---

## 4. Configuration System

### 4.1 Hierarchical Scopes

Configuration is organized from coarsest to finest:

| Scope | Controls | Example |
|-------|----------|---------|
| **Domain (default)** | Mode (OFF/MONITORING/TRACING), punit range, event enable/disable defaults | `[OpenMP.tracing]` |
| **Domain (punit)** | Per-punit-set event overrides | `[OpenMP.thread(0-3)]` |
| **Lexgion (default)** | Global rate defaults | `[Lexgion.default]` |
| **Lexgion (domain-default)** | Per-domain lexgion defaults | `[Lexgion(OpenMP).default]` |
| **Lexgion (address)** | Per-code-region rate + events | `[Lexgion(0x4010bd)]` |

### 4.2 Configuration Sources

1. **Environment variables** — Domain modes (`PINSIGHT_TRACE_OPENMP=OFF`), rate sampling (`PINSIGHT_WINDOW=0:100:1`), energy toggles
2. **Config file** — Enhanced INI format with SET/RESET/REMOVE actions, inheritance, and punit constraints

### 4.3 Config File Features
- **3-action model**: SET (merge), RESET (revert to defaults), REMOVE (delete config)
- **Inheritance**: implicit, nothing to write in the header: a Lexgion section starts from `[Lexgion(Domain).default]` when the file has one, otherwise from `[Domain.tracing]` and `[Lexgion.default]`
- **Punit constraints**: Cross-domain punit filtering (`[OpenMP.thread(0-3)] : MPI.rank(0), CUDA.device(0)`)
- **Multi-address lexgions**: `[Lexgion(0x400500, 0x400600, 0x400700)]`
- **Wildcard removal**: `[REMOVE OpenMP.thread(*)]`

---

## 5. Three Domain Trace Modes

| Mode | Description | Overhead |
|------|-------------|----------|
| **OFF** | Callbacks deregistered at runtime level | Zero per-event |
| **MONITORING** | Bookkeeping active (lexgion tracking, counters); no LTTng output | Low |
| **TRACING** | Full LTTng tracepoint emission | Normal |

Per-domain deregistration mechanisms:
- **OpenMP**: `ompt_set_callback(event, NULL)` — runtime stops dispatching
- **CUDA**: `cuptiEnableCallback(0, ...)` — native CUPTI disable
- **MPI**: Early-return guard (PMPI wrappers can't be deregistered at link time)

### Benchmark Results (Jacobi 512×512, 6-core Xeon)

| Config | 1T | 4T | 6T |
|--------|-----|-----|-----|
| OFF | +0.3% | −0.7% | +3.1% |
| MONITORING | −0.1% | +2.5% | −2.2% |
| TRACING (no session) | +0.5% | +2.4% | +4.8% |
| TRACING (with session) | +0.6% | +6.3% | +23.9% |
| Rate-limited (50:100) | +0.1% | +1.3% | +10.6% |

---

## 6. Rate-Based Sampling

Per-lexgion rate control via a triple:

| Parameter | Description | Default |
|-----------|-------------|---------|
| `trace_starts_at` | Skip N executions before tracing | 0 |
| `max_num_traces` | Stop after N traces (−1 = unlimited) | −1 |
| `tracing_rate` | Trace 1-in-N executions | 1 |

A region executed 10,000 times with `rate=100, max=50` produces only **50 traces** — a 200× I/O reduction.

---

## 7. Automatic Mode Switching (`window_end_action`)

A tracing window ends when a region has been traced `max_num_traces` times, or, if `[Lexgion.default]` has `window_timeout = N`, after N seconds, whichever comes first. `window_end_action` then switches the domains to the modes it names:

```ini
[Lexgion.default]
    max_num_traces = 100
    # every domain to MONITORING
    window_end_action = MONITORING

[Lexgion(0x400500)]
    max_num_traces = 50
    # per domain
    window_end_action = OpenMP:MONITORING, MPI:OFF
```

A mode alone switches every domain; `Domain:MODE` pairs switch only the domains they name. A domain the action switches to OFF stays OFF for the rest of the run. Write a comment on a line of its own: the parser takes everything after `=` as the value, and a mode followed by `# ...` is read as TRACING.

With no configuration file, the same through the environment: `PINSIGHT_WINDOW=0:100:1:0:MONITORING` (`start:max:rate:window_timeout:action`, `0` = no timeout). When a file is read, only the variable's `window_timeout` and the action at that timeout take effect at present.

### INTROSPECT Action

`window_end_action` also takes an **INTROSPECT** action for introspect-analyze-resume workflows:

```ini
[Lexgion.default]
    max_num_traces = 100
    window_end_action = INTROSPECT:60:analyze_traces.sh:TRACING
```

| Field | Description |
|-------|-------------|
| `INTROSPECT` | Action keyword |
| `60` | Pause in seconds, ended early by SIGUSR1 (`0` = no pause, `-1` = until SIGUSR1) |
| `analyze_traces.sh` | Script to launch (`-` = none) |
| `TRACING` | Mode after the pause: `OFF`, `STANDBY`, `MONITORING` or `TRACING` for every domain, or `Domain:MODE` pairs. Without it the modes stay as they are |

When INTROSPECT fires:
1. The **user script** is started with `bash`, with arguments `<trace_dir> <app_pid> <config_file>`: `$LTTNG_HOME/lttng-traces` (or `$HOME/lttng-traces`), the process id, and `PINSIGHT_CONFIG_FILE` (or `pinsight_trace_config.txt`). `LD_PRELOAD` and `OMP_TOOL_LIBRARIES` are removed from its environment
2. The application threads **pause** at their next PInsight callback, until SIGUSR1 or the end of the pause
3. On resume, domain modes switch to the resume mode. With `TRACING` the window starts again: trace, pause, trace the next window

PInsight does not rotate the LTTng session; the trace directory is where LTTng writes its sessions by default.

SIGUSR1 ends the pause early. At present it does not also reload the configuration file at that point; a second `kill -USR1` after the resume does.

With no configuration file, the same through the environment: `PINSIGHT_WINDOW=0:100:10:0:INTROSPECT:60:analyze_traces.sh:TRACING`

## 8. Runtime Reconfiguration (SIGUSR1)

Live reconfiguration without restarting the application:

1. Edit config file
2. `kill -USR1 <pid>`
3. PInsight re-reads config, registers/deregisters callbacks dynamically

Uses a flag-based async-signal-safe mechanism: the signal handler sets `config_reload_requested`; actual reload happens at the next callback safe point.

---

## 9. Low-Overhead Design

| Technique | Description |
|-----------|-------------|
| **Lazy config resolution** | Thread-local cached config pointer validated against `trace_config_change_counter` — one integer compare per event |
| **Hierarchical early exit** | domain mode → event enabled → punit match → lexgion rate — each level can skip remaining work |
| **Nesting optimization** | Common nested regions (work, masked) piggyback on parent's trace decision via thread-local `enclosing_work_lgp` |
| **Asynchronous I/O** | LTTng ring-buffer decouples trace emission from disk I/O |
| **Zero-overhead OFF** | Real callback deregistration at the runtime level |

---

## 10. Additional Features

| Feature | Description | Build Flag |
|---------|-------------|------------|
| **Energy monitoring** | Intel RAPL via sysfs powercap (cores, GPU, package, RAM, psys) | `PINSIGHT_ENERGY` |
| **Lexgion bookkeeping** | Per-thread lexgion stack with push/pop, counter tracking, code-region identification by address + type | Always on |
| **Library lifecycle tracing** | Enter/exit tracepoints via constructor/destructor attributes | Always on |

---

## 11. Analysis and Visualization

| Tool | Purpose |
|------|---------|
| **babeltrace** | CLI text dump of CTF traces |
| **Trace Compass** | Eclipse-based GUI for trace analysis and visualization |
| **PEAM** | [Python-based analysis scripts](https://github.com/passlab/peam) for PInsight traces |
| **trace.sh** | Helper script for LTTng session setup and trace collection |

---

## 12. Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `PINSIGHT_OPENMP` | TRUE | OpenMP OMPT tracing |
| `PINSIGHT_MPI` | FALSE | MPI PMPI tracing |
| `PINSIGHT_CUDA` | TRUE | CUDA CUPTI tracing |
| `PINSIGHT_ENERGY` | FALSE | RAPL energy monitoring |

---

## 13. Features Not Yet Implemented / Partial

| Feature | Status |
|---------|--------|
| **HIP/ROCm tracing** | Config template exists; runtime backend not implemented |
| **MPI coverage** | 8 of 40+ defined events have PMPI wrappers (Init, Send, Recv, Barrier, Reduce, Allreduce, Finalize) |
| **CUDA mode deregistration** | `pinsight_sync_cuda_callbacks()` exists but not fully wired into SIGUSR1 reload path |
| **User-defined API tracing** | Not implemented. (The `USER_LEXGION` lexgion class was removed together with the class enum: a lexgion now carries its domain's index.) |
| **Energy integration with traces** | RAPL reading functions exist but not integrated into LTTng tracepoints |
