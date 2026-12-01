/*
 * pysysmon_callback.c
 *
 * PInsight Python tracing via sys.monitoring (PEP 669, Python 3.12+).
 *
 * This C extension provides 4 callbacks registered by pinsight.py:
 *   on_py_start  — PY_START event (function entry)
 *   on_py_return — PY_RETURN event (function exit)
 *   on_c_start   — CALL event (C extension call begin)
 *   on_c_return  — C_RETURN event (C extension call end)
 *
 * Each callback integrates with PInsight's master infrastructure:
 *   - pinsight_check_pause()  for INTROSPECT cooperative pause
 *   - DOMAIN_TRACE_ACTIVE() for 4-mode domain check
 *   - lexgion_begin/end       for lexgion LRU cache + stack
 *   - lexgion_set_top_trace_bit_domain_event() for rate control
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

/* pysysmon_sampler.c (S1): thread registration table + probe lifecycle */
extern void pysysmon_sampler_register_thread(PyThreadState *ts, int py_tid,
                                             int gtid);
extern int pysysmon_sampler_start(void);
extern void pysysmon_sampler_stop(void);

/* pysysmon_thread_id is defined in pysysmon_globals.c (part of libpinsight.so).
 * Accessed directly here for tracepoint field emission. */
extern __thread int pysysmon_thread_id;

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "pysysmon_lttng_ust_tracepoint.h"

/* Event IDs (PYSYSMON_EVENT_*) are defined once, in trace_domain_Python.h. */

/* ================================================================
 * Per-thread Python state
 *
 * A thread gets two IDs on its first Python callback, both derived from
 * ONE atomic counter (pysysmon_thread_counter in pysysmon_globals.c):
 *
 * pysysmon_thread_id: domain-specific sequential ID (0, 1, 2...).
 *   This is the python_thread_id field of every Python trace record and
 *   the value the punit system filters on (Python.thread = (...)).
 *   Analogous to omp_get_thread_num() / cudaGetDevice().
 *
 * global_thread_num (via init_thread_data): PInsight-internal thread
 *   number = PYSYSMON_GLOBAL_THREAD_NUM_BASE + pysysmon_thread_id.
 *   The base keeps Python threads out of the OpenMP (0+), CUDA (2000+)
 *   and HIP (4000+) ranges. It is NOT a field of any Python trace record;
 *   it is used by PInsight-internal diagnostics and passed to the sampler's
 *   thread table.
 * ================================================================ */
#define PYSYSMON_GLOBAL_THREAD_NUM_BASE 3000
static __thread int pysysmon_tls_inited = 0;

static inline void pysysmon_ensure_thread_init(void) {
  if (__builtin_expect(!pysysmon_tls_inited, 0)) {
    /* The only atomic step: take the next domain-specific ID (idempotent
     * per thread; stores it in the thread-local pysysmon_thread_id). */
    int py_tid = pysysmon_get_thread_id();
    int tid = PYSYSMON_GLOBAL_THREAD_NUM_BASE + py_tid;
    init_thread_data(tid);
    /* D3: register (tstate -> ids) so the sampler probe can label this
     * thread's stack samples (callback context: GIL held). */
    pysysmon_sampler_register_thread(PyThreadState_Get(), py_tid, tid);
    pysysmon_tls_inited = 1;
  }
}

/* ================================================================
 * Event switches
 *
 * Two independent switches select the record types:
 *   pysysmon_py_func -> function_begin AND function_end
 *   pysysmon_c_func  -> c_call_begin   AND c_call_end
 * One switch covers both records of a pair, so begin/end stay paired.
 *
 * lgp->trace_bit is the per-function trace decision (punit filter + rate
 * control), set in on_py_start. It is set when AT LEAST ONE of the two
 * switches is on, so C-call records can be traced with function records off.
 * Every record needs: trace_bit of the (enclosing) function AND its switch.
 *
 * This is a pure bit test on the lexgion's resolved config; the punit filter
 * is already folded into trace_bit.
 * ================================================================ */
static inline int pysysmon_event_on(const lexgion_t *lgp, int event) {
  const lexgion_trace_config_t *tc = lgp->trace_config;
  return !(tc != NULL && tc->domain_events[Python_domain_index].set &&
           !((tc->domain_events[Python_domain_index].events >> event) & 1));
}

/* ================================================================
 * Helper: extract code info from PyCodeObject
 * ================================================================ */
typedef struct {
  PyObject *qualname_obj;
  PyObject *filename_obj;
  PyObject *lineno_obj;
  const char *qualname;
  const char *filename;
  int lineno;
} CodeInfo;

static void extract_code_info(PyObject *code, CodeInfo *info) {
  info->qualname_obj = PyObject_GetAttrString(code, "co_qualname");
  info->filename_obj = PyObject_GetAttrString(code, "co_filename");
  info->lineno_obj = PyObject_GetAttrString(code, "co_firstlineno");

  info->qualname =
      info->qualname_obj ? PyUnicode_AsUTF8(info->qualname_obj) : "<unknown>";
  info->filename =
      info->filename_obj ? PyUnicode_AsUTF8(info->filename_obj) : "<unknown>";
  info->lineno = info->lineno_obj ? (int)PyLong_AsLong(info->lineno_obj) : 0;
}

static void free_code_info(CodeInfo *info) {
  Py_XDECREF(info->qualname_obj);
  Py_XDECREF(info->filename_obj);
  Py_XDECREF(info->lineno_obj);
}

/* ================================================================
 * Helper: extract C callable name
 * ================================================================ */
static const char *extract_callable_name(PyObject *callable,
                                         PyObject **nameobj_out) {
  const char *name = "<unknown>";
  PyObject *nameobj = PyObject_GetAttrString(callable, "__qualname__");
  if (!nameobj) {
    PyErr_Clear();
    nameobj = PyObject_GetAttrString(callable, "__name__");
  }
  if (nameobj) {
    name = PyUnicode_AsUTF8(nameobj);
  } else {
    PyErr_Clear();
  }
  *nameobj_out = nameobj;
  return name;
}

/* ================================================================
 * Callback: PY_START — Python function entry
 *
 * sys.monitoring signature: callback(code, instruction_offset)
 * ================================================================ */
static PyObject *on_py_start(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  if (nargs < 2)
    Py_RETURN_NONE;

  /* 1. Cooperative pause check (INTROSPECT support) */
  pinsight_check_pause();

  /* 2. Fast-path domain mode check (~2ns volatile read) */
  if (!DOMAIN_TRACE_ACTIVE(Python_trace_config->mode)) Py_RETURN_NONE;

  /* 3. Thread init (once per thread) */
  pysysmon_ensure_thread_init();

  /* 4. Extract code info */
  PyObject *code = args[0];
  const void *codeptr = (const void *)code; /* lexgion identity = PyCodeObject* */

  /* 5. Lexgion begin (LRU lookup + push stack) */
  lexgion_record_t *record =
      lexgion_begin(PYTHON_LEXGION, PYSYSMON_EVENT_PY_FUNC, codeptr);
  if (!record)   /* stack overflow — silently skip this frame */
    Py_RETURN_NONE;
  lexgion_t *lgp = record->lgp;

  /* 6. Name resolution for named lexgion config matching.
   * Runs once per unique function per config reload cycle (O(1) check).
   * PyObject_GetAttrString returns a new reference; Py_XDECREF on it is safe
   * because the code object retains its own reference to co_qualname/co_filename,
   * keeping the internal UTF-8 buffer valid for the code object's lifetime. */
  if (lgp->name_resolved_gen != config_change_counter) {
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
    lgp->name_resolved_gen = config_change_counter;
    lgp->config_change_counter = (unsigned int)-1; /* force config re-resolve */
  }

  /* 7. Rate control + config resolution (TRACING mode only) */
  if (PINSIGHT_SHOULD_TRACE(Python_domain_index)) {
    /* Resolves the lexgion's config and sets trace_bit for function records.
     * If function records are switched off but C-call records are on, decide
     * trace_bit on the C-call switch instead, so C calls inside this function
     * are still traced (same punit filter and rate control). */
    if (!lexgion_set_top_trace_bit_domain_event(lgp, Python_domain_index,
                                                PYSYSMON_EVENT_PY_FUNC) &&
        !pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC) &&
        pysysmon_event_on(lgp, PYSYSMON_EVENT_C_FUNC)) {
      lexgion_set_top_trace_bit_domain_event(lgp, Python_domain_index,
                                             PYSYSMON_EVENT_C_FUNC);
    }
  }

  /* 8. Emit tracepoint if trace_bit is set and function records are on */
  if (PINSIGHT_SHOULD_TRACE(Python_domain_index) && lgp->trace_bit &&
      pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC)) {
    CodeInfo info;
    extract_code_info(code, &info);
    unsigned long code_id = (unsigned long)code;

    lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, function_begin,
                         info.qualname, info.filename, info.lineno, code_id,
                         pysysmon_thread_id);

    free_code_info(&info);
  }

  Py_RETURN_NONE;
}

/* ================================================================
 * Callback: PY_RETURN — Python function exit
 *
 * sys.monitoring signature: callback(code, instruction_offset, retval)
 * ================================================================ */
static PyObject *on_py_return(PyObject *self, PyObject *const *args,
                              Py_ssize_t nargs) {
  if (nargs < 2)
    Py_RETURN_NONE;
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[Python_domain_index].mode))
    Py_RETURN_NONE;

  /* Pop only our own record: the matching on_py_start may have skipped its
   * push on lexgion-table overflow, in which case the top record belongs to
   * an enclosing frame and must stay. */
  PyObject *code = args[0];
  lexgion_t *lgp = lexgion_end_match((const void *)code, NULL);
  if (!lgp)
    Py_RETURN_NONE;

  /* lgp->trace_bit is this function's trace decision, made in on_py_start
   * (punit filter + rate control; set when function or C-call records are
   * on). */
  if (PINSIGHT_SHOULD_TRACE(Python_domain_index) && lgp->trace_bit) {
    /* function_end follows function_begin's switch (pysysmon_py_func). */
    if (pysysmon_event_on(lgp, PYSYSMON_EVENT_PY_FUNC)) {
      CodeInfo info;
      extract_code_info(code, &info);
      unsigned long code_id = (unsigned long)code;

      lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, function_end,
                           info.qualname, info.filename, info.lineno, code_id,
                           pysysmon_thread_id);
      free_code_info(&info);
    }

    /* Rate-limit update + auto-trigger check. This must run for every traced
     * execution even when function records are switched off (C-call-only
     * tracing); otherwise trace counting, max_num_traces and window-end
     * actions stop working. */
    lexgion_post_trace_update(lgp);
  }

  Py_RETURN_NONE;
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
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[Python_domain_index].mode))
    Py_RETURN_NONE;

  PyObject *callable = args[2];

  /* Only trace C function calls */
  if (PyCFunction_Check(callable) ||
      Py_IS_TYPE(callable, &PyMethodDescr_Type)) {
    lexgion_record_t *parent = pinsight_thread_data.current_record;
    if (parent && parent->lgp &&
        PINSIGHT_SHOULD_TRACE(Python_domain_index) && parent->lgp->trace_bit &&
        pysysmon_event_on(parent->lgp, PYSYSMON_EVENT_C_FUNC)) {

      PyObject *code = args[0];
      CodeInfo info;
      extract_code_info(code, &info);
      unsigned long code_id = (unsigned long)code;

      PyObject *nameobj = NULL;
      const char *callee_name = extract_callable_name(callable, &nameobj);

      lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, c_call_begin,
                           info.qualname, callee_name, info.filename,
                           info.lineno, code_id, pysysmon_thread_id);

      free_code_info(&info);
      Py_XDECREF(nameobj);
    }
  }

  Py_RETURN_NONE;
}

/* ================================================================
 * Callback: C_RETURN — C extension function return (bridge end)
 *
 * sys.monitoring signature: callback(code, instruction_offset, callable, arg0)
 *
 * Mirrors on_c_start — same piggyback pattern on enclosing Python function.
 * ================================================================ */
static PyObject *on_c_return(PyObject *self, PyObject *const *args,
                             Py_ssize_t nargs) {
  if (nargs < 3)
    Py_RETURN_NONE;
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[Python_domain_index].mode))
    Py_RETURN_NONE;

  PyObject *callable = args[2];

  if (PyCFunction_Check(callable) ||
      Py_IS_TYPE(callable, &PyMethodDescr_Type)) {
    lexgion_record_t *parent = pinsight_thread_data.current_record;
    if (parent && parent->lgp &&
        PINSIGHT_SHOULD_TRACE(Python_domain_index) && parent->lgp->trace_bit &&
        pysysmon_event_on(parent->lgp, PYSYSMON_EVENT_C_FUNC)) {

      PyObject *code = args[0];
      CodeInfo info;
      extract_code_info(code, &info);
      unsigned long code_id = (unsigned long)code;

      PyObject *nameobj = NULL;
      const char *callee_name = extract_callable_name(callable, &nameobj);

      lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, c_call_end,
                           info.qualname, callee_name, info.filename,
                           info.lineno, code_id, pysysmon_thread_id);

      free_code_info(&info);
      Py_XDECREF(nameobj);
    }
  }

  Py_RETURN_NONE;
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
 * NOTE: this does not address import noise. runpy and the user script's own
 * imports run after activate() and are traced; see the note in
 * initial_setup_config() (trace_config.c). To be fixed separately.
 * ================================================================ */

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
     "sys.monitoring PY_START callback"},
    {"on_py_return", (PyCFunction)on_py_return, METH_FASTCALL,
     "sys.monitoring PY_RETURN callback"},
    {"on_c_start", (PyCFunction)on_c_start, METH_FASTCALL,
     "sys.monitoring CALL callback (C extension begin)"},
    {"on_c_return", (PyCFunction)on_c_return, METH_FASTCALL,
     "sys.monitoring C_RETURN callback (C extension end)"},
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
  return PyModule_Create(&pysysmon_module);
}
