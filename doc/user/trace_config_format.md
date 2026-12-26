# PInsight Trace Configuration Format

PInsight uses an enhanced INI-style configuration file to control tracing behavior at runtime.

## The two instruments

PInsight has two independent collection instruments per domain, and the
config sections split accordingly:

- **Every section kind configures the TRACING instrument** (event
  tracing) — `[Domain.tracing]`, `[Domain.PunitKind(...)]`, all
  `[Lexgion...]` sections, and subdomain forms — **except**
  `[Domain.sampling]`. (`[Domain.default]` was REMOVED 2026-10 — the
  parser rejects it with guidance. `[Lexgion.default]` and
  `[Lexgion(Domain).default]` keep their names: there, `default` marks
  scope, not an instrument.)
- **`[Domain.sampling]` configures the SAMPLING instrument** (periodic
  probes). Its only switch is `interval_us` (0 = disabled, the default);
  it is never gated by `trace_mode`, and it is never an inheritance base
  for Lexgion sections. Keys: `interval_us`, `sampler_thread =
  shared|own` (latched at start), `max_depth`, `output`,
  `overhead_budget`, `process_fraction`.
- **`[Tracing.default]` and `[Sampling.default]` hold the values every
  domain starts from**: `trace_mode`, and the sampling keys. A domain takes
  a value from them for each key its own `[Domain.tracing]` or
  `[Domain.sampling]` section does not write. See "Defaults for All
  Domains" below.
- Window actions are homed on the tracing side but may flip sampling via
  a `Domain:sampling=<interval_us>` clause in `window_end_action`
  (numeric only; `0` disables — there is no `sampling=off` keyword).
- There is no inheritance field in a section header (removed 2026-12): what a
  section starts from is fixed, see "What a section starts from" below.
- Quiescent baseline = `trace_mode = STANDBY` **and** `interval_us = 0`.
- Environment variables: `PINSIGHT_TRACE_<DOMAIN>` (trace mode),
  `PINSIGHT_SAMPLING_<DOMAIN>` (sampling interval_us), and
  `PINSIGHT_WINDOW=start:max:rate:timeout[:end_action]` (cross-instrument
  — the action may include `Domain:sampling=<us>` clauses). Env applies
  once at startup, overriding the config file (`PINSIGHT_WINDOW` only in part
  when a file is read, see its grammar at the end); a SIGUSR1 reload reads the
  file only, and only if it has changed. A mode or an interval set this way is the domain's own value:
  a later `[Tracing.default]` or `[Sampling.default]` does not replace it,
  the domain's own section does.

## File Structure

The configuration file consists of sections. Each section targets a specific tracing scope, which could be a Domain or a Code Region/Lexgion. A domain, such as OpenMP, MPI, or CUDA, defines a set of events (omp_parallel_begin, omp_parallel_end, etc.) and a group of parallel units (e.g. team, thread, device for OpenMP). A code region/lexgion enclose a specific piece of code, e.g. a function, a parallel region. 

A line whose first character other than a space is `#` is a comment (`;` does not start one). A comment must be on a line of its own: the text after a value is part of the value, so `trace_mode = OFF   # sampler only` is read as TRACING and `omp_task_create = on   # tasks` as off.

### Section Header Format

```ini
[ACTION Target] : PunitSets
```

#### 1. ACTION (Optional)
Specifies how the new configuration interacts with the existing configuration. There are three actions:

- **SET** (Default): Merge new settings with existing configuration. Only the fields explicitly specified in the section body are modified; all other fields retain their current values. If no configuration exists for the target, a new one is created.
- **RESET**: Revert the target to its computed/system defaults. No section body is needed. Only valid for `*.default` sections (see validity table below).
- **REMOVE**: Delete or disable the configuration for the target. No section body is needed. Only valid for non-default sections. Supports **wildcard removal**: `[REMOVE Domain.PunitKind(*)]` removes all configs of that punit kind.

#### 2. Target
Specifies what is being configured. There are seven types of targets:
- **`Tracing.default`**, **`Sampling.default`**: the defaults for all domains, `trace_mode`, `calling_context` and the sampling keys. Not sections of a domain; see "Defaults for All Domains" below.
- **`Domain.tracing`**: Domain-wide settings and defaults — trace mode (`trace_mode`), punit scope (`Domain.PunitKind = (Range)`), per-event on/off, plus node-policy keys such as `device_activity` (HIP/CUDA). E.g., `OpenMP.tracing`, `HIP.tracing`.
- **`Domain.PunitKind(PunitSet)`**: Configuration for a subset of parallel units (e.g., `OpenMP.team(0-3, 7, 12-20)`, `MPI.rank(0-4)`).
- **`Lexgion.default`**: Default configuration for all code regions across all domains. Holds rate keys and the window action only; event switches are not accepted here (write them in `Domain.tracing` or `Lexgion(Domain).default`).
- **`Lexgion(Domain).default`**: Default lexgion configuration for a specific domain (e.g., `Lexgion(OpenMP).default`). Eagerly initialized as `Lexgion.default ⊕ Domain.tracing` (rate triple from global default, events from domain default).
- **`Lexgion(Address)` or `Lexgion(Addr1, Addr2, ...)`**: Configuration for one or more specific code regions by address (e.g., `Lexgion(0x400500)` or `Lexgion(0x400500, 0x400600)`). When multiple addresses are listed, each gets its own config but shares the same section body settings.

> [!IMPORTANT]
> Sections should appear in the config file in the order listed above: `Domain.tracing` → `Domain.sampling` → `Domain.PunitKind(Set)` → `Lexgion.default` → `Lexgion(Domain).default` → `Lexgion(Address)`. This is required because all inheritance is resolved at parse time as a snapshot copy of the referenced target's current state. A section that inherits from or depends on a target defined later in the file will see stale or uninitialized defaults.


##### Action-Target Validity

| Target Type | SET | RESET | REMOVE |
|---|---|---|---|
| `Tracing.default`, `Sampling.default` | ✅ Merge settings | ✅ Forget the section's values | ❌ Invalid (use RESET) |
| `Domain.tracing` | ✅ Merge settings | ✅ Revert to system install defaults | ❌ Invalid (use RESET) |
| `Domain.sampling` | ✅ Merge settings | ✅ Revert to compiled defaults | ❌ Invalid (use RESET) |
| `Lexgion.default` | ✅ Merge settings | ✅ Revert to system defaults | ❌ Invalid (use RESET) |
| `Lexgion(Domain).default` | ✅ Merge settings | ✅ Revert to `Lexgion.default ⊕ Domain.tracing` | ❌ Invalid (use RESET) |
| `Domain.PunitKind(Set)` | ✅ Merge settings | ❌ Invalid (use REMOVE) | ✅ Clear/disable this punit-specific config so they will use default settings in the future |
| `Domain.PunitKind(*)` | ❌ Invalid | ❌ Invalid | ✅ Remove ALL configs of this punit kind so they will use default settings in the future |
| `Lexgion(Address)` | ✅ Merge settings | ❌ Invalid (use REMOVE) | ✅ Mark lexgion-specific config as removed so they will use default settings in the future |

##### RESET Semantics by Target

| Target | RESET reverts to... |
|---|---|
| `Tracing.default`, `Sampling.default` | No default values: the domains that took a value from the section go back to the built-in one. |
| `Domain.tracing` | System install defaults: mode = TRACING if domain has registered events (OFF otherwise), events as registered by the domain. Punit ranges are not reverted. The domain has no `trace_mode` of its own any more, so it takes the one of `Tracing.default` if that section has one. |
| `Domain.sampling` | Compiled defaults. The domain has no sampling key of its own any more, so it takes the keys of `Sampling.default` that are written. |
| `Lexgion.default` | System install defaults: `tracing_rate=1`, `trace_starts_at=0`, `max_num_traces=-1` |
| `Lexgion(Domain).default` | Computed default: rate triple from `Lexgion.default` + events from `Domain.tracing` |

#### 3. What a section starts from (implicit inheritance)
Nothing is written in the header for this. The former inheritance field (`[Target] : Domain.tracing : PunitSets`) was removed; a header that still has it gets a warning and the field is ignored.

> | Section | Event switches of domain D start from | Rate keys start from |
> |---|---|---|
> | `Lexgion(D).default` | `D.tracing` | `Lexgion.default` |
> | `Lexgion(D:name)` | `Lexgion(D).default` if written earlier in the file, otherwise `D.tracing` | `Lexgion(D).default` if written earlier in the file, otherwise `Lexgion.default` |
> | `Lexgion(Address)`, `Lexgion(name)` without a domain | the same, for **every** domain D | `Lexgion.default` (the section's domain is not known when the file is read) |
> | `Domain.PunitKind(Set)` | its own `Domain.tracing` | (no rate keys) |
>
> A lexgion therefore traces the same way with or without a section of its own, until a key in its section changes something. Two limits apply:
> - A Lexgion section may turn **on** an event that `Lexgion(D).default` has off. It cannot turn on an event that `D.tracing` has off: the domain's switch is the master switch, the key has no effect and the parser prints a warning.
> - **Cost of a switched-off event.** In the CUDA domain, a runtime call whose events are all off in `[CUDA.tracing]` is not intercepted at all, so it costs nothing (the CUPTI callback for it is disabled; this follows config reloads). In the Python domain the `sys.monitoring` event mask follows the switches in the same way, and a single function that will not be recorded (both event types off for it, or its `max_num_traces` used up) is switched off in the interpreter and costs nothing; see `python_trace_config.md`, section 1.2. In OpenMP and MPI the event is still intercepted and then dropped.
> - To give several lexgions the same settings, list them in one header (`[Lexgion(Python:foo, Python:bar)]`, `[Lexgion(0x400500, 0x400600)]`).
>
> Each domain reads only its own switches, so taking all domains never applies one domain's switches to another.

> **Note:** The starting values are taken at parse time as a **snapshot copy**. If a default section is modified later in the configuration file, sections that already inherited from it (earlier in the file) are **not** retroactively updated. Only sections defined after the change will see the new defaults. Write the sections in this order: `Domain.tracing`, then `Lexgion.default`, then `Lexgion(Domain).default`, then the named and address sections.

> **Punit filtering: what works today.** A punit set on a Lexgion section header (`[Lexgion(0x4010bd)] : OpenMP.thread(0-3)`, `[Lexgion(Python:worker)] : Python.thread(1-2)`) is honoured at run time. A standalone `[Domain.PunitKind(Set)]` section and the domain-wide punit scope key in `[Domain.tracing]` are parsed and printed but have no run-time effect yet.

#### 4. PunitSet (Optional)
Additional punit constraints from other domains, separated by commas. **Only applies to `Domain.PunitKind(Set)`, `Lexgion(Address)` and named `Lexgion(Domain:name)` sections** — Lexgion default sections do not use PunitSet.
- Format: `Domain.PunitKind(PunitSet)`
- Example: `MPI.rank(0-3, 8-15, 63), CUDA.device(0)`

**How a constraint is tested.** When a region begins, PInsight reads each constrained punit's number on the thread that runs the region and tests it against the set. All constraints of the header must match. The punit may belong to another domain than the region: `[Lexgion(Python:worker)] : OpenMP.thread(0)` limits a Python function by the OpenMP thread number.

| Punit | Its number on the calling thread | No number (the constraint does not match) |
|---|---|---|
| `OpenMP.thread` | `omp_get_thread_num()` | a thread OpenMP has not used |
| `OpenMP.team` | `omp_get_team_num()` | a thread OpenMP has not used |
| `OpenMP.device` | `omp_get_device_num()` | a thread OpenMP has not used |
| `Python.thread` | CPython's id of the thread (main thread 1) | a thread that has run no Python code |
| `CUDA.device`, `HIP.device` | the thread's current device (`cudaGetDevice()`, `hipGetDevice()`) | a thread that has made no CUDA / HIP call |
| `MPI.rank` | the rank of the process, on every one of its threads | before the rank is known; a program that does not use MPI |

- **A constraint never matches on a thread its domain has not used.** `OpenMP.thread(0)` does not select a plain Python thread or a plain pthread, although `omp_get_thread_num()` would return 0 there. The test does not change the thread: it does not make it an OpenMP thread.
- **A thread a domain has used stays that domain's thread.** A Python thread that ran one OpenMP parallel region is an OpenMP thread from then on. Outside parallel regions its OpenMP thread number is 0, so `OpenMP.thread(0)` matches there.
- **The first use does not count for the region around it.** A Python function that makes its thread's first OpenMP call is entered before OpenMP knows the thread, so `OpenMP.thread(0)` on that function does not match that one call. It matches from the thread's next call on. The same holds for a thread's first CUDA or HIP call and `CUDA.device`, `HIP.device`.
- **`MPI.rank` is about the process.** `[Lexgion(0x4010bd)] : MPI.rank(0)` on an OpenMP region selects every thread of rank 0, also worker threads that never call MPI. The rank is the `mpirank` field of the records: the launcher's value from the environment at start (`PMI_RANK`, `OMPI_COMM_WORLD_RANK`) if there is one, the real rank from `MPI_Init` on. Until it is known, and in a program that does not use MPI, an `MPI.rank` constraint matches nothing.
- **OpenMP regions:** the constraint limits the records of the region's implicit tasks and of the constructs inside it. The `parallel_begin`, `parallel_end` and join records of the region are written without the test.

### Section Body (Key-Value Pairs)

#### Domain Tracing Configuration (`Domain.tracing`)
- **Trace Mode**: `trace_mode = OFF|STANDBY|MONITORING|TRACING` — the domain-wide operating mode. Domain-wide only: not valid in `Domain.PunitKind(Set)` sections (a punit subset cannot have its own mode).
- **Calling Context**: `calling_context = on|off` — whether the records of the domain's regions carry their calling context. See "Calling Context" below for the levels at which the key can be written.
  - **OFF is final.** A domain that is `OFF` when PInsight has read its configuration at start (the file, then the `PINSIGHT_TRACE_<DOMAIN>` variables), or that a reload or a window end action switches to `OFF` later, stays `OFF` for the rest of the run, in every domain. A later request for another mode is ignored, with the message `the <Domain> domain is OFF for the rest of the run`. `OFF` means PInsight takes its hooks out of the domain's runtime as far as that runtime allows, and a hook that is out cannot be put back in every runtime. To switch a domain on later, start it in `STANDBY`.
  - **A switch takes effect at the next call.** For MPI and CUDA: the mode is read when a call begins, and the end of the call follows what its begin did. A call that is open while the mode is switched keeps the mode it began with, so its begin record has its end record. One exception in CUDA: a switch to `STANDBY` or `OFF` turns the CUDA callbacks off at once, so a call that is open at that instant (a thread blocked in `cudaDeviceSynchronize`, for example) has a begin record and no end record.
  - **In OpenMP a switch takes effect at the next parallel region.** The mode is read when a thread begins a parallel region and is not inside a region tree that is being traced. The region takes that mode for itself and for everything inside it (its implicit tasks on every thread of the team, its worksharing and masked constructs, its barriers, the regions nested in it), to its end:
    - A tree that began in `TRACING` is recorded to its last end record after the mode was lowered. Every begin record has its end record.
    - A region that began in `STANDBY` stays out of the trace after the mode was raised, with its constructs. A region nested in it that begins after the switch is recorded: it is not inside a traced tree, so it takes the mode at its own begin.
    - A program that is one parallel region for the whole run does not react to a switch: the region keeps the mode it began with. `max_num_traces` and `tracing_rate` still limit what it records.
    - The records of a thread (`thread_begin`, `thread_end`, and the begin and end of its initial region) follow the mode at the time OpenMP starts the thread: a thread that started while the mode was `STANDBY` has none of them.
    - `OFF` when the program starts means that PInsight does not attach to the OpenMP runtime at all, at no cost. `OFF` set while the program runs behaves as `STANDBY` (the OpenMP runtime cannot detach a tool while the program runs; PInsight says so once) and is final like every `OFF`.
    - Worksharing and masked constructs outside any parallel region are not recorded, in any mode.
  - **In Python a switch takes effect for all threads at once**, at the next safe point of the main thread, where the `sys.monitoring` event mask is changed (`TRACING`: function and C-call events; `MONITORING`: function events, of which the end of a function is switched off at the function's first call, since the mode only counts; `STANDBY`: none).
    - Between `TRACING` and `MONITORING` function events stay on: a function that began traced gets its end record after a switch to `MONITORING`, and a function that began in `MONITORING` gets none after a switch to `TRACING`: the calls that begin after that safe point are recorded.
    - The interpreter delivers no end for a function or a C call that is open when its events leave the mask. So the functions open at a switch to `STANDBY` or `OFF`, and a C call open at a switch from `TRACING` to a lower mode, have a begin record and no end record. The calls after a switch back are recorded with begin and end.
  - [domain_trace_modes.md](domain_trace_modes.md) has the modes and the switch for every domain in one place.
- **Punit Scope**: `Domain.PunitKind = (Range)` (e.g., `OpenMP.thread = (0-15)`) — which parallel units are traced. Domain-wide only. **Not yet effective at run time** (all domains, checked 2026-12-02 on OpenMP and Python): the range is parsed, printed and used to validate punit sets written elsewhere, but threads outside it are still traced. (Event names never contain a dot, so a dotted key is always a punit-scope key.)
- **Event Control**: `EventName = on|off`
- **GPU activity node-policy** (HIP/CUDA only): `device_activity = off | on | anyone_per_node | leader_per_node | rotate_per_node:<ms>` — controls *which ranks* open the GPU activity pool (ROCTracer/CUPTI). Default **`off`**. See **Node-Policy Keys** below.

#### Sampling Configuration (`Domain.sampling`)

The sampling instrument's per-domain section. Independent of `trace_mode`;
never an inheritance base; `RESET` reverts to compiled defaults, `REMOVE`
is invalid.

| key | values / default | hot-reload | meaning |
| --- | --- | --- | --- |
| `interval_us` | ≥ 0; default 0 (disabled) | ✅ (SIGUSR1 / window) | THE sampling switch and period |
| `sampler_thread` | `shared` \| `own`; default `shared` | ❌ latched at sampler start | which framework thread runs/paces this domain's probe |
| `max_depth` | > 0; default 128 | ✅ | stack-walk depth cap (truncation flagged in the record) |
| `output` | `record` \| `profile` \| `both`; default `record` | ✅ | `record` emits sample records; `profile` (in-memory aggregation) not yet active |
| `overhead_budget` | percent, e.g. `1%`; default unset | ✅ | parsed; auto-rate control not yet active |
| `process_fraction` | (0, 1]; default 1.0 | ❌ one draw at sampler start | sample only this fraction of processes (at-scale subset) |

```ini
[Python.tracing]
    # pure sampler: no sys.monitoring callbacks
    trace_mode = OFF

[Python.sampling]
    # 100 Hz
    interval_us = 10000
```

#### Defaults for All Domains (`Tracing.default`, `Sampling.default`)

Two sections hold the values every domain starts from. Like
`Lexgion.default` they are not sections of a domain.

| Section | Keys |
|---|---|
| `[Tracing.default]` | `trace_mode`, `calling_context` (see "Calling Context" below: this key has more levels than the three of the rule here) |
| `[Sampling.default]` | `interval_us`, `sampler_thread`, `max_depth`, `output`, `overhead_budget`, `process_fraction` |

**The rule.** The value of one of these keys in a domain is, in this order:

1. the domain's own value: written in its `[Domain.tracing]` or
   `[Domain.sampling]` section, set by `PINSIGHT_TRACE_<DOMAIN>` or
   `PINSIGHT_SAMPLING_<DOMAIN>`, or set by a window end action that names
   the domain or all domains (`MONITORING`, `OpenMP:OFF`,
   `Python:sampling=1000`; for a mode, see "Reload" below);
2. the value written in the default section;
3. the built-in value (`trace_mode = TRACING`, `interval_us = 0`, ...).

The rule is per key: `[Python.sampling] interval_us = 0` leaves Python's
`max_depth` at the value of `[Sampling.default]`.

| To get | Write |
|---|---|
| Trace MPI only | `[Tracing.default] trace_mode = OFF` and `[MPI.tracing] trace_mode = TRACING` |
| Everything in MONITORING, CUDA traced | `[Tracing.default] trace_mode = MONITORING` and `[CUDA.tracing] trace_mode = TRACING` |
| Sample at 100 Hz in every domain that has a sampler | `[Sampling.default] interval_us = 10000` |
| The same, but not Python | add `[Python.sampling] interval_us = 0` |

```ini
[Tracing.default]
    trace_mode = OFF

[MPI.tracing]
    trace_mode = TRACING
```

- **The order in the file does not matter.** The values are resolved when
  the whole file has been read: `[MPI.tracing]` may come before or after
  `[Tracing.default]`, and the domain's own value wins either way. (Lexgion
  sections are different: they copy their starting values when they are
  read.)
- **Only `trace_mode` and `calling_context` are valid in `[Tracing.default]`.** An event switch, a
  punit range or a domain setting (`device_activity`,
  `trace_during_import`) belongs to one domain. The parser reports it as an
  error, ignores the key and reads the rest of the section.
- **Reload.** A reload that changes a value of a default section reaches
  every domain that has no value of its own for that key. To make a domain
  follow the defaults again, write `[RESET Domain.tracing]` or
  `[RESET Domain.sampling]`: deleting the key from the file is not enough,
  because a reload is read on top of the state the process has. A window
  end action that changed a domain's mode counts as that domain's own value
  in the same way.
- **A domain that is `OFF` does not come back.** This holds for a mode
  taken from `[Tracing.default]` as for the domain's own, and for
  `[RESET Domain.tracing]` (see "OFF is final" below).
- **Minimum interval of a sampler.** A sampler can declare the shortest
  interval at which it is worth running. An `interval_us` that a domain
  takes from `[Sampling.default]` and that is below it is raised to it,
  with one notice; an `interval_us` in the domain's own section is taken as
  written. The Python stack sampler's minimum is 5000 (for each sample it
  has to take the interpreter's lock, which a running thread gives up after
  CPython's switch interval, 5 ms by default).
- **The config dump** (the manifest's config text) shows the two sections
  as written, and marks each key a domain took from them with a comment
  line, `# trace_mode: from [Tracing.default]`.
- **Not process-wide switches.** The process begin and end records and the
  thread records (`thread_info`) are written whatever `[Tracing.default]`
  says.

A section `[X.tracing]` or `[X.sampling]` whose `X` is not a domain of this
build on this machine is ignored with a warning (a misspelled name, or a
domain that is not compiled in or whose runtime is not present).
`[Process.tracing]` and `[Process.sampling]` are reserved for a planned
domain (threads, locks, libc calls, native stack sampling) and are ignored
with a message that says so.

#### Node-Policy Keys (`device_activity`, energy `measure`)

A *node-policy* selects **which ranks perform a per-process capability measurement** — the
GPU activity pool (`device_activity`, HIP/CUDA) or energy (`measure`, `[Energy]`). It is
resolved **once at startup (per-run)** and is **not windowed** (use `trace_mode` for
per-window on/off). Full design: `doc/node_singleton_measurement_design.md`.

Values (case-insensitive):

| Value | Meaning |
|---|---|
| `off` | disabled |
| `on` | every rank measures/collects |
| `anyone_per_node` | exactly one **arbitrary** rank/node (elected via a node-local `flock` file) |
| `leader_per_node` | exactly one **deterministic** rank/node — the node leader (`PINSIGHT_NODE_LEADER` env → local-rank env `FLUX_TASK_LOCAL_ID`/`SLURM_LOCALID`/`OMPI_COMM_WORLD_LOCAL_RANK`/`MPI_LOCALRANKID` → MPI `Comm_split_type` → lock fallback) |
| `rotate_per_node:<ms>` | one **rotating** collector/node, cycling every `<ms>`. **Phase 3 — not yet implemented; currently falls back to `leader_per_node`.** `device_activity` only. |

- **`device_activity`** gates **only** the GPU activity pool — **host-side HIP/CUDA tracing
  stays on for all ranks** regardless. Default **`off`** (activity is the expensive GPU-side
  path, now opt-in). `off` keeps host launch/memcpy/sync events but drops kernel/memcpy
  *activity* (GPU-exec) records; `anyone_per_node`/`leader_per_node` collect on exactly one
  GPU/node (≈¼ the overhead at 4 ranks/node, at the cost of 1 GPU/node of activity coverage).
  Set in `[HIP.tracing]` / `[CUDA.tracing]`. **Replaces the removed
  `PINSIGHT_HIP_DISABLE_ACTIVITY` env** (which was equivalent to `device_activity = off`).
- **Implementation status:** `off`/`on`/`anyone_per_node`/`leader_per_node` implemented and
  hardware-validated (Phase 1). `rotate_per_node` parses but is not yet active.

#### `[Energy]` Section

Energy/power is a measurement **service** — *not* a domain (no modes, lexgions, or punits),
so it uses a plain `[Energy]` section. The only runtime key today is `measure`:

```ini
[Energy]
    measure = off | on | anyone_per_node | leader_per_node
```
- Selects **which ranks measure energy** (same node-policy values; `rotate_per_node` is
  **not** valid for energy). Default **`off`** (since 2026-07-31 — energy is
  opt-in; earlier builds defaulted to `on`).
  `leader_per_node`/`anyone_per_node` → exactly one rank/node measures, yielding one clean
  node-energy series (fixes multi-rank multi-counting of the shared node counters).
- Also settable via env **`PINSIGHT_MEASURE_ENERGY`** (`ON|OFF|ANYONE_PER_NODE|LEADER_PER_NODE`),
  which **overrides** the config key.
- **Limitation:** per-platform enables and socket/device masks are future work
  (`doc/energy_power_implementation_plan.md`); any other `[Energy]` keys are currently ignored.

#### `[Manifest]` Section

The manifest (trace-provenance bursts: run_id, binding, binary identity, effective-config
hash — **user guide: `doc/user/manifest.md`**; design: `pinsight-eval/docs/design/ws1_manifest_design.md (private dev repo)`)
is a service like energy — plain section, two keys:

```ini
[Manifest]
    interval = 10
    libraries = on
```
- `libraries = on | off` (default `on`): whether a burst lists the loaded
  libraries of the process, one `manifest_library` record each (address
  range, load base, build-id, path), which is what turns an address of a
  record into a function and a source line after the run. Reloadable. A
  value that is not `on`/`off` (`1`/`0`) and a key the section does not
  have are reported with a warning and ignored.
- `interval`: periodic burst cadence in **seconds**; `0` = startup/transition bursts only. Default
  **`10`**. Reloadable via SIGUSR1. For windowed captures (snapshot/rotation), set it
  below half the shortest window so every chunk contains a full burst.
- There is deliberately **no on/off key for the manifest as a whole** — whether manifest events are recorded is
  decided by the LTTng session (`lttng enable-event -u 'pinsight_manifest_lttng_ust:*'`),
  which is uniform per session; a mid-run-flippable config key would leave later
  snapshot windows without provenance. Periodic emission additionally requires that
  something is being collected (any domain ≠ `OFF`, any domain's sampling
  `interval_us` > 0, or `[Energy] measure ≠ off`) — the
  dormancy rule: a fully-off preloaded process stays at zero ambient activity.
- With env `PINSIGHT_MANIFEST_DIR` set (normally by the launcher/`pinsight-manifest.sh`),
  the control thread also writes the effective-config content to
  `$PINSIGHT_MANIFEST_DIR/pinsight_config.<hash>.txt` (content-addressed; at start and
  after each reload). Unset → no files are ever written.

#### `[Knob]` Section

Application knobs: named values that the program reads from PInsight while
it runs. PInsight does not use them itself. A reload changes them, so a
knob can tune the program without a restart, e.g. the number of threads of
a parallel region. An INTROSPECT script, which gets the path of the
configuration file and the pid of the program, can write new values and
send SIGUSR1. During an INTROSPECT pause the signal ends the pause, and the
changed file is read before the program goes on: one signal is enough. Like
every change of the file, a new knob value starts a new tracing window (see
"Tracing window" below).

```ini
[Knob]
    solver_threads = 4
    tolerance = 1e-6
    output_prefix = run_a
```

- **Type of a value.** An integer if the whole value reads as one (`strtol`,
  base 0: `010` is octal, 8; `0x10` is 16); else a floating-point number if
  the whole value reads as one (`1e-6`, `2.5`); else a string: the rest of
  the line after `=`, without the spaces at its ends (spaces inside and
  quotes are kept).
- **No comment after a value.** `solver_threads = 8   # threads` is the
  string `8   # threads`. Write a comment on a line of its own.
- **Limits.** 64 knobs (a further one is not created, with a warning);
  names up to 63 characters and strings up to 255; longer ones are cut.
- **The section name is `Knob`**, with a capital K: `[knob]` is ignored
  without a message.

The program reads a knob with one of three functions of `libpinsight.so`,
declared in `src/app_knob.h` (not installed):

| Function | Returns | For a name not in the file |
|---|---|---|
| `int pinsight_get_knob_int(const char *name)` | an integer knob; a floating-point knob cut to an int | `0` |
| `double pinsight_get_knob_double(const char *name)` | a floating-point knob; an integer knob converted | `0.0` |
| `const char *pinsight_get_knob_string(const char *name)` | a string knob | `""` |

Use the function of the knob's type: a string knob read as a number, or a
number read as a string, gives no usable value (the value is kept in one
union, without conversion).

A program that should also run without PInsight declares the functions weak
and tests them:

```c
int pinsight_get_knob_int(const char *name) __attribute__((weak));

int nthreads = 2;  /* without PInsight, or without the knob */
if (pinsight_get_knob_int && pinsight_get_knob_int("solver_threads") > 0)
    nthreads = pinsight_get_knob_int("solver_threads");
#pragma omp parallel num_threads(nthreads)
```

- **Run it with `LD_PRELOAD=libpinsight.so`.** A weak function is looked up
  when the program starts. PInsight loaded only by `OMP_TOOL_LIBRARIES`
  comes later: the test finds no function and the program uses its own
  value. A program linked with `-lpinsight` can call the functions directly
  (`#include "app_knob.h"`, `-I<pinsight>/src`).
- **Reload.** A reload sets the knobs that the file lists. A knob that the
  file no longer lists keeps its last value: a knob cannot be removed, and
  an action word in the header (`[RESET Knob]`, `[REMOVE Knob]`) is not
  acted on, the body is read as for `[Knob]`. The program sees a new value
  at its next call.
- **Threads.** The control thread writes the new values while the
  program's threads may read them, without a lock. A string is copied in
  place: a thread that reads it during a reload can get part of the old and
  part of the new string.
- **Cost.** A call compares the name with the knobs' names one by one
  (`strcmp`, at most 64). Read a knob where a region or an iteration
  begins, not in an inner loop.
- **The config dump.** The knobs are part of the effective configuration
  that the manifest hashes (`pinsight.config_hash`) and writes to
  `PINSIGHT_MANIFEST_DIR`, so a change of a knob changes the hash (a
  floating-point knob is written with six decimals: a change below 1e-6
  does not).
- The Python module has no knob function.

#### Lexgion Configuration (applies to `Lexgion.default`, `Lexgion(Domain).default`, and `Lexgion(Address)`)
- **Tracing Rate**: `tracing_rate = N` (Trace 1 out of N executions)
  - Executions are counted per region and per thread, when an execution begins. A region that is open several times at once on a thread (recursion) is limited like any other: each nested execution counts.
  - OpenMP: a parallel region nested inside another one is counted on its own only if it has its own `[Lexgion(address)]` section; otherwise only the outermost parallel region is rate-limited.
- **Max Traces**: `max_num_traces = N` (per region and per thread, in one tracing window)
  - Python: the first thread that uses up the quota of a function switches the function off in the interpreter for every thread, so with several threads the other threads record between 0 and N calls of it (`python_trace_config.md`, section 1.2).
- **Start Delay**: `trace_starts_at = N` (executions of the region on the thread since the start of the program, without those while the domain is in STANDBY or OFF; a new tracing window does not restart this count)

> **Tracing window.** The process has one tracing window at a time, for all
> domains and regions. It ends — and `window_end_action` is carried out — when
> **either** the count trigger (`max_num_traces`, per `window_end_trigger`) **or**
> the time trigger (`window_timeout`, wall-clock seconds) fires, whichever comes
> first. The first window begins when the program starts. A new one begins
>
> - when a window end action sets a domain to TRACING (a *cyclic* window), and
> - when a changed configuration file is reloaded. A window that is still running
>   ends there, and its `window_end_action` is not carried out.
>
> In a new window every region counts its traces from 0 again, the action of each
> section can be carried out once more, and the clock of `window_timeout` starts
> again. The action of `[Lexgion.default]` is kept once for each domain and once for
> `window_timeout`, so an INTROSPECT without a resume mode can pause the program more
> than once in a window. More on both: [domain_trace_modes.md](domain_trace_modes.md), "A reload of
> the configuration file" and "Automatic switching at the end of a tracing window".

- **Auto Mode Switch**: `window_end_action = MODE` — Action performed when the TRACING window ends (count trigger and/or `window_timeout`). Supports:
  - Shorthand: `window_end_action = MONITORING` (applies to every domain, not only the domain of the lexgion)
  - Explicit per-domain: `window_end_action = OpenMP:MONITORING, MPI:OFF`
  - A domain that is OFF is not switched (OFF is final): the action's mode for it is ignored, with a message, and the other domains are switched.
  - **INTROSPECT action**: `window_end_action = INTROSPECT:pause:script[:resume_mode]`
    - `pause` — seconds to pause the app before auto-resuming (the INTROSPECT *pause duration*; internally `introspect_pause_duration`). Semantics:
      - `> 0`: pause for N seconds (interruptible by SIGUSR1)
      - `0`: no pause — run the script and immediately continue
      - `-1`: pause indefinitely — only SIGUSR1 resumes the app
    - `script` — analysis script to launch (`-` = none). It is started with `bash`, with the arguments `<trace_dir> <app_pid> <config_file>`: `$LTTNG_HOME/lttng-traces` (or `$HOME/lttng-traces`), the process id, and `PINSIGHT_CONFIG_FILE` (or `pinsight_trace_config.txt`). `LD_PRELOAD` and `OMP_TOOL_LIBRARIES` are removed from its environment.
    - `resume_mode` — domain mode after resume: `OFF`, `STANDBY`, `MONITORING` or `TRACING` for every domain, or `Domain:MODE` pairs. Without it the modes stay as they are. `TRACING` alone also switches on a domain that the file has in STANDBY or MONITORING; `OpenMP:TRACING` leaves the others as they are.
    - When INTROSPECT fires, the control thread starts the script (it does not wait for it), then pauses the application until the pause duration elapses or SIGUSR1 arrives, then sets the resume mode, and then lets the application go on. A thread pauses at its next PInsight callback. PInsight does not rotate the LTTng session; the trace directory is where LTTng writes its sessions by default.
    - SIGUSR1 during the pause ends the pause. A changed configuration file is read before the resume mode is set, so the resume mode wins over the file's `trace_mode` for the domains it names, except `trace_mode = OFF`, which is final. Without a resume mode the file sets the modes and starts the next window.
- **Window Timeout**: `window_timeout = N` — End the TRACING window after **N wall-clock seconds** (integer) and perform the `window_end_action` of `[Lexgion.default]`, **even if no region reaches `max_num_traces`**. Write it in `[Lexgion.default]`: in another Lexgion section it has no effect. `0`/absent/negative = disabled (default). This is a single per-process backstop handled entirely in the control thread (zero application overhead); the clock starts at process start and again with each new window. Use it standalone for time-windowed capture ("trace the first N seconds, then drop to MONITORING"), or alongside a count trigger as a guaranteed ceiling on TRACING duration.
- **Count Policy**: `window_end_trigger = first | all` — Which count condition ends the window (default `first`):
  - `first` — the first region to reach `max_num_traces` fires (lowest overhead; biased coverage).
  - `all` — fire only once **every** region this thread has encountered has capped (per-thread; the first thread to satisfy it fires). ⚠ If a region is rare or never re-reached the window may never end via count alone — pair `all` with a `window_timeout` backstop (PInsight warns at startup if you don't).
  - `anchor` — **reserved, not yet implemented** (the parser rejects it and falls back to `first`).
- **Event Control**: `Domain.EventName = on|off`, or the bare `EventName = on|off`. Not accepted in `Lexgion.default` (ignored with a warning). The bare form uses the section's own domain when it has one (`Lexgion(Domain).default`, `Lexgion(Domain:name)`); in other Lexgion sections the event name must be unique across domains, otherwise use the `Domain.` form. A switch changes only that event; the others keep the inherited value.
- **Unrecognized keys** in a domain tracing section (`[Domain.tracing]`, `[Domain.PunitKind(Set)]`) or a Lexgion section are reported with a warning and ignored.

#### Calling Context (`calling_context`)

(A guide with an example: [calling_context.md](calling_context.md).)

`calling_context = on | off` says whether the records of a region carry
their calling context: the chain of calls that led to the region, as the id
of a node of a call tree that PInsight writes into the trace
([trace_records.md](trace_records.md), section 5). It is off unless a
section turns it on. The OpenMP, MPI and CUDA records have it; HIP
follows. The Python records have none: the context of a Python function is
the function records around it, and `calling_context = on` written for the
Python domain alone is reported as having no effect
([python_trace_config.md](python_trace_config.md), section 1.10).

The key can be written at five levels. The value of a region is the first
that is written, from the most specific to the least:

| | Section | It holds for |
|---|---|---|
| 1 | `[Lexgion(address)]`, `[Lexgion(Domain:name)]` | that region |
| 2 | `[Lexgion(Domain).default]` | the regions of the domain without a value of their own |
| 3 | `[Lexgion.default]` | the regions of every domain |
| 4 | `[Domain.tracing]` | the domain |
| 5 | `[Tracing.default]` | the program |

The more specific section wins in both directions. This differs from an
event switch, where the domain's switch is the master.

| To get | Write |
|---|---|
| Calling context for everything | `[Tracing.default] calling_context = on` |
| For OpenMP only | `[OpenMP.tracing] calling_context = on` |
| For one region, nothing else | `[Lexgion(0x401C52)] calling_context = on` |
| For OpenMP, but not one hot region | `[OpenMP.tracing] calling_context = on` and `[Lexgion(0x401C52)] calling_context = off` |

```ini
[OpenMP.tracing]
    trace_mode = TRACING
    calling_context = on

[Lexgion(0x401C52)]
    calling_context = off
```

- **The session must record the provider `pinsight_cct_lttng_ust`**
  (`scripts/trace.sh` enables it). Without it the records carry 0 and no
  stack is walked.
- **Reading it.** `python3 analysis/calling_context.py <trace>` lists, for
  every event, the paths its records came from with calls and time.
- **The order in the file does not matter.** The value of every region is
  worked out when the whole file has been read.
- **Reload.** A reload takes effect at the next region that begins. In
  `[Tracing.default]`, `[Domain.tracing]` and `[Lexgion.default]` the key
  stays as it was written until it is written again or the section is
  reset (`[RESET ...]`), as every key of those sections. In the section of
  a region and in `[Lexgion(Domain).default]` it is what the file that was
  read last says: a section that no longer has the key takes the value of
  the next level.
- **Not valid** in a `[Domain.PunitKind(Set)]` section and in the sampling
  sections.
- **Cost.** With the key off a record costs the writing of one more field
  (about 75 instructions; none for an OpenMP record, where the field took
  the place of `omp_team_num`). With it on, the stack is walked where a
  construct or a call begins, which costs about 600 instructions (40 to 80
  ns, less than writing one record); an MPI call and a parallel region that
  are made again from the same place take no walk. See [overhead.md](overhead.md). A region that is
  not traced (rate control, the mode) pays nothing.
- **A library built without `PINSIGHT_CALLING_CONTEXT`** has no such field
  in its records; `calling_context = on` is reported with a warning.

---

## Examples

### 1. Setting Domain-Wide Configuration
Set trace mode and punit scope for the OpenMP domain.
```ini
[OpenMP.tracing]
    trace_mode = TRACING
    OpenMP.team = (0-4)
    OpenMP.thread = (0, 15)
```

### 2. Disabling a Domain at Runtime
Send `kill -USR1 <pid>` after editing the config file to stop OpenMP tracing for the rest of the run. Switched OFF while the program runs, OpenMP costs what STANDBY costs (the runtime cannot detach a tool); OFF costs nothing only when the program starts with it.
```ini
[OpenMP.tracing]
    trace_mode = OFF
```

### 2b. STANDBY Mode (Recoverable Low-Overhead)
No event is looked at: OpenMP and MPI keep their hooks and return at once, CUDA and HIP disable their callbacks, Python's event mask is empty. Unlike OFF (final), STANDBY can be switched back to TRACING via `kill -USR1`.
```ini
[OpenMP.tracing]
    trace_mode = STANDBY
```

### 3. Setting Domain Event Configuration
Merge new event settings with existing OpenMP configuration.
```ini
[OpenMP.tracing]
    omp_task_create = on
```

### 4. Resetting a Domain to Install Defaults
Revert OpenMP mode and event configuration back to system install defaults (mode = TRACING if events are registered).
```ini
[RESET OpenMP.tracing]
```

### 5. Adding Specific Thread Tracing
Set tracing config for threads 0-3 without affecting other threads.
```ini
[OpenMP.thread(0-3)]
    omp_task_schedule = on
```

### 6. Setting Domain-Specific Lexgion Defaults
Set default tracing behavior for all OpenMP lexgions.
```ini
[Lexgion(OpenMP).default]
    omp_thread_begin = on
    omp_thread_end = on
    omp_task_create = on
    omp_task_schedule = on
    trace_starts_at = 0
    max_num_traces = 200
    tracing_rate = 1
```

### 7. Resetting a Domain-Specific Lexgion Default
Revert to computed default (`Lexgion.default ⊕ OpenMP.tracing`).
```ini
[RESET Lexgion(OpenMP).default]
```

### 8. Removing a Lexgion Trace
Stop tracing a specific code region.
```ini
[REMOVE Lexgion(0x4010bd)]
```

### 9. Configuring Multiple Lexgions at Once
Apply the same settings to multiple code regions.
```ini
[Lexgion(0x400500, 0x400600, 0x400700)]
    max_num_traces = 100
    tracing_rate = 5
```

### 10. Removing Multiple Lexgions at Once
```ini
[REMOVE Lexgion(0x400500, 0x400600)]
```

### 11. Removing a Punit-Specific Config
Remove the thread-specific config; those threads fall back to domain default.
```ini
[REMOVE OpenMP.thread(0-3)]
```

### 12. Removing All Thread Configs (Wildcard)
Remove all `OpenMP.thread(*)` configs without knowing individual sets.
```ini
[REMOVE OpenMP.thread(*)]
```

### 13. Automatic Mode Switching After Tracing
Trace every lexgion until the first one has been traced 100 times on a thread, then switch every domain to MONITORING. With the default `window_end_trigger = first`, the window ends for all regions when the first region reaches `max_num_traces`: a region that runs half as often has about 50 traces then. To wait until every region a thread has seen has 100, add `window_end_trigger = all` and a `window_timeout` (example 21).
```ini
[Lexgion.default]
    max_num_traces = 100
    tracing_rate = 1
    window_end_action = MONITORING
```

### 14. Per-Domain Auto Mode Switch
Trace 50 executions of a specific region, then set OpenMP to MONITORING and MPI to OFF.
```ini
[Lexgion(0x400500)]
    max_num_traces = 50
    window_end_action = OpenMP:MONITORING, MPI:OFF
```

### 15. Introspect-Analyze-Resume Workflow
Trace 100 executions, then introspect for 60 seconds while running an analysis script. The app resumes in TRACING mode after the script sends SIGUSR1 or the timeout expires. PInsight does not rotate the LTTng session.
```ini
[Lexgion.default]
    max_num_traces = 100
    tracing_rate = 10
    window_end_action = INTROSPECT:60:analyze_traces.sh:TRACING
```

### 16. INTROSPECT via Environment Variable
Same as above, configured entirely via env var. The `PINSIGHT_WINDOW`
variable mirrors `[Lexgion.default]`; its grammar is
`start:max:rate:window_timeout[:window_end_action_string]` (see "Environment Variables"
below). Here `window_timeout` is `0` (disabled):
```bash
PINSIGHT_WINDOW=0:100:10:0:INTROSPECT:60:analyze_traces.sh:TRACING
```

### 17. Indefinite INTROSPECT (Interactive Debugging)
Introspect indefinitely with no script — only SIGUSR1 resumes the app. With the file unchanged the regions stay at their limit: the app pauses once for each domain with a region that reaches it (an OpenMP and MPI program twice), then runs on without another pause. Change the file (or `touch` it) before the signal, and the next window begins.
```ini
[Lexgion.default]
    max_num_traces = 50
    window_end_action = INTROSPECT:-1:-
```

### 18. Fire-and-Forget INTROSPECT (No Pause)
Run the analysis script immediately without pausing the application. Useful for background analysis that doesn't need the app to stop. With `TRACING` the next window begins at once: the script is started again each time a region has 100 more traces, and tracing goes on. Leave `:TRACING` out if the regions are to stop at 100 traces.
```ini
[Lexgion.default]
    max_num_traces = 100
    window_end_action = INTROSPECT:0:analyze_traces.sh:TRACING
```

### 19. INTROSPECT with STANDBY Resume
After introspection, resume in STANDBY mode (near-zero overhead, recoverable by a changed file with `trace_mode = TRACING` in the domain's section).
```ini
[Lexgion.default]
    max_num_traces = 200
    window_end_action = INTROSPECT:60:analyze.sh:STANDBY
```

### 20. Time-Windowed Capture (`window_timeout`, standalone)
Trace for the first 30 wall-clock seconds, then drop to MONITORING — no count cap
needed. Useful to bound trace volume/overhead deterministically (e.g. on GPU runs
where activity records are not rate-limited).
```ini
[HIP.tracing]
    trace_mode = TRACING
[Lexgion.default]
    window_timeout = 30
    window_end_action = HIP:MONITORING
```

### 21. Count OR Timeout, with the `all` Policy
End the window when **all** regions this thread has seen have hit 50 traces — but
guarantee the window closes by 60 s regardless (backstop for the `all` never-fires
case). Whichever fires first wins.
```ini
[Lexgion.default]
    max_num_traces = 50
    window_end_trigger = all
    window_timeout = 60
    window_end_action = MONITORING
```

### 22. Cyclic INTROSPECT Bounded by `window_timeout`
Each TRACING window ends by 45 s (or earlier if 100 traces are reached), runs the
analysis script, and resumes to TRACING for the next window. The timeout re-arms
every cycle, so each window is bounded.
```ini
[Lexgion.default]
    max_num_traces = 100
    window_timeout = 45
    window_end_action = INTROSPECT:30:analyze.sh:TRACING
```

### 23. GPU Activity on One Rank/Node (`device_activity`)
Trace host-side HIP on every rank, but collect the GPU activity pool on only the node
leader — cutting the multi-rank activity-collection overhead while keeping GPU-exec data
for one GPU/node. (Set `on` for all GPUs, `off` for host-only.)
```ini
[HIP.tracing]
    trace_mode = TRACING
    HIP_kernel_launch = on
    device_activity   = leader_per_node
```

### 24. One-Rank-Per-Node Energy (`[Energy] measure`)
Measure node energy on exactly one rank/node (avoids multiple-counting the shared node
counters). Equivalent env: `PINSIGHT_MEASURE_ENERGY=LEADER_PER_NODE` (overrides the file).
```ini
[Energy]
    measure = leader_per_node
```

---

## Environment Variables

Configuration can also be supplied without a file:

| Variable | Purpose |
|----------|---------|
| `PINSIGHT_CONFIG_FILE` | Path to a trace-config file (otherwise `./pinsight_trace_config.txt`). |
| `PINSIGHT_TRACE_<DOMAIN>` | Override one domain's mode, e.g. `PINSIGHT_TRACE_HIP=MONITORING`. Accepts `OFF`/`STANDBY`/`MONITORING`/`TRACING` (and `ON`/`1`/`TRUE` → TRACING). |
| `PINSIGHT_SAMPLING_<DOMAIN>` | Override one domain's sampling `interval_us`, e.g. `PINSIGHT_SAMPLING_PYTHON=10000`; `0` = off. |
| `PINSIGHT_WINDOW` | Configure the default tracing window (replaces `[Lexgion.default]` rate/window/mode-after knobs; with a configuration file, see the grammar below). |
| `PINSIGHT_MEASURE_ENERGY` | Energy node-policy: `ON`/`OFF`/`ANYONE_PER_NODE`/`LEADER_PER_NODE`. **Overrides** `[Energy] measure`, at start and at every reload, so the file's `measure` has no effect while it is set. Which variant measures is fixed at the first arm (per-run). |
| `PINSIGHT_NODE_LEADER` | Optional launcher-set hint (`1` on the chosen rank) that designates the node leader for `leader_per_node` policies; otherwise a local-rank env var / MPI is used. |

The README, "Environment Variables", lists every variable PInsight reads,
with the debug ones and when each is read.

> **Removed:** `PINSIGHT_HIP_DISABLE_ACTIVITY` — replaced by `[HIP.tracing] device_activity = off` (config-only; `device_activity` also defaults to `off`).

### `PINSIGHT_WINDOW` grammar
```
PINSIGHT_WINDOW = start : max : rate : window_timeout [ : window_end_action_string ]
```
Read as: *the window starts at `start`, caps at `max` traces, is sampled at `rate`,
times out after `window_timeout` seconds, then performs `window_end_action_string`.*
- `window_timeout` is integer seconds; `0` = disabled.
- To set a mode-after with **no** timeout, put `0` in the 4th field:
  `0:50:1:0:HIP:MONITORING`. For a timeout with **no** count cap:
  `0:-1:1:30:HIP:MONITORING`.
- `window_end_action_string` accepts everything `window_end_action` does, including
  `INTROSPECT:pause:script[:resume_mode]`.
- Example — cap at 50 traces *or* 30 s, then HIP→MONITORING:
  `PINSIGHT_WINDOW=0:50:1:30:HIP:MONITORING`.
- When a configuration file is read, only the variable's `window_timeout`
  and the action at that timeout take effect at start; its `start`, `max`
  and `rate` fields and the action at `max` take effect only after the
  first reload of a changed file, for the keys that `[Lexgion.default]` in the file does not
  write.

> **Old names.** This variable was `PINSIGHT_TRACE_WINDOW` (same grammar)
> from 2026-06 to 2026-10, and before 2026-06 `PINSIGHT_TRACE_RATE`, with
> grammar `start:max:rate[:window_end_action_string]` (no `window_timeout`
> field).
> Neither old name is read any more, and nothing warns about them: a run
> that sets one gets the default window. A value that used a 4th field
> (e.g. `0:50:1:HIP:MONITORING`) must insert the `window_timeout` field:
> `0:50:1:0:HIP:MONITORING`.
