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
 *   3. PInsight's events are not one-to-one with sys.monitoring's:
 *      pysysmon_c_start is "a CALL whose callable is a C function", and
 *      pysysmon_import has no sys.monitoring event at all.
 * Consequently the native_id stored in the event table for a Python event
 * equals the PInsight event ID and has no meaning to CPython. The mapping to
 * sys.monitoring events is done by the launcher (pinsight.py), by name.
 */
#define PYSYSMON_EVENT_PY_START  0 /* PY_START callback: Python function entry */
#define PYSYSMON_EVENT_PY_RETURN 1 /* PY_RETURN callback: Python function exit */
#define PYSYSMON_EVENT_C_START   2 /* CALL callback, C callable: C call begin */
#define PYSYSMON_EVENT_C_RETURN  3 /* C_RETURN callback: C call end */
#define PYSYSMON_EVENT_IMPORT    4 /* reserved for module import; no callback */

/* --- 1. DSL BLOCK: Python domain definition (data only) ---
 *
 * Events (IDs are the PYSYSMON_EVENT_* macros above):
 *   pysysmon_py_start   — PY_START callback        (on by default)
 *   pysysmon_py_return  — PY_RETURN callback        (on by default)
 *   pysysmon_c_start    — CALL callback (C ext)     (on by default)
 *   pysysmon_c_return   — C_RETURN callback (C ext) (on by default)
 *   pysysmon_import     — reserved for future use   (off by default)
 *
 * Punits:
 *   thread(0-255)  — sequential Python thread ID via pysysmon_get_thread_id()
 *
 * Subdomains:
 *   function — Python function entry/exit
 *   bridge   — C extension call/return
 *   others   — reserved events
 */

#define PYTHON_DOMAIN_DEFINITION                                               \
  TRACE_DOMAIN_BEGIN("Python", TRACE_EVENT_ID_NATIVE)                          \
                                                                               \
  /* [Python.thread(0-255)] */                                                 \
  TRACE_PUNIT("thread", 0, 255, pysysmon_get_thread_id)                        \
                                                                               \
  /* [Python(function)] */                                                     \
  TRACE_SUBDOMAIN_BEGIN("function")                                            \
  TRACE_EVENT("pysysmon_py_start",  1, PYSYSMON_EVENT_PY_START,  NULL)         \
  TRACE_EVENT("pysysmon_py_return", 1, PYSYSMON_EVENT_PY_RETURN, NULL)         \
  TRACE_SUBDOMAIN_END()                                                        \
                                                                               \
  /* [Python(bridge)] */                                                       \
  TRACE_SUBDOMAIN_BEGIN("bridge")                                              \
  TRACE_EVENT("pysysmon_c_start",  1, PYSYSMON_EVENT_C_START,  NULL)           \
  TRACE_EVENT("pysysmon_c_return", 1, PYSYSMON_EVENT_C_RETURN, NULL)           \
  TRACE_SUBDOMAIN_END()                                                        \
                                                                               \
  /* [Python(others)] */                                                       \
  TRACE_SUBDOMAIN_BEGIN("others")                                              \
  TRACE_EVENT("pysysmon_import",   0, PYSYSMON_EVENT_IMPORT, NULL)             \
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

  /* Expand the Python definition into actual calls */
  PYTHON_DOMAIN_DEFINITION;

/* Cleanup macro namespace */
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
   * the sys.monitoring callbacks in activate(). See the import-noise note in
   * initial_setup_config(). */
  Python_domain_info->starting_mode = PINSIGHT_TRACE_MODE_TRACING;
  Python_trace_config = &domain_trace_config[Python_domain_index];
  return Python_domain_info;
}

#endif /* PYTHON_DOMAIN_H */
