# Domain Trace Modes

Each domain (OpenMP, MPI, CUDA, HIP, Python) is in one of four modes. The
mode is the coarsest control PInsight has: it decides whether PInsight is
hooked into the domain's runtime at all, whether it looks at the domain's
events, and whether it writes records. A mode can be set when the program
starts and changed while it runs.

This document describes the modes as the code implements them. The syntax of
the configuration file is in [trace_config_format.md](trace_config_format.md),
what a mode costs per event in [overhead.md](overhead.md).

## The four modes

| Mode | What PInsight does in the domain | Records | Can be left |
|------|----------------------------------|---------|-------------|
| **OFF** | Nothing. Its hooks into the domain's runtime are taken out as far as that runtime allows | none | no: OFF is final |
| **STANDBY** | Stays hooked in, with as little as the runtime needs so that a switch to a higher mode can take effect. No event is looked at | none | yes |
| **MONITORING** | Counts the executions of each region (lexgion). No configuration lookup, no rate decision | none | yes |
| **TRACING** | Counts, resolves the region's configuration, decides whether this execution is traced (`max_num_traces`, `tracing_rate`, punit filter, event switches) and writes its records. The default | yes | yes |

TRACING without a recording LTTng session costs everything up to the
tracepoint; with a session it also costs the write of each record. These
are the cases "TRACING, no session" and "TRACING, session" of
[overhead.md](overhead.md).

**OFF is final.** A domain that is OFF when PInsight has read its
configuration at start, or that is switched to OFF later, stays OFF for the
rest of the run, in every domain. A later request for another mode is
ignored, with the message `the <Domain> domain is OFF for the rest of the
run`. A domain that is to be switched on later starts in STANDBY.

## What a mode is in each domain

| Domain | OFF | STANDBY | MONITORING | TRACING |
|--------|-----|---------|------------|---------|
| **OpenMP** | At start: PInsight does not attach to the OpenMP runtime (the tool's initializer returns 0). Set while the program runs: as STANDBY, the runtime cannot detach a tool then; PInsight says so once | `parallel_begin` and the two thread callbacks are registered. A region that begins is not followed | and `parallel_end`: regions are counted on the thread that begins them | all callbacks: regions, implicit tasks, worksharing and masked constructs, barriers |
| **MPI** | The wrapper tests the mode and calls the MPI library | the same | the call is counted | and its begin and end records are written |
| **CUDA** | At start: no CUPTI subscription. Set while the program runs: callbacks disabled, then unsubscribed | subscribed, every callback disabled | callbacks enabled, calls counted | and their records written; device activity is collected if `device_activity` says so |
| **HIP** | as CUDA, with roctracer: callbacks disabled, activity pool closed | callbacks disabled | callbacks enabled, calls counted | and their records written |
| **Python** | At start: nothing is registered with `sys.monitoring`. Set while the program runs: event mask cleared, callbacks unregistered, tool id freed | callbacks registered, event mask empty: the interpreter calls nothing | function events only: a call is counted at its begin; the end of a function is switched off in the interpreter at the function's first call | function events and C-call events, as the event switches say |

What remains per event in OFF and STANDBY (measured, see
[overhead.md](overhead.md)):

| Domain | OFF | STANDBY |
|--------|-----|---------|
| OpenMP | nothing when set at start; as STANDBY when set later | what the OpenMP runtime does once a tool is attached (337 instructions per parallel region, 237 per worksharing loop), and 41 per region for `parallel_begin` |
| MPI | 66 instructions per call (the wrapper and the test) | the same |
| CUDA | nothing for a runtime call | nothing |
| Python | nothing | nothing |
| HIP | not measured yet | not measured yet |

In OpenMP a callback, once registered, is never removed: the runtime cannot
do that safely while threads run. A program that was in TRACING and is put
back to STANDBY therefore pays for the dispatch of every callback (75
instructions per region and 383 per worksharing loop more than a program
that was in STANDBY all along; the case "TRACING, then STANDBY" of
[overhead.md](overhead.md)).

Unloading PInsight is not possible in any domain once it is loaded. To have
nothing at all, do not load it.

## Setting the mode

In the configuration file, per domain or for all domains:

```ini
[Tracing.default]
    # every domain that does not set its own
    trace_mode = STANDBY

[OpenMP.tracing]
    trace_mode = TRACING
```

Or with an environment variable per domain, read once when the program
starts, after the file:

```bash
PINSIGHT_TRACE_<DOMAIN>=<MODE>       # OPENMP, MPI, CUDA, HIP, PYTHON
```

| Mode | Accepted values (case does not matter) |
|------|----------------|
| OFF | `OFF`, `FALSE`, `0` |
| STANDBY | `STANDBY` |
| MONITORING | `MONITORING`, `MONITOR` |
| TRACING | `ON`, `TRACING`, `TRUE`, `1`, and any other value |

```bash
# Standby: hooked in, activated later with a reload
PINSIGHT_TRACE_OPENMP=STANDBY ./myapp

# Count OpenMP regions, write no record
PINSIGHT_TRACE_OPENMP=MONITORING ./myapp

# OpenMP off for the whole run: PInsight does not attach to the OpenMP runtime
PINSIGHT_TRACE_OPENMP=OFF ./myapp

# Trace MPI, keep OpenMP ready, CUDA off
PINSIGHT_TRACE_MPI=TRACING PINSIGHT_TRACE_OPENMP=STANDBY PINSIGHT_TRACE_CUDA=OFF ./myapp
```

A domain's mode is its own value (its `[Domain.tracing]` section, its
environment variable, or a window end action that names it), else the value
of `[Tracing.default]`, else TRACING.

## The mode and the configuration of a region

The mode comes first. The configuration of a region (address-specific or
named sections, event switches, punit filter, rate control) is looked at only
in TRACING:

| Mode of the domain | Trace decision of the execution | Result |
|---|---|---|
| OFF, STANDBY | not taken | nothing |
| MONITORING | not taken | the execution is counted |
| TRACING | traced | counted, records written |
| TRACING | not traced (rate, `max_num_traces`, punit filter) | counted, no record |

## Switching the mode while the program runs

Three things change a mode at run time.

1. **A reload of the configuration file.** Edit the file, then
   `kill -USR1 <pid>` (see "A reload of the configuration file" below). The
   environment variables are not read again.
2. **A window end action.** When a region reaches `max_num_traces`, or
   `window_timeout` seconds have passed, `window_end_action` sets the modes it
   names (see below).
3. **The end of an INTROSPECT pause**, which sets the resume mode.

A reload, a window that ends by `window_timeout`, and the end of an
INTROSPECT pause go through PInsight's control thread, which writes the new
mode and returns; it waits for no thread of the program. A window that ends
by `max_num_traces` with an action other than INTROSPECT is different: the
program's own thread whose region reached the count writes the new modes,
in that call, and then wakes the control thread, which does the rest of the
switch in each domain (CUDA callbacks enabled or disabled, Python's event
mask changed). The rules are the same whichever thread writes the mode: a
domain that is OFF stays OFF, and the mode a window end action sets is the
domain's own value, so a later reload does not put the mode of
`[Tracing.default]` back; a reload of a file with a `trace_mode` for the
domain in `[Domain.tracing]` sets that one.

### A reload of the configuration file

`kill -USR1 <pid>` asks for a reload. PInsight's control thread carries it
out while the program runs on.

- **An unchanged file is ignored.** PInsight remembers the name and the
  modification time (in nanoseconds) of the last file it read. If both are
  the same it prints `config file unchanged, nothing reloaded`, and nothing
  changes: not the configuration, the trace counts, the window end actions
  or the clock of `window_timeout`. A file that was written again counts as
  changed, also with the same text; `touch` is enough.
- **A changed file starts a new tracing window.** The window that is running
  ends there, and its `window_end_action` is not carried out. In the new
  window every region counts its traces from 0 again, every window end action
  can be carried out again, and the clock of `window_timeout` starts from
  now. So a window never mixes two configurations. This holds for every
  change of the file, also of a comment or a `[Knob]` value: raising
  `max_num_traces` from 5 to 10 gives up to 10 more traces, not 5, and a new
  knob value gives every limited region its full `max_num_traces` again.
- **Only the count for `max_num_traces` restarts.** `trace_starts_at` goes on
  counting the executions since the start of the program.
- **What has begun is finished as it began.** A region that began traced
  before the reload is recorded to its end. The exceptions are those of a
  switch to a lower mode in CUDA, HIP and Python ("When a switch takes
  effect" below).
- **A mode that a window end action has set** stays, unless the file has a
  `trace_mode` in the domain's own section. After an action has switched a
  domain to MONITORING, the new window traces it only if the file says
  `trace_mode = TRACING` there.
- **A domain started in STANDBY by its environment variable** is switched on
  the same way: the file says `trace_mode = TRACING` in the domain's section
  and has been changed since the start (`touch`), then the signal.

A region that begins while the file is being read is not traced, since the
configuration is half written then. This takes less than 0.1 ms for a small
file (45 µs on an Intel Xeon W-2133). A thread that is taking a trace
decision at the very moment the reading begins can still use old and new
values together, for that one execution.

### When a switch takes effect

A thread takes a new mode at a point where it has nothing of the domain
open, and what it begins there keeps that mode to its end. So a call or a
region that began traced is recorded to its end after the mode was lowered,
and one that began untraced stays out of the trace after the mode was
raised: a begin record has its end record.

| Domain | A thread takes the new mode | What keeps the mode it began with |
|--------|-----------------------------|-----------------------------------|
| MPI | at the entry of its next MPI call | the call |
| CUDA, HIP | at the enter callback of its next API call | the call |
| OpenMP | where it begins a parallel region and is not inside a region tree that is being traced | the region and everything inside it: implicit tasks on all threads of the team, constructs, barriers, nested regions |
| Python | all threads at once, at the next safe point of the main thread, where the event mask is changed | nothing: see the exceptions |

The exceptions, where a begin record has no end record:

| Domain | When | Why |
|--------|------|-----|
| CUDA, HIP | a call is open (a thread is blocked in `cudaDeviceSynchronize`, for example) at the instant of a switch to STANDBY or OFF | the callbacks are disabled at once, so the call's exit is not delivered |
| Python | a function is open when function events leave the event mask (a switch from TRACING or MONITORING to STANDBY or OFF) | the interpreter delivers no end for a function while its events are off. A thread drops what it kept about its open functions at its next callback |
| Python | a C call is open when C-call events leave the mask (a switch from TRACING to any lower mode) | the same |

Things that follow from the rule in OpenMP:

- A program that is one parallel region for the whole run does not react to
  a switch: the region keeps the mode it began with. `max_num_traces` and
  `tracing_rate` still limit what it records.
- A region nested in a region that began in STANDBY or MONITORING is not
  inside a traced tree: it takes the mode at its own begin.
- The records of a thread (`thread_begin`, `thread_end`, the begin and end of
  its initial region) follow the mode at the time OpenMP starts the thread.

In Python a switch between TRACING and MONITORING keeps function events in
the mask, so a function that began traced gets its end record after a switch
to MONITORING. A function that began in MONITORING gets no record after a
switch to TRACING; the calls that begin after the main thread's next safe
point are recorded.

HIP is compiled only on a machine with ROCm, and its code has not been
changed to this rule yet: the exit callback of a HIP call still tests the
mode, so a call that is open while the mode is lowered loses its end record.

### What a switch to each mode does

| Switch | MPI | CUDA, HIP | OpenMP | Python |
|--------|-----|-----------|--------|--------|
| STANDBY to MONITORING or TRACING | next call | callbacks enabled at once; next call | next region outside a traced tree; missing callbacks are registered there | mask set at the main thread's next safe point |
| MONITORING to or from TRACING | next call | next call; activity collection started or stopped at once | next region outside a traced tree | at the main thread's next safe point: C-call events enter or leave the mask, and from there on functions are recorded (to TRACING) or only counted (to MONITORING; a function that began traced keeps its end record) |
| to STANDBY | next call | callbacks disabled at once | next region outside a traced tree; callbacks stay registered | mask cleared at the next safe point |
| to OFF | as STANDBY | callbacks disabled and unsubscribed at once | as STANDBY, with a message | callbacks removed at the next safe point |
| OFF to anything | ignored | ignored | ignored | ignored |

## A program that forks

PInsight does not trace the child of a `fork()`. It switches itself off in
the child, and the child runs on its own:

- every domain is OFF, and stays OFF (as after `trace_mode = OFF`);
- nothing is sampled;
- no record is written, and the child's exit leaves no exit marker.

The parent goes on as before. A child that calls `exec` is a new program:
if PInsight is preloaded into it, it starts there from the beginning.

For Python's `multiprocessing` this means that no worker is traced. A worker
started with the method `fork` is such a child. A worker started with
`forkserver` (the default since Python 3.14) or `spawn` is a new interpreter
that was not started through `python -m pinsight`.

At each `fork()` PInsight also carries LTTng over the fork, with the
functions LTTng provides for it: the child gets its own LTTng state and ends
cleanly. (Without this, LTTng's clean-up at the child's exit can crash in a
child that has started threads: an OpenMP child ended with a segmentation
fault after its work was done.) This makes each `fork()` about 15 ms longer,
nearly all of it LTTng's time to start anew in the child. A program that
does not fork pays nothing. LTTng's own library for this,
`liblttng-ust-fork.so`, need not be preloaded; if it is, PInsight leaves the
work to it.

A child made with `vfork()`, `posix_spawn()` or a direct `clone()` is not
handled: those are meant to be followed by `exec`.

Test: `test/fork/fork_test.sh`.

## Automatic switching at the end of a tracing window

The process has one tracing window at a time, for all domains and regions.
The first begins when the program starts. A window ends when a region has
been traced `max_num_traces` times, or after `window_timeout` seconds,
whichever comes first. `window_end_action` says what happens then, for all
domains or per domain:

```ini
[Lexgion.default]
    max_num_traces = 100
    # all domains
    window_end_action = MONITORING
```

```ini
[Lexgion.default]
    max_num_traces = 100
    # per domain
    window_end_action = OpenMP:MONITORING, MPI:OFF
```

A comment goes on its own line: after a value it is read as part of the
value. A second `window_end_action` in a section replaces the first.

The keys, the `PINSIGHT_WINDOW` environment variable and the examples are in
[trace_config_format.md](trace_config_format.md) ("Lexgion Configuration",
examples 13 to 22). The modes an action sets take effect as described above.

`window_end_action = INTROSPECT:timeout:script[:resume_mode]` pauses the
program at the end of the window for an analysis of what was traced:

| Field | Meaning |
|-------|---------|
| `timeout` | seconds of pause, ended early by SIGUSR1; `0`: no pause; `-1`: until SIGUSR1 |
| `script` | an analysis script to start; `-`: none |
| `resume_mode` | the mode after the pause: `OFF`, `STANDBY`, `MONITORING` or `TRACING` for every domain, or `Domain:MODE` pairs (`OpenMP:STANDBY,CUDA:TRACING`). Without it the modes stay as they are |

With `MONITORING`, `STANDBY` or `OFF` as the resume mode the pause happens
once: nothing is traced afterwards, so no window ends again. With `TRACING`
it repeats: trace a window, pause, trace the next window. Without a resume
mode the modes stay, but a region that has reached `max_num_traces` is not
traced again. The pause then happens at most once for each domain that
reaches the limit and once for each `[Lexgion(...)]` section with an action,
since each of them has its own copy of the action, and once more at
`window_timeout` if that is set. A changed file starts a new window in every
case ("A reload of the configuration file" above).

A new window is a new one for the whole process. When an action sets a
domain to TRACING, every region starts to count again, also the regions of
other domains and of sections with an action of their own. An action whose
region does not reach its limit within one window is not carried out, and a
`max_num_traces` without an action holds for each window.

### The resume mode and the mode in the file

A domain has one mode, and the last one to write it wins: the `trace_mode` in
the domain's own section, at the start and at each reload of a changed file;
`PINSIGHT_TRACE_<DOMAIN>`, once at the start, after the file; and the action
at the end of a window. The `trace_mode` of `[Tracing.default]` counts only
for a domain whose mode none of these has set. In the table, "in the file"
means in the domain's own section, and the script has not changed the file.

| `trace_mode` in the file | Resume mode | After the pause |
|---|---|---|
| TRACING | TRACING | the next window is traced |
| TRACING | STANDBY or MONITORING | the domain stays in that mode; no new window, unless another domain resumes in TRACING |
| STANDBY or MONITORING | TRACING | the domain is traced from the next window on, although the file says otherwise |
| OFF | TRACING | the domain stays OFF, with a message |
| any | the domain is not named | the domain keeps the mode it has |

- `TRACING` alone names every domain, also one that the file has in STANDBY.
  To leave the others as they are, name the domain: `OpenMP:TRACING`.
- A file that the script changes during the pause is read first and starts
  the next window, and the resume modes are set after it. For a domain they
  name they win, unless the file sets the domain to OFF, which is final. They
  are those of the action that started this pause: a new `window_end_action`
  in the changed file counts from the end of the next window on.
- A file that is changed later sets the mode again if it has a `trace_mode`
  in the domain's own section.
- To let the script choose the modes, leave the resume mode out and write
  `trace_mode` in the domain's own section. The changed file then sets the
  modes and starts the next window.

### What INTROSPECT does

When the window ends and its action is INTROSPECT:

```
┌─ Application running (TRACING mode) ─────────────┐
│  Lexgion trace count reaches max_num_traces,      │
│  or window_timeout seconds have passed            │
└───────────────────────────────────────────────────┘
        │
        ▼
┌─ 1. Start the analysis script (posix_spawn) ─────┐
│  bash <script> <trace_dir> <pid> <config>         │
│  Not done when the script is "-".                 │
│  Script can analyze traces, modify config,        │
│  and send SIGUSR1 to end the pause early.         │
└───────────────────────────────────────────────────┘
        │
        ▼
┌─ 2. Pause all app threads (not if timeout is 0) ─┐
│  Control thread sets pinsight_app_paused = 1.     │
│  App threads block at pinsight_check_pause()      │
│  (condvar wait).                                  │
│  Blocks until:                                    │
│   • sem_timedwait timeout expires, or             │
│   • SIGUSR1 → sem_post (from script or external)  │
└───────────────────────────────────────────────────┘
        │
        ▼
┌─ 3. Resume ──────────────────────────────────────┐
│  After a SIGUSR1: reads the file, if it changed   │
│  (a new window begins).                           │
│  Sets the resume modes, if any.                   │
│  With TRACING, the next window begins: the        │
│  counts start again.                              │
│  Then the control thread sets                     │
│  pinsight_app_paused = 0 and broadcasts the       │
│  condvar to wake all app threads.                 │
│  Right after that it switches the CUDA and HIP    │
│  callbacks and asks for Python's new event mask.  │
└───────────────────────────────────────────────────┘
```

A thread pauses only where PInsight's code runs: at an MPI call in every
mode, at the begin of an OpenMP parallel region unless OpenMP was OFF from
the start, and at a CUDA, HIP or Python event only in MONITORING or
TRACING. A Python thread that runs only functions that are switched off in
the interpreter does not pause (`python_trace_config.md`, section 1.2).

A SIGUSR1 during the pause ends the pause. If the file has changed, it is
read before the program goes on: a script that writes the file signals once.
If the pause ends by its timeout, no file is read.

PInsight does not rotate or flush the LTTng session at a pause. The pause,
the script and the resume modes work without a recording session; a script
that reads traces needs one, and finds what LTTng has written to disk so
far.

### Arguments of the analysis script

The analysis script is started with `posix_spawn()` as `bash <script> ...`,
so it need not be executable. `LD_PRELOAD` and `OMP_TOOL_LIBRARIES` are
removed from its environment. It receives three positional arguments:

| Argument | Description |
|----------|-------------|
| `$1` — trace_dir | `$LTTNG_HOME/lttng-traces`, else `$HOME/lttng-traces`: where LTTng writes its sessions by default, not the directory of one session |
| `$2` — app_pid | PID of the introspecting application (send SIGUSR1 here to end the pause early) |
| `$3` — config_file | `PINSIGHT_CONFIG_FILE`, else `pinsight_trace_config.txt` (script can modify it and signal a reload) |

Example analysis script:
```bash
#!/bin/bash
# $1 is only LTTng's default folder; take the session's own output
# directory (with trace.sh: TRACEFILE_DEST, exported before the run)
TRACES=${MY_TRACE_DIR:-$1}; PID=$2; CONFIG=$3
babeltrace2 "$TRACES" | python3 analyze.py --output new_config.txt
cp new_config.txt "$CONFIG"
kill -USR1 $PID  # reads the file and ends the pause
```

## In the code

| What | Where |
|------|-------|
| The mode of each domain | `domain_trace_config[d].mode` (`trace_config.h`); `DOMAIN_TRACE_ACTIVE(mode)` is MONITORING or TRACING, `PINSIGHT_SHOULD_TRACE(domain)` is TRACING |
| OFF is final | `pinsight_domain_mode_request()` and `domain_off_final[]` (`trace_config.c`): every writer of a mode asks first |
| Reload, window end by `window_timeout`, INTROSPECT | the control thread (`pinsight_control_thread.c`): `control_reload_config()` reads a changed file, `control_execute_introspect()` starts the script and pauses, `control_apply_all_modes()` calls each domain's apply function |
| Window end by `max_num_traces` | `pinsight_fire_window_end()` (`pinsight.c`), called from `lexgion_post_trace_update()` (`pinsight.h`): writes the modes itself unless the action is INTROSPECT, then wakes the control thread |
| A new tracing window | `config_change_counter` (`trace_config.h`) goes up by 2: `lexgion_current_config()` (`pinsight.c`) looks a region's configuration up again and restarts its count, `pinsight_window_end_claim()` lets each action run once |
| The mode a window end action sets, on either thread | `pinsight_domain_window_end()` (`trace_config.c`) |
| OpenMP | `ompt_callback.c`: `pinsight_openmp_register()`, the comment "THE MODE OF A REGION TREE" |
| MPI | `pmpi_mpi.c`: `PMPI_CALL_PROLOGUE`, `PMPI_CALL_EPILOGUE` |
| CUDA | `cupti_callback.c`: `pinsight_control_cuda_apply_mode()`, `CUPTI_callback_lttng()` |
| HIP | `roctracer_callback.c`: `pinsight_control_hip_apply_mode()` |
| Python | `pinsight.py`: `_apply_mode()`, `_wanted_mask()`; `pysysmon_callback.c`: "The sys.monitoring event mask follows the mode" |

Tests of the mode switch: `test/mode_switch/mode_switch_test.sh` (MPI, CUDA,
Python) and `test/openmp_mode_switch/mode_switch_test.sh` (OpenMP).

## Earlier measurements

These were taken before 2026-12-02 with a PInsight library that was built
without optimization, and before the changes to the mode switch of 2026-12.
They show how the modes compare for a whole application; the current cost
per event is in [overhead.md](overhead.md).

### Jacobi: the modes for a whole application

#### System Specification

| Component | Detail |
|---|---|
| **CPU** | Intel Xeon W-2133 @ 3.60GHz (Turbo 3.90GHz) |
| **Cores / Threads** | 6 physical cores, Hyper-Threading ON → 12 logical CPUs |
| **Cache** | L1d: 192 KiB (6×32K), L2: 6 MiB (6×1M), L3: 8.25 MiB shared |
| **Memory** | 32 GB DDR4 |
| **OS** | Ubuntu 24.04, Linux 6.17.0-14-generic |
| **Compiler** | clang-21.1.8 (`-O3 -fopenmp`) |
| **LTTng** | lttng-tools 2.13.11, lttng-ust |

#### Benchmark Setup

**Application**: Jacobi iterative solver, 5000 iterations
**Methodology**: 5 runs per configuration, **median** reported
**Thread counts**: 1, 2, 4, 6 (= physical cores), 8, 12 (= all HT logical CPUs)

#### Results — 512×512 Grid (recommended)

##### Median Execution Time (ms)

| Config | 1T | 2T | 4T | 6T | 8T | 12T |
|---|---|---|---|---|---|---|
| **Baseline** | 4082 | 2066 | 1082 | 775 | 1074 | 959 |
| **OFF** | 4094 | 2115 | 1074 | 799 | 1074 | 988 |
| **MONITORING** | 4076 | 2112 | 1109 | 758 | 997 | 867 |
| **TRACING** (no session) | 4101 | 2161 | 1108 | 812 | 996 | 946 |
| **TRACING** (with session) | 4106 | 2151 | 1150 | 960 | 1171 | 1078 |
| **TRACING** (rate=50, max=100) | 4085 | 2147 | 1096 | 857 | 997 | 843 |

##### Overhead % vs Baseline

| Config | 1T | 2T | 4T | 6T | 8T | 12T |
|---|---|---|---|---|---|---|
| **OFF** | +0.3% | +2.4% | −0.7% | +3.1% | +0.0% | +3.0% |
| **MONITORING** | −0.1% | +2.2% | +2.5% | −2.2% | −7.2% | −9.6% |
| **TRACING** (no session) | +0.5% | +4.6% | +2.4% | +4.8% | −7.3% | −1.4% |
| **TRACING** (with session) | +0.6% | +4.1% | +6.3% | +23.9% | +9.0% | +12.4% |
| **TRACING** (rate=50, max=100) | +0.1% | +3.9% | +1.3% | +10.6% | −7.2% | −12.1% |

#### Results — 256×256 Grid (high callback density)

##### Median Execution Time (ms)

| Config | 1T | 2T | 4T | 6T | 8T | 12T |
|---|---|---|---|---|---|---|
| **Baseline** | 984 | 585 | 372 | 307 | 353 | 600 |
| **OFF** | 1001 | 553 | 359 | 321 | 354 | 587 |
| **MONITORING** | 1027 | 573 | 410 | 323 | 349 | 1091 |
| **TRACING** (no session) | 1037 | 570 | 433 | 416 | 351 | 688 |
| **TRACING** (with session) | 1056 | 629 | 407 | 447 | 462 | 827 |
| **TRACING** (rate=50, max=100) | 1033 | 574 | 366 | 422 | 362 | 598 |

##### Overhead % vs Baseline

| Config | 1T | 2T | 4T | 6T | 8T | 12T |
|---|---|---|---|---|---|---|
| **OFF** | +1.7% | −5.5% | −3.5% | +4.6% | +0.3% | −2.2% |
| **MONITORING** | +4.4% | −2.1% | +10.2% | +5.2% | −1.1% | +81.8% |
| **TRACING** (no session) | +5.4% | −2.6% | +16.4% | +35.5% | −0.6% | +14.7% |
| **TRACING** (with session) | +7.3% | +7.5% | +9.4% | +45.6% | +30.9% | +37.8% |
| **TRACING** (rate=50, max=100) | +5.0% | −1.9% | −1.6% | +37.5% | +2.5% | −0.3% |

#### Observations

1. **OFF ≈ baseline** across all thread counts and problem sizes (≤3%). Confirms callbacks are fully deregistered with zero per-event overhead.
2. **At 512×512**, overhead is much more stable than 256×256 because the computation-to-callback ratio is higher, reducing sensitivity to OS scheduling noise.
3. **MONITORING** adds ~2-3% overhead at 512×512 (1-4T), dominated by bookkeeping costs (`find_lexgion`, config lookup, `push/pop_lexgion`).
4. **TRACING (with session)** is the most expensive: +6% to +24% at 512×512, with the cost increasing at higher thread counts due to ring buffer contention.
5. **Rate-limited tracing** (`rate=50, max=100`) reduces overhead to ≤4% at 512×512 (1-4T), nearly matching baseline, while still capturing 100 representative trace samples per lexgion.
6. **At 8T and 12T** (beyond 6 physical cores), Hyper-Threading introduces contention and some results show negative overhead — this is measurement noise, not real speedup.
7. **256×256 shows higher percentage overhead** because the per-iteration computation is smaller, making the fixed callback cost a larger fraction.

#### Rate-Limited Tracing Config

File: [`test/jacobi/trace_config_rate100.txt`](../../test/jacobi/trace_config_rate100.txt)
```ini
[Lexgion.default]
    trace_starts_at = 0
    max_num_traces = 100
    tracing_rate = 50
```

**Benchmark script**: [`test/jacobi/run_bench.sh`](../../test/jacobi/run_bench.sh) — usage: `bash run_bench.sh [N] [M]`

### INTROSPECT with LULESH

Evaluation was performed using LULESH 2.0 with 4 threads on a 48-core machine.
At that time PInsight ran `lttng rotate` at each pause and gave the script
the path of the archive chunk; it no longer does (see "What INTROSPECT
does"), so a run today prints no `Rotated traces to:` line and makes no
chunk.

#### Test 1: `INTROSPECT:5:-:MONITORING` (one-shot)

```ini
[Lexgion.default]
    max_num_traces = 10
    window_end_action = INTROSPECT:5:-:MONITORING
```

| Metric | Value |
|--------|-------|
| Events in rotated chunk (babeltrace2) | **792** |
| Events after INTROSPECT (MONITORING) | **0** |
| Elapsed time | 15s (10s computation + 5s introspection) |
| INTROSPECT triggers | 1 |

Key events captured in rotated chunk:

| Count | Event |
|------:|-------|
| 108 | `work_begin` |
| 100 | `parallel_join_sync_wait_begin` / `sync_begin` / `implicit_task_begin` |
| 97 | `parallel_join_sync_wait_end` / `sync_end` / `implicit_task_end` |
| 26 | `parallel_begin` |
| 25 | `parallel_end` |
| 4 | `thread_begin` |

#### Test 2: `INTROSPECT:5:-:TRACING` (cyclic)

```ini
[Lexgion.default]
    max_num_traces = 10
    window_end_action = INTROSPECT:5:-:TRACING
```

| Metric | Value |
|--------|-------|
| INTROSPECT triggers | **33** |
| Archive chunks produced | **34** |
| Events per chunk (post-INTROSPECT) | ~30 |
| Total elapsed time | ~200s (33 × 5s pauses + computation) |

Console output (abbreviated):
```
PInsight: Auto-trigger: OpenMP mode -> TRACING
PInsight: INTROSPECTING (timeout=5s, script=none)
PInsight: Rotated traces to: .../archives/...-0
PInsight: INTROSPECT timeout (5s), auto-resuming
PInsight: INTROSPECTING (timeout=5s, script=none)       ← re-triggers
PInsight: Rotated traces to: .../archives/...-1
PInsight: INTROSPECT timeout (5s), auto-resuming
...  (31 more cycles)
PInsight: INTROSPECTING (timeout=5s, script=none)
PInsight: Rotated traces to: .../archives/...-33
PInsight: INTROSPECT timeout (5s), auto-resuming
Elapsed time = 200 (s)
```

Each post-INTROSPECT chunk contains ~30 PInsight events (`work_begin`, `parallel_join_sync_*`,
`implicit_task_*`), verifying that TRACING mode continues to emit events after each resume.
The final chunk (chunk 34) contains `thread_end` and `parallel_end` events from application shutdown.

#### Test 3: `INTROSPECT:5:./analyze_introspect_test.sh:MONITORING` (with script)

```ini
[Lexgion.default]
    max_num_traces = 10
    window_end_action = INTROSPECT:5:./analyze_introspect_test.sh:MONITORING
```

```
PInsight: INTROSPECTING (timeout=5s, script=./analyze_introspect_test.sh)
PInsight: Rotated traces to: .../archives/...-0
PInsight: Launched analysis script './analyze_introspect_test.sh' (pid 497477)
PInsight: INTROSPECT timeout (5s), auto-resuming
PInsight: Auto-trigger: OpenMP mode -> MONITORING
```

The analysis script receives the chunk path as `$1` and can use `babeltrace2` to verify
the rotated traces contain real event data. Test script at
`analyze_introspect_test.sh` of the LULESH evaluation (repository `pinsight-eval`).
