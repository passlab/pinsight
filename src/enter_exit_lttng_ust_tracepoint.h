//
// Created by Yonghong Yan on 3/3/20.
//

#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER pinsight_enter_exit_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./enter_exit_lttng_ust_tracepoint.h"

#if !defined(_ENTER_EXIT_LTTNG_UST_TRACEPOINT_H_) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _ENTER_EXIT_LTTNG_UST_TRACEPOINT_H_

#include <lttng/tracepoint.h>

#ifndef _ENTER_EXIT_LTTNG_UST_TRACEPOINT_H_ONCE_
#define _ENTER_EXIT_LTTNG_UST_TRACEPOINT_H_ONCE_
#include "common_tp_fields_global_lttng_ust_tracepoint.h"
/* Written once per process: host name and pid, then mpirank (build with MPI)
 * and tid as in the records of events. No omp_thread_num (2026-12-10): it is
 * in the records of OpenMP, and of MPI, CUDA and HIP calls. */
#if defined(PINSIGHT_MPI)
#define COMMON_LTTNG_UST_TP_FIELDS_MPI \
    lttng_ust_field_integer(int, mpirank, mpirank)
#else
#define COMMON_LTTNG_UST_TP_FIELDS_MPI
#endif
#define COMMON_LTTNG_UST_TP_FIELDS_TID \
    COMMON_LTTNG_UST_TP_FIELDS_THREAD

#endif

LTTNG_UST_TRACEPOINT_EVENT(
		pinsight_enter_exit_lttng_ust,
        enter_pinsight,
        LTTNG_UST_TP_ARGS(
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_GLOBAL
            COMMON_LTTNG_UST_TP_FIELDS_MPI
            COMMON_LTTNG_UST_TP_FIELDS_TID
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
		pinsight_enter_exit_lttng_ust,
        exit_pinsight,
        LTTNG_UST_TP_ARGS(
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_GLOBAL
            COMMON_LTTNG_UST_TP_FIELDS_MPI
            COMMON_LTTNG_UST_TP_FIELDS_TID
        )
)

#endif /* _ENTER_EXIT_LTTNG_UST_TRACEPOINT_H_ */

#include <lttng/tracepoint-event.h>
