//
// PInsight thread record — tracepoint provider pinsight_thread_lttng_ust.
// Design: pinsight-eval/docs/design/thread_management_step2_design.md
// (private dev repo); the registry it describes is pinsight_thread.h.
//
#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER pinsight_thread_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./pinsight_thread_lttng_ust_tracepoint.h"

#if !defined(_PINSIGHT_THREAD_LTTNG_UST_TRACEPOINT_H_) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _PINSIGHT_THREAD_LTTNG_UST_TRACEPOINT_H_

#include <lttng/tracepoint.h>
#include <stdint.h>

#include "common_tp_fields_global_lttng_ust_tracepoint.h"

/* What PInsight knows about one thread. Every record is complete.
 *   tid      the OS thread id of the thread the record describes. In a
 *            manifest burst that is not the thread that writes the record.
 *   reason   why the record was written: register (the thread's first call
 *            into PInsight) | bind (a domain used the thread for the first
 *            time, or set its number for it) | exit | manifest (a manifest
 *            burst lists every live thread).
 *   seq      with reason manifest: the number of the burst, the seq of its
 *            manifest_process record. 0 otherwise (the first burst is 0 too:
 *            read it together with reason).
 *   role     application | utility (PInsight's control thread, a sampler).
 *   is_main  1 for the main thread of the process.
 *   domains  the domains that have used the thread, by name, in the order of
 *            the domains' indexes, separated by commas; a domain that has
 *            its own number for the thread is written Name:number. Example:
 *            Python:1,OpenMP:0,CUDA. Empty if none.
 * No host name, as in the records of events: the manifest records of the
 * same pid carry it. How a reader puts the records of one thread together:
 * pinsight_thread.h. */
LTTNG_UST_TRACEPOINT_EVENT(
    pinsight_thread_lttng_ust,
    thread_info,
    LTTNG_UST_TP_ARGS(
        int, tid_v,
        const char *, reason,
        uint64_t, seq,
        const char *, role,
        int, is_main,
        const char *, domains
    ),
    LTTNG_UST_TP_FIELDS(
        COMMON_LTTNG_UST_TP_FIELDS_PROCESS
        lttng_ust_field_integer(int, tid, tid_v)
        lttng_ust_field_string(reason, reason)
        lttng_ust_field_integer(uint64_t, seq, seq)
        lttng_ust_field_string(role, role)
        lttng_ust_field_integer(int, is_main, is_main)
        lttng_ust_field_string(domains, domains)
    )
)

#endif /* _PINSIGHT_THREAD_LTTNG_UST_TRACEPOINT_H_ */

#include <lttng/tracepoint-event.h>
