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

/* The Python number of the calling thread, for the punit system
 * ([...] : Python.thread(N)); -1 for a thread Python has not used. The
 * number is CPython's id of the thread's state (PyThreadState_GetID, 1 for
 * the main thread), stored by the Python domain when it binds the thread
 * (pysysmon_callback.c). This file is part of libpinsight.so, which cannot
 * call into Python: it only reads the number from the thread's object. */
int pysysmon_get_thread_id(void) {
  pinsight_thread_t *t = pinsight_thread_self();
  return (int)t->domain[Python_domain_index].local_id;
}
