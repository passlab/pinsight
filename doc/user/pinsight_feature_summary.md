# PInsight: Feature and Capability Summary

PInsight is a dynamic, asynchronous tracing library for parallel applications using OpenMP, MPI, CUDA, HIP and Python. It receives runtime events through each runtime's tool interface (OMPT, PMPI, CUPTI, ROCTracer, `sys.monitoring`), redirects them to [LTTng UST](https://lttng.org) for high-performance asynchronous trace collection, and provides flexible runtime configuration to minimize overhead.

---

## 1. Multi-Domain Tracing

PInsight traces five domains, each through the tool interface of its runtime. A domain is in the library when its build option is on (section 12) and is registered at start; CUDA and HIP only if their runtime library is found (`libcuda.so`, `libroctracer64.so`), with a warning otherwise.

| Domain | Interposition API | Mechanism | Key Source |
|--------|------------------|-----------|------------|
| **OpenMP** | [OMPT](https://www.openmp.org/wp-content/uploads/ompt-tr.pdf) | `ompt_set_callback()` — callbacks for 9 of the 35 OpenMP events | [ompt_callback.c](file:///home/yyan7/work/tools/pinsight/src/ompt_callback.c) |
| **MPI** | [PMPI](https://www.open-mpi.org/faq/?category=perftools#PMPI) | Link-time wrapper interposition | [pmpi_mpi.c](file:///home/yyan7/work/tools/pinsight/src/pmpi_mpi.c) (27 MPI functions) |
| **CUDA** | [CUPTI](https://docs.nvidia.com/cuda/cupti/) | `cuptiSubscribe()` + callback | [cupti_callback.c](file:///home/yyan7/work/tools/pinsight/src/cupti_callback.c) |
| **HIP** | ROCTracer | Callback API for the HIP calls, activity records for the GPU side | [roctracer_callback.c](file:///home/yyan7/work/tools/pinsight/src/roctracer_callback.c) |
| **Python** | `sys.monitoring` (PEP 669, CPython 3.12+) | Callbacks registered by the launcher `python3 -m pinsight script.py`; stack samples from a sampler thread | [pysysmon_callback.c](file:///home/yyan7/work/tools/pinsight/src/pysysmon_callback.c), [pysysmon_sampler.c](file:///home/yyan7/work/tools/pinsight/src/pysysmon_sampler.c), [pinsight.py](file:///home/yyan7/work/tools/pinsight/src/pinsight.py) |

### OpenMP Events Traced (via OMPT)
The OpenMP domain declares 35 events, one per OMPT callback. PInsight registers a callback for 9 of them, and only these write records:
- Thread begin/end (`omp_thread_begin`, `omp_thread_end`)
- Parallel begin/end, implicit task begin/end (`omp_parallel_begin`, `omp_parallel_end`, `omp_implicit_task`)
- Worksharing constructs (`omp_work`): loop, sections, single, workshare, distribute, taskloop, scope
- Masked and master (`omp_masked`)
- Barriers (`omp_sync_region`, `omp_sync_region_wait`): the join barrier of a parallel region, explicit barriers, and the implicit barrier at the end of a worksharing construct. Taskwait, taskgroup and reduction regions write no record

The other 26 events (tasks and task dependences, dispatch, reduction, mutex, lock, flush, target and device, cancel, error, control_tool) are declared for the configuration, but no callback is registered for them and they write no record. Two of them, `omp_task_create` and `omp_task_schedule`, are on by default in `[OpenMP.tracing]`.

### MPI Functions Traced (via PMPI)
27 functions, each with a begin and an end record (the groups are the subdomains of [trace_domain_MPI.h](file:///home/yyan7/work/tools/pinsight/src/trace_domain_MPI.h)):
- Init (3): `MPI_Init`, `MPI_Init_thread`, `MPI_Finalize`
- Point-to-point (3): `MPI_Send`, `MPI_Recv`, `MPI_Sendrecv`
- Non-blocking point-to-point (4): `MPI_Isend`, `MPI_Irecv`, `MPI_Wait`, `MPI_Waitall`
- Collectives (17): `MPI_Barrier`, `MPI_Bcast`, `MPI_Reduce`, `MPI_Allreduce`, `MPI_Reduce_scatter`, `MPI_Reduce_scatter_block`, `MPI_Scan`, `MPI_Exscan`, `MPI_Gather`, `MPI_Gatherv`, `MPI_Scatter`, `MPI_Scatterv`, `MPI_Allgather`, `MPI_Allgatherv`, `MPI_Alltoall`, `MPI_Alltoallv`, `MPI_Alltoallw`

### CUDA Operations Traced (via CUPTI)
- Kernel launch/complete/enqueue
- Memory: malloc, free, memcpy (HtoD, DtoH, DtoD, HtoH), memset, managed memory
- Streams, events, context, device, synchronization
- Graphs, modules, unified memory, NVTX markers

### HIP Operations Traced (via ROCTracer)
- Kernel launch (`hipLaunchKernel`), with the kernel's execution on the GPU from the activity records
- Memory: `hipMalloc`, `hipFree`, `hipMemcpy` (an event switch per kind: HtoD, DtoH, DtoD, HtoH), `hipMemcpyAsync`, with each copy on the GPU from the activity records
- Synchronization: `hipDeviceSynchronize`, `hipStreamSynchronize`

What HIP does not have yet is in section 13.

### Python Operations Traced (via `sys.monitoring`)
- Function begin/end (`pysysmon_py_func`: records `function_begin`, `function_end`)
- Calls of C functions (`pysysmon_c_func`: records `c_call_begin`, `c_call_end`)
- Stack samples from a sampler thread when `interval_us` in `[Python.sampling]` (or `[Sampling.default]`) is not 0 (`stack_sample`, with `code_manifest` records that name the sampled code)
- Code that runs during an import is not traced unless `trace_during_import = on`; the event `pysysmon_import` is declared and writes no record

Details in [python_trace_config.md](python_trace_config.md) and [python_sampling_and_selective_tracing.md](python_sampling_and_selective_tracing.md).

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
| **Domain (default)** | Mode (OFF/STANDBY/MONITORING/TRACING), punit range, event enable/disable defaults | `[OpenMP.tracing]` |
| **Domain (punit)** | Per-punit-set event overrides | `[OpenMP.thread(0-3)]` |
| **Lexgion (default)** | Global rate defaults | `[Lexgion.default]` |
| **Lexgion (domain-default)** | Per-domain lexgion defaults | `[Lexgion(OpenMP).default]` |
| **Lexgion (address)** | Per-code-region rate + events | `[Lexgion(0x4010bd)]` |

A punit set takes effect today only on a Lexgion section header (`[Lexgion(0x4010bd)] : OpenMP.thread(0-3)`). A `[Domain.PunitKind(Set)]` section has no run-time effect yet. The punit range in `[Domain.tracing]` (`OpenMP.thread = (0-3)`) selects nothing on its own: it only limits the numbers a Lexgion header's set can match ([trace_config_format.md](trace_config_format.md)).

### 4.2 Configuration Sources

1. **Environment variables** — Domain modes (`PINSIGHT_TRACE_OPENMP=OFF`), rate sampling (`PINSIGHT_WINDOW=0:100:1`), energy toggles
2. **Config file** — Enhanced INI format with SET/RESET/REMOVE actions, inheritance, and punit constraints

### 4.3 Config File Features
- **3-action model**: SET (merge), RESET (revert to defaults), REMOVE (delete config)
- **Inheritance**: implicit, nothing to write in the header: a Lexgion section starts from `[Lexgion(Domain).default]` when the file has one, otherwise from `[Domain.tracing]` and `[Lexgion.default]`
- **Punit constraints**: Cross-domain punit filtering (`[Lexgion(0x4010bd)] : OpenMP.thread(0-3), MPI.rank(0)`)
- **Multi-address lexgions**: `[Lexgion(0x400500, 0x400600, 0x400700)]`
- **Wildcard removal**: `[REMOVE OpenMP.thread(*)]`

---

## 5. Four Domain Trace Modes

Each domain (OpenMP, MPI, CUDA, HIP, Python) is in one of four modes. The mode is set by `trace_mode` in `[Domain.tracing]`, else by `trace_mode` in `[Tracing.default]`, else it is TRACING; `PINSIGHT_TRACE_<DOMAIN>` is read once at start, after the file, and overrides it. Details in [domain_trace_modes.md](domain_trace_modes.md).

| Mode | Description | Overhead |
|------|-------------|----------|
| **OFF** | PInsight's hooks into the domain's runtime are taken out as far as that runtime allows; no records. Final for the domain | None where the hooks can be taken out; as STANDBY where they cannot |
| **STANDBY** | Stays hooked in with as little as the runtime needs, so that a later switch to a higher mode can take effect; no event is looked at, no records | Near zero |
| **MONITORING** | Counts the executions of each region (lexgion); no configuration lookup, no records | Low |
| **TRACING** | Counts, resolves the region's configuration, decides whether this execution is traced (`max_num_traces`, `tracing_rate`, punit filter, event switches) and writes its LTTng records | Normal |

INTROSPECT is not a mode: it is a window end action (section 7) that pauses the program and then sets the modes it names.

**OFF is final.** A domain that is OFF once PInsight has read its configuration at start, or that a reload or a window end action switches to OFF later, stays OFF for the rest of the run. A later request for another mode is ignored, with the message `the <Domain> domain is OFF for the rest of the run`; a domain that is to be switched on later starts in STANDBY.

What OFF and STANDBY are in each domain:

- **OpenMP**: OFF at start: the tool's initializer returns 0, and PInsight does not attach to the OpenMP runtime. OFF set while the program runs: as STANDBY, because the runtime cannot detach a tool then. STANDBY: only `parallel_begin` and the two thread callbacks are registered. A callback, once registered, stays registered
- **CUDA**: OFF at start: no CUPTI subscription. OFF set later: callbacks disabled, then `cuptiUnsubscribe`. STANDBY: subscribed, every callback disabled
- **HIP**: as CUDA, with ROCTracer: callbacks disabled, activity pool closed
- **MPI**: the wrappers cannot be taken out; a wrapper tests the mode and calls the PMPI function, so OFF costs what STANDBY costs
- **Python**: OFF at start: nothing registered with `sys.monitoring`. OFF set later: event mask cleared, callbacks unregistered, tool id freed. STANDBY: callbacks registered, event mask empty

The cost per event of each mode in each domain is in [overhead.md](overhead.md).

### Benchmark Results (Jacobi 512×512, 6-core Xeon)

Measured before 2026-12-02 with a PInsight library built without optimization, and before the changes to the mode switch of 2026-12. They compare the modes for a whole application; see [overhead.md](overhead.md) for today's cost per event.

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

The process has one tracing window at a time. It ends when a region has been traced `max_num_traces` times, or, if `[Lexgion.default]` has `window_timeout = N`, after N seconds, whichever comes first. `window_end_action` then switches the domains to the modes it names:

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

With no configuration file, the same through the environment: `PINSIGHT_WINDOW=0:100:1:0:MONITORING` (`start:max:rate:window_timeout:action`, `0` = no timeout). When a file is read, only the variable's `window_timeout` and the action at that timeout take effect at start; its other fields take effect only after the first reload of a changed file, for the keys that `[Lexgion.default]` in the file does not write.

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
3. After a SIGUSR1, the configuration file is read if it has changed. Then the domain modes switch to the resume mode, and the application goes on. With `TRACING` the window starts again: trace, pause, trace the next window

PInsight does not rotate the LTTng session; the trace directory is where LTTng writes its sessions by default.

SIGUSR1 ends the pause early, and one signal is enough for a script that has changed the configuration file. The resume mode is set after the file is read, so for the domains it names it wins over the file's `trace_mode`, except `OFF`, which is final. Without a resume mode the changed file sets the modes and starts the next window.

With no configuration file, the same through the environment: `PINSIGHT_WINDOW=0:100:10:0:INTROSPECT:60:analyze_traces.sh:TRACING`

## 8. Runtime Reconfiguration (SIGUSR1)

Live reconfiguration without restarting the application:

1. Edit config file
2. `kill -USR1 <pid>`
3. PInsight's control thread reads the file, if it has changed, and applies it

The signal handler only does what is safe in a signal handler: it notes a reload request and posts a semaphore. PInsight's control thread, which sleeps on that semaphore (and blocks SIGUSR1 itself), then does the reload while the application runs on; it waits for no application thread ([pinsight_control_thread.c](file:///home/yyan7/work/tools/pinsight/src/pinsight_control_thread.c)). It:

- looks at the file (`PINSIGHT_CONFIG_FILE`, else `pinsight_trace_config.txt` in the current directory): if its name and its modification time are those of the last one, the reload ends here and nothing changes;
- reads it and starts a new tracing window: a window that is running ends without its action, every region counts its traces from 0 again (at its next execution), every window end action can be carried out again, and the `window_timeout` clock starts from now;
- applies `[Energy] measure`, and writes the effective configuration to `PINSIGHT_MANIFEST_DIR` when that is set;
- applies the domain modes and event switches: CUDA and HIP callbacks are enabled or disabled at once; MPI takes the new mode at a thread's next MPI call; OpenMP at the next parallel region a thread begins outside a traced region tree; Python at the main thread's next safe point, where the `sys.monitoring` event mask is changed;
- wakes the sampler threads, so that a new sampling interval takes effect, and writes a manifest burst.

A reload is read on top of the configuration the process has: a key deleted from the file keeps its value; the RESET and REMOVE actions (section 4.3) take a section's values back. Two exceptions: `[Lexgion(Domain).default]` starts again from `[Lexgion.default]` and `[Domain.tracing]` at each reload, so a key deleted there goes back to their value, and a named section (`[Lexgion(Domain:name)]`) that is deleted from the file no longer applies. `PINSIGHT_TRACE_<DOMAIN>`, `PINSIGHT_SAMPLING_<DOMAIN>` and `PINSIGHT_WINDOW` are not read again: to change such a value while the program runs, write its key in the file. A domain that is OFF stays OFF (section 5). During an INTROSPECT pause, SIGUSR1 also ends the pause (section 7). The rules in detail: [domain_trace_modes.md](domain_trace_modes.md), "A reload of the configuration file".

---

## 9. Low-Overhead Design

| Technique | Description |
|-----------|-------------|
| **Lazy config resolution** | A thread's lexgion keeps a pointer to its resolved configuration, checked against `config_change_counter` (raised when a changed file is read and when a cyclic window starts again) — one integer compare where the trace decision is made; the trace count restarts at the same place |
| **Hierarchical early exit** | domain mode → event enabled → punit match → lexgion rate — each level can skip remaining work |
| **Nesting optimization** | A worksharing or masked construct without a section of its own takes the trace decision of its parallel region, from the implicit task's record; one with a `[Lexgion(address)]` section of its own (not combined with its parallel construct) gets its own lexgion and decision, and the barrier at the end of a worksharing construct uses that decision (`enclosing_work_lgp`) |
| **Asynchronous I/O** | LTTng ring-buffer decouples trace emission from disk I/O |
| **OFF** | PInsight's hooks are taken out where the runtime allows it. OpenMP OFF at start: the tool does not attach. CUDA: `cuptiUnsubscribe`. HIP: callbacks disabled, activity pool closed. Python: callbacks unregistered, tool id freed. Not for MPI (the wrappers stay; each tests the mode and calls the PMPI function) and not for OpenMP switched OFF while the program runs (the callbacks stay registered): there OFF costs what STANDBY costs (section 5) |

---

## 10. Additional Features

| Feature | Description | Build Flag |
|---------|-------------|------------|
| **Energy monitoring** | One energy counter per CPU package from sysfs: powercap `intel-rapl:N/energy_uj` (Intel, and AMD on current kernels) or the `amd_energy` hwmon counters, not both. With `PINSIGHT_ENERGY_AMD_GPU`, also each AMD GPU/APU's counter through AMD-SMI (on MI300A the whole APU). The Variorum backend (`PINSIGHT_ENERGY_VARIORUM`) is a stub that reports itself unavailable. A backend none of whose counters is readable (often root-only) is skipped, and the next one is tried | `PINSIGHT_ENERGY` |
| **Lexgion bookkeeping** | Per-thread lexgion stack with push/pop, counter tracking, code-region identification by address + type | Always on |
| **Library lifecycle tracing** | Enter/exit tracepoints via constructor/destructor attributes | Always on |

---

## 11. Analysis and Visualization

| Tool | Purpose |
|------|---------|
| **babeltrace** | CLI text dump of CTF traces |
| **Trace Compass** | Eclipse-based GUI for trace analysis and visualization |
| **analysis/** | Python analysis scripts for PInsight traces (load imbalance, MPI latency, GPU data movement, calling context, ...) and their TraceCompass integration (`analysis/tc/`); see [analysis/README.md](../../analysis/README.md) |
| **trace.sh** | Helper script for LTTng session setup and trace collection |

---

## 12. Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `PINSIGHT_OPENMP` | TRUE | OpenMP OMPT tracing |
| `PINSIGHT_MPI` | TRUE | MPI PMPI tracing; cmake stops if it finds no MPI |
| `PINSIGHT_CUDA` | TRUE | CUDA CUPTI tracing; cmake stops if it finds no CUDA toolkit |
| `PINSIGHT_HIP` | FALSE | AMD HIP/ROCm tracing through ROCTracer, under `ROCM_PATH` (default `/opt/rocm`) |
| `PINSIGHT_PYTHON` | FALSE | Python tracing through `sys.monitoring` and stack sampling (CPython 3.12+): the extension `_pinsight_python` and the launcher package `pinsight/` |
| `PINSIGHT_CALLING_CONTEXT` | TRUE | Records can carry their calling context; off at run time unless the configuration says `calling_context = on` |
| `PINSIGHT_ENERGY` | FALSE | Energy records from the CPU package counters in sysfs (`powercap` `intel-rapl`, `amd_energy`); off at run time unless `[Energy] measure` or `PINSIGHT_MEASURE_ENERGY` turns it on |
| `PINSIGHT_ENERGY_AMD_GPU` | FALSE | Adds AMD GPU/APU energy through AMD-SMI; turns on `PINSIGHT_ENERGY` |
| `PINSIGHT_ENERGY_VARIORUM` | FALSE | Adds a node-energy backend through Variorum, a stub that reports itself unavailable; turns on `PINSIGHT_ENERGY` |
| `PINSIGHT_THREAD_TLS_INITIAL_EXEC` | FALSE | PInsight's per-thread pointer in the initial-exec TLS model (two loads, no call); needs room in the static TLS area when `libpinsight.so` is loaded with `dlopen` |

What each option needs at build and run time, and example cmake lines, are in the README, "Build Options".

---

## 13. Features Not Yet Implemented / Partial

| Feature | Status |
|---------|--------|
| **HIP/ROCm tracing** | Partial. Built with `PINSIGHT_HIP`, through ROCTracer ([roctracer_callback.c](file:///home/yyan7/work/tools/pinsight/src/roctracer_callback.c)): seven HIP calls are recorded (`hipLaunchKernel`, `hipMemcpy`, `hipMemcpyAsync`, `hipMalloc`, `hipFree`, `hipDeviceSynchronize`, `hipStreamSynchronize`; 10 of the 52 HIP event names the configuration knows), with the GPU time of kernels and copies from the activity records. Not on the mode-switch rule of the other domains yet: the exit callback tests the mode, so a call that is open while the mode is lowered loses its end record. The overhead script (`test/overhead/`) has no HIP unit |
| **MPI coverage** | 27 of the 47 MPI functions named in the configuration have PMPI wrappers. Named but not recorded: `MPI_Test`; communicator, datatype and time functions (`MPI_Comm_rank`, `_size`, `_split`, `_create`, `_dup`, `MPI_Type_commit`, `MPI_Type_free`, `MPI_Wtime`, `MPI_Wtick`); one-sided (`MPI_Win_create`, `_lock`, `_unlock`, `MPI_Put`, `MPI_Get`, `MPI_Accumulate`); I/O (`MPI_File_open`, `_close`, `_read`, `_write`) |
| **User-defined API tracing** | Not implemented. (The `USER_LEXGION` lexgion class was removed together with the class enum: a lexgion now carries its domain's index.) |
| **Energy integration with traces** | Partial. Energy records (provider `energy_pinsight_lttng_ust`: `energy_enter`, `energy_exit`, with the CPU socket and GPU counters) are written at the start and the end of the run, and when a reload switches `[Energy] measure` on or off; there is no energy reading per region or per tracing window |
