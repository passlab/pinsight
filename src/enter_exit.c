//
// Created by Yonghong Yan on 3/3/20.
//

#include <pinsight.h>
#include "pinsight_control_thread.h"
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef PINSIGHT_ENERGY
#include "energy.h"
#endif
#include "manifest.h"

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "enter_exit_lttng_ust_tracepoint.h"

/* Priority 200 (> LTTng-UST's provider-registration priority of 150) so the
 * enter/exit tracepoints emitted here fire after providers are registered and
 * before they are torn down.  A lower priority drops these events. */
void enter_pinsight_func() __attribute__((constructor(200)));
void exit_pinsight_func() __attribute__((destructor(200)));

#pragma startup enter_pinsight_func 100
#pragma exit exit_pinsight_func 100

unsigned int pid;
char hostname[48];

#ifdef PINSIGHT_OPENMP
extern void pinsight_openmp_finalize(void);
#endif
#ifdef PINSIGHT_CUDA
extern void LTTNG_CUPTI_Init(void);
extern void LTTNG_CUPTI_Fini(void);
#endif
#ifdef PINSIGHT_HIP
extern void LTTNG_ROCTRACER_Init(void);
extern void LTTNG_ROCTRACER_Fini(void);
#endif

#ifdef PINSIGHT_MPI
/* enter_pinsight fires before MPI_Init, so the authoritative PMPI_Comm_rank()
 * capture in pmpi_mpi.c's MPI_Init/MPI_Init_thread wrapper hasn't run yet and
 * mpirank is still at its initial value, -1 (not known) — every rank's
 * enter_pinsight event would otherwise show that regardless of its real
 * rank (verified 2026-07-17 on a real multi-node run). Take a best-effort
 * early guess from the launcher's own pre-MPI_Init rank env var, checking
 * PMI_RANK (generic MPICH-family PMI convention) first, then
 * OMPI_COMM_WORLD_RANK (Open MPI). Left at -1 if neither is set (a program
 * that does not use MPI), and the authoritative PMPI_Comm_rank() call in MPI_Init
 * still runs afterward and overwrites this with the real value regardless,
 * so this is purely a best-effort improvement for the pre-MPI_Init window,
 * never the source of truth once MPI_Init has actually run. */
static void pinsight_early_rank_init(void) {
  const char *v = getenv("PMI_RANK");
  if (!v || !*v) v = getenv("OMPI_COMM_WORLD_RANK");
  if (v && *v) mpirank = atoi(v);
}
#endif

/**
 * This has to be the initial/main thread of the main program and I do not see a
 * situation that this is not true
 */
void enter_pinsight_func() {
  pid = getpid();
  gethostname(hostname, 48);
  // printf("entering pinsight at host: %s by process: %d\n", hostname, pid);
#ifdef PINSIGHT_MPI
  pinsight_early_rank_init();
#endif
  /* Register the main thread before anything writes a record: records read
   * pinsight_thread->tid. After pid and the rank guess are set, because the
   * registration writes the thread's own record, which carries them. */
  pinsight_thread_self();
  /* Parse config first so energy `measure` (and domain node-policies) are known
   * before energy init / the activity pool decide who measures. */
  initial_setup_config();

#ifdef PINSIGHT_ENERGY
  /* Arm energy (backend init + baseline energy_enter, span 0) if [Energy]
   * measure != off; no-op under the default off. Precedes the enter_pinsight
   * app-start marker. */
  pinsight_energy_arm();
#endif
  /* First manifest burst (reason="init", rank best-effort from env) —
   * emitted before the app-start marker so even a trace of a crashing app
   * carries its provenance. */
  pinsight_manifest_init();
  pinsight_manifest_emit("init");
  lttng_ust_tracepoint(pinsight_enter_exit_lttng_ust, enter_pinsight);

#ifdef PINSIGHT_CUDA
  LTTNG_CUPTI_Init();
#endif
#ifdef PINSIGHT_HIP
  LTTNG_ROCTRACER_Init();
#endif

  /* Start the control thread after all domain callbacks are registered so
   * the control thread never races with the initial enable calls. */
  pinsight_control_thread_start();
  pinsight_install_signal_handler();
#ifdef PINSIGHT_BACKTRACE
#endif
}

void exit_pinsight_func() {
  // printf("exiting pinsight at host: %s by process: %d\n", hostname, pid);
  /* The thread that calls exit() need not be one that has registered. */
  pinsight_thread_self();
#ifdef PINSIGHT_OPENMP
  /* Let the OpenMP runtime deliver its end-of-run events while the tracepoint
   * providers are still registered (see pinsight_openmp_finalize). */
  pinsight_openmp_finalize();
#endif
  /* Final manifest burst precedes the app-end marker (mirrors init order). */
  pinsight_manifest_emit("fini");
  lttng_ust_tracepoint(pinsight_enter_exit_lttng_ust, exit_pinsight);
#ifdef PINSIGHT_CUDA
  LTTNG_CUPTI_Fini();
#endif
#ifdef PINSIGHT_HIP
  LTTNG_ROCTRACER_Fini();
#endif
  /* Stop the control thread after domain finalization. The control thread emits
   * the closing energy_exit snapshot as it shuts down (inside this stop call) —
   * it must run on a live thread, not this destructor, because AMD-SMI is unsafe
   * to read on the main thread during DSO teardown. See pinsight_control_thread.c. */
  pinsight_control_thread_stop();
}
