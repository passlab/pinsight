#include "pinsight.h"
#include "pinsight_control_thread.h"
#include "trace_config.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


/**
 * Fire auto-trigger mode changes when a lexgion reaches max_num_traces.
 * Uses the unified window_end_action_t struct.
 *
 * If INTROSPECT is configured, delegates to the control thread which
 * handles script execution and pause/resume.
 * Otherwise, updates mode flags directly and wakes the control thread
 * to apply domain-specific changes (CUPTI enable/disable, OMPT register).
 */
void pinsight_fire_window_end(lexgion_trace_config_t *tc) {
  window_end_action_t *ma = &tc->end_action;

  /* Atomic latch: only the FIRST lexgion to reach max_num_traces fires
   * the trigger. All subsequent lexgions see fired==1 and skip.
   * This prevents duplicate posix_spawn and mode transitions. */
  int expected = 0;
  if (!__atomic_compare_exchange_n(&ma->fired, &expected, 1,
                                   0 /* strong */, __ATOMIC_SEQ_CST,
                                   __ATOMIC_SEQ_CST)) {
    return; /* Already fired by another lexgion in this cycle */
  }

  /* For non-INTROSPECT triggers, apply domain mode changes immediately in
   * the calling thread. This avoids a race window where the app continues
   * executing (and tracing) before the asynchronous control thread wakes up
   * and applies the change. The volatile + atomic write ensures other
   * threads see the new mode on their next PINSIGHT_SHOULD_TRACE check.
   * The control thread is still notified so it can run control_apply_all_modes()
   * (e.g. disable callbacks for zero-overhead MONITORING). */
  if (!ma->introspect) {
    for (int d = 0; d < MAX_NUM_DOMAINS; d++) {
      domain_trace_mode_t new_mode = ma->mode[d];
      if (new_mode == PINSIGHT_TRACE_MODE_NONE) continue;
      if (!domain_trace_config[d].mode_change_fired &&
          new_mode != (domain_trace_mode_t)domain_trace_config[d].mode) {
        domain_trace_config[d].last_mode =
            (domain_trace_mode_t)domain_trace_config[d].mode;
        __atomic_store_n(&domain_trace_config[d].mode, new_mode,
                         __ATOMIC_SEQ_CST);
        domain_trace_config[d].mode_change_fired = 1;
        fprintf(stderr, "PInsight: Auto-trigger (immediate): %s mode -> %s\n",
                domain_info_table[d].name, pinsight_trace_mode_str(new_mode));
      }
    }
  }

  /* Delegate to the control thread for INTROSPECT (script/pause/resume)
   * and for control_apply_all_modes() (callback re-registration). */
  pinsight_control_set_pending_action(ma);

  if (ma->introspect) {
    pinsight_control_thread_wakeup(PINSIGHT_WAKEUP_INTROSPECT);
  } else {
    pinsight_control_thread_wakeup(PINSIGHT_WAKEUP_MODE_CHANGE);
  }
}

/* 'all' count-policy gate. Returns 1 iff every lexgion THIS THREAD has
 * encountered that has a finite max_num_traces has reached its cap. Unlimited
 * regions (max_num_traces == -1) are not gates. Returns 0 if the thread has
 * seen no finite-cap region yet. The first thread to satisfy this trips the
 * global end_action.fired latch in pinsight_fire_window_end().
 *
 * COST (why the O(N) scan is acceptable — do not "optimize" without a profile):
 * This is NOT called per traced invocation. It runs only at a region's CAP EDGE
 * — the single call to lexgion_post_trace_update() where trace_counter first
 * reaches max_num_traces — because once trace_counter >= max the lexgion's
 * decision is 0 (lexgion_trace_decision_*, pinsight.c) so the region stops tracing
 * and stops calling post_trace_update until a cyclic generation reset. Hence the
 * scan fires exactly once per finite-cap region per window: O(N) per scan, O(N^2)
 * per window total (N = finite-cap lexgions this thread has seen, bounded by
 * MAX_NUM_LEXGIONS). For realistic N (tens) that is microseconds per window, paid
 * only during the brief cap-out phase at the window's end, never in steady state.
 * The default 'first' policy never calls this at all (short-circuited at the call
 * site). If a pathological case ever shows up (hundreds of capped regions in
 * tight cyclic windows), replace this with two per-thread counters
 * (num_finite_seen / num_finite_capped, the latter reset on the generation bump)
 * for an O(1) gate. */
int pinsight_all_seen_lexgions_capped(void) {
  /* reached only at a region's cap edge (see above), so it looks the thread
   * up itself rather than making lexgion_post_trace_update() take it */
  pinsight_thread_t *td = pinsight_thread_self();
  int seen_finite = 0;
  for (int i = 0; i < td->num_lexgions; i++) {
    lexgion_t *lg = &td->lexgions[i];
    lexgion_trace_config_t *c = lg->trace_config;
    if (!c || c->max_num_traces == (unsigned int)-1)
      continue; /* unlimited region: not a gate */
    seen_finite++;
    if (lg->trace_counter < c->max_num_traces)
      return 0; /* a finite-cap region this thread saw is not yet capped */
  }
  return seen_finite > 0;
}

/* pinsight_execute_introspect() and the old pinsight_fire_window_end()
 * have been moved to pinsight_control_thread.c. The control thread now
 * handles introspection, pause/resume, and callback re-registration. */

/**
 * push the encounting lexgion instance to the stack
 * @param lgp
 * @param record_id
 */
lexgion_record_t *push_lexgion(pinsight_thread_t *t, lexgion_t *lgp,
                               unsigned int record_id) {
  int top = t->stack_top + 1;
  if (top == MAX_LEXGION_STACK_DEPTH) {
    /* warn once per thread: this fires per skipped push and deep Python
     * call chains would otherwise flood stderr (and the flood itself is a
     * bigger perturbation than the skipped records) */
    if (!t->stack_overflow_warned) {
      t->stack_overflow_warned = 1;
      fprintf(stderr,
              "PInsight WARNING: thread %d lexgion stack overflow (depth %d); "
              "deeper nested regions on this thread are not tracked. Rebuild "
              "with -DMAX_LEXGION_STACK_DEPTH=<n> if deeper nesting matters.\n",
              t->tid, MAX_LEXGION_STACK_DEPTH);
    }
    return NULL;
  }
  lexgion_record_t *record = &t->lexgion_stack[top];
  record->lgp = lgp;
  record->record_id = record_id;
  record->trace_bit = 0;
  record->enclosing = NULL;
  record->enclosing_value = 0;
  t->stack_top = top;

  return record;
}

/**
 * pop the lexgion out of the stack and also return the record_id if it is
 * requested.
 * @param record_id
 * @return
 */
lexgion_t *pop_lexgion(pinsight_thread_t *t, unsigned int *record_id) {
  if (t->stack_top < 0)
    return NULL;
  lexgion_record_t *record = &t->lexgion_stack[t->stack_top];
  if (record_id != NULL)
    *record_id = record->record_id;
  t->stack_top--;
  return record->lgp;
}

/**
 * Read-only search of the calling thread's lexgion table: does not count an
 * execution and does not touch the stack.
 * @param codeptr_ra
 * @param index  out: the lexgion's index in the table
 * @return the lexgion, or NULL if this thread has not seen it
 */
lexgion_t *find_lexgion(pinsight_thread_t *t, int domain, int type,
                        const void *codeptr_ra, int *index) {
  /* play it safe for dealing with data race */
  if (t->recent_lexgion < 0 || t->num_lexgions <= 0)
    return NULL;
  int i;
  lexgion_t *lexgions = t->lexgions;

  /* search forward from the most recent one */
  for (i = t->recent_lexgion; i < t->num_lexgions; i++) {
    if (domain == lexgions[i].domain && type == lexgions[i].type &&
        lexgions[i].codeptr_ra == codeptr_ra) {
      *index = i;
      return &lexgions[i];
    }
  }
  /* search from 0 to most recent one */
  for (i = 0; i < t->recent_lexgion; i++) {
    if (domain == lexgions[i].domain && lexgions[i].codeptr_ra == codeptr_ra &&
        type == lexgions[i].type) {
      *index = i;
      return &lexgions[i];
    }
  }
  return NULL;
}
/**
 * Find or create the lexgion and count one execution of it, WITHOUT pushing
 * an instance on the stack. @return NULL when the lexgion is new and the
 * table is full. lexgion_begin() = lexgion_enter() + push_lexgion(); a domain
 * calls this directly for an instance it cannot push (stack full).
 * This is a thread-specific call.
 */
lexgion_t *lexgion_enter(pinsight_thread_t *t, int domain, int type,
                         const void *codeptr_ra) {
  int index;

  lexgion_t *lgp = find_lexgion(t, domain, type, codeptr_ra, &index);
  if (lgp == NULL) {
    if (t->num_lexgions == MAX_NUM_LEXGIONS) {
      /* Table full and this is a NEW lexgion: warn once per thread and make
       * the caller skip this region. The cap must only gate new entries —
       * known lexgions (found above) keep resolving, so one domain flooding
       * the table (e.g. Python tracing a large application) does not take
       * down the other domains. Callers must tolerate NULL, and their
       * region-end paths must use lexgion_end_match() so a skipped begin
       * never unbalances the record stack. */
      if (!t->lexgion_overflow_warned) {
        t->lexgion_overflow_warned = 1;
        fprintf(stderr,
                "PInsight WARNING: thread %d reached the max number of "
                "lexgions (%d); further new lexgions on this thread are not "
                "tracked. Rebuild with -DMAX_NUM_LEXGIONS=<n> or restrict "
                "traced regions (named lexgions / event filters).\n",
                t->tid, MAX_NUM_LEXGIONS);
      }
      return NULL;
    }
    index = t->num_lexgions;
    lgp = &t->lexgions[index];
    t->num_lexgions++;
    lgp->codeptr_ra = codeptr_ra;
    lgp->type = type;
    lgp->domain = domain;

    /* init counters for number of exes, traces, and sampling */
    lgp->counter = 0;
    lgp->trace_counter = 0;
    lgp->num_exes_after_last_trace = 0;
    lgp->trace_config =
        NULL; /* resolved lazily by lexgion_trace_decision_domain_event */
    lgp->config_change_counter =
        -1; /* force mismatch to trigger config resolution */
    lgp->name_resolved_gen =
        (unsigned int)-1; /* force name resolution on first callback */
    /* lgp->name and lgp->filename_hint are NULL: an unused entry of the
     * table is zero (fresh mapping, or pages given back when an earlier
     * thread that owned the object exited) */
  }
  t->recent_lexgion = index; /* cache it for future search */

  lgp->num_exes_after_last_trace++;
  lgp->counter++; // counter only increment
  if (lgp->counter >= 0xFFFF) {
    // fprintf(stderr, "FATAL: Trace record overflow, more than 2^^16 traces
    // (%d) would be recorded for lexgion: %p\n", lgp->counter, codeptr_ra);
  }

  return lgp;
}

/**
 * Begin an instance of a lexgion: count it and push it on the stack.
 * @return NULL if the lexgion table or the stack is full.
 * This is a thread-specific call.
 */
lexgion_record_t *lexgion_begin(pinsight_thread_t *t, int domain, int type,
                                const void *codeptr_ra) {
  lexgion_t *lgp = lexgion_enter(t, domain, type, codeptr_ra);
  if (lgp == NULL)
    return NULL;
  return push_lexgion(t, lgp, lgp->counter);
}

/**
 * Begin an instance of a lexgion WITHOUT pushing it on the stack: count it and
 * fill `record`, which is storage owned by the caller. For an instance that
 * does not nest with the other regions of the thread and so must not be on
 * the stack, where the end of a region of another domain could remove it
 * (OpenMP: the initial parallel region and the initial task of a thread). The
 * caller ends the instance itself; there is nothing to pop.
 * @return record, or NULL if the lexgion table is full.
 */
lexgion_record_t *lexgion_begin_detached(pinsight_thread_t *t,
                                         lexgion_record_t *record, int domain,
                                         int type, const void *codeptr_ra) {
  lexgion_t *lgp = lexgion_enter(t, domain, type, codeptr_ra);
  if (lgp == NULL)
    return NULL;
  record->lgp = lgp;
  record->record_id = lgp->counter;
  record->trace_bit = 0;
  record->enclosing = NULL;
  record->enclosing_value = 0;
  return record;
}

/**
 * mark the end of a lexgion, return the lexgion and the record_id of the
 * instance if it is requested
 * @param record_id: record_id of the lexgion instance that is just ended.
 * @return
 */
lexgion_t *lexgion_end(pinsight_thread_t *t, unsigned int *record_id) {
  return pop_lexgion(t, record_id);
}

/**
 * End the instance whose record is `record`: pop it and every record above
 * it. For a domain that has the record of the instance that ends (OpenMP
 * keeps it in the runtime's parallel data and task data), so that the end
 * does not depend on the record being on top: a record above it belongs to an
 * instance whose end was not seen (the domain's mode was switched off in
 * between) and is stale.
 * @return the lexgion, or NULL, with nothing popped, if `record` is not an
 * open record of t's stack. The record's fields stay readable until the next
 * push.
 */
lexgion_t *lexgion_end_record(pinsight_thread_t *t, lexgion_record_t *record) {
  if (!lexgion_on_stack(t, record))
    return NULL;
  t->stack_top = (int)(record - &t->lexgion_stack[0]) - 1;
  return record->lgp;
}

/**
 * Unwinding end: pop records down to and including the topmost record whose
 * lexgion belongs to codeptr_ra; pop NOTHING if no record on the stack
 * matches. Callers whose begin/end pairing is not guaranteed use this
 * instead of lexgion_end():
 *   - a begin may have been skipped (lexgion-table overflow returns NULL),
 *     in which case the unmatched end must not pop an enclosing record;
 *   - a begin may never see its end (Python PY_YIELD / exception unwind
 *     leave records behind), in which case the next enclosing end must
 *     sweep the stale records away or the stack fills up.
 * Records above the match are stale by construction (their frames are gone).
 */
lexgion_t *lexgion_end_match(pinsight_thread_t *t, const void *codeptr_ra,
                             unsigned int *record_id) {
  return lexgion_end_match_bit(t, codeptr_ra, record_id, NULL);
}

/** lexgion_end_match() that also returns the matched instance's trace_bit
 * (the per-instance decision stored in its stack record). */
lexgion_t *lexgion_end_match_bit(pinsight_thread_t *t, const void *codeptr_ra,
                                 unsigned int *record_id,
                                 unsigned int *trace_bit) {
  int i = t->stack_top;
  while (i >= 0 && (t->lexgion_stack[i].lgp == NULL ||
                    t->lexgion_stack[i].lgp->codeptr_ra != codeptr_ra))
    i--;
  if (i < 0)
    return NULL; /* no matching begin on the stack: pop nothing */
  lexgion_record_t *record = &t->lexgion_stack[i];
  if (trace_bit != NULL)
    *trace_bit = record->trace_bit;
  if (record_id != NULL)
    *record_id = record->record_id;
  t->stack_top = i - 1; /* pop the match and every record above it */
  return record->lgp;
}

/**
 * Decide whether the instance of a lexgion that is beginning is traced for the
 * given domain event, with 4-level config resolution:
 *   1. Search lexgion_trace_config by lgp->codeptr_ra
 *   2. Search lexgion_trace_config by lgp->name (named lexgion)
 *   3. Fall back to lexgion_domain_default_trace_config[domain]
 *   4. Fall back to lexgion_default_trace_config
 * The caller stores the result in the instance's record (record->trace_bit)
 * and, if it is 1, calls lexgion_trace_commit().
 * @return 1 if the instance should be traced, 0 otherwise
 */
int lexgion_trace_decision_domain_event(lexgion_t *lgp, int domain,
                                        int event) {

  /* SIGUSR1 config reload is deferred to the sequential post-join point
   * in on_ompt_callback_parallel_end, next to mode_change_requested.
   * This avoids data races from reloading config or re-registering
   * callbacks while other threads are in-flight. */

  /* Auto-trigger mode changes are deferred to the sequential path:
   * on_ompt_callback_parallel_end (after join) in ompt_callback.c
   * checks mode_change_requested and calls
   * pinsight_register_openmp_callbacks() when safe. */

  lexgion_trace_config_t *trace_config = lgp->trace_config;

  /* Re-resolve config if not yet set or if a reconfig has occurred since last
   * resolution */
  if (trace_config == NULL ||
      lgp->config_change_counter != config_change_counter) {
    trace_config = NULL;

    /* 1. Search the lexgion_trace_config table by lgp->codeptr_ra */
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr == lgp->codeptr_ra &&
          !lexgion_trace_config[i].removed) {
        trace_config = &lexgion_trace_config[i];
        break;
      }
    }

    /* 2. Search by name if the codeptr search found nothing and the lexgion
     * has a runtime-resolved name (set by the domain callback). Named entries
     * have codeptr==NULL and name[0]!='\0'. */
    if (trace_config == NULL && lgp->name) {
      for (int i = 0; i < num_lexgion_trace_configs; i++) {
        lexgion_trace_config_t *c = &lexgion_trace_config[i];
        if (c->removed || c->codeptr != NULL || !c->name[0]) continue;
        if (c->domain_index != -1 && c->domain_index != domain) continue;
        if (c->filename_hint[0] && lgp->filename_hint &&
            strncmp(lgp->filename_hint, c->filename_hint,
                    strlen(c->filename_hint)) != 0) continue;
        if (strcmp(lgp->name, c->name) == 0) {
          trace_config = c;
          break;
        }
      }
    }

    /* 3. If not found, try the domain-specific default config */
    if (trace_config == NULL) {
      lexgion_trace_config_t *domain_default =
          &lexgion_domain_default_trace_config[domain];
      if (domain_default->codeptr != NULL) {
        trace_config = domain_default;
      }
    }

    /* 4. If still not found, fall back to the global default */
    if (trace_config == NULL) {
      trace_config = lexgion_default_trace_config;
    }

    /* Cache the resolved config and current generation */
    lgp->trace_config = trace_config;
    lgp->config_change_counter = config_change_counter;
  }

  /* Order of checks: the domain's mode (by the caller), the domain's event
   * switch, the lexgion's event switch, the punit set, then rate control.
   * The domain's switch is the master switch: an event that is off in
   * [Domain.tracing] is off for every lexgion, even one whose section turns
   * it on. */
  if (!((domain_trace_config[domain].events >> event) & 1)) {
    return 0;
  }

  /* Check whether the current domain event is enabled for this lexgion */
  if (trace_config->domain_events[domain].set &&
      !((trace_config->domain_events[domain].events >> event) & 1)) {
    return 0;
  }

  /* Check whether the punit set is enabled for tracing */
  if (trace_config->domain_punit_set_set) {
    if (!domain_punit_set_match(trace_config->domain_punits)) {
      return 0;
    }
  }

  /* INTROSPECT cycling: if the control thread advanced the generation
   * (cyclic INTROSPECT completed), reset trace_counter so the new
   * tracing window can start. Checked here (before trace_bit) so the
   * reset fires even when the counter is currently >= max_num_traces
   * and no trace is being emitted. */
  if (trace_config->max_num_traces != (unsigned int)-1) {
    unsigned int cur_gen = trace_config->end_action.generation;
    if (lgp->introspect_gen != cur_gen) {
      lgp->trace_counter = 0;
      lgp->introspect_gen = cur_gen;
    }
  }

  /* The rate-based decision */
  return (trace_config->trace_starts_at <= (lgp->counter - 1) &&
          ((trace_config->max_num_traces == -1) ||
           (lgp->trace_counter < trace_config->max_num_traces)) &&
          (lgp->num_exes_after_last_trace >= trace_config->tracing_rate));
}

/**
 * Set the trace config for a lexgion using the 4-level hierarchy:
 *   1. lexgion_trace_config by codeptr_ra
 *   2. lexgion_trace_config by name (named lexgion)
 *   3. lexgion_domain_default_trace_config[domain]
 *   4. lexgion_default_trace_config
 * @return the trace config for the lexgion
 */
lexgion_trace_config_t *lexgion_set_trace_config(lexgion_t *lgp, int domain) {
  lexgion_trace_config_t *trace_config = lgp->trace_config;
  /* Re-resolve config if not yet set or if a reconfig has occurred since last
   * resolution */
  if (trace_config == NULL ||
      lgp->config_change_counter != config_change_counter) {
    trace_config = NULL;

    /* 1. Search the lexgion_trace_config table by lgp->codeptr_ra */
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr == lgp->codeptr_ra &&
          !lexgion_trace_config[i].removed) {
        trace_config = &lexgion_trace_config[i];
        break;
      }
    }

    /* 2. Search by name if the codeptr search found nothing */
    if (trace_config == NULL && lgp->name) {
      for (int i = 0; i < num_lexgion_trace_configs; i++) {
        lexgion_trace_config_t *c = &lexgion_trace_config[i];
        if (c->removed || c->codeptr != NULL || !c->name[0]) continue;
        if (c->domain_index != -1 && c->domain_index != domain) continue;
        if (c->filename_hint[0] && lgp->filename_hint &&
            strncmp(lgp->filename_hint, c->filename_hint,
                    strlen(c->filename_hint)) != 0) continue;
        if (strcmp(lgp->name, c->name) == 0) {
          trace_config = c;
          break;
        }
      }
    }

    /* 3. If not found, try the domain-specific default config */
    if (trace_config == NULL) {
      lexgion_trace_config_t *domain_default =
          &lexgion_domain_default_trace_config[domain];
      if (domain_default->codeptr != NULL) {
        trace_config = domain_default;
      }
    }

    /* 4. If still not found, fall back to the global default */
    if (trace_config == NULL) {
      trace_config = lexgion_default_trace_config;
    }

    /* Cache the resolved config and current generation */
    lgp->trace_config = trace_config;
    lgp->config_change_counter = config_change_counter;
  }
  return trace_config;
}

/**
 * Decide from the rate configuration alone (lgp->trace_config must be set)
 * whether the instance of a lexgion that is beginning is traced. The caller
 * stores the result in the instance's record and commits it, as above.
 * @return 1 if the instance should be traced, 0 otherwise
 */
int lexgion_trace_decision_rate(lexgion_t *lgp) {
  lexgion_trace_config_t *trace_config = lgp->trace_config;

  /* INTROSPECT cycling: reset trace_counter when the control thread has
   * advanced the generation (same logic as lexgion_trace_decision_domain_event).
   * Required for OpenMP/MPI domains that go through this function. */
  if (trace_config->max_num_traces != (unsigned int)-1) {
    unsigned int cur_gen = trace_config->end_action.generation;
    if (lgp->introspect_gen != cur_gen) {
      lgp->trace_counter = 0;
      lgp->introspect_gen = cur_gen;
    }
  }

  return (trace_config->trace_starts_at <= (lgp->counter - 1) &&
          ((trace_config->max_num_traces == -1) ||
           (lgp->trace_counter < trace_config->max_num_traces)) &&
          (lgp->num_exes_after_last_trace >= trace_config->tracing_rate));
}

/**
 * Check if a specific domain/event is enabled for a lexgion or not: the
 * domain's event switch, then the lexgion's, then the punit set.
 * @return 1 if the event should be traced, 0 otherwise
 */
int lexgion_check_event_enabled(lexgion_t *lgp, int domain, int event) {
  /* The domain's switch first (the master switch), then the lexgion's */
  if (!((domain_trace_config[domain].events >> event) & 1))
    return 0;

  lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc != NULL && tc->domain_events[domain].set &&
      !((tc->domain_events[domain].events >> event) & 1)) {
    return 0;
  }

  /* Check whether the punit set is enabled for tracing */
  if (tc != NULL && tc->domain_punit_set_set) {
    if (!domain_punit_set_match(tc->domain_punits)) {
      return 0;
    }
  }

  return 1;
}
