/*
 * pysysmon_globals.c
 *
 * Domain globals and thread-ID assignment for the Python tracing domain.
 * Compiled into libpinsight.so so they are available when the constructor
 * calls register_Python_trace_domain() — before _pinsight_python.so is
 * imported by Python.
 *
 * pysysmon_callback.c (the Python C extension) calls pysysmon_get_thread_id()
 * via the libpinsight.so symbol, keeping the Python C API out of this file.
 */

#include "pinsight.h" /* the thread registry */
#include "trace_config.h"

/* Domain registration globals — declared extern in trace_domain_Python.h */
int Python_domain_index;
domain_info_t *Python_domain_info;
domain_trace_config_t *Python_trace_config;

/* Sequential ID used by the punit system for config filtering, 0-based within
 * the Python domain (analogous to omp_get_thread_num()). It is the Python
 * domain's number for the thread in the thread registry: the local_id of the
 * Python slot of the thread's object. No thread-local variable. */
_Atomic int pysysmon_thread_counter = 0;

/* Mode/event-switch changes -> sys.monitoring event mask.
 * libpinsight.so cannot call into Python, so the extension registers a hook
 * (set in activate(), cleared in deactivate()). The control thread calls
 * pinsight_control_python_apply_mode() after every config reload and window
 * action, like the CUDA/HIP apply_mode functions. */
void (*volatile pysysmon_apply_mode_hook)(void) = NULL;

void pinsight_control_python_apply_mode(void) {
  void (*hook)(void) = pysysmon_apply_mode_hook;
  if (hook)
    hook();
}

int pysysmon_get_thread_id(void) {
  pinsight_thread_t *t = pinsight_thread_self();
  long id = t->domain[Python_domain_index].local_id;
  if (__builtin_expect(id < 0, 0)) {
    /* the thread's first request: take the next number. A thread that the
     * Python domain bound without a number (when it made the thread's
     * Python state) gets the number set; both write the thread record. */
    id = __atomic_fetch_add(&pysysmon_thread_counter, 1, __ATOMIC_RELAXED);
    if (!pinsight_thread_bind(t, Python_domain_index, id))
      pinsight_thread_set_local_id(t, Python_domain_index, id);
  }
  return (int)id;
}
