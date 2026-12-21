/**
 *
 * Copyright (c) Yonghong Yan (yanyh15@ github or gamil) and PASSLab (http://passlab.github.io/). All rights reserved.
 *
 * This file is subject to the terms and conditions defined in
 * file 'LICENSE.txt', which is part of this source code package.
 *
 * LTTng UST tracepoint definition for MPI, so far, only MPI_Init/Finalize/Send/Recv/Reduce/Allreduce/Barrier
 *
 */
#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER pmpi_pinsight_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./pmpi_lttng_ust_tracepoint.h"

#if !defined(_PMPI_LTTNG_UST_TRACEPOINT_H_) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _PMPI_LTTNG_UST_TRACEPOINT_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <lttng/tracepoint.h>
#include <stdbool.h>

/* Because of the way this file is being used multiple times in preprocessing by LTTNG,
 * we need to protect this declaration to appear only once by using the #ifndef way
 *
 * This myrank global variable will be recorded in every PMPI event, thus we define it
 * as global variable and we do not need to pass it as argument.
 */
#ifndef _PMPI_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#define _PMPI_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#include <common_tp_fields_global_lttng_ust_tracepoint.h>
#endif

/* Every MPI event takes the calling thread's object `t` and the address the
 * MPI call returns to, `codeptr`, as its first two arguments (the wrapper
 * macros in pmpi_mpi.c pass them). An argument is a register, where a
 * thread-local variable read in a field expression is a call to
 * __tls_get_addr. MPI_Sendrecv_begin has 8 arguments of its own: with these
 * two it is at the 10 that LTTng-UST allows. */
#define COMMON_LTTNG_UST_TP_ARGS_PMPI \
    const pinsight_thread_t *, t, \
    const void *, codeptr
/* The fields of every MPI record: pid, mpirank and tid as in every domain
 * (common_tp_fields_global_lttng_ust_tracepoint.h), omp_thread_num in a build
 * with OpenMP, the address the MPI call returns to, and the calling context:
 * there is no argument left for it (see above), so it is read from the
 * thread's object, where the wrapper puts it before each record. */
#define COMMON_LTTNG_UST_TP_FIELDS_PMPI \
    COMMON_LTTNG_UST_TP_FIELDS_PROCESS \
    COMMON_LTTNG_UST_TP_FIELDS_THREAD_OF(t) \
    COMMON_LTTNG_UST_TP_FIELDS_OMP_THREAD_NUM_OF(t) \
    lttng_ust_field_integer_hex(unsigned long int, mpi_codeptr, (unsigned long int)(codeptr)) \
    COMMON_LTTNG_UST_TP_FIELDS_CALLING_CONTEXT(t->calling_context_id)

/* int MPI_Init(int *argc, char ***argv) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust,
        MPI_Init_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            unsigned int,        useless
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust,
        MPI_Init_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer(int, return_value, return_value)
        )
)

/* int MPI_Init_thread(int *argc, char ***argv, int required, int *provided) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust,
        MPI_Init_thread_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, required
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer(int, required, required)
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust,
        MPI_Init_thread_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, provided,
            int, return_value
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer(int, provided, provided)
            lttng_ust_field_integer(int, return_value, return_value)
        )
)

/**
 * For the tracepoints immediately after most PMPI_* call, we only need to record necessary info such as mpirank, codeptr,
 * and the return value of the PMPI call. Since those records have exactly same fields, we can use LTTNG_UST_TRACEPOINT_EVENT_CLASS
 * and LTTNG_UST_TRACEPOINT_EVENT_INSTANCE to define. LTTNG_UST_TRACEPOINT_EVENT_CLASS is used to define a class of those events that have
 * the same record fields, and it unfortunatelly requires their LTTNG_UST_TP_ARGS (tracepoint call arguments) are the same (limitation
 * of C preprocessing macros). Then LTTNG_UST_TRACEPOINT_EVENT_INSTANCE can be used to define the LTTNG_UST_TRACEPOINT_EVENT for a specific
 * event. When defining via LTTNG_UST_TRACEPOINT_EVENT_INSTANCE, LTTNG_UST_TP_FIELDS must be specified and to be exactly the same as
 * LTTNG_UST_TRACEPOINT_EVENT_CLASS, and LTTNG_UST_TP_FIELDS should be omitted.
 */
LTTNG_UST_TRACEPOINT_EVENT_CLASS(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        ),

        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer(int, return_value, return_value)
        )
)

/**int MPI_Finalize(void) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust,
        MPI_Finalize_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, useless_but_needed
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
        )
)

LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Finalize_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Send(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Send_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *,  buf,
            unsigned int,  count,
            unsigned int,  dest,
            unsigned int,  tag
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, buf, buf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, dest, dest)
            lttng_ust_field_integer(unsigned int, tag, tag)
        )
)

/**
 * use MPI_Func_end_class LTTNG_UST_TRACEPOINT_EVENT_CLASS definition created before
 */
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Send_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Recv(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Status * status)

typedef struct _MPI_Status {
  int count;
  int cancelled;
  int MPI_SOURCE;
  int MPI_TAG;
  int MPI_ERROR;
} MPI_Status, *PMPI_Status;

 */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Recv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *,  buf,
            unsigned int,  count,
            unsigned int,  source,
            unsigned int,  tag
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, buf, buf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, source, source)
            lttng_ust_field_integer(unsigned int, tag, tag)
        )
)

/** TODO: ideally, one may want the end tracepoint to record the real transfer status based on the status of the call */
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Recv_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Barrier( MPI_Comm comm ) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Barrier_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, useless_but_needed
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
        )
)

LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Barrier_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Reduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype,
               MPI_Op op, int root, MPI_Comm comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Reduce_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *,  sendbuf,
            const void *,  recvbuf,
            unsigned int,  count,
            unsigned int,  root,
            void *,  mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, root, root)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)

LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Reduce_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Allreduce(const void *sendbuf, void *recvbuf, int count,
                  MPI_Datatype datatype, MPI_Op op, MPI_Comm comm)*/
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Allreduce_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *,  sendbuf,
            const void *,  recvbuf,
            unsigned int,  count,
            void *,  mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)

LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(
        pmpi_pinsight_lttng_ust,
        MPI_Func_end_class,
        pmpi_pinsight_lttng_ust,
        MPI_Allreduce_end,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            int, return_value
        )
)

/* int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Bcast_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            void *,       buffer,
            unsigned int, count,
            unsigned int, root
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, buffer, buffer)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, root, root)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Bcast_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Sendrecv(...) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Sendrecv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            unsigned int, dest,
            unsigned int, sendtag,
            void *,       recvbuf,
            unsigned int, recvcount,
            unsigned int, source,
            unsigned int, recvtag
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer(unsigned int, dest, dest)
            lttng_ust_field_integer(unsigned int, sendtag, sendtag)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
            lttng_ust_field_integer(unsigned int, source, source)
            lttng_ust_field_integer(unsigned int, recvtag, recvtag)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Sendrecv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Isend(const void *buf, int count, MPI_Datatype, int dest, int tag, MPI_Comm, MPI_Request *) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Isend_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, buf,
            unsigned int, count,
            unsigned int, dest,
            unsigned int, tag
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, buf, buf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, dest, dest)
            lttng_ust_field_integer(unsigned int, tag, tag)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Isend_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Irecv(void *buf, int count, MPI_Datatype, int source, int tag, MPI_Comm, MPI_Request *) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Irecv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            void *,       buf,
            unsigned int, count,
            unsigned int, source,
            unsigned int, tag
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, buf, buf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer(unsigned int, source, source)
            lttng_ust_field_integer(unsigned int, tag, tag)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Irecv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Wait(MPI_Request *, MPI_Status *) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Wait_begin,
        LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, useless_but_needed),
        LTTNG_UST_TP_FIELDS(COMMON_LTTNG_UST_TP_FIELDS_PMPI)
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Wait_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Waitall(int count, MPI_Request[], MPI_Status[]) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Waitall_begin,
        LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
unsigned int, count),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer(unsigned int, count, count)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Waitall_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Scatter(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Scatter_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, recvcount,
            unsigned int, root
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
            lttng_ust_field_integer(unsigned int, root, root)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Scatter_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Gather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Gather_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, recvcount,
            unsigned int, root
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
            lttng_ust_field_integer(unsigned int, root, root)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Gather_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Allgather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Allgather_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, recvcount
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Allgather_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Alltoall(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Alltoall_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, recvcount
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Alltoall_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Gatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts[], displs[], recvtype, root, comm)
 * recvcounts is only significant at root; record the always-valid per-rank sendcount. */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Gatherv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, root
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, root, root)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Gatherv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Scatterv(sendbuf, sendcounts[], displs[], sendtype, recvbuf, recvcount, recvtype, root, comm)
 * sendcounts is only significant at root; record the always-valid per-rank recvcount. */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Scatterv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            void *,       recvbuf,
            unsigned int, recvcount,
            unsigned int, root
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
            lttng_ust_field_integer(unsigned int, root, root)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Scatterv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Allgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts[], displs[], recvtype, comm)
 * recvcounts is significant on every rank: total_recvcount = sum(recvcounts). */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Allgatherv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, sendcount,
            void *,       recvbuf,
            unsigned int, total_recvcount
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, sendcount, sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, total_recvcount, total_recvcount)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Allgatherv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Alltoallv(sendbuf, sendcounts[], sdispls[], sendtype, recvbuf, recvcounts[], rdispls[], recvtype, comm)
 * per-peer counts are arrays; record their sums (0 for sendcounts under MPI_IN_PLACE). */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Alltoallv_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, total_sendcount,
            void *,       recvbuf,
            unsigned int, total_recvcount
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, total_sendcount, total_sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, total_recvcount, total_recvcount)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Alltoallv_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Alltoallw(sendbuf, sendcounts[], sdispls[], sendtypes[], recvbuf, recvcounts[], rdispls[], recvtypes[], comm)
 * counts are per-peer element counts of per-peer datatypes; sums are indicative only. */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Alltoallw_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            unsigned int, total_sendcount,
            void *,       recvbuf,
            unsigned int, total_recvcount
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer(unsigned int, total_sendcount, total_sendcount)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, total_recvcount, total_recvcount)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Alltoallw_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Reduce_scatter(sendbuf, recvbuf, recvcounts[], datatype, op, comm)
 * recvcounts is significant on every rank; total_count = sum(recvcounts) = reduced vector length. */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Reduce_scatter_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            const void *, recvbuf,
            unsigned int, total_count,
            void *,       mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, total_count, total_count)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Reduce_scatter_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Reduce_scatter_block(sendbuf, recvbuf, recvcount, datatype, op, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Reduce_scatter_block_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            const void *, recvbuf,
            unsigned int, recvcount,
            void *,       mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, recvcount, recvcount)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Reduce_scatter_block_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Scan(sendbuf, recvbuf, count, datatype, op, comm) — same shape as Allreduce */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Scan_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            const void *, recvbuf,
            unsigned int, count,
            void *,       mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Scan_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

/* int MPI_Exscan(sendbuf, recvbuf, count, datatype, op, comm) */
LTTNG_UST_TRACEPOINT_EVENT(
        pmpi_pinsight_lttng_ust, MPI_Exscan_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_LTTNG_UST_TP_ARGS_PMPI,
            const void *, sendbuf,
            const void *, recvbuf,
            unsigned int, count,
            void *,       mpi_op
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_PMPI
            lttng_ust_field_integer_hex(unsigned long int, sendbuf, sendbuf)
            lttng_ust_field_integer_hex(unsigned long int, recvbuf, recvbuf)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_integer_hex(unsigned int, mpi_op, mpi_op)
        )
)
LTTNG_UST_TRACEPOINT_EVENT_INSTANCE(pmpi_pinsight_lttng_ust, MPI_Func_end_class,
    pmpi_pinsight_lttng_ust, MPI_Exscan_end, LTTNG_UST_TP_ARGS(COMMON_LTTNG_UST_TP_ARGS_PMPI,
int, return_value))

#ifdef __cplusplus
}
#endif

#endif /* _PMPI_LTTNG_UST_TRACEPOINT_H_ */

/* This part must be outside ifdef protection */
#include <lttng/tracepoint-event.h>
