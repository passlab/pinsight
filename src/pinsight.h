//
// Created by Yonghong Yan on 1/12/19.
//

#ifndef PINSIGHT_PINSIGHT_H
#define PINSIGHT_PINSIGHT_H
#include "pinsight_config.h"
#include "trace_config.h"
#include <stdint.h>

/* For OpenMP, this is max number of code regions that use OpenMP directives */
// #define MAX_NUM_LEXGIONS 256

/**
 * A lexgion (lexical region) is a region in the source code that has its
 * footprint in the runtime, e.g. a parallel region, a worksharing region,
 * master/single region, task region, target region, etc. lexgion in OpenMP are
 * mostly translated to runtime calls.
 *
 * For MPI, each MPI method represents a lexgion
 *
 * A lexgion belongs to a domain (OpenMP, MPI, CUDA, HIP, Python) and is
 * identified by the domain, the type and the codeptr together.
 * codeptr is the binary address of the first instruction of the lexgion (retun
 * address of the runtime call), e.g. codeptr_ra in OMPT, return address of an
 * MPI call, etc. end_codeptr_ra is the binary address at the end of the
 * lexgion, which could be the same as codeptr.
 *
 * About the codeptr_ra of different regions of OpenMP when using OMPT, check
 * the OpenMP 5.0 standard and https://github.com/passlab/pinsight/issues/41.
 * Issues/41 includes the following info:
 *
 * For parallel, codeptr_ra for parallel_begin, parallel_end, AND barrier_begin,
 * wait_barrier_begin, wait_barrier_end and barrier_end of the implicit join
 * barrier of the MASTER thread are the same. For non-master thread, codeptr of
 * barrier-related events for parallel join is the same, and it is NULL. Thus,
 * the codeptr_ra and end_codeptr_ra field of the lexgion objects for those are
 * the same.
 *
 * For for (omp for or omp parallel for), master, and single, codeptr for
 * scope_begin and score_end are different, Thus codeptr and end_codeptr of the
 * lexgion are different. For master, only master thread will trigger the
 * events. For single, all threads will trigger the events.
 *
 * for parallel for, codeptr for parallel_begin and work_begin (loop_begin) are
 * different. For single with barrier, the codeptr for single-related events and
 * for the barrier-related events are different.
 *
 * For explicit barrier or barrier with for/single, codeptr for both begin and
 * end events are all the same, not NULL.
 *
 * The reasons we need type for identify a lexgion are:
 * 1). OpenMP combined and composite construct, e.g. parallel for
 * 2). implicit barrier, e.g. parallel.
 * Because of that, the events for those constructs may use the same codeptr_ra
 * for the callback, thus we need further check the type so we know whether we
 * need to create two different lexgion objects
 *
 * This is per-thread data structure, i.e. for the same code region, an object
 * is created for each thread when it is needed. No two threads share the same
 * object of the same code region
 * */
typedef struct lexgion {
  /* we use the binary address and type of the lexgion as key for each lexgion.
   * A code region may be entered from multiple callpath.
   */
  const void *codeptr_ra; /* the codeptr_ra at the beginning of the lexgion */
  int domain; /* the domain the lexgion belongs to: the domain's index
               * (OpenMP_domain_index, MPI_domain_index, ...), the number that
               * also indexes domain_trace_config[] and domain_info_table[] */
  int type;   /* the type of the region within its domain, defined by the
               * domain. OpenMP: the construct (pinsight_openmp_region_t:
               * parallel, teams, implicit task, loop, single, taskloop,
               * masked, ...), not the callback that reports it: one callback
               * reports several constructs. MPI, CUDA, HIP: one type per API
               * function, the same number as the function's event id.
               * Python: one type. */
  const void *end_codeptr_ra; /* the codeptr_ra at the end of the lexgion */

  // fields for logging purpose
  /* we need volatile and atomic inc this counter only in the situation where
   * two master threads enter into the same region */
  volatile unsigned int
      counter; /* counter for total number of execution of the region */
  unsigned int trace_counter; /* counter for traced invocations of this lexgion
                               * (used for rate-limiting via max_num_traces;
                               * incremented only for regions with independent
                               * rate-limiting: topmost parallel/task or regions
                               * with address-specific config) */
  unsigned int introspect_gen; /* generation when trace_counter was last reset;
                                * compared against end_action.generation to detect
                                * new cycles and auto-reset the counter */
  unsigned int
      first_trace_num; // the execution number when the first trace is recorded
  unsigned int
      last_trace_num; // the execution number when the last trace is recorded
  unsigned int num_exes_after_last_trace; /* counter to control the sampling
                                             based on trace rate */
  lexgion_trace_config_t *trace_config;
  unsigned int config_change_counter; /* change counter when trace_config
                                               was resolved */
  /* There is no trace bit here: the decision whether an execution is traced
   * belongs to that execution, lexgion_record_t.trace_bit. */

  /* Runtime-resolved name for named lexgion config matching.
   * Set by domain callbacks on first encounter (or after each reload).
   * Borrowed pointer — caller owns the lifetime:
   *   Python: PyUnicode internal buffer (stable for code object lifetime)
   *   MPI:    domain_info_table event name (static string)
   *   CUDA:   CUPTI functionName (stable for session lifetime)
   * NULL for domains that do not support named matching (e.g. OpenMP). */
  const char *name;
  const char *filename_hint; /* optional: source file basename */
  unsigned int name_resolved_gen; /* config_change_counter value when
                                   * name was last set; init = (unsigned int)-1
                                   * to force resolution on first callback */
} lexgion_t;

/**
 * The runtime instance/frame/record of a lexgion of a thread. The records of
 * the open instances of a thread are kept in the array lexgion_stack[] of its
 * pinsight_thread_t: the record below record r is r - 1.
 */
typedef struct lexgion_record_t {
  lexgion_t *lgp;
  unsigned int record_id; /* the record_id is the counter of lgp when an lexgion
                           * instance is created and pushed to the stack */
  unsigned int trace_bit; /* trace decision of THIS instance: 0 at push, set
                           * by the domain when the instance begins and read
                           * by every later event of the instance, including
                           * its end. Kept per instance, not per lexgion,
                           * because a lexgion can be open more than once on a
                           * thread (recursion), and because threads of an
                           * OpenMP team emit events of an instance after the
                           * lexgion has started its next one. */
  unsigned int calling_context; /* the node of the instance's calling
                                 * context (calling_context.h), for the records
                                 * of the instance after its begin record.
                                 * Written and read only by a domain that uses
                                 * it (OpenMP): a push does not clear it. */
  const void *calling_context_node; /* the node itself (a pinsight_cct_node_t
                                     * of the thread that took it), NULL if
                                     * calling_context is not a node's id; as
                                     * calling_context, only for a domain
                                     * that uses it */
} lexgion_record_t;

extern domain_trace_config_t domain_trace_config[];

/* The max depth of nested lexgion instances per thread. OpenMP/MPI/CUDA
 * nesting stays in the low tens; Python needs the interpreter call depth, so
 * the default covers ordinary Python code (a record is 32 bytes: 8 KB per
 * thread). A domain that can go deeper must count the frames it could not
 * push (see the Python domain) so its region ends never pop a wrong record.
 * Overridable: cc -DMAX_LEXGION_STACK_DEPTH=<n>. */
#ifndef MAX_LEXGION_STACK_DEPTH
#define MAX_LEXGION_STACK_DEPTH 256
#endif
/* Everything PInsight keeps per OS thread, including the lexgion stack and
 * the lexgion table: pinsight_thread_t, see pinsight_thread.h. */
#include "pinsight_thread.h"

/* true when the lexgion stack of thread t has no free slot */
#define LEXGION_STACK_FULL(t) ((t)->stack_top + 1 >= MAX_LEXGION_STACK_DEPTH)

/* The OpenMP numbers of a thread that the records of the other domains carry
 * (CUDA, HIP, MPI, enter/exit). It is the first member of the OpenMP domain's
 * per-thread state (pinsight_openmp_thread_t, ompt_callback.c), so the other
 * domains read it through pinsight_openmp_public() and need no OMPT type and
 * no thread-local variable of the OpenMP domain. */
typedef struct pinsight_openmp_public {
  int thread_num; /* the thread's number in its team */
} pinsight_openmp_public_t;

#ifdef PINSIGHT_OPENMP
extern int OpenMP_domain_index;
/* what a thread that OpenMP has not used reports: -1 */
extern const pinsight_openmp_public_t pinsight_openmp_public_none;
/* The OpenMP numbers of thread t; t is the calling thread's own object. */
static inline const pinsight_openmp_public_t *
pinsight_openmp_public(const pinsight_thread_t *t) {
  const pinsight_openmp_public_t *p =
      (const pinsight_openmp_public_t *)t->domain[OpenMP_domain_index].data;
  return (p != NULL) ? p : &pinsight_openmp_public_none;
}
#endif

/* 1 in the child of a fork, where PInsight is off (enter_exit.c,
 * pinsight_fork_child). */
extern int pinsight_forked_child;

// Forward declaration for auto-trigger (defined in pinsight.c)
extern void pinsight_fire_window_end(lexgion_trace_config_t *tc);
/* 'all' count-policy gate: 1 iff every finite-cap lexgion THIS THREAD has seen
 * has capped (defined in pinsight.c). */
extern int pinsight_all_seen_lexgions_capped(void);

/**
 * Rate control has three steps per traced instance of a lexgion:
 *   1. decide, when the instance begins: lexgion_trace_decision_rate() or
 *      lexgion_trace_decision_domain_event(). Advances no counter (it only
 *      restarts trace_counter when a new cyclic window has begun).
 *   2. commit, right after a positive decision: lexgion_trace_commit() counts
 *      the instance against max_num_traces and restarts the tracing_rate
 *      interval.
 *   3. lexgion_post_trace_update(), when the instance ends: fires the window
 *      end action if the lexgion has reached max_num_traces.
 * The counters move at the BEGIN of the instance so that instances which
 * begin before an earlier one has ended (recursion) are rate-limited too.
 * When they moved at the end, a recursive descent with tracing_rate = 3
 * traced 601 of 605 calls and max_num_traces was overshot by the depth.
 * A domain that deliberately does not rate-limit some instances (OpenMP:
 * nested parallel regions without their own config, work constructs that
 * borrow the parallel region's lexgion) skips all three steps for them: such
 * an instance takes the decision of the instance that encloses it.
 */
static inline void lexgion_trace_commit(lexgion_t *lgp) {
  lgp->trace_counter++;
  if (lgp->trace_counter == 1) {
    lgp->first_trace_num = lgp->counter - 1;
  }
  lgp->num_exes_after_last_trace = 0;
  lgp->last_trace_num = lgp->counter - 1;
}

static inline void lexgion_post_trace_update(lexgion_t *lgp) {
  // Auto-trigger: fire mode changes when max_num_traces is reached
  lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc && tc->max_num_traces != (unsigned int)-1) {
    if (lgp->trace_counter >= tc->max_num_traces) {
      /* Count-policy: 'first' (default) fires on the first region to cap;
       * 'all' fires only once every region THIS THREAD has seen has capped.
       * The global end_action.fired latch makes the first thread to satisfy
       * the policy the one that applies the switch.
       * Reached only at a region's cap edge (this branch runs once per region
       * per window — see set_top_trace_bit). 'first' short-circuits to a single
       * int compare; the 'all' scan's cost is documented on the helper. */
      if (tc->end_action.trigger != TRIGGER_ALL ||
          pinsight_all_seen_lexgions_capped()) {
        pinsight_fire_window_end(tc);
      }
      /* Do NOT reset trace_counter here. Keeping it at max_num_traces
       * permanently stops tracing when there is no window_end_action.
       * For INTROSPECT cycling, the counter is reset via the generation
       * check in lexgion_trace_decision_domain_event when the
       * control thread advances end_action.generation after each cycle. */
    }
  }
}

/**
 * Check if this lexgion has a user-specified (address-specific) trace config,
 * as opposed to inheriting domain/global default config.
 * Address-specific configs have codeptr matching the lexgion's codeptr_ra.
 * @return 1 if address-specific config, 0 if default/domain config
 */
static inline int lexgion_has_address_specific_config(lexgion_t *lgp) {
  return lgp->trace_config != NULL &&
         lgp->trace_config->codeptr == lgp->codeptr_ra;
}

#ifdef __cplusplus
extern "C" {
#endif

/* The lexgion functions work on the lexgion stack and table of thread `t`,
 * which must be the calling thread's own object (pinsight_thread_self()).
 * A domain callback gets it once and passes it to every call. */
extern lexgion_record_t *push_lexgion(pinsight_thread_t *t, lexgion_t *lexgion,
                                      unsigned int record_id);
extern lexgion_t *pop_lexgion(pinsight_thread_t *t, unsigned int *record_id);
extern lexgion_t *lexgion_end_match(pinsight_thread_t *t,
                                    const void *codeptr_ra,
                                    unsigned int *record_id);
extern lexgion_t *lexgion_end_match_bit(pinsight_thread_t *t,
                                        const void *codeptr_ra,
                                        unsigned int *record_id,
                                        unsigned int *trace_bit);
extern lexgion_t *lexgion_enter(pinsight_thread_t *t, int domain, int type,
                                const void *codeptr_ra);
extern lexgion_t *find_lexgion(pinsight_thread_t *t, int domain, int type,
                               const void *codeptr_ra, int *index);
extern lexgion_record_t *lexgion_begin(pinsight_thread_t *t, int domain,
                                       int type, const void *codeptr_ra);
extern lexgion_record_t *lexgion_begin_detached(pinsight_thread_t *t,
                                                lexgion_record_t *record,
                                                int domain, int type,
                                                const void *codeptr_ra);
extern lexgion_t *lexgion_end(pinsight_thread_t *t, unsigned int *record_id);

extern lexgion_t *lexgion_end_record(pinsight_thread_t *t,
                                     lexgion_record_t *record);

/* The top record of t's lexgion stack, NULL if the stack is empty. */
static inline lexgion_record_t *top_lexgion(pinsight_thread_t *t) {
  return (t->stack_top >= 0) ? &t->lexgion_stack[t->stack_top] : NULL;
}

/* ---- Domains whose calls do not nest on a thread (CUDA, HIP) ----
 * The enter callback of a call is the thread's consistent point for the
 * domain: no call of the domain is open on it, so no record of the domain is
 * on top of its stack. The exit callback obeys the enter: it ends the record
 * the enter opened, if it opened one, and reads no mode.
 * (pinsight-eval/docs/design/mode_switch_design.md, sections 4.2 and 5.3) */

/* 1 if the top record of the thread belongs to the domain */
static inline int lexgion_top_is_domain(pinsight_thread_t *t, int domain) {
  int i = t->stack_top;
  return i >= 0 && t->lexgion_stack[i].lgp != NULL &&
         t->lexgion_stack[i].lgp->domain == domain;
}

/* At an enter: a record of the domain on top is a leftover of a call whose
 * exit was not delivered (the domain's callbacks were disabled while the call
 * was open). Drop it. */
static inline void lexgion_drop_leftover(pinsight_thread_t *t, int domain) {
  while (__builtin_expect(lexgion_top_is_domain(t, domain), 0))
    t->stack_top--;
}

/* At an exit: end the call's record if it is the top record of the thread,
 * and return its lexgion and the trace decision its enter took. NULL, and
 * nothing is popped, if the top record is not this call's: its enter was not
 * recorded. */
static inline lexgion_t *lexgion_end_top(pinsight_thread_t *t, int domain,
                                         const void *codeptr_ra,
                                         unsigned int *trace_bit) {
  int i = t->stack_top;
  if (i < 0)
    return NULL;
  lexgion_record_t *record = &t->lexgion_stack[i];
  lexgion_t *lgp = record->lgp;
  if (lgp == NULL || lgp->domain != domain || lgp->codeptr_ra != codeptr_ra)
    return NULL;
  *trace_bit = record->trace_bit;
  t->stack_top = i - 1;
  return lgp;
}

/* Is `record` one of the open records of t's lexgion stack? */
static inline int lexgion_on_stack(pinsight_thread_t *t,
                                   lexgion_record_t *record) {
  return t->stack_top >= 0 &&
         (uintptr_t)record >= (uintptr_t)&t->lexgion_stack[0] &&
         (uintptr_t)record <= (uintptr_t)&t->lexgion_stack[t->stack_top];
}
extern int lexgion_trace_decision_domain_event(lexgion_t *lgp, int domain,
                                               int event);

// implemented in pinsight.c
extern lexgion_trace_config_t *lexgion_set_trace_config(lexgion_t *lgp, int domain);
extern lexgion_trace_config_t *
lexgion_trace_config_lookup(int domain, const void *codeptr, const char *name,
                            const char *filename_hint);
extern int lexgion_trace_decision_rate(lexgion_t *lgp);
extern int lexgion_check_event_enabled(lexgion_t *lgp, int domain, int event);

// implemented in lexgion_trace_cnofig.c
extern lexgion_trace_config_t *
retrieve_lexgion_trace_config(const void *codeptr);
// read env or config file at runtime to allow for user to provide new config
// for tracing
extern void lexgion_trace_reconfig();
extern void initial_setup_config();

#ifdef __cplusplus
};
#endif

#endif // PINSIGHT_PINSIGHT_H
