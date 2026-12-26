/**
 *
 * Copyright (c) Yonghong Yan (yanyh15@ github or gamil) and PASSLab
 * (http://passlab.github.io/). All rights reserved.
 *
 * This file is subject to the terms and conditions defined in
 * file 'LICENSE.txt', which is part of this source code package.
 *
 * MPI APIs with PMPI and LTTng UST tracepoint inserted.
 *
 */
#include "manifest.h"
#include "pinsight.h"
#ifdef PINSIGHT_CALLING_CONTEXT
#include "calling_context.h"
#endif
#include "pinsight_control_thread.h"
#include "trace_config.h"
#include "trace_domain_MPI.h"
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifndef _EXTERN_C_
#ifdef __cplusplus
#define _EXTERN_C_ extern "C"
#else /* __cplusplus */
#define _EXTERN_C_
#endif /* __cplusplus */
#endif /* _EXTERN_C_ */

int mpirank = -1; /* -1 until it is known: a guess from the launcher's
                   * environment at startup (enter_exit.c), the rank in
                   * MPI_COMM_WORLD after MPI_Init */
int MPI_domain_index;
domain_info_t *MPI_domain_info;
domain_trace_config_t *MPI_trace_config;

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "pmpi_lttng_ust_tracepoint.h"

/**
 * The idea to add an MPI method to the tracing framework of LTTng is via PMPI
 * interface. Each an MPI method is implemented using the corresponding PMPI
 * method. In general, before and after the PMPI call, we use LTTng-UST
 * tracepoint to record the MPI call. Each MPI call record contains myrank (the
 * MPI rank), codeptr (the address in the user code of the MPI call), and MPI
 * method-specific fields. To facilitate runtime bookkeeping and to optimize
 * tracing frequency, an MPI call and its address location (lexgion) are kept
 * track in the runtime system so tracing can be turned on and off based on
 * user-provided tracing rate (check README.md file).
 *
 * The implemention (in this file pmpi_mpi.c and pmpi_lttng_tracepoint.h file)
 * uses two preprocesing macros (PMPI_CALL_PROLOGUE and PMPI_CALL_EPILOGUE), and
 * LTTng TRACEPOINT_EVENT definitions are also macro based. Those macros are
 * refactored nicely in such a way that using them is pretty straightforward by
 * following the examples. Their implementations are however complicated to
 * understand, But I hope most of those who will develop based on these files do
 * not need to know that.
 *
 * To add an MPI method, e.g. MPI_Foo, to the tracing framework:
 * 1. Add to the MPI_LEXGION_type_t enum an entry named MPI_Foo_LEXGION, must be
 * exactly this name because of the way it is used in the PMPI_CALL_PROLOGUE and
 * PMPI_CALL_EPILOGUE macro
 * 2. Define LTTng-UST TRACEPOINT_EVENTs in pmpi_lttng_tracepoint.h file for the
 * MPI_Foo, using LTTng-UST TRACEPOINT_EVENT-related macro. The two events
 * should be named as MPI_Foo_begin and MPI_Foo_end, representing the event
 * before the MPI_Foo call and after the call. In the definition, the tracepoint
 * call arguments (TP_ARGS), and the event record fields (TP_FIELDS) should be
 * selected and defined based on the parameters of the MPI_Foo call itself.
 * First, decide what fields are needed to be recorded in a trace record, and
 * then decide what arguments are needed to pass to the trace recording. To work
 * with the PMPI_CALL_PROLOGUE and PMPI_CALL_EPILOGUE macro, the first TP_ARGS
 * argument MUST be CODEPTR_ARG (codeptr), and the first TP_FIELDS field MUST be
 * COMMON_TP_FIELDS_PMPI (includes mpirank and codeptr). The use of
 * TRACEPOINT_EVENT_INSTANCE for defining MPI_Foo_end TRACEPOINT_EVENT is
 * optional. It is used with the definition of TRACEPOINT_EVENT_CLASS that is
 * created for most the MPI_*_end events (the end events for most MPI methods).
 *    Because most MPI_*_end events only need to record COMMON_TP_FIELDS_PMPI
 * and a return value of the corresponding PMPI call, we can use LTTng-UST
 * TRACEPOINT_EVENT_CLASS feature to define a single event for all those records
 * that have the same fields. After this step, it is important to note the
 * TP_ARGS definition of those arguments that will be passed to the tracepoint
 * call via PMPI_CALL_PROLOGUE
 *
 * 3. In this file, create the MPI_Foo implementation using the corresponding
 * PMPI_Foo function, and then add calls to PMPI_CALL_PROLOGUE and
 * PMPI_CALL_EPILOGUE macros before and after the PMPI_Foo call. The arguments
 * passed to the two macros calls should match the parameters of the TP_ARGS
 * arguments (not including CODEPTR_ARG) of the TRACEPOINT_EVENT definition for
 * MPI_Foo_begin and MPI_Foo_end.
 *
 * By following the above steps, it should be straightforward to add an MPI
 * method to the tracing framework.
 */

/**
 * enum to define code for each MPI methods, used as one of the key of lexgion
 * directory maintained by the runtime.
 *
 * Values MUST equal the native_id of the same event in trace_domain_MPI.h:
 * the MPI domain registers with TRACE_EVENT_ID_NATIVE, so this value is used
 * directly as the event_table index (name resolution) and as the bit index in
 * per-event enable masks (lexgion_trace_decision_domain_event). Events
 * declared in the DSL without a wrapper (e.g. MPI_Test, native_id 10) still
 * occupy their id — hence the explicit values.
 */
typedef enum MPI_LEXGION_type {
  MPI_Init_LEXGION = 0,
  MPI_Init_thread_LEXGION = 1,
  MPI_Finalize_LEXGION = 2,
  MPI_Send_LEXGION = 3,
  MPI_Recv_LEXGION = 4,
  MPI_Sendrecv_LEXGION = 5,
  MPI_Isend_LEXGION = 6,
  MPI_Irecv_LEXGION = 7,
  MPI_Wait_LEXGION = 8,
  MPI_Waitall_LEXGION = 9,
  /* 10 = MPI_Test, declared in the DSL but no wrapper yet */
  MPI_Bcast_LEXGION = 11,
  MPI_Barrier_LEXGION = 12,
  MPI_Reduce_LEXGION = 13,
  MPI_Allreduce_LEXGION = 14,
  MPI_Scatter_LEXGION = 15,
  MPI_Gather_LEXGION = 16,
  MPI_Allgather_LEXGION = 17,
  MPI_Alltoall_LEXGION = 18,
  /* 19-37 = others/oneside/io events, no wrappers yet */
  MPI_Gatherv_LEXGION = 38,
  MPI_Scatterv_LEXGION = 39,
  MPI_Allgatherv_LEXGION = 40,
  MPI_Alltoallv_LEXGION = 41,
  MPI_Alltoallw_LEXGION = 42,
  MPI_Reduce_scatter_LEXGION = 43,
  MPI_Reduce_scatter_block_LEXGION = 44,
  MPI_Scan_LEXGION = 45,
  MPI_Exscan_LEXGION = 46,
} MPI_LEXGION_type_t;

/* The getter of the MPI.rank punit (the rule is at TRACE_PUNIT in
 * trace_domain_dsl.h): the rank of the process, the same on every thread.
 * It is the value the records carry: -1 until it is known (the launcher's
 * value from the environment at start, the real one from MPI_Init), and -1
 * matches no set. No MPI call is made: MPI_Comm_rank aborts a program that
 * has not called MPI_Init yet, or never does. */
int MPI_get_rank(void) { return mpirank; }

/**
 * This two macros are complicatedly refactored so we can have the code for
 * MPI_* implemented cleanly. The two macros must be used together for each MPI
 * function. The first argument of the macro is the MPI function name, and the
 * rest arguments are basically the parameters of the MPI call. Those arguments
 * will be passed to lttng tracepoint call and recorded.
 *
 * Those parameters needs to coordinated with the lttng MPI tracepoint
 * definition in pmpi_lttng_tracepoint.h
 *
 * codeptr that is used by all MPI tracepoints are handled implicitly in this
 * macro. mpirank that is recorded in a trace record is passed to tracepoint
 * fields from a global variable.
 */
/* ================================================================
 * PMPI_CALL_PROLOGUE / PMPI_CALL_EPILOGUE
 *
 * Pattern mirrors the OMPT and CUDA callback designs:
 *   1. Domain killswitch: if MPI domain is OFF, skip lexgion and tracepoint
 *      entirely (lgp stays NULL; epilogue guards on lgp).
 *   2. Rate control: lexgion_trace_decision_domain_event decides whether
 *      to fire the tracepoint for this invocation.
 *
 * Configuration reloading and mode switching are handled by the dedicated
 * control thread (pinsight_control_thread.c). Mode flags are volatile —
 * reads here see the latest value written by the control thread.
 * ================================================================ */
/* THE CALLING CONTEXT OF AN MPI RECORD (the field calling_context)
 * The begin record of a call walks the stack, if the configuration has
 * calling_context on for the call site (lexgion_trace_config_t
 * .calling_context_on) and a session records the event; the end record
 * carries the same node. The wrapper is PInsight's own frame and is left out
 * by the walk, so the path ends in the function that makes the MPI call, at
 * the call (for a Fortran program: in the MPI library's Fortran binding that
 * calls this wrapper). The id goes to the record through the thread's
 * object: the events have no argument left. */
#ifdef PINSIGHT_CALLING_CONTEXT
static inline unsigned int mpi_calling_context(pinsight_thread_t *t,
                                               const lexgion_t *lgp,
                                               uintptr_t cfa, uintptr_t ip) {
  const lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc == NULL || !((tc->calling_context_on >> MPI_domain_index) & 1))
    return 0;
  return pinsight_calling_context_at(t, cfa, ip, NULL, 0, NULL);
}
/* Expanded in the wrapper itself: the wrapper's own frame address and return
 * address are what the unwinder reports for the frame that makes the MPI
 * call, so a call made again from the same place needs no walk. */
#define MPI_CC(event, t, lgp)                                                  \
  (lttng_ust_tracepoint_enabled(pmpi_pinsight_lttng_ust, event)                \
       ? mpi_calling_context(t, lgp, (uintptr_t)__builtin_dwarf_cfa(),         \
                             (uintptr_t)__builtin_return_address(0))           \
       : 0u)
#define MPI_CC_SET(t, cc) ((t)->calling_context_id = (cc))
#else
#define MPI_CC(event, t, lgp) 0u
#define MPI_CC_SET(t, cc) ((void)0)
#endif

#define PMPI_CALL_PROLOGUE(MPI_FUNC, ...)                                      \
  pinsight_check_pause(); /* cooperative pause for introspection */            \
  /* the calling context of the call's two records */                          \
  unsigned int _cc = 0;                                                        \
  (void)_cc;                                                                   \
  /* OFF/STANDBY killswitch: lgp = NULL signals epilogue to skip entirely */   \
  lexgion_t *lgp = NULL;                                                       \
  /* the calling thread's object (registers the thread on its first call);     \
   * set whenever lgp is */                                                    \
  pinsight_thread_t *_pt = NULL;                                               \
  /* the address the MPI call returns to: the call site. A local of the        \
   * wrapper, passed to the records with _pt */                                \
  const void *mpi_codeptr = NULL;                                              \
  if (DOMAIN_TRACE_ACTIVE(domain_trace_config[MPI_domain_index].mode)) {       \
    _pt = pinsight_thread_self();                                              \
    /* MPI uses the thread: its thread record names MPI from the first call */ \
    pinsight_thread_bind(_pt, MPI_domain_index, -1);                           \
    mpi_codeptr = __builtin_return_address(0);                                 \
    lexgion_record_t *_record =                                                \
        lexgion_begin(_pt, MPI_domain_index, MPI_FUNC##_LEXGION, mpi_codeptr); \
    /* NULL on lexgion-table overflow: lgp stays NULL, epilogue skips */       \
    lgp = _record ? _record->lgp : NULL;                                       \
    /* Name resolution for named lexgion config matching. Runs once per        \
     * unique call site per window. MPI event names are static strings         \
     * in domain_info_table — zero allocation. */                            \
    if (lgp && lgp->name_resolved_gen != config_change_counter) {              \
      lgp->name =                                                              \
          domain_info_table[MPI_domain_index].event_table[lgp->type].name;     \
      lgp->filename_hint = NULL;                                               \
      lgp->name_resolved_gen = config_change_counter;                          \
      lgp->config_change_counter = (unsigned int)-1;                           \
    }                                                                          \
    /* Rate decision and LTTng only in TRACING mode */                         \
    if (lgp && PINSIGHT_SHOULD_TRACE(MPI_domain_index) &&                      \
        lexgion_trace_decision_domain_event(lgp, MPI_domain_index,             \
                                            MPI_FUNC##_LEXGION)) {             \
      _record->trace_bit = 1; /* the end reads it from this instance */        \
      lexgion_trace_commit(lgp);                                               \
      _cc = MPI_CC(MPI_FUNC##_begin, _pt, lgp);                                \
      MPI_CC_SET(_pt, _cc);                                                    \
      lttng_ust_tracepoint(pmpi_pinsight_lttng_ust, MPI_FUNC##_begin, _pt,     \
                           mpi_codeptr, __VA_ARGS__);                          \
    }                                                                          \
  }

#define PMPI_CALL_EPILOGUE(MPI_FUNC, ...)                                      \
  if (lgp) {                                                                   \
    unsigned int _traced = 0;                                                  \
    lexgion_end_match_bit(_pt, mpi_codeptr, NULL, &_traced);                   \
    lgp->end_codeptr_ra = mpi_codeptr;                                         \
    /* the end obeys the begin: an end record if and only if the begin record  \
     * was written, whatever the mode is now */                                \
    if (_traced) {                                                             \
      MPI_CC_SET(_pt, _cc);                                                    \
      lttng_ust_tracepoint(pmpi_pinsight_lttng_ust, MPI_FUNC##_end, _pt,       \
                           mpi_codeptr, __VA_ARGS__);                          \
      lexgion_post_trace_update(lgp);                                          \
    }                                                                          \
  }

_EXTERN_C_ int PMPI_Init_thread(int *argc, char ***argv, int required,
                                int *provided);

/* Publish node-local rank + ranks/node for the node-policy machinery
 * (leader election step 3, rotate_per_node N). Authoritative and
 * launcher-agnostic; runs once right after MPI init. Uses PMPI_* directly so
 * no PInsight wrappers fire. Failure leaves the globals at -1 (callers fall
 * back to env / degrade to leader). */
extern void pinsight_control_thread_wakeup(int reason);

static void pinsight_mpi_publish_node_info(void) {
  /* Diagnostic gate (2026-07-26 ghost-mode discriminator): PINSIGHT_NO_MPI_NODE_INFO=1
   * skips the split_type publish entirely — same binary, runtime-selected. The
   * split's early comm alloc/free is the prime suspect for perturbing glibc
   * adaptive malloc state (see code-memory OPEN ANOMALY). Leader election still
   * works via the launcher env chain; rotate degrades to leader. */
  const char *skip = getenv("PINSIGHT_NO_MPI_NODE_INFO");
  if (skip && *skip && *skip != '0')
    return;
  MPI_Comm node_comm;
  if (PMPI_Comm_split_type(MPI_COMM_WORLD, MPI_COMM_TYPE_SHARED, 0,
                           MPI_INFO_NULL, &node_comm) == MPI_SUCCESS) {
    PMPI_Comm_rank(node_comm, &pinsight_mpi_local_rank);
    PMPI_Comm_size(node_comm, &pinsight_mpi_ranks_per_node);
    PMPI_Comm_free(&node_comm);
    /* Node topology just became known: poke the control thread (benign wake,
     * reason 0) so a rotate_per_node policy that degraded to leader at the
     * constructor (topology unknown pre-MPI_Init) re-evaluates and starts its
     * rotation boundary wakes (Phase 2 §6.9.5). Without this the loop stays
     * blocked in sem_wait and rotation never engages. */
    pinsight_control_thread_wakeup(0);
  }
}

/* WS1 §2.5 (Step 2): unify the provisional per-process run_id — rank 0's
 * value becomes the experiment-wide one via a 64-byte bcast inside the
 * already-collective Init — then re-emit the manifest so every rank's
 * "mpi_init" burst carries the unified run_id AND the authoritative
 * mpirank. When the launcher exported PINSIGHT_RUN_ID, all ranks already
 * agree and the bcast is a no-op by value. Latest-wins-per-key consumers
 * see the provisional->unified transition as a normal update. */
static void pinsight_manifest_mpi_unify(void) {
  char rid[64];
  snprintf(rid, sizeof(rid), "%s", pinsight_manifest_get_run_id());
  PMPI_Bcast(rid, (int)sizeof(rid), MPI_CHAR, 0, MPI_COMM_WORLD);
  rid[sizeof(rid) - 1] = '\0';
  pinsight_manifest_set_run_id(rid);
  pinsight_manifest_emit("mpi_init");
}

/* ================== C Wrappers for MPI_Init ================== */
_EXTERN_C_ int MPI_Init_thread(int *argc, char ***argv, int required,
                               int *provided) {
  PMPI_CALL_PROLOGUE(MPI_Init_thread, required);

  int return_val = PMPI_Init_thread(argc, argv, required, provided);
  PMPI_Comm_rank(MPI_COMM_WORLD, &mpirank);
  pinsight_mpi_publish_node_info();
  pinsight_manifest_mpi_unify();
  // printf("process %d rank: %d\n", pid, mpirank);

  PMPI_CALL_EPILOGUE(MPI_Init_thread, *provided, return_val);

  return return_val;
}

/* ================== C Wrappers for MPI_Init ================== */
_EXTERN_C_ int PMPI_Init(int *argc, char ***argv);
_EXTERN_C_ int MPI_Init(int *argc, char ***argv) {
  PMPI_CALL_PROLOGUE(MPI_Init, 0);
  int return_val = PMPI_Init(argc, argv);
  PMPI_Comm_rank(MPI_COMM_WORLD, &mpirank);
  pinsight_mpi_publish_node_info();
  pinsight_manifest_mpi_unify();
  PMPI_CALL_EPILOGUE(MPI_Init, return_val);

  // printf("process %d rank: %d\n", pid, mpirank);
  return return_val;
}

/* ================== C Wrappers for MPI_Finalize ================== */
_EXTERN_C_ int PMPI_Finalize();
_EXTERN_C_ int MPI_Finalize() {
  PMPI_CALL_PROLOGUE(MPI_Finalize, 0);
  int return_val = PMPI_Finalize();
  PMPI_CALL_EPILOGUE(MPI_Finalize, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Send ================== */
_EXTERN_C_ int PMPI_Send(const void *buf, int count, MPI_Datatype datatype,
                         int dest, int tag, MPI_Comm comm);
_EXTERN_C_ int MPI_Send(const void *buf, int count, MPI_Datatype datatype,
                        int dest, int tag, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Send, buf, count, dest, tag);
  int return_val = PMPI_Send(buf, count, datatype, dest, tag, comm);
  PMPI_CALL_EPILOGUE(MPI_Send, return_val);

  return return_val;
}

/* ================== C Wrappers for MPI_Recv ================== */
_EXTERN_C_ int PMPI_Recv(void *buf, int count, MPI_Datatype datatype,
                         int source, int tag, MPI_Comm comm,
                         MPI_Status *status);
_EXTERN_C_ int MPI_Recv(void *buf, int count, MPI_Datatype datatype, int source,
                        int tag, MPI_Comm comm, MPI_Status *status) {
  PMPI_CALL_PROLOGUE(MPI_Recv, buf, count, source, tag);
  int return_val = PMPI_Recv(buf, count, datatype, source, tag, comm, status);
  PMPI_CALL_EPILOGUE(MPI_Recv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Barrier ================== */
_EXTERN_C_ int PMPI_Barrier(MPI_Comm comm);
_EXTERN_C_ int MPI_Barrier(MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Barrier, 0);
  int return_val = PMPI_Barrier(comm);
  PMPI_CALL_EPILOGUE(MPI_Barrier, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Reduce ================== */
_EXTERN_C_ int PMPI_Reduce(const void *sendbuf, void *recvbuf, int count,
                           MPI_Datatype datatype, MPI_Op op, int root,
                           MPI_Comm comm);
_EXTERN_C_ int MPI_Reduce(const void *sendbuf, void *recvbuf, int count,
                          MPI_Datatype datatype, MPI_Op op, int root,
                          MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Reduce, sendbuf, recvbuf, count, root, (void *)op);
  int return_val =
      PMPI_Reduce(sendbuf, recvbuf, count, datatype, op, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Reduce, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Allreduce ================== */
_EXTERN_C_ int PMPI_Allreduce(const void *sendbuf, void *recvbuf, int count,
                              MPI_Datatype datatype, MPI_Op op, MPI_Comm comm);
_EXTERN_C_ int MPI_Allreduce(const void *sendbuf, void *recvbuf, int count,
                             MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Allreduce, sendbuf, recvbuf, count, (void *)op);
  int return_val = PMPI_Allreduce(sendbuf, recvbuf, count, datatype, op, comm);
  PMPI_CALL_EPILOGUE(MPI_Allreduce, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Bcast ================== */
_EXTERN_C_ int PMPI_Bcast(void *buffer, int count, MPI_Datatype datatype,
                          int root, MPI_Comm comm);
_EXTERN_C_ int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype,
                         int root, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Bcast, buffer, count, root);
  int return_val = PMPI_Bcast(buffer, count, datatype, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Bcast, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Sendrecv ================== */
_EXTERN_C_ int PMPI_Sendrecv(const void *sendbuf, int sendcount,
                             MPI_Datatype sendtype, int dest, int sendtag,
                             void *recvbuf, int recvcount,
                             MPI_Datatype recvtype, int source, int recvtag,
                             MPI_Comm comm, MPI_Status *status);
_EXTERN_C_ int MPI_Sendrecv(const void *sendbuf, int sendcount,
                            MPI_Datatype sendtype, int dest, int sendtag,
                            void *recvbuf, int recvcount, MPI_Datatype recvtype,
                            int source, int recvtag, MPI_Comm comm,
                            MPI_Status *status) {
  PMPI_CALL_PROLOGUE(MPI_Sendrecv, sendbuf, sendcount, dest, sendtag, recvbuf,
                     recvcount, source, recvtag);
  int return_val =
      PMPI_Sendrecv(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf,
                    recvcount, recvtype, source, recvtag, comm, status);
  PMPI_CALL_EPILOGUE(MPI_Sendrecv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Isend ================== */
_EXTERN_C_ int PMPI_Isend(const void *buf, int count, MPI_Datatype datatype,
                          int dest, int tag, MPI_Comm comm,
                          MPI_Request *request);
_EXTERN_C_ int MPI_Isend(const void *buf, int count, MPI_Datatype datatype,
                         int dest, int tag, MPI_Comm comm,
                         MPI_Request *request) {
  PMPI_CALL_PROLOGUE(MPI_Isend, buf, count, dest, tag);
  int return_val = PMPI_Isend(buf, count, datatype, dest, tag, comm, request);
  PMPI_CALL_EPILOGUE(MPI_Isend, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Irecv ================== */
_EXTERN_C_ int PMPI_Irecv(void *buf, int count, MPI_Datatype datatype,
                          int source, int tag, MPI_Comm comm,
                          MPI_Request *request);
_EXTERN_C_ int MPI_Irecv(void *buf, int count, MPI_Datatype datatype,
                         int source, int tag, MPI_Comm comm,
                         MPI_Request *request) {
  PMPI_CALL_PROLOGUE(MPI_Irecv, buf, count, source, tag);
  int return_val = PMPI_Irecv(buf, count, datatype, source, tag, comm, request);
  PMPI_CALL_EPILOGUE(MPI_Irecv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Wait ================== */
_EXTERN_C_ int PMPI_Wait(MPI_Request *request, MPI_Status *status);
_EXTERN_C_ int MPI_Wait(MPI_Request *request, MPI_Status *status) {
  PMPI_CALL_PROLOGUE(MPI_Wait, 0);
  int return_val = PMPI_Wait(request, status);
  PMPI_CALL_EPILOGUE(MPI_Wait, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Waitall ================== */
_EXTERN_C_ int PMPI_Waitall(int count, MPI_Request array_of_requests[],
                            MPI_Status array_of_statuses[]);
_EXTERN_C_ int MPI_Waitall(int count, MPI_Request array_of_requests[],
                           MPI_Status array_of_statuses[]) {
  PMPI_CALL_PROLOGUE(MPI_Waitall, count);
  int return_val = PMPI_Waitall(count, array_of_requests, array_of_statuses);
  PMPI_CALL_EPILOGUE(MPI_Waitall, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Scatter ================== */
_EXTERN_C_ int PMPI_Scatter(const void *sendbuf, int sendcount,
                            MPI_Datatype sendtype, void *recvbuf, int recvcount,
                            MPI_Datatype recvtype, int root, MPI_Comm comm);
_EXTERN_C_ int MPI_Scatter(const void *sendbuf, int sendcount,
                           MPI_Datatype sendtype, void *recvbuf, int recvcount,
                           MPI_Datatype recvtype, int root, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Scatter, sendbuf, sendcount, recvbuf, recvcount, root);
  int return_val = PMPI_Scatter(sendbuf, sendcount, sendtype, recvbuf,
                                recvcount, recvtype, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Scatter, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Gather ================== */
_EXTERN_C_ int PMPI_Gather(const void *sendbuf, int sendcount,
                           MPI_Datatype sendtype, void *recvbuf, int recvcount,
                           MPI_Datatype recvtype, int root, MPI_Comm comm);
_EXTERN_C_ int MPI_Gather(const void *sendbuf, int sendcount,
                          MPI_Datatype sendtype, void *recvbuf, int recvcount,
                          MPI_Datatype recvtype, int root, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Gather, sendbuf, sendcount, recvbuf, recvcount, root);
  int return_val = PMPI_Gather(sendbuf, sendcount, sendtype, recvbuf, recvcount,
                               recvtype, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Gather, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Allgather ================== */
_EXTERN_C_ int PMPI_Allgather(const void *sendbuf, int sendcount,
                              MPI_Datatype sendtype, void *recvbuf,
                              int recvcount, MPI_Datatype recvtype,
                              MPI_Comm comm);
_EXTERN_C_ int MPI_Allgather(const void *sendbuf, int sendcount,
                             MPI_Datatype sendtype, void *recvbuf,
                             int recvcount, MPI_Datatype recvtype,
                             MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Allgather, sendbuf, sendcount, recvbuf, recvcount);
  int return_val = PMPI_Allgather(sendbuf, sendcount, sendtype, recvbuf,
                                  recvcount, recvtype, comm);
  PMPI_CALL_EPILOGUE(MPI_Allgather, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Alltoall ================== */
_EXTERN_C_ int PMPI_Alltoall(const void *sendbuf, int sendcount,
                             MPI_Datatype sendtype, void *recvbuf,
                             int recvcount, MPI_Datatype recvtype,
                             MPI_Comm comm);
_EXTERN_C_ int MPI_Alltoall(const void *sendbuf, int sendcount,
                            MPI_Datatype sendtype, void *recvbuf, int recvcount,
                            MPI_Datatype recvtype, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Alltoall, sendbuf, sendcount, recvbuf, recvcount);
  int return_val = PMPI_Alltoall(sendbuf, sendcount, sendtype, recvbuf,
                                 recvcount, recvtype, comm);
  PMPI_CALL_EPILOGUE(MPI_Alltoall, return_val);
  return return_val;
}

/* Sum a per-peer counts array (v-variant collectives) over the communicator
 * size. Passed as a tracepoint argument, so it is only evaluated when the
 * tracepoint actually fires (trace_bit set and LTTng event enabled). */
static unsigned int pinsight_sum_counts(const int *counts, MPI_Comm comm) {
  int size;
  if (counts == NULL || PMPI_Comm_size(comm, &size) != MPI_SUCCESS)
    return 0;
  unsigned long total = 0;
  for (int i = 0; i < size; i++)
    total += (unsigned int)counts[i];
  return (unsigned int)total;
}

/* ================== C Wrappers for MPI_Gatherv ================== */
_EXTERN_C_ int PMPI_Gatherv(const void *sendbuf, int sendcount,
                            MPI_Datatype sendtype, void *recvbuf,
                            const int *recvcounts, const int *displs,
                            MPI_Datatype recvtype, int root, MPI_Comm comm);
_EXTERN_C_ int MPI_Gatherv(const void *sendbuf, int sendcount,
                           MPI_Datatype sendtype, void *recvbuf,
                           const int *recvcounts, const int *displs,
                           MPI_Datatype recvtype, int root, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Gatherv, sendbuf, sendcount, recvbuf, root);
  int return_val = PMPI_Gatherv(sendbuf, sendcount, sendtype, recvbuf,
                                recvcounts, displs, recvtype, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Gatherv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Scatterv ================== */
_EXTERN_C_ int PMPI_Scatterv(const void *sendbuf, const int *sendcounts,
                             const int *displs, MPI_Datatype sendtype,
                             void *recvbuf, int recvcount,
                             MPI_Datatype recvtype, int root, MPI_Comm comm);
_EXTERN_C_ int MPI_Scatterv(const void *sendbuf, const int *sendcounts,
                            const int *displs, MPI_Datatype sendtype,
                            void *recvbuf, int recvcount, MPI_Datatype recvtype,
                            int root, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Scatterv, sendbuf, recvbuf, recvcount, root);
  int return_val = PMPI_Scatterv(sendbuf, sendcounts, displs, sendtype, recvbuf,
                                 recvcount, recvtype, root, comm);
  PMPI_CALL_EPILOGUE(MPI_Scatterv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Allgatherv ================== */
_EXTERN_C_ int PMPI_Allgatherv(const void *sendbuf, int sendcount,
                               MPI_Datatype sendtype, void *recvbuf,
                               const int *recvcounts, const int *displs,
                               MPI_Datatype recvtype, MPI_Comm comm);
_EXTERN_C_ int MPI_Allgatherv(const void *sendbuf, int sendcount,
                              MPI_Datatype sendtype, void *recvbuf,
                              const int *recvcounts, const int *displs,
                              MPI_Datatype recvtype, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Allgatherv, sendbuf, sendcount, recvbuf,
                     pinsight_sum_counts(recvcounts, comm));
  int return_val = PMPI_Allgatherv(sendbuf, sendcount, sendtype, recvbuf,
                                   recvcounts, displs, recvtype, comm);
  PMPI_CALL_EPILOGUE(MPI_Allgatherv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Alltoallv ================== */
_EXTERN_C_ int PMPI_Alltoallv(const void *sendbuf, const int *sendcounts,
                              const int *sdispls, MPI_Datatype sendtype,
                              void *recvbuf, const int *recvcounts,
                              const int *rdispls, MPI_Datatype recvtype,
                              MPI_Comm comm);
_EXTERN_C_ int MPI_Alltoallv(const void *sendbuf, const int *sendcounts,
                             const int *sdispls, MPI_Datatype sendtype,
                             void *recvbuf, const int *recvcounts,
                             const int *rdispls, MPI_Datatype recvtype,
                             MPI_Comm comm) {
  /* sendcounts is ignored (and may be invalid) under MPI_IN_PLACE */
  PMPI_CALL_PROLOGUE(
      MPI_Alltoallv, sendbuf,
      (sendbuf == MPI_IN_PLACE) ? 0 : pinsight_sum_counts(sendcounts, comm),
      recvbuf, pinsight_sum_counts(recvcounts, comm));
  int return_val = PMPI_Alltoallv(sendbuf, sendcounts, sdispls, sendtype,
                                  recvbuf, recvcounts, rdispls, recvtype, comm);
  PMPI_CALL_EPILOGUE(MPI_Alltoallv, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Alltoallw ================== */
_EXTERN_C_ int PMPI_Alltoallw(const void *sendbuf, const int *sendcounts,
                              const int *sdispls, const MPI_Datatype *sendtypes,
                              void *recvbuf, const int *recvcounts,
                              const int *rdispls, const MPI_Datatype *recvtypes,
                              MPI_Comm comm);
_EXTERN_C_ int MPI_Alltoallw(const void *sendbuf, const int *sendcounts,
                             const int *sdispls, const MPI_Datatype *sendtypes,
                             void *recvbuf, const int *recvcounts,
                             const int *rdispls, const MPI_Datatype *recvtypes,
                             MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(
      MPI_Alltoallw, sendbuf,
      (sendbuf == MPI_IN_PLACE) ? 0 : pinsight_sum_counts(sendcounts, comm),
      recvbuf, pinsight_sum_counts(recvcounts, comm));
  int return_val = PMPI_Alltoallw(sendbuf, sendcounts, sdispls, sendtypes,
                                  recvbuf, recvcounts, rdispls, recvtypes,
                                  comm);
  PMPI_CALL_EPILOGUE(MPI_Alltoallw, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Reduce_scatter ================== */
_EXTERN_C_ int PMPI_Reduce_scatter(const void *sendbuf, void *recvbuf,
                                   const int *recvcounts, MPI_Datatype datatype,
                                   MPI_Op op, MPI_Comm comm);
_EXTERN_C_ int MPI_Reduce_scatter(const void *sendbuf, void *recvbuf,
                                  const int *recvcounts, MPI_Datatype datatype,
                                  MPI_Op op, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Reduce_scatter, sendbuf, recvbuf,
                     pinsight_sum_counts(recvcounts, comm), (void *)op);
  int return_val =
      PMPI_Reduce_scatter(sendbuf, recvbuf, recvcounts, datatype, op, comm);
  PMPI_CALL_EPILOGUE(MPI_Reduce_scatter, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Reduce_scatter_block ================== */
_EXTERN_C_ int PMPI_Reduce_scatter_block(const void *sendbuf, void *recvbuf,
                                         int recvcount, MPI_Datatype datatype,
                                         MPI_Op op, MPI_Comm comm);
_EXTERN_C_ int MPI_Reduce_scatter_block(const void *sendbuf, void *recvbuf,
                                        int recvcount, MPI_Datatype datatype,
                                        MPI_Op op, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Reduce_scatter_block, sendbuf, recvbuf, recvcount,
                     (void *)op);
  int return_val = PMPI_Reduce_scatter_block(sendbuf, recvbuf, recvcount,
                                             datatype, op, comm);
  PMPI_CALL_EPILOGUE(MPI_Reduce_scatter_block, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Scan ================== */
_EXTERN_C_ int PMPI_Scan(const void *sendbuf, void *recvbuf, int count,
                         MPI_Datatype datatype, MPI_Op op, MPI_Comm comm);
_EXTERN_C_ int MPI_Scan(const void *sendbuf, void *recvbuf, int count,
                        MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Scan, sendbuf, recvbuf, count, (void *)op);
  int return_val = PMPI_Scan(sendbuf, recvbuf, count, datatype, op, comm);
  PMPI_CALL_EPILOGUE(MPI_Scan, return_val);
  return return_val;
}

/* ================== C Wrappers for MPI_Exscan ================== */
_EXTERN_C_ int PMPI_Exscan(const void *sendbuf, void *recvbuf, int count,
                           MPI_Datatype datatype, MPI_Op op, MPI_Comm comm);
_EXTERN_C_ int MPI_Exscan(const void *sendbuf, void *recvbuf, int count,
                          MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) {
  PMPI_CALL_PROLOGUE(MPI_Exscan, sendbuf, recvbuf, count, (void *)op);
  int return_val = PMPI_Exscan(sendbuf, recvbuf, count, datatype, op, comm);
  PMPI_CALL_EPILOGUE(MPI_Exscan, return_val);
  return return_val;
}
