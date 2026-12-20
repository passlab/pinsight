//
// PInsight calling context: the LTTng-UST provider of the tree's records.
//
// A record of a domain carries the number of a node, its calling context.
// A node is one frame of a call path: `ip` is the frame's return address,
// `parent` the node of the frame that called it (0: the frame is the
// outermost one of its thread). The path of a record is the chain of nodes
// from its node up to parent 0.
//
// A cct_node record defines one node. It is written before the first record
// that carries the node, and again after each manifest burst. A node's id is
// never used for another node of the process, so a cct_node record found
// anywhere in a trace holds for every record of that id, before or after it.
//
// Enable with the domain's records: `lttng enable-event -u
// 'pinsight_cct_lttng_ust:*'`. While no session records the event, PInsight
// computes no calling context and the domain records carry 0.
//
// Design: pinsight-eval/docs/design/s2_cct_impl_plan.md (private dev repo),
// sections 3.2, 3.9 and 3.10.
//
#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER pinsight_cct_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./calling_context_lttng_ust_tracepoint.h"

#if !defined(_CALLING_CONTEXT_LTTNG_UST_TRACEPOINT_H_) ||                      \
    defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _CALLING_CONTEXT_LTTNG_UST_TRACEPOINT_H_

#include <lttng/tracepoint.h>
#include <stdint.h>

#ifndef _CALLING_CONTEXT_LTTNG_UST_TRACEPOINT_H_ONCE_
#define _CALLING_CONTEXT_LTTNG_UST_TRACEPOINT_H_ONCE_
extern unsigned int pid;
#endif

/* ip = 0 marks a path that was cut: the thread's stack was deeper than
 * PInsight keeps, and the node stands for the frames below its parent. */
LTTNG_UST_TRACEPOINT_EVENT(
    pinsight_cct_lttng_ust,
    cct_node,
    LTTNG_UST_TP_ARGS(
        uint32_t, id,
        uint32_t, parent,
        unsigned long, ip
    ),
    LTTNG_UST_TP_FIELDS(
        lttng_ust_field_integer(unsigned int, pid, pid)
        lttng_ust_field_integer(uint32_t, id, id)
        lttng_ust_field_integer(uint32_t, parent, parent)
        lttng_ust_field_integer_hex(unsigned long, ip, ip)
    )
)

#endif /* _CALLING_CONTEXT_LTTNG_UST_TRACEPOINT_H_ */

#include <lttng/tracepoint-event.h>
