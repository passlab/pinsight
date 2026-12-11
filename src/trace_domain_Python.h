/* trace_domain_Python.h
 *
 * Python tracing domain registration via sys.monitoring (PEP 669).
 * Follows the same DSL pattern as trace_domain_OpenMP.h and trace_domain_CUDA.h.
 */
#ifndef PYTHON_DOMAIN_H
#define PYTHON_DOMAIN_H

#include "trace_config.h"
#include "trace_domain_dsl.h"
#include "trace_domain_loader.h"

/* Provided by pysysmon_globals.c (compiled into libpinsight.so) */
extern int pysysmon_get_thread_id(void);

/* Provided by core implementation */
extern struct domain_info domain_info_table[];
extern int num_domain;
extern int Python_domain_index;
extern domain_info_t *Python_domain_info;
extern domain_trace_config_t *Python_trace_config;

/* --- 0. Event IDs --------------------------------------------------------
 *
 * The single definition of the Python event IDs. They are used below in the
 * DSL block and by the callbacks in pysysmon_callback.c; do not write the
 * numbers anywhere else.
 *
 * The domain is declared with TRACE_EVENT_ID_NATIVE, so an event's ID is the
 * value given in its TRACE_EVENT line (not its position in the list), and the
 * DSL loader rejects a duplicate ID.
 *
 * "Native" here means PInsight's OWN numbering for the Python domain. These
 * are NOT the sys.monitoring event IDs (sys.monitoring.events.* in Python,
 * PY_MONITORING_EVENT_* in CPython's cpython/monitoring.h), which cannot be
 * used because:
 *   1. They change between Python versions: C_RETURN is 15 in Python 3.12 and
 *      16 in 3.14, PY_UNWIND is 12 and 13 (3.14 split the BRANCH event in two
 *      and shifted every later event).
 *   2. This header is compiled into libpinsight.so, which must not include
 *      Python.h or depend on a Python version.
 *   3. PInsight's events are not one-to-one with sys.monitoring's: each
 *      PInsight event is a begin/end PAIR of records fed by several
 *      sys.monitoring events (pysysmon_py_func: PY_START/PY_RESUME/PY_THROW
 *      begin, PY_RETURN/PY_YIELD/PY_UNWIND end; pysysmon_c_func: "a CALL
 *      whose callable is a C function" begin, C_RETURN/C_RAISE end).
 * Consequently the native_id stored in the event table for a Python event
 * equals the PInsight event ID and has no meaning to CPython. The mapping to
 * sys.monitoring events is done by the launcher (pinsight.py), by name.
 */
#define PYSYSMON_EVENT_PY_FUNC 0 /* Python function: function_begin + function_end */
#define PYSYSMON_EVENT_C_FUNC  1 /* C call: c_call_begin + c_call_end */
#define PYSYSMON_EVENT_IMPORT  2 /* reserved: one record per imported module
                                  * (not implemented, not installed) */

/* On/off settings of the domain (TRACE_SETTING), by declaration order = bit in
 * domain_trace_config[Python].settings. */
#define PYSYSMON_SETTING_DURING_IMPORT 0 /* trace_during_import */

/* The "kind" field of the begin/end records: which sys.monitoring event
 * produced the record. Values must match the enums in
 * pysysmon_lttng_ust_tracepoint.h.
 *   function_begin.kind                 function_end.kind / c_call_end.kind */
#define PYSYSMON_BEGIN_START  0 /* PY_START: a call */
#define PYSYSMON_BEGIN_RESUME 1 /* PY_RESUME: generator/coroutine resumed */
#define PYSYSMON_BEGIN_THROW  2 /* PY_THROW: resumed by throw() */
#define PYSYSMON_END_RETURN    0 /* PY_RETURN / C_RETURN */
#define PYSYSMON_END_YIELD     1 /* PY_YIELD: generator/coroutine suspends */
#define PYSYSMON_END_EXCEPTION 2 /* PY_UNWIND / C_RAISE: left by an exception */

/* --- 1. DSL BLOCK: Python domain definition (data only) ---
 *
 * Events (IDs are the PYSYSMON_EVENT_* macros above):
 *   pysysmon_py_func — Python function: function_begin + function_end
 *                      records                           (on by default)
 *   pysysmon_c_func  — C extension call: c_call_begin + c_call_end
 *                      records                           (on by default)
 *   pysysmon_import  — reserved for a future "one record per imported
 *                      module" event; not installed, cannot be turned on.
 *
 * Settings (not events: they change how the domain traces and write no record
 * of their own; [Python.tracing] only):
 *   trace_during_import — also trace the functions and C calls that run
 *                      DURING a module import: the import machinery, the
 *                      imported module's top-level code and everything they
 *                      call                              (off by default)
 *                      Implemented by counting entry and exit of importlib's
 *                      _find_and_load on a thread.
 *
 * One switch covers both records of a pair, so begin/end cannot be switched
 * separately.
 *
 * Punits:
 *   thread(1-1023) — Python's own number of the thread: CPython's id of the
 *                    thread's state (1 = the main thread, then in creation
 *                    order), via pysysmon_get_thread_id(). A thread with a
 *                    larger number matches no thread filter.
 *
 * Subdomains:
 *   function — Python function entry/exit
 *   bridge   — C extension call/return
 *   others   — pysysmon_import
 */

#define PYTHON_DOMAIN_DEFINITION                                               \
  TRACE_DOMAIN_BEGIN("Python", TRACE_EVENT_ID_NATIVE)                          \
                                                                               \
  /* [Python.thread(1-1023)] */                                                \
  TRACE_PUNIT("thread", 1, 1023, pysysmon_get_thread_id)                       \
                                                                               \
  /* PYSYSMON_SETTING_DURING_IMPORT */                                         \
  TRACE_SETTING("trace_during_import", 0)                                      \
                                                                               \
  /* [Python(function)] */                                                     \
  TRACE_SUBDOMAIN_BEGIN("function")                                            \
  TRACE_EVENT("pysysmon_py_func", 1, PYSYSMON_EVENT_PY_FUNC, NULL)             \
  TRACE_SUBDOMAIN_END()                                                        \
                                                                               \
  /* [Python(bridge)] */                                                       \
  TRACE_SUBDOMAIN_BEGIN("bridge")                                              \
  TRACE_EVENT("pysysmon_c_func", 1, PYSYSMON_EVENT_C_FUNC, NULL)               \
  TRACE_SUBDOMAIN_END()                                                        \
                                                                               \
  /* [Python(others)] */                                                       \
  TRACE_SUBDOMAIN_BEGIN("others")                                              \
  TRACE_EVENT("pysysmon_import", 0, PYSYSMON_EVENT_IMPORT, NULL)               \
  TRACE_SUBDOMAIN_END()                                                        \
                                                                               \
  TRACE_DOMAIN_END()

/* --- 2. Registration function (returns pointer to this Python domain) --- */

static inline struct domain_info *register_Python_trace_domain(void) {
  Python_domain_index =
      num_domain; /* assign to global, defined in pysysmon_globals.c */

/* Bind DSL macros to the generic helpers */
#define TRACE_IMPL_DOMAIN_BEGIN(name, mode)                                    \
  do {                                                                         \
    dsl_add_domain((name), (mode));

#define TRACE_IMPL_DOMAIN_END()                                                \
  }                                                                            \
  while (0)

#define TRACE_IMPL_PUNIT(name, low, high, punit_id_func, arg, num_arg)         \
  dsl_add_punit((name), (low), (high), ((int (*)())(punit_id_func)), (arg),    \
                (num_arg));

#define TRACE_IMPL_SUBDOMAIN_BEGIN(name)                                       \
  {                                                                            \
    dsl_add_subdomain((name));

#define TRACE_IMPL_SUBDOMAIN_END() }

#define TRACE_IMPL_EVENT(name, initial_status, native_id, callback_fn)         \
  dsl_add_event((name), (initial_status), (native_id), (void *)(callback_fn));

#define TRACE_IMPL_SETTING(name, default_on)                                   \
  dsl_add_setting((name), (default_on));

  /* Expand the Python definition into actual calls */
  PYTHON_DOMAIN_DEFINITION;

/* Cleanup macro namespace */
#undef TRACE_IMPL_SETTING
#undef TRACE_IMPL_EVENT
#undef TRACE_IMPL_SUBDOMAIN_END
#undef TRACE_IMPL_SUBDOMAIN_BEGIN
#undef TRACE_IMPL_PUNIT
#undef TRACE_IMPL_DOMAIN_END
#undef TRACE_IMPL_DOMAIN_BEGIN

  /* Return pointer to this domain's entry */
  Python_domain_info = &domain_info_table[Python_domain_index];
  /* Starting mode is TRACING (the normal default); the config file and env
   * vars applied by initial_setup_config() override it. There is no STANDBY
   * hold at startup: nothing can be recorded before the launcher registers
   * the sys.monitoring callbacks in activate(). See the Python note in
   * initial_setup_config(). */
  Python_domain_info->starting_mode = PINSIGHT_TRACE_MODE_TRACING;
  Python_trace_config = &domain_trace_config[Python_domain_index];
  return Python_domain_info;
}

#endif /* PYTHON_DOMAIN_H */
