# Python Trace Configuration

> **Status**: domain-level and event-level control, named lexgion matching, and thread filtering on a Lexgion section header are implemented. Not yet effective at run time: the domain-wide `Python.thread = (...)` scope (§1.2) and standalone `[Python.thread(...)]` sections (§1.4).

This document covers how to configure PInsight's Python tracing domain
(`pysysmon_pinsight_lttng_ust`) using the standard PInsight config file and
environment variables.

For the general config file format, see [trace_config_format.md](trace_config_format.md).
For a guide to looking at a Python program at low cost (sampling, tracing
only the functions you name, and both together, with an example), see
[python_sampling_and_selective_tracing.md](python_sampling_and_selective_tracing.md).
For Python tracing implementation details, see [python_tracing_implementation.md](python_tracing_implementation.md).

---

## Part 1 — What Works Today (No Code Changes Needed)

The PInsight configuration engine is fully domain-agnostic. Because the Python
domain is registered via the same DSL as OpenMP and CUDA, all existing config
mechanisms work for Python out of the box.

### 1.1 Environment Variables

#### Domain mode

```bash
# Disable Python tracing entirely (zero overhead)
export PINSIGHT_TRACE_PYTHON=OFF

# Enable Python tracing (default when PINSIGHT_PYTHON=TRUE)
export PINSIGHT_TRACE_PYTHON=TRACING

# Bookkeeping only — lexgion LRU runs but no LTTng output
export PINSIGHT_TRACE_PYTHON=MONITORING
```

#### Sampling instrument (statistical stack sampling)

```bash
# Enable Python stack sampling at 100 Hz (interval in microseconds; 0 = disabled)
export PINSIGHT_SAMPLING_PYTHON=10000
```

The sampling instrument is independent of `trace_mode` (two-instrument
rule): `PINSIGHT_TRACE_PYTHON=OFF` + `PINSIGHT_SAMPLING_PYTHON=10000` is
the pure-sampler configuration. Env values apply at startup (after the
config file); a SIGUSR1 reload of a changed file supersedes them if it has the
key in `[Python.tracing]` or `[Python.sampling]`.

Python also takes `trace_mode` from `[Tracing.default]` and the sampling
keys from `[Sampling.default]`, for each key that `[Python.tracing]`,
`[Python.sampling]` or the two variables above do not set (see
[trace_config_format.md](trace_config_format.md), "Defaults for All
Domains"). An `interval_us` below 5000 that comes from
`[Sampling.default]` is raised to 5000, the Python stack sampler's
minimum; `[Python.sampling] interval_us` is taken as written.

##### The names of sampled functions

A sample (`stack_sample`) holds the addresses of the code objects on the
stack of a thread (`code_ids`, the innermost first). The name, file and
first line of a code object are in a separate record, `code_manifest`,
with the same address in `code_id`. The sampler writes it

- at the first samples of a code object in a session (at every tick of the
  session's first 100 ms, then no more), also in a session that starts
  after the program, and
- once more after every manifest burst ([manifest.md](manifest.md); every
  10 s by default, `[Manifest] interval`), so a session that begins while
  another one records, a rotated chunk and a live reader have the names
  after at most one interval.

A reader joins the two by the address, with this rule: **the name of an
address in a sample is the last `code_manifest` of that address before the
sample; if there is none before, the first one after it.** An address can
have more than one name in a trace: Python frees a code object when
nothing uses it (code made by `exec`, as `dataclasses` and `namedtuple`
make it) and can give its address to a new one, which is then written
with its own name. The second half of the rule is for the one tick in
which a session begins, whose samples can come before their names.

Nothing is written while no session records `code_manifest`. A session
that records `stack_sample` should record `code_manifest` too (both are in
`pysysmon_pinsight_lttng_ust`).

##### A sample among the function records

With `trace_mode = TRACING` and sampling on, a trace has both: the
`function_begin` and `function_end` records of a thread and its samples.
They carry the same `tid`, and the same number for a function (`code_id`
in a function record, an element of `code_ids` in a sample).

The sampler writes a thread's sample while it holds the interpreter's
lock (the GIL), so no record of that thread can come between the moment
the stack was read and the sample. **The recorded functions in a sample's
stack are the functions that are open on its thread by the function
records before the sample** (open: a `function_begin` with no
`function_end` yet). The sample holds more than those: the functions that
are not recorded (switched off, limited by a rate, or begun before
tracing was on) and the launcher's own.

One exception, which a reader should expect: a sample can hold one
recorded function more, as its innermost recorded one, whose
`function_begin` is the thread's next record. The interpreter lets
another thread run at a function's entry, when the function is already on
the stack and its begin is not yet reported. Measured with two threads
that call a function about 350,000 times a second each: 3 of 100 samples.

What this costs: the sampler holds the GIL for the time of one record per
sampled thread longer (per tick, 6 to 7 µs for the first thread and
0.7 µs for each further one).

#### Rate-based tracing window (applies to all Python lexgions)

```bash
# Skip first 10 calls per function, then trace 1-in-50, stop after 100 traces
export PINSIGHT_WINDOW=10:100:50

# Trace first 100 calls per function, then switch Python to MONITORING
export PINSIGHT_WINDOW=0:100:1:0:Python:MONITORING
```

### 1.2 Domain-Wide Mode and Punit Scope

> **Punit scope is not yet effective.** The `Python.thread = (...)` key is
> parsed, printed in the config dump and used as the valid range for thread
> sets written elsewhere, but the runtime does not filter on it: all threads
> are still traced (checked 2026-12-02). To restrict tracing to specific
> threads today, put the thread set on a Lexgion section header, see
> [Part 3 — Thread/Punit Filtering](#part-3--threadpunit-filtering).

Control the Python domain globally and restrict which Python threads are traced:

```ini
[Python.tracing]
    trace_mode = TRACING
    # only trace Python threads 1, 2, 3, 4
    Python.thread = (1-4)
```

```ini
# Stop Python tracing for good (send kill -USR1 <pid> after writing this)
[Python.tracing]
    trace_mode = OFF
```

```ini
# Pause Python tracing at no per-call cost; recoverable via SIGUSR1
[Python.tracing]
    trace_mode = STANDBY
```

**What each mode costs.** PInsight tells the interpreter which events to
deliver (`sys.monitoring.set_events`), so a mode that needs no callback has no
per-call cost at all:

| Mode / switches | Events delivered | Records |
|---|---|---|
| `OFF` | none; callbacks removed. **Permanent**: a later reload cannot turn Python tracing back on | none |
| `STANDBY` | none; callbacks stay registered, a reload can raise the mode | none |
| `MONITORING` | function begin only, after a function's first call (the calls of each function are counted) | none |
| `TRACING`, `pysysmon_c_func = on` | function begin/end and calls | per the switches |
| `TRACING`, `pysysmon_c_func = off` | function begin/end only | function records |
| `TRACING`, both event types off | none | none |

Turning `pysysmon_c_func` off saves the most: the call event fires for every
call a function makes, Python or C.

Functions that are running when function events are switched off have a
`function_begin` without a `function_end` in the trace; a reader should close
open intervals at that point.

**A function that will not be recorded costs nothing.** In `TRACING`,
PInsight switches a function off in the interpreter when no call of it will
be recorded until the configuration changes. The interpreter then stops
calling PInsight for it, and the function runs as fast as without PInsight
(a call of an empty function: 516 instructions with and without PInsight;
it was 2,049 while the callback still ran). A function is switched off when

- the configuration turns both record types off for it, or gives it
  `max_num_traces = 0`. Such a function also takes no entry of PInsight's
  table of regions (512 per thread), so "everything off, a few functions
  on" works for a program of any size;
- a thread has used up its `max_num_traces`.

What follows from it:

- **Several threads.** `max_num_traces` is counted per thread, but a
  function is switched off for all threads at once, by the first thread
  that uses up its quota. Of T threads that run a function with quota M, one
  records M calls and the others up to M each: the total is between M and
  T x M and depends on how the threads interleave.
- **Everything is decided anew** after a reload of a changed configuration
  file, a mode change and a window action: a function that was off is recorded again if the new
  configuration or the new tracing window allows it.
- **Begin and end stay paired.** A function is not switched off while a call
  of it that PInsight follows is still running (a recursion, another
  thread); it is switched off at a later call.
- **Not switched off**: a function limited by `tracing_rate` or by a thread
  filter. A quota whose `window_end_action` is an `INTROSPECT` with a pause
  does not switch functions off either: the threads pause inside PInsight's
  callback.
- **`MONITORING` costs one callback per call.** The mode counts every call
  of a function, so the begin of a call is still reported. The end is not
  needed: PInsight switches it off at a function's first call in
  `MONITORING` (a call of an empty function: 513 instructions more than
  without PInsight; it was 1,007 with both callbacks). A function of which
  a call that began in `TRACING` is still running keeps both until that
  call has ended.
- **Raising the mode from `MONITORING` to `TRACING`.** Functions are
  recorded from the main thread's next safe point on, where PInsight arms
  everything again; a call that began before that point has no record.
- **Calls made by a function.** The interpreter reports every call a
  function makes. PInsight switches the call instructions of a function off
  when the function is off, or when C-call records are off for it. A
  function that is recorded with C-call records on pays for each call it
  makes, also for calls of functions that are off (about 580 instructions
  per call).
- **During an `INTROSPECT` pause** a thread pauses at its next PInsight
  callback. A thread that runs only functions that are switched off has no
  callback and does not pause.
- The number of executions PInsight counts for a function stops when the
  function is switched off.

**Other tools that use `sys.monitoring`.** The interpreter has six tool ids
and a tool takes one to get events. PInsight takes the first free one of 3,
4 and 2 (2 is the id named for profilers; 0, 1 and 5 are left to debuggers,
coverage tools and optimizers), so it runs next to another tool that holds
an id, each with its own callbacks. If another tool holds 3, 4 and 2,
PInsight prints `no free sys.monitoring tool id` and writes no function and
C-call records; the program runs, and sampling is not affected. One thing to
know when two tools run together: `sys.monitoring.restart_events()` acts on
every tool. PInsight calls it at a reload of a changed file, a mode change and a window
action, which arms the places another tool had switched off for itself (that
tool's callback is called there once more), and another tool's call does the
same to PInsight, which then switches its places off again.

### 1.3 Domain Default Event Selection

Two independent switches choose which record types are traced:

```ini
[Python.tracing]
    # Python function records: function_begin + function_end (default: on)
    pysysmon_py_func = on
    # C extension call records: c_call_begin + c_call_end (default: on)
    pysysmon_c_func  = on
```

| `pysysmon_py_func` | `pysysmon_c_func` | Records traced |
|---|---|---|
| on | on | Function and C-call records (default) |
| on | off | Function records only |
| off | on | C-call records only |
| off | off | None |

Each switch covers both records of its pair, so begin and end stay paired;
there is no separate switch for the end record.

**What counts as a begin and an end.** A `function_begin` is written when a
Python frame starts running and a `function_end` when it stops, whatever the
reason:

| Record | Written when | `kind` field |
|---|---|---|
| `function_begin` | the function is called | `start` |
| | a generator or coroutine is resumed | `resume` |
| | a generator or coroutine is resumed by `throw()` | `throw` |
| `function_end` | the function returns | `return` |
| | a generator or coroutine yields/awaits | `yield` |
| | the function is left by an exception | `exception` |
| `c_call_end` | the C function returns | `return` |
| | the C function raises | `exception` |

The `kind` field tells a resumed generator from a fresh call, and an exit by
an exception from a normal return.

**The callee of a C call.** `c_call_begin` and `c_call_end` are written for
calls of built-in functions and methods (`len`, `math.sqrt`, `list.append`,
`numpy.zeros`, a method of an `ndarray`). The field `callee_name` holds what
the callable's `__qualname__` gives: the function's name for a function of a
module (`len`, `sqrt`, `zeros`), and the type's name, a dot and the method's
name for a method (`list.append`, `dict.fromkeys`, `ndarray.sum`). A call
of a type (`range(3)`, `dict()`) and a call of another object written in C
(a NumPy ufunc such as `numpy.add`) have no C-call record.

A generator or coroutine therefore appears as one begin/end interval **per
activation** (from each start or resume to the next yield), not one interval
for its whole lifetime, and each activation counts as one execution for rate
control (`max_num_traces`, `tracing_rate`).

**Import activity (`trace_during_import`).** By default nothing that runs
while a module is being imported is traced: the import machinery, the imported
module's top-level code, and everything they call. For a small script this is
about 97% of all function calls. Functions of the module are traced normally
when they are called after the import has finished. To trace import activity
too (for example to study start-up time), set:

```ini
[Python.tracing]
    # default: off; expect a much larger trace
    trace_during_import = on
```

`trace_during_import` is a setting of the domain, not an event: it writes no
record of its own and only widens what the function and C-call records cover.
Like `trace_mode` it is valid in `[Python.tracing]` only; in a
`[Lexgion(...)]` section it is an unrecognized key.

The event name `pysysmon_import` is reserved for a future record of the
imports themselves (one per imported module). It is not implemented and
cannot be turned on.

**Python functions only** — no C bridge noise:

```ini
[Python.tracing]
    pysysmon_c_func = off
```

**C extension calls only** — useful for tracing numpy/scipy overhead without
Python call stack noise:

```ini
[Python.tracing]
    pysysmon_py_func = off
```

In C-calls-only mode, thread filters, rate control and `max_num_traces` still
apply per enclosing Python function: a C call is traced when the Python
function that makes it is selected.

### 1.4 Per-Thread Configuration

> **Not yet effective.** The standalone per-thread sections shown in this
> subsection are parsed and printed in the config dump, but the runtime does
> not consult them yet, so they do not change what is traced. The planned
> runtime support is described in the design note
> `docs/design/punit_section_runtime_impl_plan.md` in the `pinsight-eval`
> repository. To restrict tracing to specific threads today, put the thread
> set on a named function section — see
> [Part 3 — Thread/Punit Filtering](#part-3--threadpunit-filtering).

Intended form: trace only specific Python threads. A thread's number is
CPython's own id of the thread: 1 for the main thread, then 2, 3, ... in the
order the threads are created (see
[Python thread numbers](#31-syntax) in Part 3):

```ini
# Trace only the main thread (thread 1) and the first worker (thread 2)
[Python.thread(1-2)]
```

```ini
# Trace all threads except thread 1 (main thread — often just coordination code)
[Python.thread(2-1023)]
```

```ini
# Remove thread-specific config (threads fall back to Python.tracing)
[REMOVE Python.thread(1-2)]
```

### 1.5 Default Lexgion Rate Control

Apply rate-limited sampling to all Python function calls (all lexgions):

```ini
# Trace at most 200 calls per function, at 1-in-10 rate
[Lexgion(Python).default]
    trace_starts_at = 0
    max_num_traces  = 200
    tracing_rate    = 10
    pysysmon_py_func  = on
    pysysmon_c_func   = off
```

```ini
# Warm-up skip: ignore first 50 calls per function, then trace 100 at rate 1
[Lexgion(Python).default]
    trace_starts_at = 50
    max_num_traces  = 100
    tracing_rate    = 1
```

### 1.6 Auto Mode Switch After Tracing

Automatically drop to MONITORING (near-zero overhead) after collecting enough data:

```ini
[Lexgion(Python).default]
    max_num_traces  = 100
    tracing_rate    = 1
    window_end_action = MONITORING
```

Switch Python to MONITORING and leave the other domains as they are, for
example OpenMP in TRACING:

```ini
[Lexgion(Python).default]
    max_num_traces   = 200
    window_end_action = Python:MONITORING
```

An action that names `TRACING` for a domain does more: it starts a new
tracing window, in which every region counts from 0 again.

### 1.7 INTROSPECT Workflow

Collect 50 traces per Python function, then pause the application and run an
analysis script (e.g., detect hotspots), then resume in TRACING mode:

```ini
[Lexgion(Python).default]
    max_num_traces   = 50
    tracing_rate     = 1
    window_end_action = INTROSPECT:60:analyze_python_traces.sh:TRACING
```

The script is run as `bash <script> <trace_dir> <app_pid> <config_file>`,
where `<trace_dir>` is `$LTTNG_HOME/lttng-traces` (else
`$HOME/lttng-traces`). It can use `kill -USR1 <app_pid>` to end the pause
early; a changed configuration file is read before the program goes on
(`domain_trace_modes.md`, "What INTROSPECT does").

### 1.8 Runtime Reconfiguration via SIGUSR1

All of the above can be changed while the application is running:

```bash
# Application is running with TRACING...

# 1. Edit the config file
cat > pinsight_trace_config.txt << 'EOF'
[Python.tracing]
    trace_mode = STANDBY

[Lexgion(Python).default]
    max_num_traces = 500
    tracing_rate   = 20
EOF

# 2. Signal the application to reload
kill -USR1 $APP_PID
```

The file is re-read by PInsight's control thread, and the Python event mask is
then updated on the main Python thread at its next safe point (normally within
microseconds; later if the main thread is inside a long C call). No restart is
needed. A reload changes only the keys the file contains: an event switch that
was turned off stays off until a file turns it on again.

An unchanged file is ignored. A changed one starts a new tracing window: every
function has its full `max_num_traces` again (`domain_trace_modes.md`, "A
reload of the configuration file").

### 1.9 Combined Multi-Domain Example

Mixed Python + OpenMP application. Trace Python main thread only, with rate
limiting; keep OpenMP at full tracing:

```ini
[Python.tracing]
    trace_mode    = TRACING
    # main thread only
    Python.thread = (1)

[OpenMP.tracing]
    trace_mode       = TRACING
    OpenMP.thread    = (0-15)

[Python.tracing]
    pysysmon_py_func  = on
    # skip C bridges to reduce volume
    pysysmon_c_func   = off

[Lexgion(Python).default]
    trace_starts_at = 0
    max_num_traces  = 100
    tracing_rate    = 5
    window_end_action = Python:MONITORING

[Lexgion(OpenMP).default]
    max_num_traces  = 200
    tracing_rate    = 1
```

### 1.10 Calling Context on a Python Thread

The records of OpenMP, MPI and CUDA can carry their calling context
(`calling_context = on`, [trace_config_format.md](trace_config_format.md);
[trace_records.md](trace_records.md), section 5). On a thread that runs
Python the native path of such a record is the interpreter at work
(`_PyEval_EvalFrameDefault` and its helpers), which says nothing about the
Python program. `analysis/calling_context.py` puts the Python functions in
its place:

```ini
[Tracing.default]
    calling_context = on
[Python.tracing]
    trace_mode = TRACING
[OpenMP.tracing]
    trace_mode = TRACING
```

```
== OpenMP parallel: 16 records, 8 calls, 1.378 ms, 2 path(s)
      calls    time ms  share  path
          5      0.977  70.9%  py:<module> > py:run > py:outer > py:compute > ompwork
          3      0.401  29.1%  py:Thread._bootstrap > ... > py:outer > py:compute > ompwork
```

What to know:

- **The Python functions are the recorded ones.** They come from the
  function records of the trace: the functions that were open on the
  thread when the OpenMP, MPI or CUDA record was written. A function that
  the configuration turns off, or whose quota is used up, has no record
  and is not in the path: with only `compute` recorded the path is
  `py:compute > ompwork`. With no function record at all (MONITORING, or a
  trace that begins in the middle of the functions), `(python)` stands for
  the interpreter. The whole Python stack of a thread is in the stack
  samples, if sampling is on.
- **The Python records carry no calling context of their own.** At the
  rate of Python function calls a stack walk per record is not affordable,
  and the context of a function is the function records around it.
  `calling_context = on` written for the Python domain alone
  (`[Python.tracing]`, a `Lexgion(Python...)` section) is reported as
  having no effect; written for the program (`[Tracing.default]`) it
  reaches the other domains.
- **The frames of the interpreter are left out by their file**: the Python
  executable or `libpython`, and the glue of `ctypes` and `cffi`. An
  extension module is not left out: its functions are the program's.
  `--raw` shows the native path as it is.
- Where a C function called from Python calls back into Python, the path
  has all Python functions at the first of the two places.

---

## Part 2 — Named Lexgion Matching

For OpenMP and CUDA, lexgions are identified by `codeptr_ra` — a machine code
address stable across runs. For Python, the lexgion identity is `PyCodeObject*` —
a heap pointer that changes each run and is meaningless to users. Named lexgion
config lets you identify Python functions by their qualified name (`co_qualname`).

### 2.1 Syntax

```ini
# Single function by qualified name
[Lexgion(Python:main)]
    max_num_traces = 200
    tracing_rate   = 1

# Nested function / method
[Lexgion(Python:MyClass.compute)]
    max_num_traces = 50
    tracing_rate   = 1

# Inner function (closure)
[Lexgion(Python:main.<locals>.do_work)]
    max_num_traces = 100
    tracing_rate   = 5

# Multiple functions sharing the same settings
[Lexgion(Python:solver.compute, Python:solver.setup)]
    max_num_traces = 200
    tracing_rate   = 1

# Disambiguate by filename stem (when same qualname appears in multiple files)
[Lexgion(Python:solver.py:MyClass.compute)]
    max_num_traces = 50
```

A named section starts from `[Lexgion(Python).default]` (event switches and
rate keys) when that section is written earlier in the file; otherwise from
the `[Python.tracing]` event switches and the `[Lexgion.default]` rate keys.
It overrides only what it sets. To give several functions the same settings, list them in one header.

**The domain's switch is the master switch.** An event type that is off in
`[Python.tracing]` is off for every function; a Lexgion section can only turn
off what the domain allows (it may turn on what `[Lexgion(Python).default]`
has off). Writing `pysysmon_c_func = on` in a Lexgion
section while the domain has it off has no effect and gets a warning. To trace
an event type in selected functions only, leave it on for the domain, turn it
off for all regions, and on for the ones you want:

```ini
[Python.tracing]
    # allowed by the domain
    pysysmon_c_func = on

[Lexgion(Python).default]
    # off for every function ...
    pysysmon_c_func = off

[Lexgion(Python:solver.compute)]
    # ... except this one
    pysysmon_c_func = on
```
 Event switches can be written bare (`pysysmon_c_func = on`) or as
`Python.pysysmon_c_func = on`. Rate control works the same as for
address-based lexgions:

```ini
# Rate limit the hot solver function
[Lexgion(Python:solver.compute)]
    trace_starts_at  = 0
    max_num_traces   = 50
    tracing_rate     = 1
    window_end_action = Python:MONITORING

# Stop tracing a noisy utility function entirely
[Lexgion(Python:utils.log_debug)]
    max_num_traces = 0
```

### 2.2 Matching Semantics

| Config syntax | Matches |
|---------------|---------|
| `[Lexgion(Python:compute)]` | Any function whose `co_qualname == "compute"` in any file |
| `[Lexgion(Python:MyClass.compute)]` | `MyClass.compute` in any file |
| `[Lexgion(Python:solver.py:MyClass.compute)]` | `MyClass.compute` only in files named `solver.py` |
| `[Lexgion(Python:main.<locals>.do_work)]` | The `do_work` closure defined inside `main` |

**Priority order**:
1. Named Python lexgion match (if found)
2. `[Lexgion(Python).default]`
3. `[Lexgion.default]`

**Config reload**: when a changed file is read (SIGUSR1), and when a cyclic window starts again, names are re-resolved. Each function is re-matched
against the updated named config table on its next call. This uses the
`name_resolved_gen` generation counter in `lexgion_t` — no flag-clearing loop
needed; stale entries are detected lazily per-function.

### 2.3 How It Works (Implementation)

At `on_py_start`, the name is resolved once per function and thread in each
tracing window: again after a changed file is read and when a cyclic window
starts again. The key check is:

```c
if (lgp->name_resolved_gen != config_change_counter) {
    // Extract co_qualname and co_filename (new references, safe to DECREF after storing)
    // Store lgp->name (UTF-8 ptr) and lgp->filename_hint (basename)
    // Set lgp->name_resolved_gen = config_change_counter
    // Force config re-resolve: lgp->config_change_counter = (unsigned int)-1
}
```

The stored `lgp->name` is used by `lexgion_trace_decision_domain_event()` to
look up named lexgion configs. After the first call, subsequent calls are O(1) —
no string operations until the next tracing window.

**String lifetime**: `PyUnicode_AsUTF8()` returns a pointer into the Python
object's internal buffer. The `PyCodeObject` (and thus its `co_qualname` /
`co_filename` string objects) lives for the application's lifetime — the internal
UTF-8 buffer is valid permanently. The new references from `PyObject_GetAttrString`
are `Py_XDECREF`-ed immediately after storing the pointer; the parent code object
retains ownership.

### 2.4 Example: Full Named Config

```ini
# ── Domain event defaults ────────────────────────────────────────────────
[Python.tracing]
    pysysmon_py_func  = on
    # allowed by the domain (the domain is the master switch)
    pysysmon_c_func   = on

# ── Lexgion defaults ─────────────────────────────────────────────────────
[Lexgion(Python).default]
    # C calls off for every function without a section of its own
    pysysmon_c_func = off
    trace_starts_at = 0
    max_num_traces  = 50
    tracing_rate    = 1
    window_end_action = Python:MONITORING

# ── Named function overrides ─────────────────────────────────────────────

# Hot solver — full C bridge tracing, high rate limit
[Lexgion(Python:Solver.run)]
    pysysmon_c_func  = on
    max_num_traces    = 200
    tracing_rate      = 1

# Initialization — trace only once
[Lexgion(Python:Solver.setup)]
    max_num_traces = 1

# Suppress a noisy helper
[Lexgion(Python:utils.log_debug)]
    max_num_traces = 0

# Two functions with same settings, disambiguated by filename
[Lexgion(Python:solver_a.py:compute, Python:solver_b.py:compute)]
    max_num_traces = 100
    tracing_rate   = 5
```

### 2.5 Limitations

| Item | Notes |
|------|-------|
| Wildcard matching | `Python:Solver.*` — deferred |
| Lambda tracing | Lambda `co_qualname` is `<lambda>` — not uniquely identifiable by name |
| Decorator wrappers | May show wrapper's `co_qualname` instead of original |
| Pattern matching | Exact `co_qualname` match only |

---

## Part 3 — Thread/Punit Filtering

Restrict tracing to specific Python threads by appending a punit constraint
to a named or default lexgion config section:

### 3.1 Syntax

```ini
[Lexgion(Python:funcname)] : Python.thread(N-M)
    max_num_traces = K
```

The `: Python.thread(N-M)` part
restricts this config entry to Python threads whose `pysysmon_get_thread_id()`
returns a value in the range `[N, M]`.

The header may also name a punit of another domain, for example
`[Lexgion(Python:compute)] : OpenMP.thread(0)` or `: MPI.rank(0)`. Such a
constraint matches only on a thread that domain has used: on a Python thread
that has never run OpenMP code `OpenMP.thread(0)` matches nothing, and a
Python thread's first call into OpenMP is not matched either (the function is
entered before OpenMP knows the thread). `MPI.rank` holds for every thread of
the process once the rank is known. The rules for all punits are in
[trace_config_format.md](trace_config_format.md), section "PunitSet".
In the other direction, `Python.thread(N)` on a region of another domain
matches only on a thread that has run Python code: `Python.thread(1)` on an
OpenMP region selects the main thread and none of the region's worker
threads.

**Python thread numbers.** A thread's number is CPython's own id of the
thread (the C API's `PyThreadState_GetID`). PInsight does not hand out
numbers. It is the `python_thread_id` field of Python records and the
`Python:N` entry of the thread's `thread_info` record.

- **Thread 1**: the main Python thread.
- **Threads 2, 3, ...**: in the order the interpreter creates them. The same
  program gets the same numbers in every run.
- The valid range is 1-1023. `Python.thread(0)` matches nothing: the parser
  warns and ignores the 0 (in earlier versions the main thread was 0). A
  thread with a number above 1023 matches no thread filter.
- The number counts every thread the interpreter has created, also the ones
  that have ended, so a program that starts and ends many threads reaches
  large numbers.
- With sampling on, PInsight's sampler thread takes one number, once, at its
  first sample. Threads created after that are one higher than in a run
  without sampling.
- A thread that Python did not start and that calls into Python (a callback
  from a C library's thread) keeps the number of its first call. Every
  Python record also carries `tid`, the OS thread id, which identifies the
  thread in every case.

### 3.2 Examples

```ini
# Suppress all Python tracing by default, then selectively enable:
[Lexgion(Python).default]
    max_num_traces = 0

# Trace "worker" function only on threads 2 and 3, the first two threads the
# program starts (at most 8 traces each, see below)
[Lexgion(Python:worker)] : Python.thread(2-3)
    max_num_traces = 8

# Trace "main_work" function only on the main thread (thread 1)
[Lexgion(Python:main_work)] : Python.thread(1)
    max_num_traces = 5
```

```ini
# Trace worker on threads 4 and 5 only
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(4-5)
    max_num_traces = 6
```

```ini
# All 4 worker threads traced, at most 5 per thread
[Lexgion(Python).default]
    max_num_traces = 0

[Lexgion(Python:worker)] : Python.thread(2-5)
    max_num_traces = 5
```

The quota of a function is counted per thread, and the first thread that
uses it up switches the function off for every thread (section 1.2). In the
first example one of the threads 2 and 3 records 8 calls of `worker` and the
other between 0 and 8, depending on whether it ran its calls before the
first one was done.

### 3.3 How It Works

The punit filter is checked when an instance of the function begins
(`lexgion_trace_decision_domain_event()`). When a lexgion config entry has
`domain_punit_set_set = 1`, the function calls
`domain_punit_set_match(domain_punits)`, which calls the getter of each
constrained punit (`pysysmon_get_thread_id()` for `Python.thread`) on the
current thread and tests the value against the bitset. If a value is not in
its set, the instance is not traced. A getter returns -1, which is in no set,
on a thread for which the punit has no number.

The punit filter is stored per lexgion config entry, allowing different
thread ranges for different named functions simultaneously.

### 3.4 Combining Thread Filter with Other Config

Named lexgion config, thread filter, rate control, and auto-trigger all compose:

```ini
[Lexgion(Python).default]
    # suppress all functions by default
    max_num_traces = 0

# Worker traced only on threads 2-3, at most 7 calls each in a window
[Lexgion(Python:worker)] : Python.thread(2-3)
    max_num_traces   = 7

# Main thread work: 5 traces end the window, then INTROSPECT
[Lexgion(Python:main_work)] : Python.thread(1)
    max_num_traces   = 5
    window_end_action = INTROSPECT:30:analyze.sh:TRACING
```

The process has one tracing window: each time `main_work` ends it, the count
of `worker` restarts too. A `window_end_action` in the section of `worker`
would be carried out only in a window in which `worker` reaches its 7 traces
before `main_work` reaches its 5.

---

## Summary

| Capability | Status |
|------------|:------:|
| Domain ON/OFF/STANDBY/MONITORING | ✅ |
| Event enable/disable (`c_start`, `py_start`…) | ✅ |
| Per-thread filtering (domain-level) | ✅ |
| Rate control (all functions) | ✅ |
| INTROSPECT auto-pause | ✅ |
| SIGUSR1 reconfiguration | ✅ |
| Rate control per named function | ✅ |
| Enable C bridge for one function only | ✅ |
| Suppress tracing for a specific function | ✅ |
| Thread filter per named lexgion | ✅ |
| Wildcard/regex name matching | Deferred |
