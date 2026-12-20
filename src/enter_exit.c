//
// Created by Yonghong Yan on 3/3/20.
//

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* dl_iterate_phdr */
#endif
#include <pinsight.h>
#include "pinsight_control_thread.h"
#include <link.h>
#include <lttng/ust-fork.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef PINSIGHT_ENERGY
#include "energy.h"
#endif
#include "manifest.h"
#ifdef PINSIGHT_CALLING_CONTEXT
#include "calling_context.h"
#endif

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

/* ---- A fork ----
 *
 * Of the parent's threads the child of a fork has only the one that called
 * fork(); the control thread, the sampler threads and LTTng's own threads are
 * not there. Two things are done at a fork.
 *
 * 1. PInsight is off in the child (pinsight_fork_child), so that the child
 *    runs on its own:
 *   - every domain is OFF, and OFF is final (domain_off_final): the callbacks
 *     of the runtimes return at their first test;
 *   - nothing is sampled, and the sampler's functions do nothing;
 *   - no record of PInsight's own is written (thread table, manifest, the
 *     exit marker);
 *   - the destructor does nothing. Until 2026-12 it joined the control
 *     thread, which the child does not have, and a child that left through
 *     exit() never ended.
 *
 * 2. LTTng is carried over the fork with its own three functions
 *    (<lttng/ust-fork.h>): before the fork LTTng takes its locks and blocks
 *    the signals, after it the parent releases them and the child starts
 *    LTTng anew (its own buffers, its own listener threads). Without this
 *    the child shares the parent's buffers, and LTTng's destructor crashes
 *    in a child that has started threads: it cancels its listener threads,
 *    which the child does not have. These are the functions that LTTng's
 *    liblttng-ust-fork.so calls from its wrapper of fork(); if that library
 *    is loaded PInsight leaves the work to it (done twice, a fork took
 *    300 ms).
 *
 * The cost is paid per fork and by no program that does not fork: about
 * 15 ms, nearly all of it LTTng's. The parent goes on as before. A child
 * that calls exec is a new program and starts PInsight anew. A child that
 * forks again is handled the same way (LTTng runs in it). A child made with
 * clone() directly, or with vfork() or posix_spawn(), runs no handler. */
int pinsight_forked_child = 0;

static int lttng_fork_lib_seen(struct dl_phdr_info *info, size_t size,
                               void *found) {
  (void)size;
  if (info->dlpi_name && strstr(info->dlpi_name, "liblttng-ust-fork.so")) {
    *(int *)found = 1;
    return 1;
  }
  return 0;
}

/* 1: PInsight calls LTTng's fork functions; 0: liblttng-ust-fork.so does.
 * Decided at the first fork: by then every preloaded library is mapped. */
static int pinsight_fork_lttng = -1;
/* the signal mask that lttng_ust_before_fork saves for the two functions
 * after the fork, which run on the same thread */
static __thread sigset_t pinsight_fork_sigset;

static void pinsight_fork_prepare(void) {
  if (pinsight_fork_lttng < 0) {
    int found = 0;
    dl_iterate_phdr(lttng_fork_lib_seen, &found);
    pinsight_fork_lttng = !found;
  }
  if (pinsight_fork_lttng)
    lttng_ust_before_fork(&pinsight_fork_sigset);
}

static void pinsight_fork_parent(void) {
  if (pinsight_fork_lttng)
    lttng_ust_after_fork_parent(&pinsight_fork_sigset);
}

static void pinsight_fork_child(void) {
  pinsight_forked_child = 1;
  for (int d = 0; d < MAX_NUM_DOMAINS; d++) {
    domain_trace_config[d].mode = PINSIGHT_TRACE_MODE_OFF;
    domain_off_final[d] = 1;
    domain_sampling_config[d].interval_us = 0;
  }
  pinsight_control_thread_fork_child();
  if (pinsight_fork_lttng)
    lttng_ust_after_fork_child(&pinsight_fork_sigset);
}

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
#ifdef PINSIGHT_CALLING_CONTEXT
  pinsight_calling_context_init();
#endif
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
  pthread_atfork(pinsight_fork_prepare, pinsight_fork_parent,
                 pinsight_fork_child);
}

void exit_pinsight_func() {
  // printf("exiting pinsight at host: %s by process: %d\n", hostname, pid);
  /* PInsight is off in a forked child: see pinsight_fork_child. */
  if (pinsight_forked_child)
    return;
  /* The thread that calls exit() need not be one that has registered. */
  pinsight_thread_self();
#ifdef PINSIGHT_OPENMP
  /* Let the OpenMP runtime deliver its end-of-run events while the tracepoint
   * providers are still registered (see pinsight_openmp_finalize). */
  pinsight_openmp_finalize();
#endif
#ifdef PINSIGHT_CALLING_CONTEXT
  pinsight_calling_context_fini();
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
