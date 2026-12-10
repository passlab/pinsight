#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER ompt_pinsight_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./ompt_lttng_ust_tracepoint.h"

#if !defined(_OMPT_LTTNG_UST_TRACEPOINT_H_) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _OMPT_LTTNG_UST_TRACEPOINT_H_
#ifdef __cplusplus
extern "C" {
#endif

#include <lttng/tracepoint.h>
#include <stdbool.h>

#ifndef _OMPT_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#define _OMPT_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#ifdef PINSIGHT_MPI
extern int mpirank ;
#include <common_tp_fields_global_lttng_ust_tracepoint.h>
#endif
#ifdef PINSIGHT_BACKTRACE
#include <backtrace.h>
#else
#define LTTNG_UST_TP_FIELDS_BACKTRACE
#endif
#include "pinsight.h"
/* The OpenMP state of a thread; defined in ompt_callback.c, before it includes
 * this file. */
struct pinsight_openmp_thread;
#endif

/** Macros used to simplify the definition of LTTNG_UST_TRACEPOINT_EVENT */
/* Every OpenMP event takes the calling thread's object `t` and its OpenMP
 * state `s` as its first two arguments, and the fields that are in every
 * record read from them. An argument is a register, where a thread-local
 * variable read in a field expression is a call to __tls_get_addr (5 per
 * record before). */
#define COMMON_LTTNG_UST_TP_ARGS_OMPT \
    const pinsight_thread_t *, t, \
    const struct pinsight_openmp_thread *, s
#define COMMON_LTTNG_UST_TP_FIELDS_OMPT_THREAD \
    lttng_ust_field_integer(int, tid, t->tid) \
    lttng_ust_field_integer(int, omp_team_num, s->pub.team_num) \
    lttng_ust_field_integer(int, omp_thread_num, s->pub.thread_num) \
    lttng_ust_field_integer_hex(unsigned long int, parallel_codeptr, (unsigned long int)(s->parallel_codeptr)) \
    lttng_ust_field_integer(unsigned int, parallel_record_id, s->parallel_record_id)
#if defined(PINSIGHT_MPI)
#define COMMON_LTTNG_UST_TP_FIELDS_OMPT \
    COMMON_LTTNG_UST_TP_FIELDS_GLOBAL \
	LTTNG_UST_TP_FIELDS_BACKTRACE \
    lttng_ust_field_integer(unsigned int, mpirank, mpirank) \
    COMMON_LTTNG_UST_TP_FIELDS_OMPT_THREAD
#else
#define COMMON_LTTNG_UST_TP_FIELDS_OMPT \
	LTTNG_UST_TP_FIELDS_BACKTRACE \
    COMMON_LTTNG_UST_TP_FIELDS_OMPT_THREAD
#endif
// For future tasking extension of OpenMP
//    lttng_ust_field_integer_hex(long int, task_codeptr, s->task_codeptr) \
//    lttng_ust_field_integer(unsigned int, task_record_id, s->task_record_id)

/* Energy/power tracing has its own dedicated provider (energy_pinsight_lttng_ust);
 * it is no longer piggy-backed onto OMPT tracepoints. The old ENERGY_LTTNG_UST_TP_*
 * macros and the package_energy[] global have been removed. */

//LTTNG_UST_TRACEPOINT_EVENT definition
/**
 * thread_begin and thread_end
 */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_THREAD(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned short,    thread_type                                     \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                               \
        )                                                                      \
    )

//lttng_ust_field_integer(unsigned short, thread_type, thread_type)      \

LTTNG_UST_TRACEPOINT_EVENT_OMPT_THREAD(thread_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_THREAD(thread_end)

/**
 * parallel_begin
 */
LTTNG_UST_TRACEPOINT_EVENT(
    ompt_pinsight_lttng_ust,
    parallel_begin,
    LTTNG_UST_TP_ARGS(
        COMMON_LTTNG_UST_TP_ARGS_OMPT,
        unsigned int,         requested_team_size,
        int,                  flag,
        const void *,         parent_task_frame
    ),
    LTTNG_UST_TP_FIELDS(
        COMMON_LTTNG_UST_TP_FIELDS_OMPT
        lttng_ust_field_integer(unsigned int, team_size, requested_team_size)
        lttng_ust_field_integer(int, flag, flag)
        lttng_ust_field_integer_hex(long int, parent_task_frame, (long int)(parent_task_frame))
    )
)

LTTNG_UST_TRACEPOINT_EVENT(
    ompt_pinsight_lttng_ust,
    parallel_end,
    LTTNG_UST_TP_ARGS(
        COMMON_LTTNG_UST_TP_ARGS_OMPT,
        int,           flag
    ),
    LTTNG_UST_TP_FIELDS(
        COMMON_LTTNG_UST_TP_FIELDS_OMPT
        lttng_ust_field_integer(int, flag, flag)
    )
)

/**
 * implicit task begin and end
 */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_IMPLICIT_TASK(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned int,    team_size                                     \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer(unsigned int, team_size, team_size)      \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_IMPLICIT_TASK(implicit_task_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_IMPLICIT_TASK(implicit_task_end)

/**
 * thread worksharing work
 */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_WORK(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned short,    wstype,                                     \
            const void *,  work_begin_codeptr,                                          \
            const void *,  work_end_codeptr,                                          \
            unsigned int,  record_id,            \
            unsigned int,  count            \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer(unsigned short, wstype, wstype)      \
            lttng_ust_field_integer_hex(unsigned long int, work_begin_codeptr, (unsigned long int)(work_begin_codeptr))                  \
            lttng_ust_field_integer_hex(unsigned long int, work_end_codeptr, (unsigned long int)(work_end_codeptr))                  \
            lttng_ust_field_integer(unsigned int, record_id, record_id)                 \
            lttng_ust_field_integer(unsigned int, count, count)                        \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_WORK(work_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_WORK(work_end)

/**
 * masked
 */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_MASKED(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                               \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            const void *,  masked_begin_codeptr,                                          \
            const void *,  masked_end_codeptr,                                          \
            unsigned int,  record_id            \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer_hex(unsigned long int, masked_begin_codeptr, (unsigned long int)(masked_begin_codeptr))                  \
            lttng_ust_field_integer_hex(unsigned long int, masked_end_codeptr, (unsigned long int)(masked_end_codeptr))                  \
            lttng_ust_field_integer(unsigned int, record_id, record_id)                 \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_MASKED(masked_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_MASKED(masked_end)

/* synchronization: explicit barrier */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_EXPLICIT_SYNC(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned short,    kind,                                     \
            const void *,  sync_codeptr                                          \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer(unsigned short, kind, kind)      \
            lttng_ust_field_integer_hex(unsigned long int, sync_codeptr, (unsigned long int)(sync_codeptr))                  \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_EXPLICIT_SYNC(barrier_explicit_sync_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_EXPLICIT_SYNC(barrier_explicit_sync_end)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_EXPLICIT_SYNC(barrier_explicit_sync_wait_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_EXPLICIT_SYNC(barrier_explicit_sync_wait_end)

/* synchronization, e.g. implicit barrier for parallel/teams/for, etc. not sure taskwait and taskgroup yet */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_IMPLICIT_SYNC(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned short,    kind,                                     \
            const void *,  sync_codeptr                                          \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer(unsigned short, kind, kind)      \
            lttng_ust_field_integer_hex(unsigned long int, sync_codeptr, (unsigned long int)(sync_codeptr))                  \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_IMPLICIT_SYNC(barrier_implicit_sync_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_IMPLICIT_SYNC(barrier_implicit_sync_end)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_IMPLICIT_SYNC(barrier_implicit_sync_wait_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_BARRIER_IMPLICIT_SYNC(barrier_implicit_sync_wait_end)


/**
 * parallel join begin and end
 * There are OMPT event for sync_begin, sync_end, sync_wait_begin and sync_wait_end,
 * We are able to detect when each thread enters
 * into join barrier (before sync_region) and when it completes the joining (upon the parallel_end)
 */
#define LTTNG_UST_TRACEPOINT_EVENT_OMPT_PARALLEL_JOIN(event_name)                                    \
    LTTNG_UST_TRACEPOINT_EVENT(                                                          \
        ompt_pinsight_lttng_ust, event_name,                                            \
        LTTNG_UST_TP_ARGS(                                                               \
            COMMON_LTTNG_UST_TP_ARGS_OMPT,                                        \
            unsigned short,    useless                                     \
        ),                                                                     \
        LTTNG_UST_TP_FIELDS(                                                             \
            COMMON_LTTNG_UST_TP_FIELDS_OMPT                                                    \
            lttng_ust_field_integer(unsigned short, useless, useless)      \
        )                                                                      \
    )

LTTNG_UST_TRACEPOINT_EVENT_OMPT_PARALLEL_JOIN(parallel_join_sync_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_PARALLEL_JOIN(parallel_join_sync_end)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_PARALLEL_JOIN(parallel_join_sync_wait_begin)
LTTNG_UST_TRACEPOINT_EVENT_OMPT_PARALLEL_JOIN(parallel_join_sync_wait_end)

#ifdef __cplusplus
}
#endif

#endif /* _OMPT_LTTNG_UST_TRACEPOINT_H_ */

/* This part must be outside ifdef protection */
#include <lttng/tracepoint-event.h>
