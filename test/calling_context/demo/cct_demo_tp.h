/* The demonstration's own record: what a domain's record will look like once
 * it has the calling context as a field (step 4.2). */
#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER cct_demo_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./cct_demo_tp.h"

#if !defined(CCT_DEMO_TP_H) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define CCT_DEMO_TP_H

#include <lttng/tracepoint.h>

LTTNG_UST_TRACEPOINT_EVENT(
    cct_demo_lttng_ust, work,
    LTTNG_UST_TP_ARGS(const char *, what, uint64_t, ns, uint32_t,
                      calling_context),
    LTTNG_UST_TP_FIELDS(lttng_ust_field_string(what, what)
                            lttng_ust_field_integer(uint64_t, ns, ns)
                                lttng_ust_field_integer(uint32_t,
                                                        calling_context,
                                                        calling_context)))

#endif /* CCT_DEMO_TP_H */

#include <lttng/tracepoint-event.h>
