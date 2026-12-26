/*
 * pysysmon_callback.c
 *
 * PInsight Python tracing via sys.monitoring (PEP 669, Python 3.12+).
 *
 * This C extension provides the callbacks pinsight.py registers, one entry
 * point per sys.monitoring event so that each record knows its kind:
 *   function_begin  on_py_start (PY_START), on_py_resume (PY_RESUME),
 *                   on_py_throw (PY_THROW)
 *   function_end    on_py_return (PY_RETURN), on_py_yield (PY_YIELD),
 *                   on_py_unwind (PY_UNWIND)
 *   c_call_begin    on_c_start (CALL, when the callable is a C function)
 *   c_call_end      on_c_return (C_RETURN), on_c_raise (C_RAISE)
 * The entry points of a record type share one body.
 *
 * The callbacks use PInsight's common infrastructure:
 *   - pinsight_check_pause()  for INTROSPECT cooperative pause
 *   - DOMAIN_TRACE_ACTIVE() for 4-mode domain check
 *   - lexgion_begin / lexgion_end_match_bit for the lexgion table + stack
 *   - lexgion_trace_decision_domain_event() for rate control
 *   - lexgion_post_trace_update() for auto-trigger mode changes
 *
 * Naming convention follows: ompt_callback.c, cupti_callback.c, pmpi_mpi.c
 */

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "pinsight.h"
#include "pinsight_control_thread.h"
#include "pinsight_sampler.h"
#include "trace_config.h"
#include "trace_domain_Python.h"

/* pysysmon_sampler.c (S1): probe lifecycle */
extern int pysysmon_sampler_start(void);
extern void pysysmon_sampler_stop(void);
/* for pysysmon_sampler.c: see "The sampler's part of the record" below */
unsigned int *pysysmon_code_manifest_mark(PyObject *code);

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "pysysmon_lttng_ust_tracepoint.h"

/* Event IDs (PYSYSMON_EVENT_*) are defined once, in trace_domain_Python.h. */

/* ================================================================
 * Per-thread Python state
 *
 * What the Python domain keeps for one thread is one object, in the Python
 * slot of the thread's object (t->domain[Python_domain_index].data). It is
 * created on the thread's first Python callback and freed by
 * pysysmon_thread_exit() when the thread exits. A callback gets the thread's
 * object `t` once (pinsight_thread_self()), this object `p` from it with a
 * plain load, and passes both on. The Python domain has no thread-local
 * variable of its own.
 *
 * thread_id is the python_thread_id field of the function and C-call records
 * and the value the punit system filters on (Python.thread = (...)). It is
 * Python's own number for the thread: CPython's id of the thread's state
 * (PyThreadState_GetID: 1 for the main thread, then 2, 3, ... in the order
 * the interpreter creates thread states), read once, when this object is
 * created. PInsight hands out no Python thread numbers. It is the Python
 * domain's number for the thread in PInsight's thread registry (the slot's
 * local_id, written in the thread_info record), and this is a copy of it.
 * The thread's identity is the OS thread id (pinsight_thread_t.tid), which
 * every Python record carries.
 *
 * A thread started by Python has one thread state for its whole life, so its
 * number is CPython's id of the thread and equals the python_thread_id of
 * its stack samples. A native thread that calls into Python (a ctypes
 * callback from a C library's thread) gets a new thread state, with a new
 * id, at each call; such a thread keeps the number of its first call here,
 * one number per OS thread, while its samples carry the current id.
 * ================================================================ */
#define PYSYSMON_OVERFLOW_LEVELS 1024 /* covers the default recursion limit */
typedef struct pinsight_python_thread {
  int thread_id;           /* python_thread_id (see above) */
  int during_import_depth; /* see "The trace_during_import setting" */
  int internal_depth;      /* nesting of the launcher's own functions */
  int overflow_depth;      /* see "Call chains deeper than the lexgion stack" */
  int overflow_warned;
  unsigned int seen_mask_gen; /* pysysmon_mask_gen at the last callback */
  unsigned long
      overflow_bits[PYSYSMON_OVERFLOW_LEVELS / (8 * sizeof(unsigned long))];
  /* the code object of the frame at each level above the stack (compared
   * only, never used as an object) */
  const PyObject *overflow_code[PYSYSMON_OVERFLOW_LEVELS];
} pinsight_python_thread_t;

/* Used by a thread whose state could not be allocated, so that running out of
 * memory in PInsight does not by itself crash the application. */
static pinsight_python_thread_t pysysmon_out_of_memory_thread = {.thread_id =
                                                                     -1};

static __attribute__((noinline)) pinsight_python_thread_t *
pysysmon_thread_create(pinsight_thread_t *t) {
  pinsight_python_thread_t *p =
      (pinsight_python_thread_t *)calloc(1, sizeof(*p));
  if (p == NULL) {
    static int warned = 0;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
      fprintf(stderr,
              "PInsight WARNING: out of memory for the Python state "
              "of thread %d; its Python records may be wrong.\n",
              t->tid);
    p = &pysysmon_out_of_memory_thread;
  } else {
    /* Created in a callback, so the thread holds the GIL and has a thread
     * state: CPython's id of it is the thread's Python number. */
    p->thread_id = (int)PyThreadState_GetID(PyThreadState_Get());
  }
  /* Bound from here on, with its number, so that the exit hook frees the
   * state. */
  pinsight_thread_bind(t, Python_domain_index, p->thread_id);
  t->domain[Python_domain_index].data = p;
  return p;
}

/* The calling thread's Python state. */
static inline pinsight_python_thread_t *pysysmon_thread(pinsight_thread_t *t) {
  pinsight_python_thread_t *p =
      (pinsight_python_thread_t *)t->domain[Python_domain_index].data;
  if (__builtin_expect(p == NULL, 0))
    p = pysysmon_thread_create(t);
  return p;
}

/* Thread exit (registered with the thread registry): free the Python state.
 * Runs on the exiting thread. */
static void pysysmon_thread_exit(pinsight_thread_t *t) {
  pinsight_python_thread_t *p =
      (pinsight_python_thread_t *)t->domain[Python_domain_index].data;
  if (p != NULL && p != &pysysmon_out_of_memory_thread)
    free(p);
}

/* ================================================================
 * Event switches
 *
 * Two independent switches select the record types:
 *   pysysmon_py_func -> function_begin AND function_end
 *   pysysmon_c_func  -> c_call_begin   AND c_call_end
 * One switch covers both records of a pair, so begin/end stay paired.
 *
 * The trace decision (punit filter + rate control) is made per execution in
 * on_py_start and kept in that execution's stack record (record->trace_bit),
 * not in the lexgion: a recursive call would overwrite it before the outer
 * call returns. It is set when AT LEAST ONE of the two switches is on, so
 * C-call records can be traced with function records off.
 * Every record needs: trace_bit of the (enclosing) execution AND its switch.
 *
 * pysysmon_event_on() is a pure bit test on the lexgion's resolved config;
 * the punit filter is already folded into trace_bit.
 * ================================================================ */
static inline int pysysmon_event_on(const lexgion_t *lgp, int event) {
  /* the domain's switch first (the master switch), then the lexgion's */
  if (!((domain_trace_config[Python_domain_index].events >> event) & 1))
    return 0;
  const lexgion_trace_config_t *tc = lgp->trace_config;
  return !(tc != NULL && tc->domain_events[Python_domain_index].set &&
           !((tc->domain_events[Python_domain_index].events >> event) & 1));
}

/* ================================================================
 * The trace_during_import setting: code that runs during an import
 *
 * This is about the SCOPE of function and C-call tracing, not about tracing
 * imports. It writes no record of its own. (A record of the imports
 * themselves, one per imported module, would be the event pysysmon_import;
 * that event is reserved and not implemented, and nothing in this file
 * reads it.)
 *
 * Importing a module runs a lot of code that is rarely what the user wants
 * to see: the importlib machinery, the module's top-level code, and whatever
 * those call. For a small script it is ~97% of all events, and it overflows
 * the per-thread lexgion table and stack.
 *
 * Every non-cached import goes through one Python function,
 * importlib._bootstrap._find_and_load. The launcher hands us its code object
 * (set_find_and_load_code). While a thread is inside that function —
 * p->during_import_depth > 0 — the callbacks return at once: no
 * lexgion, no record. With trace_during_import = on in [Python.tracing]
 * (default off) that code is traced like any other. The setting is read at
 * each outermost _find_and_load entry, so a config reload takes effect at the
 * next import.
 *
 * The depth is counted BEFORE the mode check in the callbacks: a mode change
 * in the middle of an import must not leave the depth stuck above zero.
 * ================================================================ */
static PyObject *pysysmon_find_and_load_code = NULL; /* strong ref; NULL =
                                                      * trace everything */

/* The launcher's own functions that run while events are on (deactivate(),
 * and the functions that change the event mask, which can run in the middle
 * of user code). They and everything they call are never recorded:
 * p->internal_depth counts the nesting, like the import depth. The
 * outermost one may never be seen to return (it clears the event mask); the
 * mask-generation reset clears the count then. */
#define PYSYSMON_MAX_INTERNAL_CODE 4
static PyObject *pysysmon_internal_code[PYSYSMON_MAX_INTERNAL_CODE];
static int pysysmon_num_internal_code = 0;

static inline int pysysmon_is_internal_code(const PyObject *code) {
  for (int i = 0; i < pysysmon_num_internal_code; i++)
    if (code == pysysmon_internal_code[i])
      return 1;
  return 0;
}

static inline int pysysmon_trace_during_import(void) {
  return (int)((domain_trace_config[Python_domain_index].settings >>
                PYSYSMON_SETTING_DURING_IMPORT) & 1);
}

/* Call on every function entry. @return 1 if the frame runs during an import
 * that is not traced, and the caller must skip it. */
static inline int pysysmon_during_import_enter(pinsight_python_thread_t *p,
                                               const PyObject *code) {
  if (__builtin_expect(p->internal_depth > 0 || pysysmon_is_internal_code(code),
                       0)) {
    if (pysysmon_is_internal_code(code))
      p->internal_depth++;
    return 1;
  }
  if (__builtin_expect(code == pysysmon_find_and_load_code, 0) &&
      (p->during_import_depth > 0 || !pysysmon_trace_during_import())) {
    p->during_import_depth++;
    return 1;
  }
  return p->during_import_depth > 0;
}

/* Call on every function exit. @return 1 if the frame ran during an import
 * that is not traced, and the caller must skip it. */
static inline int pysysmon_during_import_leave(pinsight_python_thread_t *p,
                                               const PyObject *code) {
  if (__builtin_expect(p->internal_depth > 0, 0)) {
    if (pysysmon_is_internal_code(code))
      p->internal_depth--;
    return 1;
  }
  if (p->during_import_depth > 0) {
    if (code == pysysmon_find_and_load_code)
      p->during_import_depth--;
    return 1;
  }
  return 0;
}

/* ================================================================
 * Call chains deeper than the lexgion stack
 *
 * The lexgion stack holds MAX_LEXGION_STACK_DEPTH instances. A frame that
 * starts when the stack is full is not pushed; p->overflow_depth counts
 * such frames (up on every start while the stack is full or the count is
 * above zero, down on every return while it is above zero). While the count
 * is above zero a return belongs to an unpushed frame, so nothing is popped:
 * without this a deep recursive frame would pop a shallower instance of the
 * same code object. Pushing resumes when the count is back to zero.
 *
 * An unpushed frame still gets its function_begin / function_end records
 * (same config, punit filter and rate control, looked up in the lexgion
 * table). Its trace decision is one bit in p->overflow_bits, indexed by
 * its level above the stack; frames beyond that bitmap are counted but not
 * recorded. C calls made in an unpushed frame are not recorded: they take
 * their decision from the enclosing function's stack record, and there is
 * none.
 *
 * Counted BEFORE the mode check, like the import depth, so a mode change in
 * the middle of a deep chain cannot leave the count stuck.
 *
 * A return is taken for the frame at the top level only if it is of that
 * level's code object (p->overflow_code): the return of a frame whose begin
 * was not delivered (its function was switched off in the interpreter when
 * it began, and events were restarted before it returned) is not counted.
 * ================================================================ */
static inline void pysysmon_overflow_set(pinsight_python_thread_t *p, int level,
                                         int on) {
  if (level < PYSYSMON_OVERFLOW_LEVELS) {
    unsigned long mask = 1UL << (level % (8 * sizeof(unsigned long)));
    unsigned long *w = &p->overflow_bits[level / (8 * sizeof(unsigned long))];
    *w = on ? (*w | mask) : (*w & ~mask);
  }
}
static inline int pysysmon_overflow_get(const pinsight_python_thread_t *p,
                                        int level) {
  return level < PYSYSMON_OVERFLOW_LEVELS &&
         ((p->overflow_bits[level / (8 * sizeof(unsigned long))] >>
           (level % (8 * sizeof(unsigned long)))) &
          1UL);
}

/* ================================================================
 * The sys.monitoring event mask follows the mode and the event switches
 *
 * The launcher (pinsight.py, _apply_mode) sets the event mask from the
 * domain's mode and event switches: STANDBY and "both event types off" clear
 * it, MONITORING and "C calls off" drop CALL, OFF tears the callbacks down for
 * good. With an event out of the mask the interpreter does not call us at
 * all, so those states cost nothing per call.
 *
 * A change is requested by the control thread (config reload, window action)
 * through pysysmon_apply_mode_hook. That thread holds no GIL and
 * libpinsight.so cannot call Python, so the hook only schedules
 * pysysmon_apply_mode_pending() with Py_AddPendingCall; it runs on the main
 * Python thread at its next safe point and calls the launcher's function.
 *
 * While function events are out of the mask, running functions never deliver
 * their end, so a thread's lexgion-stack entries and its import/overflow
 * counters go stale. pysysmon_mask_gen is bumped whenever function events are
 * added or removed; each thread compares it on its next callback and, on a
 * change, drops its Python records and resets the counters. Functions open
 * at such a switch have a function_begin with no function_end in the trace.
 * ================================================================ */
extern void (*volatile pysysmon_apply_mode_hook)(void); /* pysysmon_globals.c */
static PyObject *pysysmon_apply_mode_cb = NULL; /* strong ref, or NULL */
static volatile int pysysmon_apply_scheduled = 0;
static volatile unsigned int pysysmon_mask_gen = 0;

static int pysysmon_apply_mode_pending(void *arg) {
  (void)arg;
  __atomic_store_n(&pysysmon_apply_scheduled, 0, __ATOMIC_SEQ_CST);
  PyObject *cb = pysysmon_apply_mode_cb;
  if (cb != NULL) {
    Py_INCREF(cb);
    PyObject *r = PyObject_CallNoArgs(cb);
    if (r == NULL)
      PyErr_WriteUnraisable(cb);
    Py_XDECREF(r);
    Py_DECREF(cb);
  }
  return 0;
}

/* Called by the control thread (no GIL). */
static void pysysmon_apply_mode_hook_fn(void) {
  if (__atomic_exchange_n(&pysysmon_apply_scheduled, 1, __ATOMIC_SEQ_CST))
    return; /* one is already queued */
  if (Py_AddPendingCall(pysysmon_apply_mode_pending, NULL) != 0)
    __atomic_store_n(&pysysmon_apply_scheduled, 0, __ATOMIC_SEQ_CST);
}

/* First thing in every callback: drop this thread's state if function events
 * were switched off and on again since its last callback. */
static inline void pysysmon_sync_mask_gen(pinsight_thread_t *t,
                                          pinsight_python_thread_t *p) {
  unsigned int gen = pysysmon_mask_gen;
  if (__builtin_expect(p->seen_mask_gen != gen, 0)) {
    p->seen_mask_gen = gen;
    lexgion_record_t *top;
    while ((top = top_lexgion(t)) != NULL && top->lgp != NULL &&
           top->lgp->domain == Python_domain_index)
      pop_lexgion(t, NULL);
    p->overflow_depth = 0;
    p->during_import_depth = 0;
    p->internal_depth = 0;
  }
}

/* ================================================================
 * A function PInsight has no use for is switched off in the interpreter
 *
 * A callback that returns sys.monitoring.DISABLE is not called again for
 * that place in the code (one function begin, one return or yield
 * instruction, one call instruction), for every thread, until
 * sys.monitoring.restart_events(). A function all of whose places are off
 * runs as without a tool. PInsight switches a function off when no instance
 * of it will be recorded until the configuration changes:
 *   - the configuration turns both record types off for it, or gives it
 *     max_num_traces = 0. Asked when the function is first seen, before a
 *     lexgion is created for it (pysysmon_code_config_off), so it takes no
 *     entry of the lexgion table;
 *   - a thread has used up the function's max_num_traces (pysysmon_no_use).
 *     The quota is counted per thread; the first thread that uses it up
 *     switches the function off for every thread.
 * Not a reason: tracing_rate (1 in K needs the count), a punit filter (the
 * verdict differs per thread), code that runs during an import (the same
 * code can run later outside one). MONITORING counts every execution: there
 * the begin callbacks stay and only the end places are switched off, see
 * "MONITORING" below.
 * A quota does not switch off either while its window end action still needs
 * the callbacks: an INTROSPECT that pauses the program (the threads pause in
 * a callback), and the trigger 'all' until it has fired (every thread counts
 * its own regions).
 *
 * The launcher restarts the events after every configuration reload, mode
 * change and window action (pinsight.py, _apply_mode, which calls restart()
 * here), and the functions are decided anew. restart() forgets what was
 * switched off and calls sys.monitoring.restart_events() in one step, with
 * no point between the two where another thread can run a callback: a
 * function PInsight takes for active has all its places armed.
 *
 * Begin and end stay paired by one rule. PInsight keeps a record per code
 * object (pysysmon_code_t, in the slot CPython offers for it:
 * PyUnstable_Code_SetExtra; freed with the code object). It holds
 *   open  the number of instances of the function that PInsight follows and
 *         that have not ended, on all threads: frames with a record on a
 *         lexgion stack, and frames counted above a full stack;
 *   off   PYSYSMON_OFF while the function is switched off, or
 *         PYSYSMON_ENDS_OFF while only its ends are (MONITORING).
 * A function is switched off only at a begin that finds no other instance
 * open (pysysmon_code_switch_off; the beginning one is taken back). While it
 * is off, no callback follows an instance: every callback of the function
 * returns DISABLE at once, or returns only (PY_THROW, PY_UNWIND, C_RETURN
 * and C_RAISE cannot be disabled). So no end is lost and no record is left
 * on a stack. If instances are open, the function goes on as before and is
 * switched off at a later begin.
 *
 * MONITORING. The mode counts the executions of a function and records
 * nothing, so it needs the begin of an instance and not its end: the end
 * only removed the record the begin had pushed. A begin in MONITORING that
 * finds no instance of its function open sets the function to
 * PYSYSMON_ENDS_OFF (pysysmon_code_ends_off). From then on a begin counts
 * the execution (lexgion_enter) and pushes nothing, and an end returns
 * DISABLE, until the next restart; the function then costs one callback per
 * call. The same rule keeps the pairs: no instance is followed while the
 * ends are off, also if the mode is raised to TRACING before the restart
 * that belongs to the change has run (the function is recorded from that
 * restart on, where C-call events enter the mask too). A function with
 * instances that began in TRACING and are still open is followed as before
 * until they have ended.
 *
 * After a restart the instances that began while the function was off end
 * with a callback: they have no record on the stack (every record of the
 * function on this thread is younger and already gone) and nothing is
 * popped; see also "Call chains deeper than the lexgion stack".
 *
 * `open` can be too high (a record swept from the stack by the end of an
 * outer function, lexgion_end_match_bit), never too low: the function is
 * then not switched off, which costs time and loses nothing. The counts are
 * dropped together with the threads' records when function events leave the
 * mask (pysysmon_mask_gen).
 *
 * The record is read and written under the GIL only.
 * ================================================================ */
#define PYSYSMON_OFF 1      /* no callback of the function is wanted */
#define PYSYSMON_ENDS_OFF 2 /* its begins count, its ends are not wanted */

typedef struct pysysmon_code {
  unsigned int gen;        /* pysysmon_code_gen when off and open were last
                            * valid */
  unsigned int mask_gen;   /* pysysmon_mask_gen when open was last valid */
  unsigned int restart_gen; /* pysysmon_restart_gen when off was last valid */
  unsigned int config_gen; /* config_change_counter when the configuration
                            * was last asked about the function before a
                            * lexgion (pysysmon_code_config_off) */
  int open;
  int off;
  unsigned int manifest_mark; /* the sampler's: see
                               * pysysmon_code_manifest_mark */
} pysysmon_code_t;

static Py_ssize_t pysysmon_code_index = -1; /* PInsight's slot in a code
                                             * object */
static PyObject *pysysmon_disable = NULL;   /* sys.monitoring.DISABLE */
static PyObject *pysysmon_restart_events = NULL; /* sys.monitoring
                                                  * .restart_events */
/* bumped at every restart of the events and every change of the function
 * events in the mask: the records are brought up to date at their next use */
static volatile unsigned int pysysmon_code_gen = 0;
/* bumped at every restart of the events only. `off` is forgotten at a
 * restart and not at a change of the mask alone: places that were switched
 * off can still be off after function events left the mask and came back
 * (the interpreter arms them again only in code that ran in between) */
static volatile unsigned int pysysmon_restart_gen = 0;
/* stands for the record of a code object that has none (out of memory, no
 * slot): never switched off */
static pysysmon_code_t pysysmon_code_none;
/* for switch_off_stats(): counted where a function or a place is switched
 * off and at a restart, not per callback */
static unsigned long pysysmon_num_functions_off = 0;
static unsigned long pysysmon_num_functions_ends_off = 0;
static unsigned long pysysmon_num_places_off = 0;
static unsigned long pysysmon_num_restarts = 0;

static void pysysmon_code_free(void *extra) { free(extra); }

static __attribute__((noinline)) pysysmon_code_t *
pysysmon_code_create(PyObject *code) {
  pysysmon_code_t *cr = NULL;
  if (pysysmon_code_index >= 0 && pysysmon_disable != NULL &&
      PyCode_Check(code) &&
      (cr = (pysysmon_code_t *)calloc(1, sizeof(*cr))) != NULL) {
    cr->gen = pysysmon_code_gen;
    cr->mask_gen = pysysmon_mask_gen;
    cr->restart_gen = pysysmon_restart_gen;
    cr->config_gen = config_change_counter - 1; /* not asked yet */
    if (PyUnstable_Code_SetExtra(code, pysysmon_code_index, cr) < 0) {
      PyErr_Clear();
      free(cr);
      cr = NULL;
    }
  }
  return cr ? cr : &pysysmon_code_none;
}

/* The record of a code object; created at its first use. */
static inline pysysmon_code_t *pysysmon_code(PyObject *code) {
  void *extra = NULL;
  if (__builtin_expect(
          PyUnstable_Code_GetExtra(code, pysysmon_code_index, &extra) < 0, 0)) {
    PyErr_Clear(); /* not a code object */
    return &pysysmon_code_none;
  }
  if (__builtin_expect(extra == NULL, 0))
    return pysysmon_code_create(code);
  return (pysysmon_code_t *)extra;
}

/* The sampler's part of the record (pysysmon_sampler.c). A sample holds the
 * addresses of the code objects on a stack; the name, file and line of a code
 * object are written apart, in a code_manifest record. manifest_mark is the
 * sampler's number of the last time it wrote that record for this code
 * object (0: never). The record is freed with the code object, so a code
 * object that takes the address of a freed one starts at 0 and is written
 * with its own name. NULL: the code object has no record. The sampler holds
 * the GIL while it walks the stacks. */
unsigned int *pysysmon_code_manifest_mark(PyObject *code) {
  pysysmon_code_t *cr = pysysmon_code(code);
  return cr == &pysysmon_code_none ? NULL : &cr->manifest_mark;
}

static __attribute__((noinline)) void pysysmon_code_sync(pysysmon_code_t *cr) {
  unsigned int mask_gen = pysysmon_mask_gen;
  if (cr->mask_gen != mask_gen) { /* the threads dropped their records */
    cr->mask_gen = mask_gen;
    cr->open = 0;
  }
  unsigned int restart_gen = pysysmon_restart_gen;
  if (cr->restart_gen != restart_gen) { /* the events were restarted */
    cr->restart_gen = restart_gen;
    cr->off = 0;
  }
  cr->gen = pysysmon_code_gen;
}

/* 0, PYSYSMON_OFF or PYSYSMON_ENDS_OFF. First thing a callback asks. */
static inline int pysysmon_code_state(pysysmon_code_t *cr) {
  if (__builtin_expect(cr->gen != pysysmon_code_gen, 0))
    pysysmon_code_sync(cr);
  return cr->off;
}

/* What a callback of a function that is off returns: DISABLE where the
 * event can be disabled. */
static inline PyObject *pysysmon_site_off(int can_disable) {
  if (can_disable) {
    pysysmon_num_places_off++;
    return Py_NewRef(pysysmon_disable);
  }
  Py_RETURN_NONE;
}

static inline void pysysmon_code_closed(pysysmon_code_t *cr) {
  if (cr->open > 0)
    cr->open--;
}

/* Switch the function off at the begin of an instance, if no other instance
 * that PInsight follows is open. The beginning instance is taken back: its
 * record, if it was pushed, or its level above a full stack.
 * @return 1 if the function is off now and the callback returns DISABLE */
static __attribute__((noinline)) int
pysysmon_code_switch_off(pinsight_thread_t *t, pinsight_python_thread_t *p,
                         pysysmon_code_t *cr, const PyObject *code,
                         lexgion_record_t *record, int overflow_level) {
  int followed = (record != NULL || overflow_level >= 0);
  if (cr == &pysysmon_code_none || cr->open != followed ||
      /* the import and launcher functions are counted by their callbacks */
      code == pysysmon_find_and_load_code || pysysmon_is_internal_code(code))
    return 0;
  if (record != NULL)
    pop_lexgion(t, NULL);
  else if (overflow_level >= 0)
    p->overflow_depth = overflow_level;
  cr->open = 0;
  cr->off = PYSYSMON_OFF;
  pysysmon_num_functions_off++;
  return 1;
}

/* MONITORING, at a begin that finds no instance of the function open: from
 * now on its begins count and its ends are switched off.
 * @return 1 if so */
static __attribute__((noinline)) int
pysysmon_code_ends_off(pysysmon_code_t *cr, const PyObject *code) {
  if (cr == &pysysmon_code_none ||
      /* the end of the import function is counted (the import depth) */
      code == pysysmon_find_and_load_code)
    return 0;
  cr->off = PYSYSMON_ENDS_OFF;
  pysysmon_num_functions_ends_off++;
  return 1;
}

/* What the configuration says about a function, asked before a lexgion
 * exists for it, once per function and configuration.
 * @return 1 if no instance of it can be recorded: both record types of the
 * Python domain are off for it, or its max_num_traces is 0 */
static __attribute__((noinline)) int
pysysmon_code_config_off(pysysmon_code_t *cr, PyObject *code) {
  cr->config_gen = config_change_counter;
  if (cr == &pysysmon_code_none)
    return 0;
  PyCodeObject *co = (PyCodeObject *)code; /* it has a record: a code object */
  const char *name = NULL, *file = NULL;
  if (co->co_qualname && (name = PyUnicode_AsUTF8(co->co_qualname)) == NULL)
    PyErr_Clear();
  if (co->co_filename && (file = PyUnicode_AsUTF8(co->co_filename)) == NULL)
    PyErr_Clear();
  if (file != NULL) {
    const char *base = strrchr(file, '/');
    if (base)
      file = base + 1;
  }
  const lexgion_trace_config_t *tc = lexgion_trace_config_lookup(
      Python_domain_index, (const void *)code, name, file);
  if (tc->max_num_traces == 0)
    return 1;
  unsigned long ev = domain_trace_config[Python_domain_index].events;
  if (tc->domain_events[Python_domain_index].set)
    ev &= tc->domain_events[Python_domain_index].events;
  return !(ev &
           ((1UL << PYSYSMON_EVENT_PY_FUNC) | (1UL << PYSYSMON_EVENT_C_FUNC)));
}

/* Asked after a decision not to trace an instance (the lexgion's config is
 * resolved): will no instance of the function be traced until the
 * configuration changes or a new tracing window begins?
 * @return 1 if so: both record types are off for it, or this thread has
 * used up its max_num_traces and the window end action does not need the
 * callbacks any more */
static inline int pysysmon_no_use(const lexgion_t *lgp) {
  if (!pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC) &&
      !pysysmon_event_on(lgp, PYSYSMON_EVENT_C_FUNC))
    return 1;
  const lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc == NULL || tc->max_num_traces == (unsigned int)-1 ||
      lgp->trace_counter < tc->max_num_traces)
    return 0;
  const window_end_action_t *ma = &tc->end_action;
  if (ma->introspect && ma->introspect_pause_duration != 0)
    return 0; /* the threads pause in a callback */
  if (ma->trigger == TRIGGER_ALL && ma->fired != config_change_counter)
    return 0; /* every thread counts its own regions until the action fires */
  return 1;
}

/* ================================================================
 * Helper: extract code info from PyCodeObject
 *
 * Cost of a record nobody listens to: PInsight may decide to trace (TRACING
 * mode, event on, rate control says yes) while no LTTng session records the
 * event. The tracepoint macro evaluates its arguments only when the event is
 * enabled, but anything prepared BEFORE the macro is paid regardless. So
 * every record block below is guarded by PYSYSMON_TP_ENABLED(), and the
 * fields are read straight from the code object (no attribute lookup by
 * name, no new references).
 * ================================================================ */
#define PYSYSMON_TP_ENABLED(event)                                             \
  lttng_ust_tracepoint_enabled(pysysmon_pinsight_lttng_ust, event)

typedef struct {
  const char *qualname;
  const char *filename;
  int lineno;
} CodeInfo;

/* The strings are owned by the code object (PyUnicode_AsUTF8 caches the
 * UTF-8 form in the str object), valid while the code object is alive, which
 * it is for the duration of the callback. */
static void extract_code_info(PyObject *code, CodeInfo *info) {
  info->qualname = "<unknown>";
  info->filename = "<unknown>";
  info->lineno = 0;
  if (!PyCode_Check(code))
    return;
  PyCodeObject *co = (PyCodeObject *)code;
  const char *s;
  if (co->co_qualname && (s = PyUnicode_AsUTF8(co->co_qualname)) != NULL)
    info->qualname = s;
  else
    PyErr_Clear();
  if (co->co_filename && (s = PyUnicode_AsUTF8(co->co_filename)) != NULL)
    info->filename = s;
  else
    PyErr_Clear();
  info->lineno = co->co_firstlineno;
}

/* ================================================================
 * The name of a C callable, for the C-call records
 *
 * What the callable's __qualname__ gives: "len" for a function of a module,
 * "list.append" for a method of an object or of a type, with the type's own
 * __qualname__ before the dot. It is taken from the method definition (a C
 * string) and the type, without a call into the interpreter: reading
 * __qualname__ makes two string objects per record, the attribute's name
 * and, for a built-in, the result (it was 1,590 of the 3,990 instructions of
 * a C-call record). `callable` is a built-in function or method
 * (PyCFunction_Check) or a method descriptor (PyMethodDescr_Type); `buf`
 * holds the name if it has two parts.
 * ================================================================ */
#define PYSYSMON_CALLEE_NAME_MAX 256
static inline const char *pysysmon_callee_name(PyObject *callable, char *buf) {
  const char *name;
  PyTypeObject *type;
  if (PyCFunction_Check(callable)) {
    name = ((PyCFunctionObject *)callable)->m_ml->ml_name;
    /* the field, not PyCFunction_GET_SELF: that is NULL for a static
     * method, whose m_self is its type ("str.maketrans") */
    PyObject *self = ((PyCFunctionObject *)callable)->m_self;
    if (self == NULL || PyModule_Check(self))
      return name;
    type = PyType_Check(self) ? (PyTypeObject *)self : Py_TYPE(self);
  } else {
    PyMethodDescrObject *d = (PyMethodDescrObject *)callable;
    name = d->d_method->ml_name;
    type = d->d_common.d_type;
  }
  /* the type's __qualname__: of a class made in Python its qualified name,
   * of a static type the last part of tp_name */
  const char *tname = NULL;
  if (type->tp_flags & Py_TPFLAGS_HEAPTYPE) {
    tname = PyUnicode_AsUTF8(((PyHeapTypeObject *)type)->ht_qualname);
    if (tname == NULL)
      PyErr_Clear();
  }
  if (tname == NULL) {
    tname = type->tp_name;
    const char *dot = strrchr(tname, '.');
    if (dot != NULL)
      tname = dot + 1;
  }
  size_t tn = strlen(tname), nn = strlen(name);
  if (tn > PYSYSMON_CALLEE_NAME_MAX - 2)
    tn = PYSYSMON_CALLEE_NAME_MAX - 2;
  if (nn > PYSYSMON_CALLEE_NAME_MAX - 2 - tn)
    nn = PYSYSMON_CALLEE_NAME_MAX - 2 - tn;
  memcpy(buf, tname, tn);
  buf[tn] = '.';
  memcpy(buf + tn + 1, name, nn);
  buf[tn + 1 + nn] = '\0';
  return buf;
}

/* The name and the file of a function, for the sections of the configuration
 * that name it. Runs once per function, thread and configuration.
 * PyObject_GetAttrString returns a new reference; Py_XDECREF on it is safe
 * because the code object retains its own reference to
 * co_qualname/co_filename, keeping the internal UTF-8 buffer valid for the
 * code object's lifetime. */
static __attribute__((noinline)) void pysysmon_resolve_name(lexgion_t *lgp,
                                                            PyObject *code) {
  PyObject *qn = PyObject_GetAttrString(code, "co_qualname");
  PyObject *fn = PyObject_GetAttrString(code, "co_filename");
  lgp->name = qn ? PyUnicode_AsUTF8(qn) : NULL;
  if (fn) {
    const char *fp = PyUnicode_AsUTF8(fn);
    const char *base = fp ? strrchr(fp, '/') : NULL;
    lgp->filename_hint = base ? base + 1 : fp;
  }
  Py_XDECREF(qn);
  Py_XDECREF(fn);
  if (PyErr_Occurred())
    PyErr_Clear(); /* not a code object: the callback returns no error */
  lgp->name_resolved_gen = config_change_counter;
  lgp->config_change_counter = (unsigned int)-1; /* force config re-resolve */
}

/* ================================================================
 * A Python frame starts running — function_begin
 *
 * Shared body of three entry points; the events all pass the code object
 * first, and the entry point supplies the record's kind:
 *   on_py_start   PY_START  (code, instruction_offset)            function
 *                                                                 entry
 *   on_py_resume  PY_RESUME (code, instruction_offset)            generator/
 *                                                                 coroutine
 *                                                                 resumed
 *   on_py_throw   PY_THROW  (code, instruction_offset, exception) resumed by
 *                                                                 throw()
 * A generator or coroutine therefore produces one begin/end interval per
 * activation (from start/resume to the next yield/return/unwind), not one for
 * its whole lifetime. This keeps the lexgion stack a real stack: a suspended
 * generator is not on the call stack.
 * ================================================================ */
static inline PyObject *pysysmon_function_begin(PyObject *const *args,
                                                Py_ssize_t nargs, int kind) {
  if (nargs < 2)
    Py_RETURN_NONE;

  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_python_thread_t *p = pysysmon_thread(t);
  pysysmon_sync_mask_gen(t, p);

  /* A function that is switched off: this place too (before everything
   * else: nothing of such a function is counted) */
  PyObject *code = args[0];
  pysysmon_code_t *cr = pysysmon_code(code);
  int state = pysysmon_code_state(cr);
  if (__builtin_expect(state == PYSYSMON_OFF, 0))
    return pysysmon_site_off(kind != PYSYSMON_BEGIN_THROW);

  /* 0. Code running during an untraced import (before the mode check, see
   * "The trace_during_import setting") */
  if (pysysmon_during_import_enter(p, code))
    Py_RETURN_NONE;

  /* 1. Cooperative pause check (INTROSPECT support) */
  pinsight_check_pause();

  /* 2. MONITORING: the execution is counted and the instance is not
   * followed, so its end is not needed (see "MONITORING" in "A function
   * PInsight has no use for"). Not while instances of the function that
   * began in TRACING are open: then it goes on as before. */
  domain_trace_mode_t mode = Python_trace_config->mode;
  if (state == PYSYSMON_ENDS_OFF ||
      (mode == PINSIGHT_TRACE_MODE_MONITORING && cr->open == 0 &&
       pysysmon_code_ends_off(cr, code))) {
    lexgion_t *lgp;
    if (DOMAIN_TRACE_ACTIVE(mode) &&
        (lgp = lexgion_enter(t, Python_domain_index, PYSYSMON_EVENT_PY_FUNC,
                             (const void *)code)) != NULL &&
        __builtin_expect(lgp->name_resolved_gen != config_change_counter, 0))
      pysysmon_resolve_name(lgp, code);
    Py_RETURN_NONE;
  }

  /* 3. A frame the lexgion stack has no room for (before the mode check, see
   * "Call chains deeper than the lexgion stack") */
  int overflow_level = -1;
  if (__builtin_expect(p->overflow_depth > 0 || LEXGION_STACK_FULL(t), 0)) {
    overflow_level = p->overflow_depth++;
    pysysmon_overflow_set(p, overflow_level, 0);
    if (overflow_level < PYSYSMON_OVERFLOW_LEVELS)
      p->overflow_code[overflow_level] = code;
    cr->open++;
  }

  /* 4. Neither MONITORING nor TRACING (the mask has not followed yet) */
  if (!DOMAIN_TRACE_ACTIVE(mode))
    Py_RETURN_NONE;
  int tracing = (mode == PINSIGHT_TRACE_MODE_TRACING);

  const void *codeptr = (const void *)code; /* lexgion identity = PyCodeObject* */

  /* 5. A function that the configuration turns off is switched off before
   * a lexgion is created for it (asked once per function and
   * configuration) */
  if (tracing && __builtin_expect(cr->config_gen != config_change_counter, 0) &&
      pysysmon_code_config_off(cr, code) &&
      pysysmon_code_switch_off(t, p, cr, code, NULL, overflow_level))
    return pysysmon_site_off(kind != PYSYSMON_BEGIN_THROW);

  /* 6. Lexgion begin: count the execution and push an instance; an overflow
   * frame is counted but not pushed. */
  lexgion_record_t *record = NULL;
  lexgion_t *lgp;
  if (__builtin_expect(overflow_level >= 0, 0)) {
    if (!p->overflow_warned) {
      p->overflow_warned = 1;
      fprintf(stderr,
              "PInsight WARNING: Python thread %d call depth exceeds the "
              "lexgion stack (%d); deeper frames get function records only "
              "(no C-call records), up to %d more levels.\n",
              p->thread_id, MAX_LEXGION_STACK_DEPTH, PYSYSMON_OVERFLOW_LEVELS);
    }
    lgp = lexgion_enter(t, Python_domain_index, PYSYSMON_EVENT_PY_FUNC,
                        codeptr);
  } else {
    record = lexgion_begin(t, Python_domain_index, PYSYSMON_EVENT_PY_FUNC,
                           codeptr);
    lgp = record ? record->lgp : NULL;
    if (record != NULL)
      cr->open++;
  }
  if (!lgp)   /* lexgion table full — skip this frame */
    Py_RETURN_NONE;

  /* 7. The function's name, for the sections of the configuration that
   * name it (once per function and configuration) */
  if (__builtin_expect(lgp->name_resolved_gen != config_change_counter, 0))
    pysysmon_resolve_name(lgp, code);

  if (!tracing)
    Py_RETURN_NONE; /* MONITORING, followed: record->trace_bit stays 0 */

  /* 8. Rate control + config resolution (TRACING mode only).
   * Resolves the lexgion's config and decides whether this execution is
   * traced. If function records are switched off but C-call records are on,
   * decide on the C-call switch instead, so C calls inside this function are
   * still traced (same punit filter and rate control). */
  int traced = lexgion_trace_decision_domain_event(lgp, Python_domain_index,
                                                   PYSYSMON_EVENT_PY_FUNC);
  if (!traced && record != NULL &&
      !pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC) &&
      pysysmon_event_on(lgp, PYSYSMON_EVENT_C_FUNC)) {
    traced = lexgion_trace_decision_domain_event(lgp, Python_domain_index,
                                                 PYSYSMON_EVENT_C_FUNC);
  }
  /* No instance will be recorded until the configuration changes: the
   * function is switched off, unless instances of it are open (then this
   * one is followed like them, not recorded, and a later begin switches
   * it off). */
  if (!traced && pysysmon_no_use(lgp) &&
      pysysmon_code_switch_off(t, p, cr, code, record, overflow_level))
    return pysysmon_site_off(kind != PYSYSMON_BEGIN_THROW);

  /* The decision stays with this instance (its stack record), and the rate
   * counters move now, so a nested call of the same function that begins
   * before this one returns is decided on its own. */
  if (traced)
    lexgion_trace_commit(lgp);
  int emit = traced && pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC);
  if (record != NULL)
    record->trace_bit = (unsigned int)traced;
  else if (overflow_level < PYSYSMON_OVERFLOW_LEVELS)
    pysysmon_overflow_set(p, overflow_level, emit);
  else
    emit = 0; /* beyond the bitmap: the end could not be paired */

  /* 9. Emit function_begin */
  if (emit && PYSYSMON_TP_ENABLED(function_begin)) {
    CodeInfo info;
    extract_code_info(code, &info);
    unsigned long code_id = (unsigned long)code;

    lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, function_begin, t,
                         info.qualname, info.filename, info.lineno, code_id,
                         p->thread_id, kind);
  }

  Py_RETURN_NONE;
}

/* One registered entry point per sys.monitoring event: the three events have
 * the same leading arguments, so the callback cannot tell them apart. */
static PyObject *on_py_start(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  return pysysmon_function_begin(args, nargs, PYSYSMON_BEGIN_START);
}
static PyObject *on_py_resume(PyObject *self, PyObject *const *args,
                              Py_ssize_t nargs) {
  return pysysmon_function_begin(args, nargs, PYSYSMON_BEGIN_RESUME);
}
static PyObject *on_py_throw(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  return pysysmon_function_begin(args, nargs, PYSYSMON_BEGIN_THROW);
}

/* ================================================================
 * A Python frame stops running — function_end
 *
 * Shared body of three entry points; the events all pass the code object
 * first, and the entry point supplies the record's kind:
 *   on_py_return  PY_RETURN (code, instruction_offset, retval)    normal
 *                                                                 return
 *   on_py_yield   PY_YIELD  (code, instruction_offset, retval)    generator/
 *                                                                 coroutine
 *                                                                 suspends
 *   on_py_unwind  PY_UNWIND (code, instruction_offset, exception) exit by an
 *                                                                 exception
 * Without PY_UNWIND and PY_YIELD a function left by an exception, or a
 * suspended generator, has a begin record with no end and leaves a stale
 * record on the lexgion stack.
 * ================================================================ */
static inline PyObject *pysysmon_function_end(PyObject *const *args,
                                              Py_ssize_t nargs, int kind) {
  if (nargs < 2)
    Py_RETURN_NONE;

  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_python_thread_t *p = pysysmon_thread(t);
  pysysmon_sync_mask_gen(t, p);

  /* A function that is switched off, or whose ends are (MONITORING): no
   * instance of it is followed, there is nothing to end; this place is
   * switched off too */
  PyObject *code = args[0];
  pysysmon_code_t *cr = pysysmon_code(code);
  if (__builtin_expect(pysysmon_code_state(cr) != 0, 0))
    return pysysmon_site_off(kind != PYSYSMON_END_EXCEPTION);

  /* Code running during an untraced import (before the mode check) */
  if (pysysmon_during_import_leave(p, code))
    Py_RETURN_NONE;

  /* A frame that was not pushed (before the mode check, see "Call chains
   * deeper than the lexgion stack"): nothing to pop. Its function_end follows
   * the bit its function_begin stored. */
  if (__builtin_expect(p->overflow_depth > 0, 0)) {
    int level = p->overflow_depth - 1;
    /* Not the frame of the top level: one that began while its function was
     * switched off. (Beyond the levels that keep their code object: a
     * function with no open instance cannot be the one.) */
    if (level < PYSYSMON_OVERFLOW_LEVELS ? p->overflow_code[level] != code
                                         : cr->open == 0)
      Py_RETURN_NONE;
    p->overflow_depth = level;
    pysysmon_code_closed(cr);
    /* the bit is set only if function_begin was written: the end follows it,
     * whatever the mode is now */
    if (pysysmon_overflow_get(p, level)) {
      if (PYSYSMON_TP_ENABLED(function_end)) {
        CodeInfo info;
        extract_code_info(code, &info);
        lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, function_end, t,
                             info.qualname, info.filename, info.lineno,
                             (unsigned long)code, p->thread_id, kind);
      }
      int index;
      lexgion_t *olgp =
          find_lexgion(t, Python_domain_index, PYSYSMON_EVENT_PY_FUNC,
                       (const void *)code, &index);
      if (olgp)
        lexgion_post_trace_update(olgp);
    }
    Py_RETURN_NONE;
  }

  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[Python_domain_index].mode))
    Py_RETURN_NONE;

  /* Pop only our own record: the matching on_py_start may have skipped its
   * push on lexgion-table overflow, in which case the top record belongs to
   * an enclosing frame and must stay. */
  unsigned int traced = 0;
  lexgion_t *lgp =
      lexgion_end_match_bit(t, (const void *)code, NULL, &traced);
  if (!lgp)
    Py_RETURN_NONE;
  pysysmon_code_closed(cr);

  /* traced is this instance's trace decision, made in on_py_start (punit
   * filter + rate control; set when function or C-call records are on) and
   * kept in its stack record. The mode is not asked again: a function that
   * began traced and ends after the mode was lowered to MONITORING (function
   * events stay in the mask, so its end is delivered) gets its end record. A
   * function that began in MONITORING has the bit 0 and gets none after the
   * mode was raised. */
  if (traced) {
    /* function_end follows function_begin's switch (pysysmon_py_func). */
    if (pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC) &&
        PYSYSMON_TP_ENABLED(function_end)) {
      CodeInfo info;
      extract_code_info(code, &info);
      unsigned long code_id = (unsigned long)code;

      lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, function_end, t,
                           info.qualname, info.filename, info.lineno, code_id,
                           p->thread_id, kind);
    }

    /* Rate-limit update + auto-trigger check. This must run for every traced
     * execution even when function records are switched off (C-call-only
     * tracing); otherwise trace counting, max_num_traces and window-end
     * actions stop working. */
    lexgion_post_trace_update(lgp);
  }

  Py_RETURN_NONE;
}

static PyObject *on_py_return(PyObject *self, PyObject *const *args,
                              Py_ssize_t nargs) {
  return pysysmon_function_end(args, nargs, PYSYSMON_END_RETURN);
}
static PyObject *on_py_yield(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  return pysysmon_function_end(args, nargs, PYSYSMON_END_YIELD);
}
static PyObject *on_py_unwind(PyObject *self, PyObject *const *args,
                              Py_ssize_t nargs) {
  return pysysmon_function_end(args, nargs, PYSYSMON_END_EXCEPTION);
}

/* ================================================================
 * Callback: CALL — C extension function call (bridge begin)
 *
 * sys.monitoring signature: callback(code, instruction_offset, callable, arg0)
 *
 * This does NOT create its own lexgion — it piggybacks on the enclosing
 * Python function's trace decision, same pattern as OpenMP work regions
 * piggybacking on the enclosing parallel region (punit filter and rate
 * control come from that function). On top of that the record needs the
 * pysysmon_c_func switch, which is independent of pysysmon_py_func; see
 * "Event switches" above. c_call_end (on_c_return) follows the same switch.
 * ================================================================ */
static PyObject *on_c_start(PyObject *self, PyObject *const *args,
                         Py_ssize_t nargs) {
  if (nargs < 3)
    Py_RETURN_NONE;
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_python_thread_t *p = pysysmon_thread(t);
  pysysmon_sync_mask_gen(t, p);

  /* The calling function is switched off: this call instruction too */
  PyObject *code = args[0];
  if (__builtin_expect(pysysmon_code_state(pysysmon_code(code)) == PYSYSMON_OFF,
                       0))
    return pysysmon_site_off(1);

  if (p->during_import_depth > 0 || /* during an untraced import */
      p->internal_depth > 0)        /* or inside the launcher */
    Py_RETURN_NONE;
  if (!PINSIGHT_SHOULD_TRACE(Python_domain_index))
    Py_RETURN_NONE;

  /* The record of the calling function's execution: the top record, if it
   * is of this code object. If it is not, the calling function is not
   * followed (lexgion table full, a frame above a full stack) and the top
   * record is an outer function's, whose decision is not this call's. */
  lexgion_record_t *parent = top_lexgion(t);
  if (parent == NULL || parent->lgp == NULL ||
      parent->lgp->codeptr_ra != (const void *)code || p->overflow_depth > 0)
    Py_RETURN_NONE;

  if (!pysysmon_event_on(parent->lgp, PYSYSMON_EVENT_C_FUNC)) {
    /* C-call records are off for the calling function: no call it makes is
     * recorded until the configuration changes, and this call instruction
     * is switched off (if the lexgion's config is the current one). */
    if (parent->lgp->trace_config != NULL &&
        parent->lgp->config_change_counter == config_change_counter)
      return pysysmon_site_off(1);
    Py_RETURN_NONE;
  }

  /* Only C function calls are recorded. A call instruction that called a
   * Python function keeps its callback: it can call a C function next time
   * (a decorator's func(*args)). */
  PyObject *callable = args[2];
  if (parent->trace_bit &&
      (PyCFunction_Check(callable) ||
       Py_IS_TYPE(callable, &PyMethodDescr_Type)) &&
      PYSYSMON_TP_ENABLED(c_call_begin)) {
    CodeInfo info;
    extract_code_info(code, &info);
    unsigned long code_id = (unsigned long)code;

    char namebuf[PYSYSMON_CALLEE_NAME_MAX];
    const char *callee_name = pysysmon_callee_name(callable, namebuf);

    lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, c_call_begin, t,
                         info.qualname, callee_name, info.filename, info.lineno,
                         code_id, p->thread_id);
  }

  Py_RETURN_NONE;
}

/* ================================================================
 * A C extension function ends — c_call_end (bridge end)
 *
 * Shared body of two entry points (the entry point supplies the kind):
 *   on_c_return  C_RETURN (code, instruction_offset, callable, arg0)
 *   on_c_raise   C_RAISE  (code, instruction_offset, callable, arg0)
 * C_RAISE is the C function leaving by an exception; without it such a call
 * has a c_call_begin with no c_call_end.
 *
 * Mirrors on_c_start — same piggyback pattern on enclosing Python function.
 * ================================================================ */
static inline PyObject *pysysmon_c_call_end(PyObject *const *args,
                                            Py_ssize_t nargs, int kind) {
  if (nargs < 3)
    Py_RETURN_NONE;
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_python_thread_t *p = pysysmon_thread(t);
  pysysmon_sync_mask_gen(t, p);

  /* The calling function is switched off (these two events cannot be
   * disabled: the end of a call whose CALL was just switched off arrives) */
  PyObject *code = args[0];
  if (__builtin_expect(pysysmon_code_state(pysysmon_code(code)) == PYSYSMON_OFF,
                       0))
    Py_RETURN_NONE;

  if (p->during_import_depth > 0 || /* during an untraced import */
      p->internal_depth > 0)        /* or inside the launcher */
    Py_RETURN_NONE;
  if (!PINSIGHT_SHOULD_TRACE(Python_domain_index))
    Py_RETURN_NONE;

  /* as in on_c_start: the record of the calling function's execution */
  lexgion_record_t *parent = top_lexgion(t);
  if (parent == NULL || parent->lgp == NULL ||
      parent->lgp->codeptr_ra != (const void *)code || p->overflow_depth > 0)
    Py_RETURN_NONE;

  PyObject *callable = args[2];
  if (parent->trace_bit &&
      pysysmon_event_on(parent->lgp, PYSYSMON_EVENT_C_FUNC) &&
      (PyCFunction_Check(callable) ||
       Py_IS_TYPE(callable, &PyMethodDescr_Type)) &&
      PYSYSMON_TP_ENABLED(c_call_end)) {
    CodeInfo info;
    extract_code_info(code, &info);
    unsigned long code_id = (unsigned long)code;

    char namebuf[PYSYSMON_CALLEE_NAME_MAX];
    const char *callee_name = pysysmon_callee_name(callable, namebuf);

    lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, c_call_end, t,
                         info.qualname, callee_name, info.filename, info.lineno,
                         code_id, p->thread_id, kind);
  }

  Py_RETURN_NONE;
}

static PyObject *on_c_return(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  return pysysmon_c_call_end(args, nargs, PYSYSMON_END_RETURN);
}
static PyObject *on_c_raise(PyObject *self, PyObject *const *args,
                            Py_ssize_t nargs) {
  return pysysmon_c_call_end(args, nargs, PYSYSMON_END_EXCEPTION);
}

/* ================================================================
 * Domain mode: no launcher-side control
 *
 * The Python domain's mode is whatever the config file, env vars, a SIGUSR1
 * reload or a window-end action last set (default TRACING). The launcher does
 * not change it at activate()/deactivate(): outside that window no
 * sys.monitoring callback is registered, so nothing can be recorded in any
 * mode. (The former set_trace_mode()/reset_trace_mode() pair and the startup
 * STANDBY hold were removed 2026-11-27 for this reason.)
 *
 * Code that runs during the script's imports after activate() is handled by
 * the trace_during_import setting above, not by the mode.
 * ================================================================ */

static void pysysmon_set_code_ref(PyObject **slot, PyObject *arg) {
  PyObject *old = *slot;
  if (arg == Py_None) {
    *slot = NULL;
  } else {
    Py_INCREF(arg);
    *slot = arg;
  }
  Py_XDECREF(old);
}

/* set_find_and_load_code(code_or_None): the code object of
 * importlib._bootstrap._find_and_load, see "The trace_during_import
 * setting". */
static PyObject *set_find_and_load_code(PyObject *self, PyObject *arg) {
  pysysmon_set_code_ref(&pysysmon_find_and_load_code, arg);
  Py_RETURN_NONE;
}

/* set_internal_code(tuple_of_code_objects): the launcher's own functions,
 * never recorded (see pysysmon_internal_code). An empty tuple clears it. */
static PyObject *set_internal_code(PyObject *self, PyObject *arg) {
  if (!PyTuple_Check(arg) ||
      PyTuple_GET_SIZE(arg) > PYSYSMON_MAX_INTERNAL_CODE) {
    PyErr_SetString(PyExc_ValueError,
                    "set_internal_code: a tuple of at most 4 code objects");
    return NULL;
  }
  int n = (int)PyTuple_GET_SIZE(arg);
  pysysmon_num_internal_code = 0;
  for (int i = 0; i < PYSYSMON_MAX_INTERNAL_CODE; i++)
    Py_CLEAR(pysysmon_internal_code[i]);
  for (int i = 0; i < n; i++) {
    pysysmon_internal_code[i] = PyTuple_GET_ITEM(arg, i);
    Py_INCREF(pysysmon_internal_code[i]);
  }
  pysysmon_num_internal_code = n;
  Py_RETURN_NONE;
}

/* ================================================================
 * Sampler lifecycle + config introspection (S1)
 * ================================================================ */
static PyObject *start_sampler(PyObject *self, PyObject *args) {
  /* Registers the Python stack probe with the framework (bookkeeping only;
   * a thread spawns lazily when interval_us > 0 — possibly later, via
   * SIGUSR1/window reload). Idempotent. */
  if (pysysmon_sampler_start() != 0) {
    PyErr_SetString(PyExc_RuntimeError, "PInsight sampler start failed");
    return NULL;
  }
  Py_RETURN_NONE;
}

static PyObject *stop_sampler(PyObject *self, PyObject *args) {
  /* Joins the sampler thread if it was the last probe — MUST run before
   * interpreter finalization (the probe uses PyGILState_Ensure). */
  Py_BEGIN_ALLOW_THREADS /* the probe may be blocked in PyGILState_Ensure —
                          * release the GIL so it can finish its tick and
                          * the framework can join without deadlocking */
  pysysmon_sampler_stop();
  Py_END_ALLOW_THREADS
  Py_RETURN_NONE;
}

/* set_apply_mode_callback(fn_or_None): the launcher's function that
 * recomputes the event mask; installs/removes the control-thread hook. */
static PyObject *set_apply_mode_callback(PyObject *self, PyObject *arg) {
  if (arg == Py_None) {
    pysysmon_apply_mode_hook = NULL;
    Py_CLEAR(pysysmon_apply_mode_cb);
  } else {
    Py_INCREF(arg);
    Py_XSETREF(pysysmon_apply_mode_cb, arg);
    pysysmon_apply_mode_hook = pysysmon_apply_mode_hook_fn;
  }
  Py_RETURN_NONE;
}

/* mask_changed(): function events were added to or removed from the mask */
static PyObject *mask_changed(PyObject *self, PyObject *args) {
  __atomic_add_fetch(&pysysmon_mask_gen, 1, __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&pysysmon_code_gen, 1, __ATOMIC_SEQ_CST);
  Py_RETURN_NONE;
}

/* restart(): every place that was switched off is armed again
 * (sys.monitoring.restart_events()) and every function that was switched
 * off is decided anew. One step: the call from C runs no Python code and
 * does not give up the GIL, so no callback of another thread runs between
 * the two. If one did, it would find a function PInsight takes for active
 * with an end place that is still off, follow an instance of it and never
 * see its end. */
static PyObject *restart(PyObject *self, PyObject *args) {
  if (pysysmon_restart_events == NULL)
    Py_RETURN_NONE; /* nothing was switched off either */
  __atomic_add_fetch(&pysysmon_restart_gen, 1, __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&pysysmon_code_gen, 1, __ATOMIC_SEQ_CST);
  pysysmon_num_restarts++;
  return PyObject_CallNoArgs(pysysmon_restart_events);
}

/* is_off(code) -> bool: is the function switched off in the interpreter
 * now? (for tests) */
static PyObject *is_off(PyObject *self, PyObject *arg) {
  void *extra = NULL;
  if (PyUnstable_Code_GetExtra(arg, pysysmon_code_index, &extra) < 0)
    return NULL; /* not a code object */
  const pysysmon_code_t *cr = (const pysysmon_code_t *)extra;
  return PyBool_FromLong(cr != NULL && cr->off == PYSYSMON_OFF &&
                         cr->restart_gen == pysysmon_restart_gen);
}

/* ends_off(code) -> bool: are the ends of the function switched off now
 * (MONITORING)? (for tests) */
static PyObject *ends_off(PyObject *self, PyObject *arg) {
  void *extra = NULL;
  if (PyUnstable_Code_GetExtra(arg, pysysmon_code_index, &extra) < 0)
    return NULL; /* not a code object */
  const pysysmon_code_t *cr = (const pysysmon_code_t *)extra;
  return PyBool_FromLong(cr != NULL && cr->off == PYSYSMON_ENDS_OFF &&
                         cr->restart_gen == pysysmon_restart_gen);
}

/* executions(code) -> int: how many executions of the function the calling
 * thread has counted (MONITORING and TRACING) (for tests) */
static PyObject *executions(PyObject *self, PyObject *arg) {
  int index;
  lexgion_t *lgp =
      find_lexgion(pinsight_thread_self(), Python_domain_index,
                   PYSYSMON_EVENT_PY_FUNC, (const void *)arg, &index);
  return PyLong_FromUnsignedLong(lgp ? lgp->counter : 0);
}

/* switch_off_stats() -> (functions, places, restarts, functions whose ends
 * were switched off): how many times a function was switched off, how many
 * times a callback returned DISABLE, how many times the events were
 * restarted, how many times the ends of a function were switched off
 * (MONITORING) (for tests) */
static PyObject *switch_off_stats(PyObject *self, PyObject *args) {
  return Py_BuildValue("(kkkk)", pysysmon_num_functions_off,
                       pysysmon_num_places_off, pysysmon_num_restarts,
                       pysysmon_num_functions_ends_off);
}

/* get_trace_state() -> (trace_mode, py_func_on, c_func_on): the domain's mode
 * and its two event switches (the master switches). */
static PyObject *get_trace_state(PyObject *self, PyObject *args) {
  unsigned long ev = domain_trace_config[Python_domain_index].events;
  return Py_BuildValue("(iii)",
                       (int)domain_trace_config[Python_domain_index].mode,
                       (int)((ev >> PYSYSMON_EVENT_PY_FUNC) & 1),
                       (int)((ev >> PYSYSMON_EVENT_C_FUNC) & 1));
}

static PyObject *get_config(PyObject *self, PyObject *args) {
  /* (trace_mode, sampling_interval_us) for the launcher to drive the two
   * instruments independently (decoupling, REV 10): callbacks are worth
   * registering only when the domain's mode is above OFF; the sampler is
   * worth starting always (lazy + hot-reloadable). */
  domain_trace_mode_t intended = domain_trace_config[Python_domain_index].mode;
  unsigned int interval =
      domain_sampling_config[Python_domain_index].interval_us;
  return Py_BuildValue("(iI)", (int)intended, interval);
}

/* ================================================================
 * Python module definition
 * ================================================================ */
static PyMethodDef pysysmon_methods[] = {
    {"on_py_start", (PyCFunction)on_py_start, METH_FASTCALL,
     "sys.monitoring PY_START callback (function_begin, kind start)"},
    {"on_py_resume", (PyCFunction)on_py_resume, METH_FASTCALL,
     "sys.monitoring PY_RESUME callback (function_begin, kind resume)"},
    {"on_py_throw", (PyCFunction)on_py_throw, METH_FASTCALL,
     "sys.monitoring PY_THROW callback (function_begin, kind throw)"},
    {"on_py_return", (PyCFunction)on_py_return, METH_FASTCALL,
     "sys.monitoring PY_RETURN callback (function_end, kind return)"},
    {"on_py_yield", (PyCFunction)on_py_yield, METH_FASTCALL,
     "sys.monitoring PY_YIELD callback (function_end, kind yield)"},
    {"on_py_unwind", (PyCFunction)on_py_unwind, METH_FASTCALL,
     "sys.monitoring PY_UNWIND callback (function_end, kind exception)"},
    {"on_c_start", (PyCFunction)on_c_start, METH_FASTCALL,
     "sys.monitoring CALL callback (c_call_begin)"},
    {"on_c_return", (PyCFunction)on_c_return, METH_FASTCALL,
     "sys.monitoring C_RETURN callback (c_call_end, kind return)"},
    {"on_c_raise", (PyCFunction)on_c_raise, METH_FASTCALL,
     "sys.monitoring C_RAISE callback (c_call_end, kind exception)"},
    {"set_apply_mode_callback", (PyCFunction)set_apply_mode_callback, METH_O,
     "Set the function that recomputes the event mask (or None)"},
    {"mask_changed", (PyCFunction)mask_changed, METH_NOARGS,
     "Tell the callbacks that function events were added or removed"},
    {"restart", (PyCFunction)restart, METH_NOARGS,
     "Arm every place that was switched off (it calls "
     "sys.monitoring.restart_events()) and decide the functions anew"},
    {"is_off", (PyCFunction)is_off, METH_O,
     "Is the function of this code object switched off in the interpreter?"},
    {"ends_off", (PyCFunction)ends_off, METH_O,
     "Are the ends of the function of this code object switched off?"},
    {"executions", (PyCFunction)executions, METH_O,
     "How many executions of the function of this code object the calling "
     "thread has counted"},
    {"switch_off_stats", (PyCFunction)switch_off_stats, METH_NOARGS,
     "Return (functions switched off, places switched off, restarts, "
     "functions whose ends were switched off)"},
    {"get_trace_state", (PyCFunction)get_trace_state, METH_NOARGS,
     "Return (trace_mode, py_func_on, c_func_on) of the Python domain"},
    {"set_find_and_load_code", (PyCFunction)set_find_and_load_code, METH_O,
     "Set the code object of importlib._bootstrap._find_and_load (or None); "
     "code running inside it is traced only if trace_during_import is on"},
    {"set_internal_code", (PyCFunction)set_internal_code, METH_O,
     "Set the launcher's own functions (tuple of code objects), which are "
     "never recorded"},
    {"start_sampler", (PyCFunction)start_sampler, METH_NOARGS,
     "Register the Python stack probe with the sampler framework "
     "(lazy: thread spawns only when [Python.sampling] interval_us > 0)"},
    {"stop_sampler", (PyCFunction)stop_sampler, METH_NOARGS,
     "Unregister the Python stack probe and join its sampler thread; "
     "call before interpreter teardown"},
    {"get_config", (PyCFunction)get_config, METH_NOARGS,
     "Return (trace_mode, sampling_interval_us) for the launcher"},
    {NULL, NULL, 0, NULL}};

static struct PyModuleDef pysysmon_module = {
    PyModuleDef_HEAD_INIT,
    "_pinsight_python",
    "PInsight Python Trace Extension (sys.monitoring, PEP 669)",
    -1,
    pysysmon_methods};

PyMODINIT_FUNC PyInit__pinsight_python(void) {
  /* The Python domain is registered by trace_config.c constructor(101)
   * via register_Python_trace_domain(), which runs when libpinsight.so
   * is loaded (before any Python code). The domain index is already
   * valid at this point. */
  /* frees a thread's Python state when the thread exits */
  pinsight_thread_set_exit_hook(Python_domain_index, pysysmon_thread_exit);
  /* For switching functions off (see "A function PInsight has no use for"):
   * a slot in the code objects and sys.monitoring.DISABLE. Without either,
   * no function is switched off. */
  pysysmon_code_index =
      PyUnstable_Eval_RequestCodeExtraIndex(pysysmon_code_free);
  PyObject *monitoring = PySys_GetObject("monitoring"); /* borrowed */
  if (monitoring != NULL) {
    pysysmon_disable = PyObject_GetAttrString(monitoring, "DISABLE");
    pysysmon_restart_events =
        PyObject_GetAttrString(monitoring, "restart_events");
  }
  if (pysysmon_disable == NULL || pysysmon_restart_events == NULL) {
    PyErr_Clear();
    Py_CLEAR(pysysmon_disable); /* nothing is switched off without both */
    Py_CLEAR(pysysmon_restart_events);
  }
  return PyModule_Create(&pysysmon_module);
}
