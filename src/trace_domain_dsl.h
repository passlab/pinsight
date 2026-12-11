
/* trace_domain_dsl.h */
#ifndef TRACE_DOMAIN_DSL_H
#define TRACE_DOMAIN_DSL_H

/*
 * Generic tracing domain DSL.
 *
 * Domain definition headers (e.g., openmp_domain.h, mpi_domain.h) may use:
 *
 *   TRACE_DOMAIN_BEGIN(domain_display_name)
 *   TRACE_DOMAIN_END()
 *
 *   TRACE_PUNIT(name_string, low, high, punit_id_fun, arg)
 *
 *   TRACE_SUBDOMAIN_BEGIN(subdomain_name_string)
 *   TRACE_SUBDOMAIN_END()
 *
 *   TRACE_EVENT(native_id, event_name_string, initial_status)
 *
 * where:
 *   - domain_display_name: const char * ("OpenMP", "MPI", ...)
 *   - name_string, subdomain_name_string, event_name_string: const char *
 *   - native_id: int  (your native event ID)
 *   - initial_status: 0 or 1
 *
 * These expand into TRACE_IMPL_* macros that must be defined by the
 * including translation unit (usually inside a register_* function).
 */

/* Event-ID mode */
#define TRACE_EVENT_ID_INTERNAL 0
#define TRACE_EVENT_ID_NATIVE 1

#define PUNIT_ID_FUNC_0_ARG 0
#define PUNIT_ID_FUNC_1_ARG 1

#define TRACE_DOMAIN_BEGIN(display_name, event_id_mode)                        \
  TRACE_IMPL_DOMAIN_BEGIN(display_name, event_id_mode)

#define TRACE_DOMAIN_END() TRACE_IMPL_DOMAIN_END()

/*
 * A punit and its getter (punit_id_func). A punit constraint of a config
 * section is checked by calling the getter on the thread that runs the
 * region and testing the value against the configured set
 * (domain_punit_set_match). A section may name a punit of another domain
 * than the region's own, so a getter is called on any thread, also on one
 * its domain has never used. The rule for a getter:
 *
 *   It returns the punit's number for the calling thread, low..high. On a
 *   thread for which the punit has no number it returns -1 (which matches
 *   no set), and it has no side effect on the thread or on the runtime.
 *
 * A function of a runtime (omp_get_thread_num, cudaGetDevice, ...) answers
 * for a thread the runtime knows; called on another thread it returns a
 * valid-looking number or makes the thread known to the runtime. So a getter
 * asks PInsight first whether the domain has used the thread
 * (pinsight_thread_is_bound) and calls the runtime only then. A number that
 * holds for the whole process (MPI.rank) is returned on every thread.
 */
#define TRACE_PUNIT(name, low, high, punit_id_func)                            \
  TRACE_IMPL_PUNIT(name, low, high, punit_id_func, NULL, PUNIT_ID_FUNC_0_ARG)

#define TRACE_PUNIT1(name, low, high, punit_id_func, arg)                      \
  TRACE_IMPL_PUNIT(name, low, high, punit_id_func, arg, PUNIT_ID_FUNC_1_ARG)

#define TRACE_SUBDOMAIN_BEGIN(name) TRACE_IMPL_SUBDOMAIN_BEGIN(name)

#define TRACE_SUBDOMAIN_END() TRACE_IMPL_SUBDOMAIN_END()

#define TRACE_EVENT(name, initial_status, native_id, callback_fn)              \
  TRACE_IMPL_EVENT(name, initial_status, native_id, callback_fn)

/* Declare a node-policy key for the domain (e.g. "device_activity"). The value
 * is set in [Domain.default]; default_policy is a pinsight_nodepolicy_t. */
#define TRACE_NODEPOLICY(name, default_policy)                                  \
  TRACE_IMPL_NODEPOLICY(name, default_policy)

/* Declare an on/off setting of the domain (e.g. Python "trace_during_import").
 * A setting changes how the domain traces; it is not an event and writes no
 * record of its own. It is set in [Domain.tracing] only (in a Lexgion section
 * the key is unrecognized), [RESET Domain.tracing] restores default_on, and
 * the runtime value is bit <declaration order> of
 * domain_trace_config_t.settings. */
#define TRACE_SETTING(name, default_on) TRACE_IMPL_SETTING(name, default_on)

#endif /* TRACE_DOMAIN_DSL_H */
