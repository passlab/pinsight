# Design: `pinsight_region_begin` / `pinsight_region_end` User Instrumentation API

> **Status: a proposal, not built.** The library has no User domain and no
> `pinsight_region_begin()` / `pinsight_region_end()`: nothing in `src/` or
> `CMakeLists.txt` defines them, and a configuration with `[User.tracing]` gets the
> warning "unknown domain 'User'". The code sketches below use the names the code
> has today (the lexgion and its record, the trace bit of each instance, the domain
> DSL); the names that do not exist yet (`User_domain_index`, `register_User_trace_domain()`,
> the provider `pinsight_user_lttng_ust`, the files of section 8) are proposed. The
> questions of section 10 are open.

## Goal

Allow users to manually instrument code regions for PInsight tracing, complementing
the automatic interposition (OMPT, PMPI, CUPTI) with explicit begin/end markers.

---

## 1. API Signature

### Recommended API

```c
#include <pinsight_user.h>

void pinsight_region_begin(const char *name);
void pinsight_region_end(const char *name);
```

### Arguments

| Argument | Type | Purpose |
|----------|------|---------|
| `name` | `const char *` | Region identifier (e.g., `"solver_phase"`, `"matrix_multiply"`) |

### Rationale

- **Name-based identification** instead of codeptr — user regions don't have runtime return
  addresses like OMPT callbacks. The name string serves as the stable, human-readable identifier.
- **Name in both begin/end** — enables validation (mismatched begin/end detection) and supports
  interleaved regions across different code paths.
- **No `type` parameter needed** — a lexgion has a domain and a type within the domain
  (`lexgion_t.domain`, `lexgion_t.type`); for user regions the domain is the User domain
  and there is a single type (0), as in the Python domain.

### Alternative: Name + Category

```c
void pinsight_region_begin(const char *category, const char *name);
void pinsight_region_end(const char *category, const char *name);
```

This would allow users to group regions (e.g., `"solver"`, `"io"`, `"comm"`) and enable
category-level config. **Defer this to a future extension** — start simple with just `name`.

### Alternative: Return codeptr automatically

```c
// Use __builtin_return_address(0) internally to get the call site
void pinsight_region_begin(const char *name);
// Internally: codeptr_ra = __builtin_return_address(0);
```

This gives each call site a unique binary address, allowing address-specific config like
OpenMP regions. The name is then used only for display/config file matching.

> [!IMPORTANT]
> **Design decision**: Should lexgions be identified by **name** or by **codeptr** (call site address)?
>
> | Approach | Pros | Cons |
> |----------|------|------|
> | **Name only** | Stable across rebuilds, human-readable config, same name = same region | Hash table lookup, string comparison overhead |
> | **Codeptr only** | Consistent with OMPT, existing lookup code works | Changes on recompile, not human-readable |
> | **Both** (recommended) | Name for config matching + display, codeptr for fast lookup | Slightly more complex, best of both worlds |
>
> **Recommendation**: Use `__builtin_return_address(0)` as the primary key (like OMPT), but
> store the `name` string in the lexgion for config file matching and trace output. This approach
> reuses the existing `find_lexgion()` fast-path lookup by address, while allowing name-based
> config in the config file.

---

## 2. Lexgion Identification & Lookup

### Option A: Codeptr-primary (recommended)

```c
void pinsight_region_begin(const char *name) {
    const void *codeptr = __builtin_return_address(0);
    pinsight_thread_t *t = pinsight_thread_self();
    lexgion_record_t *rec = lexgion_begin(t, User_domain_index, 0, codeptr);
    if (rec == NULL)
        return;                    // lexgion table or stack full
    lexgion_t *lgp = rec->lgp;
    // Name for the named sections, once per call site and reload (as the MPI wrapper):
    if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = name;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;  // resolve the config again
    }
    // ... rate decision into rec->trace_bit, LTTng tracepoint ...
}
```

**Requires**: no new field. `lexgion_t` has `const char *name`, which the Python, MPI and
CUDA domains set for the named sections. It is a borrowed pointer: the name must stay valid
while the lexgion uses it. A string literal does; a name built at run time would have to be
copied by the User domain.

### Option B: Name-primary (hash table)

```c
void pinsight_region_begin(const char *name) {
    lexgion_t *lgp = find_or_create_user_lexgion_by_name(name);
    // ... push, rate-limit, trace ...
}
```

**Requires**: A hash table mapping `name → lexgion_t*`. Thread-safe with reader-writer lock.

### Recommendation

**Option A (codeptr-primary)** — reuses the existing `lexgion_begin()` infrastructure with minimal
changes. The name is supplementary for config matching and trace output.

---

## 3. Domain Registration: "User" Domain

### Domain Index

A domain gets its index when it is registered: `register_<Domain>_trace_domain()` stores
`num_domain` in a global (`OpenMP_domain_index`, `MPI_domain_index`, ...) and adds the domain
to `domain_info_table[]`. The User domain would have `User_domain_index`, set the same way.

### Domain definition

In the DSL of the other domains, as `src/trace_domain_MPI.h`:

```c
// src/trace_domain_User.h
#define USER_DOMAIN_DEFINITION                                    \
  TRACE_DOMAIN_BEGIN("User", TRACE_EVENT_ID_NATIVE)               \
  TRACE_SUBDOMAIN_BEGIN("region")                                 \
  TRACE_EVENT("pinsight_region", 1, 0, NULL)                      \
  TRACE_SUBDOMAIN_END()                                           \
  TRACE_DOMAIN_END()

static inline struct domain_info *register_User_trace_domain(void) {
  User_domain_index = num_domain;
  // bind the TRACE_IMPL_* macros and expand USER_DOMAIN_DEFINITION,
  // as register_MPI_trace_domain() does
  domain_info_table[User_domain_index].starting_mode = PINSIGHT_TRACE_MODE_TRACING;
  return &domain_info_table[User_domain_index];
}
```

`initial_setup_config()` (`trace_config.c`) calls it, under `#ifdef PINSIGHT_USER`, next to
the other `register_*_trace_domain()` calls. One event covers the begin and the end record,
as one MPI function does: the end record is written if and only if the begin record was.

### Environment Variable

```bash
PINSIGHT_TRACE_USER=TRACING    # (default)
PINSIGHT_TRACE_USER=MONITORING # bookkeeping only
PINSIGHT_TRACE_USER=STANDBY    # nothing done, can be switched on later
PINSIGHT_TRACE_USER=OFF        # skip entirely, for the rest of the run
```

This gives users domain-level control for all user-instrumented regions, just like
`PINSIGHT_TRACE_OPENMP`. It needs no code: `setup_config_env()` reads
`PINSIGHT_TRACE_<DOMAIN>` for every registered domain.

---

## 4. LTTng Tracepoint Design

### New Tracepoint Provider

Create `user_lttng_ust_tracepoint.h`:

```c
LTTNG_UST_TRACEPOINT_EVENT(
    pinsight_user_lttng_ust,
    region_begin,
    LTTNG_UST_TP_ARGS(
        const pinsight_thread_t *, t,
        const char *, region_name,
        const void *, codeptr,
        unsigned int, record_id,
        unsigned int, counter
    ),
    LTTNG_UST_TP_FIELDS(
        COMMON_LTTNG_UST_TP_FIELDS_PROCESS
        COMMON_LTTNG_UST_TP_FIELDS_THREAD_OF(t)
        COMMON_LTTNG_UST_TP_FIELDS_OMP_THREAD_NUM_OF(t)
        lttng_ust_field_string(region_name, region_name)
        lttng_ust_field_integer_hex(unsigned long, codeptr, (unsigned long)codeptr)
        lttng_ust_field_integer(unsigned int, record_id, record_id)
        lttng_ust_field_integer(unsigned int, counter, counter)
    )
)

LTTNG_UST_TRACEPOINT_EVENT(
    pinsight_user_lttng_ust,
    region_end,
    LTTNG_UST_TP_ARGS(
        const pinsight_thread_t *, t,
        const char *, region_name,
        const void *, codeptr,
        unsigned int, record_id,
        unsigned int, counter
    ),
    LTTNG_UST_TP_FIELDS(
        COMMON_LTTNG_UST_TP_FIELDS_PROCESS
        COMMON_LTTNG_UST_TP_FIELDS_THREAD_OF(t)
        COMMON_LTTNG_UST_TP_FIELDS_OMP_THREAD_NUM_OF(t)
        lttng_ust_field_string(region_name, region_name)
        lttng_ust_field_integer_hex(unsigned long, codeptr, (unsigned long)codeptr)
        lttng_ust_field_integer(unsigned int, record_id, record_id)
        lttng_ust_field_integer(unsigned int, counter, counter)
    )
)
```

**Key fields**:
- `pid`, `mpirank` (in a build with MPI), `tid` and `omp_thread_num` (in a build with
  OpenMP) — what the records of every domain carry
  (`common_tp_fields_global_lttng_ust_tracepoint.h`); the event takes the calling thread's
  object `t` as its first argument, as the OpenMP and MPI events do
- `region_name` — the user-specified string identifier
- `codeptr` — call site address for symbol resolution
- `record_id` — links begin/end pairs (from lexgion counter)
- `counter` — total invocation count

Whether the records also carry the `calling_context` field, as the MPI records do, is open.

**LTTng session**: `lttng enable-event -u 'pinsight_user_lttng_ust:*'`

---

## 5. trace_config Integration

### Config File: Name-Based Sections

Since user regions are identified by name, the config file uses **name-based** lexgion
sections in addition to address-based sections. The parser already reads them as
`[Lexgion(Domain:name)]` (the Python, MPI and CUDA domains use them); the User domain
would use the same form:

```ini
# Domain-level: control all user regions
[User.tracing]
    trace_mode = TRACING

# Default for all user regions
[Lexgion(User).default]
    max_num_traces = 200
    tracing_rate = 10

# Name-specific config: matched by region name
[Lexgion(User:solver_phase)]
    max_num_traces = 500
    tracing_rate = 1
    window_end_action = INTROSPECT:30:analyze_solver.sh:MONITORING

[Lexgion(User:matrix_multiply)]
    max_num_traces = 50
    tracing_rate = 5
    window_end_action = MONITORING
```

Today, without a User domain, the parser warns about `[User.tracing]` and ignores it, and
ignores `[Lexgion(User).default]` without a word. It reads `[Lexgion(User:solver_phase)]` in
the form `[Lexgion(file:name)]`: a section for every region named `solver_phase` whose source
file name begins with `User`, or that has no source file name (an MPI call, a CUDA function).

### Config Resolution Order

```
[Lexgion(User:solver_phase)]     ← name-specific (highest priority): the keys it writes
    ⊕ [Lexgion(User).default]    ← domain default: rate keys, if written earlier in the file
    ⊕ [Lexgion.default]          ← global default: rate keys otherwise, and the window keys
```

A user region without a section of its own takes `[Lexgion(User).default]`; when the file
has none, that is `[Lexgion.default]` with the event switches of `[User.tracing]`.

### Implementation in trace_config_parse.c

Nothing is to be added to the parser. It reads named sections and stores each as a named
entry of `lexgion_trace_config[]` (`get_or_create_named_lexgion_config()`):

```c
// In parse_section_header():
// [Lexgion(0x401234)]           → match by codeptr
// [Lexgion(User:solver_phase)]  → match by name, in the User domain
```

At run time `lexgion_trace_config_lookup()` (`pinsight.c`) tries the address, then the name
in `lgp->name`, then `[Lexgion(Domain).default]`, then `[Lexgion.default]`. So
`pinsight_region_begin()` only has to set `lgp->name` to the region name before the config
is resolved, as the MPI and CUDA callbacks do.

### Interaction with Existing Features

| Feature | Behavior with User Regions |
|---------|---------------------------|
| **Rate-limiting** (`max_num_traces`, `tracing_rate`) | Works — the same decision as in the other domains, kept in the trace bit of the instance's record (`lexgion_record_t.trace_bit`) |
| **Mode switching** (`window_end_action`) | Works — triggers when user region hits `max_num_traces` |
| **INTROSPECT action** | Works — runs the script and pauses the application when user region limit reached. Today a SIGUSR1 sent during the pause ends the pause without reading the file; the file is read the next time the control thread wakes, for example at a second SIGUSR1 |
| **Event filtering** | Not applicable (the User domain has one event, for the begin and end records) |
| **SIGUSR1 reload** | Works — `[User.tracing]` trace_mode changes take effect on reload |
| **Domain OFF** | `PINSIGHT_TRACE_USER=OFF` → `pinsight_region_begin()` returns early |

---

## 6. Implementation Sketch

### pinsight_region_begin()

Modeled on the MPI wrapper (`PMPI_CALL_PROLOGUE` / `PMPI_CALL_EPILOGUE` in `pmpi_mpi.c`):
rate control in three steps (decide and commit when the instance begins, check the window
when it ends; see `pinsight.h`), and the decision kept in the instance's record.

```c
void pinsight_region_begin(const char *name) {
    pinsight_check_pause();                    // cooperative pause for INTROSPECT

    // 1. OFF and STANDBY: nothing is done, nothing is pushed
    if (!DOMAIN_TRACE_ACTIVE(domain_trace_config[User_domain_index].mode))
        return;

    // 2. Count the execution and push its record (reuses existing infrastructure)
    pinsight_thread_t *t = pinsight_thread_self();
    pinsight_thread_bind(t, User_domain_index, -1);
    const void *codeptr = __builtin_return_address(0);
    lexgion_record_t *rec = lexgion_begin(t, User_domain_index, 0, codeptr);
    if (rec == NULL)
        return;                                // lexgion table or stack full
    lexgion_t *lgp = rec->lgp;

    // 3. The name for the named sections, once per call site and reload
    if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;  // resolve the config again
    }

    // 4. TRACING: decide (resolves the config: address, name, [Lexgion(User).default],
    //    [Lexgion.default]; event switch; punit set; rate keys), commit, write the record.
    //    MONITORING only counts (step 2).
    if (PINSIGHT_SHOULD_TRACE(User_domain_index) &&
        lexgion_trace_decision_domain_event(lgp, User_domain_index, 0)) {
        rec->trace_bit = 1;                    // the decision of this instance
        lexgion_trace_commit(lgp);             // trace_counter++
        lttng_ust_tracepoint(pinsight_user_lttng_ust, region_begin, t,
                             name, codeptr, rec->record_id, lgp->counter);
    }
}
```

### pinsight_region_end()

```c
void pinsight_region_end(const char *name) {
    pinsight_thread_t *t = pinsight_thread_self();

    // The end obeys the begin: it ends the record its begin pushed and reads
    // no mode. No User record on top: the begin pushed nothing.
    if (!lexgion_top_is_domain(t, User_domain_index))
        return;
    unsigned int trace_bit = top_lexgion(t)->trace_bit;
    unsigned int record_id;
    lexgion_t *lgp = pop_lexgion(t, &record_id);
    lgp->end_codeptr_ra = __builtin_return_address(0);

    if (trace_bit) {
        lttng_ust_tracepoint(pinsight_user_lttng_ust, region_end, t,
                             name, lgp->codeptr_ra, record_id, lgp->counter);
        lexgion_post_trace_update(lgp);        // window end at max_num_traces
    }
}
```

The end has another call site than the begin, so it cannot find its record by address as
the MPI wrapper does (`lexgion_end_match_bit()`). If a begin pushed nothing (STANDBY, a full
table) inside an open user region, the end above pops the enclosing region's record; matching
the name (question 1 of section 10) would tell the two apart.

---

## 7. Thread Safety

- Each thread's lexgion stack and lexgion table are in its own `pinsight_thread_t`
  (`pinsight_thread_self()`), so begin and end take no lock
- `find_lexgion()` lookup is per-thread (no shared state)
- Name-based config lookup reads the config table, which only the control thread writes, at a
  reload; a lexgion resolves its config again when `config_change_counter` has changed, as in
  the other domains
- The control thread handles SIGUSR1 and reloads the file (`pinsight_control_thread.c`)

---

## 8. New Files

| File | Purpose |
|------|---------|
| `src/pinsight_user.h` | Public API header: `pinsight_region_begin()` / `pinsight_region_end()` |
| `src/pinsight_user.c` | Implementation + `LTTNG_UST_TRACEPOINT_CREATE_PROBES` |
| `src/user_lttng_ust_tracepoint.h` | LTTng tracepoint definitions for User domain |
| `src/trace_domain_User.h` | Domain definition in the DSL and `register_User_trace_domain()`, as `src/trace_domain_MPI.h` |

### Changes to existing files

| File | Change |
|------|--------|
| `pinsight.h` | None: `lexgion_t` has `const char *name`, and each instance's record has its trace bit |
| `trace_config.c` | Call `register_User_trace_domain()` in `initial_setup_config()`; `PINSIGHT_TRACE_USER` needs no code |
| `trace_config_parse.c` | None: it reads `[User.tracing]`, `[Lexgion(User).default]` and `[Lexgion(User:name)]` once the domain is registered |
| `pinsight_config.h.cmake.in` | `#cmakedefine PINSIGHT_USER`, as for the other domains |
| `CMakeLists.txt` | Add `pinsight_user.c` to build, add a `PINSIGHT_USER` option |

---

## 9. Language Compatibility

```c
// C
pinsight_region_begin("solver");
solve();
pinsight_region_end("solver");
```

```cpp
// C++ — same API via extern "C"
pinsight_region_begin("matrix_op");
matrix.multiply(a, b);
pinsight_region_end("matrix_op");
```

```fortran
! Fortran — needs C binding wrapper
call pinsight_region_begin("timestep"//C_NULL_CHAR)
call timestep(...)
call pinsight_region_end("timestep"//C_NULL_CHAR)
```

The Fortran name is a temporary string, so the User domain would have to copy it (see the
borrowed `lgp->name` in section 2).

---

## 10. Open Questions for User

1. **Name requirement in `_end`**: Should `pinsight_region_end()` require the name, or should
   it just pop the lexgion stack (simpler but no mismatch detection)?

2. **Nesting**: Should nested user regions be supported? The lexgion stack
   already supports depth 256 (`MAX_LEXGION_STACK_DEPTH`), but naming collisions need consideration:
   ```c
   pinsight_region_begin("outer");
   pinsight_region_begin("inner");  // fine — different name, different codeptr
   pinsight_region_end("inner");
   pinsight_region_end("outer");
   ```

3. **Category/group parameter**: Defer or include from the start?

4. **Build flag**: Should user API require `PINSIGHT_USER=ON` at build time,
   or should it always be available when linking `libpinsight.so`?
