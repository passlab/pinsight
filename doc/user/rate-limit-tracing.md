# Rate-Limit Tracing

## What is Rate-Limit Tracing?

Rate-limit tracing is a PInsight feature that constrains the volume of trace data collected during program execution. Instead of tracing **every** invocation of a region (which can generate gigabytes of data), rate-limit tracing allows users to specify:

- **`trace_starts_at`**: Skip the first N invocations before tracing begins.
- **`max_num_traces`**: Stop tracing after collecting N traces.
- **`tracing_rate`**: Trace every Kth invocation (sampling).

Together, these three parameters form the **rate-limit triple** `(trace_starts_at, max_num_traces, tracing_rate)`.

## Motivation and Benefits

1. **Reduced data volume**: Full tracing of every OpenMP region in a real application (e.g., LULESH with 6 threads) can produce 1.5 GB+ of trace data per run. Rate-limit tracing bounds the output to kilobytes or low megabytes.

2. **Lower overhead**: Writing trace data to LTTng buffers has measurable cost (12–42% overhead with full tracing). Rate-limited tracing followed by a mode switch to OFF, STANDBY or MONITORING at the end of the tracing window leaves only the cost of that mode for the rest of the run (see [domain_trace_modes.md](domain_trace_modes.md)).

3. **Representative sampling**: Many parallel applications exhibit steady-state behavior. Tracing the first N iterations is often sufficient to characterize performance. `trace_starts_at` can skip warm-up iterations, and `tracing_rate` enables periodic sampling over longer runs.

4. **Auto-triggered mode switch**: When a region has been traced `max_num_traces` times, the tracing window ends and PInsight switches the domains named by the `window_end_action` key (e.g., TRACING → OFF or TRACING → MONITORING). From then on those domains write no records, and what remains is the cost of the new mode.

## User Configuration

Rate-limit tracing is configured in the PInsight configuration file (`PINSIGHT_CONFIG_FILE`, or `pinsight_trace_config.txt` in the current directory) at two levels. The mode of the domain is set in its `[OpenMP.tracing]` section; the rate keys and `window_end_action` are keys of the Lexgion sections. Write a comment on a line of its own: the parser takes everything after `=` as the value, and a mode followed by `# ...` is read as TRACING.

### Domain-level (default for all regions)

```ini
[OpenMP.tracing]
trace_mode = TRACING

[Lexgion(OpenMP).default]
trace_starts_at = 0
max_num_traces = 100
tracing_rate = 1
# switch OpenMP to OFF when a region has been traced max_num_traces times
window_end_action = OpenMP:OFF
```

`[Lexgion(OpenMP).default]` applies rate-limiting to all OpenMP regions that have no section of their own (`[Lexgion.default]` does the same for every domain). Only the **outermost parallel or teams region** enforces these limits; the regions inside it take its decision. `window_end_action = OpenMP:OFF` switches only OpenMP; a mode alone (`window_end_action = OFF`) switches every domain.

### Address-level (specific region)

```ini
[Lexgion(0x401234)]
trace_starts_at = 10
max_num_traces = 50
tracing_rate = 5
window_end_action = OpenMP:MONITORING
```

This applies rate-limiting to a specific code region identified by its address (`codeptr_ra`). This is required for nested/inner regions (e.g., a specific work loop) to have independent rate-limiting.

## Regions That Can Be Rate-Limit Traced (OpenMP)

### Enclosing regions (topmost — rate-limited by default)

These are the outermost regions that can be independently rate-limit traced using the domain-level config:

| Region | Callback | Implementation Status |
|--------|----------|----------------------|
| **parallel** | `parallel_begin/end` | ✅ Implemented |
| **teams** | `parallel_begin/end` (flag-based) | ✅ Implemented (shares parallel callback) |

### Nested regions (rate-limited only with address-specific config)

These regions are nested inside parallel/teams. By default, they **piggyback** on the enclosing region's tracing decision. To independently rate-limit them, the user must provide an address-specific config entry (`[Lexgion(0xADDRESS)]` section):

| Region | Callback | Implementation Status |
|--------|----------|----------------------|
| **loop** | `work_begin/end` (wstype=loop) | ✅ Implemented |
| **sections** | `work_begin/end` (wstype=sections) | ✅ Implemented |
| **single** | `work_begin/end` (wstype=single) | ✅ Implemented |
| **distribute** | `work_begin/end` (wstype=distribute) | ✅ Implemented |
| **taskloop** | `work_begin/end` (wstype=taskloop) | ✅ Implemented |
| **masked** | `masked_begin/end` | ✅ Implemented |
| **explicit task** | `task_create/schedule` | ❌ Not yet implemented |
| **taskgroup** | `sync_region (taskgroup)` | ❌ Not yet implemented |
| **target** | `target_begin/end` | ❌ Not yet implemented |

### Associated regions (never independently rate-limited)

| Region | Callback | Rationale |
|--------|----------|-----------|
| **implicit_task** | `implicit_task_begin/end` | Associated with the enclosing parallel region. The implicit_task lexgion exists mainly so non-master threads can access the enclosing task record: at `implicit_task_begin` each thread copies the region instance's decision into its own implicit task record. Rate-limiting is done for the parallel region, by the thread that began it. |
| **sync_region (barrier)** | `sync_region_begin/end` | Inherits tracing decision from the enclosing work or parallel region. |

## Runtime Rate-Limit Checking

### How it works

Each lexgion (a code region identified by its code address and type; every thread has its own lexgion for a region) maintains a `trace_counter` that tracks how many times it has been traced. When an execution begins, `lexgion_trace_decision_rate()` decides from `trace_starts_at`, `max_num_traces` and `tracing_rate` whether it is traced, and `lexgion_trace_commit()` increments the counter if it is. `lexgion_post_trace_update()`, called when the execution ends, checks if `max_num_traces` has been reached. When reached, the tracing window ends: `pinsight_fire_window_end()` carries out the region's `window_end_action` (e.g., switch to OFF mode). When a new tracing window begins (a changed configuration file, or an action that sets a domain to TRACING), the counter restarts from 0 at the region's next execution.

### Per-region enforcement rules

#### Parallel / teams regions

`parallel` and `teams` share one callback and follow the same rules; a teams region has a lexgion of its own type. Everything is done on the thread that encounters the construct (thread 0 of the new team): the trace decision and the count at `parallel_begin`, the check for the end of the window at `parallel_end`.

In TRACING, a region decides for itself, and is counted against `max_num_traces`, if either holds:

1. **Outermost** — the region does not begin inside a parallel region that PInsight follows in TRACING: the thread is in its initial task, or in a region begun in STANDBY or MONITORING, whose tasks PInsight does not follow. PInsight sees this from the encountering task, which has no PInsight record then. `parallel_begin` keeps the answer in the `nested` flag of the thread's level for the region, and `parallel_end` reads the same flag, so begin and end agree. There is no walk of the lexgion stack.
2. **Has address-specific config** — `lexgion_has_address_specific_config(lgp)`: `lgp->trace_config->codeptr == lgp->codeptr_ra`, i.e. a `[Lexgion(0x...)]` section has the region's address. Such a region decides for itself even when it is nested.

```c
/* parallel_begin */
lexgion_set_trace_config(lgp, OpenMP_domain_index);
rate_limited = lexgion_has_address_specific_config(lgp) || !nested;
if (rate_limited ? lexgion_trace_decision_rate(lgp)
                 : (enc->trace_bit & OPENMP_BIT_TRACED)) { /* the enclosing instance's decision */
    record->trace_bit = OPENMP_BIT_TRACING | OPENMP_BIT_TRACED;
    if (rate_limited)
        lexgion_trace_commit(lgp);                         /* trace_counter++ */
}

/* parallel_end, same thread; rate_limited again from the level's nested flag */
if (traced && rate_limited)
    lexgion_post_trace_update(lgp);                        /* window end at max_num_traces */
```

A region that decides for itself takes the rate keys of its `[Lexgion(0x...)]` section, else of `[Lexgion(OpenMP).default]`, else of `[Lexgion.default]`. A nested region without a section of its own takes the decision of the instance it is nested in, read from the thread's implicit task record, and is not counted. So with nested parallel (parallel inside parallel), only the **outermost** parallel is rate-limited by default. A nested region with a section of its own is rate-limited on its own: it can be traced when the instance it is nested in is not.

The counts are per thread, because every thread has its own lexgion for a region. When the threads of an outer team begin the same nested region, each thread counts its own instances, and with `window_end_trigger = first` (the default) the first thread whose count reaches `max_num_traces` ends the window.

An outermost region that begins in MONITORING is only counted as an execution: no decision is made, nothing is counted against `max_num_traces`, and the region ends no window. (A region nested in a region followed in TRACING does not read the mode; it follows the enclosing region.)

#### Work regions (loop, sections, single, distribute, taskloop, masked)

At `work_begin`, PInsight checks `retrieve_lexgion_trace_config(codeptr_ra)`:
- **Address-specific config exists**: Creates its own lexgion with independent `trace_counter` and rate-limiting. A work construct whose address is the address of its parallel region does not get one. (With clang and LLVM's OpenMP runtime, the loop of a combined `parallel for` has an address of its own and gets one.)
- **No address-specific config**: Piggybacks on the enclosing parallel region: it takes the region instance's decision from the thread's implicit task record, and the region's lexgion for the event switches. No independent rate-limiting — the enclosing parallel region handles it.

At `work_end`, PInsight finds out whether the construct has its own lexgion from the record on top of the stack: it is the construct's own if it is an OpenMP record whose type is the construct's type (loop, sections, single, taskloop, ...; a `masked` likewise):
```
// top != NULL && top->lgp->domain == OpenMP_domain_index &&
// top->lgp->type == pinsight_openmp_work_region(wstype)
if (work_has_own_lexgion) {
    lexgion_post_trace_update(lgp);
}
```
The type is the construct, not the `work` callback, so a construct without its own lexgion that ends inside a construct with one (a `taskloop` inside a `single` that has an address config) does not take the outer construct's record for its own.

The same pattern applies to **masked** regions.

#### Implicit task

Never independently rate-limited. The implicit_task lexgion exists for non-master threads to access the enclosing task record. Rate-limiting for the parallel region is done by the thread that began it: the decision and the count at `parallel_begin`, the window end at `parallel_end`.

#### Explicit task (not yet implemented)

Task regions can nest (task inside task). When implemented, the rate-limiting check will use the same combined condition as parallel regions:
- Rate-limit if address-specific config **OR** topmost explicit task (no enclosing explicit task on the stack).

#### Taskgroup (not yet implemented)

Taskgroup regions are sync regions that group tasks. When implemented, they would follow the same pattern as work regions — rate-limited only with address-specific config.

#### Target (not yet implemented)

Target regions offload computation to accelerators. When implemented, they would be treated as top-level regions (similar to parallel) for rate-limiting purposes, enforcing the domain default by default.

## Example Configuration

### Trace first 100 iterations, then switch to OFF

```ini
[OpenMP.tracing]
trace_mode = TRACING

[Lexgion(OpenMP).default]
trace_starts_at = 0
max_num_traces = 100
tracing_rate = 1
window_end_action = OpenMP:OFF
```

This traces every invocation of the topmost parallel region until 100 traces are collected, then switches OpenMP to OFF. OFF is final: OpenMP stays OFF for the rest of the run. The OpenMP runtime cannot detach a tool while the program runs, so PInsight stays attached, says so once, and records nothing, at the cost of STANDBY. With `window_end_action = OpenMP:STANDBY` the cost is the same, and a configuration reload (`kill -USR1`) can switch OpenMP back to TRACING. The file must have changed, else the reload is ignored; a changed file starts a new tracing window, in which every region has its full `max_num_traces` again.

### Sample every 10th iteration, no limit

```ini
[OpenMP.tracing]
trace_mode = TRACING

[Lexgion(OpenMP).default]
trace_starts_at = 0
max_num_traces = -1
tracing_rate = 10
```

This traces every 10th invocation indefinitely, reducing data volume by ~10×.

### Rate-limit a specific hot loop independently

```ini
[OpenMP.tracing]
trace_mode = TRACING

[Lexgion(0x401234)]
trace_starts_at = 50
max_num_traces = 20
tracing_rate = 1
window_end_action = OpenMP:MONITORING
```

This skips the first 50 invocations of the loop at address `0x401234`, collects 20 traces, then switches OpenMP to MONITORING. Until then, other regions use the domain default (full TRACING with no rate limit). The switch is for the whole OpenMP domain: after it, no OpenMP region is recorded, only counted. Without `window_end_action`, the loop is no longer traced after its 20 traces and the other regions go on being traced.
