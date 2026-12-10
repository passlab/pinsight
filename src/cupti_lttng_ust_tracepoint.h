/**
 *
 * Copyright (c) Yonghong Yan (yanyh15@ github or gmail) and
 * PASSLab (http://passlab.github.io/). All rights reserved.
 *
 * This file is subject to the terms and conditions defined in
 * file 'LICENSE.txt', which is part of this source code package.
 *
 * cupti_lttng_tracepoint.h
 * LTTng UST tracepoint definition for CUPTI callback API, so far, only cudaMemcpy,
 * kernel launch and synchronization are provided
 *
 */
#undef LTTNG_UST_TRACEPOINT_PROVIDER
#define LTTNG_UST_TRACEPOINT_PROVIDER cupti_pinsight_lttng_ust

#undef LTTNG_UST_TRACEPOINT_INCLUDE
#define LTTNG_UST_TRACEPOINT_INCLUDE "./cupti_lttng_ust_tracepoint.h"

#if !defined(_CUPTI_LTTNG_UST_TRACEPOINT_H_) || defined(LTTNG_UST_TRACEPOINT_HEADER_MULTI_READ)
#define _CUPTI_LTTNG_UST_TRACEPOINT_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <lttng/tracepoint.h>
#include <stdbool.h>

#ifndef _CUPTI_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#define _CUPTI_LTTNG_UST_TRACEPOINT_H_DECLARE_ONCE_
#ifdef PINSIGHT_MPI
extern int mpirank;
#include "common_tp_fields_global_lttng_ust_tracepoint.h"
#endif
#ifdef PINSIGHT_OPENMP
#include "pinsight.h" /* pinsight_thread: the thread's object. The records
                       * carry its tid, and its OpenMP numbers, which are
                       * -1 on a thread that OpenMP has not used */
#endif
#ifdef PINSIGHT_BACKTRACE
#include <backtrace.h>
#else
#define LTTNG_UST_TP_FIELDS_BACKTRACE
#endif

struct contextStreamId_t {
	unsigned int contextId;
	unsigned int streamId;
};

struct dimension_t {
    unsigned int gridx;
    unsigned int gridy;
    unsigned int gridz;
    unsigned int blockx;
    unsigned int blocky;
    unsigned int blockz;
};

#endif

/** Macros used to simplify the definition of LTTng LTTNG_UST_TRACEPOINT_EVENT */
#define COMMON_CUDA_ARG \
    unsigned int, devId, \
    unsigned int, correlationId, \
    unsigned long int, cupti_timeStamp, \
    const void *, codeptr, \
    const char *, func_name

//COMMON_LTTNG_UST_TP_FIELDS_PMPI are those fields in the thread-local storage. These fields will be added to all the trace records
#if defined(PINSIGHT_MPI) && defined(PINSIGHT_OPENMP)
#define COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP \
    COMMON_LTTNG_UST_TP_FIELDS_GLOBAL \
    LTTNG_UST_TP_FIELDS_BACKTRACE \
    lttng_ust_field_integer(unsigned int, mpirank, mpirank) \
    lttng_ust_field_integer(int, tid, pinsight_thread->tid) \
    lttng_ust_field_integer(int, omp_team_num, pinsight_openmp_public(pinsight_thread)->team_num) \
    lttng_ust_field_integer(int, omp_thread_num, pinsight_openmp_public(pinsight_thread)->thread_num) \
    lttng_ust_field_integer(unsigned int, devId, devId) \
    lttng_ust_field_integer(unsigned int, correlationId, correlationId) \
    lttng_ust_field_integer(unsigned long int, cupti_timeStamp, cupti_timeStamp) \
    lttng_ust_field_integer_hex(unsigned long int, cuda_codeptr, codeptr) \
    lttng_ust_field_string(kernel_func, func_name)
#elif defined(PINSIGHT_MPI) && !defined(PINSIGHT_OPENMP)
#define COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP \
    COMMON_LTTNG_UST_TP_FIELDS_GLOBAL \
    LTTNG_UST_TP_FIELDS_BACKTRACE \
    lttng_ust_field_integer(unsigned int, mpirank, mpirank) \
    lttng_ust_field_integer(unsigned int, devId, devId) \
    lttng_ust_field_integer(unsigned int, correlationId, correlationId) \
    lttng_ust_field_integer(unsigned long int, cupti_timeStamp, cupti_timeStamp) \
    lttng_ust_field_integer_hex(unsigned long int, cuda_codeptr, codeptr) \
    lttng_ust_field_string(kernel_func, func_name)
#elif !defined(PINSIGHT_MPI) && defined(PINSIGHT_OPENMP)
#define COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP \
    LTTNG_UST_TP_FIELDS_BACKTRACE \
    lttng_ust_field_integer(int, tid, pinsight_thread->tid) \
    lttng_ust_field_integer(int, omp_team_num, pinsight_openmp_public(pinsight_thread)->team_num) \
    lttng_ust_field_integer(int, omp_thread_num, pinsight_openmp_public(pinsight_thread)->thread_num) \
    lttng_ust_field_integer(unsigned int, devId, devId) \
    lttng_ust_field_integer(unsigned int, correlationId, correlationId) \
    lttng_ust_field_integer(unsigned long int, cupti_timeStamp, cupti_timeStamp) \
    lttng_ust_field_integer_hex(unsigned long int, cuda_codeptr, codeptr) \
    lttng_ust_field_string(kernel_func, func_name)
#else
#define COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP \
    LTTNG_UST_TP_FIELDS_BACKTRACE \
    lttng_ust_field_integer(unsigned int, devId, devId) \
    lttng_ust_field_integer(unsigned int, correlationId, correlationId) \
    lttng_ust_field_integer(unsigned long int, cupti_timeStamp, cupti_timeStamp) \
    lttng_ust_field_integer_hex(unsigned long int, cuda_codeptr, codeptr) \
    lttng_ust_field_string(kernel_func, func_name)
#endif

/* define cudaMemcpyKind enum
        cudaMemcpyHostToHost = 0
Host -> Host
        cudaMemcpyHostToDevice = 1
Host -> Device
        cudaMemcpyDeviceToHost = 2
Device -> Host
        cudaMemcpyDeviceToDevice = 3
Device -> Device
        cudaMemcpyDefault = 4
*/
LTTNG_UST_TRACEPOINT_ENUM(cupti_pinsight_lttng_ust, cudaMemcpyKind_enum,
        LTTNG_UST_TP_ENUM_VALUES(
            lttng_ust_field_enum_value("cudaMemcpyHostToHost", 0)
            lttng_ust_field_enum_value("cudaMemcpyHostToDevice", 1)
            lttng_ust_field_enum_value("cudaMemcpyDeviceToHost", 2)
            lttng_ust_field_enum_value("cudaMemcpyDeviceToDevice", 3)
            lttng_ust_field_enum_value("cudaMemcpyDefault", 4)
        )
)

/* for cudaMemcpy event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMemcpy_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            void *, dst,
            const void *, src,
            size_t, count,
            unsigned int, kind
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(unsigned int, dst, dst)
            lttng_ust_field_integer(unsigned int, src, src)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_enum(cupti_pinsight_lttng_ust, cudaMemcpyKind_enum, int, cudaMemcpyKind, kind)
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMemcpy_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            int, return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(int, return_val, return_val)
        )
)


/* for cudaMemcpyAsync event */
//**NOTE: LTTng only allows to have max 10 args/fields. This tracepoint already has 10.
// We thus do not include contextId at this moment. Filed a report to LLTng already
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMemcpyAsync_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            void *, dst,
            const void *, src,
            size_t, count,
            unsigned int, kind,
			struct contextStreamId_t*, contextStreamId
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(unsigned int, dst, dst)
            lttng_ust_field_integer(unsigned int, src, src)
            lttng_ust_field_integer(unsigned int, count, count)
            lttng_ust_field_enum(cupti_pinsight_lttng_ust, cudaMemcpyKind_enum, int, cudaMemcpyKind, kind)
            lttng_ust_field_integer(unsigned int, contextId, contextStreamId->contextId)
            lttng_ust_field_integer(unsigned int, streamId, contextStreamId->streamId)
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMemcpyAsync_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            int, return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(int, return_val, return_val)
        )
)

/* for kernel launch event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaKernelLaunch_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
			struct contextStreamId_t*, contextStreamId,
                        struct dimension_t*, dimension
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(unsigned int, contextId, contextStreamId->contextId)
            lttng_ust_field_integer(unsigned int, streamId, contextStreamId->streamId)
            lttng_ust_field_integer(unsigned int, gridDimX, dimension->gridx)
            lttng_ust_field_integer(unsigned int, gridDimY, dimension->gridy)
            lttng_ust_field_integer(unsigned int, gridDimZ, dimension->gridz)
            lttng_ust_field_integer(unsigned int, blockDimX, dimension->blockx)
            lttng_ust_field_integer(unsigned int, blockDimY, dimension->blocky)
            lttng_ust_field_integer(unsigned int, blockDimZ, dimension->blockz)
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaKernelLaunch_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
        )
)

/* for cudaDeviceSynchronize event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaDeviceSync_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaDeviceSync_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            int, return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(int, return_val, return_val)
        )
)

/* for cudaStreamSynchronize event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaStreamSync_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            struct contextStreamId_t*, contextStreamId
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(unsigned int, contextId, contextStreamId->contextId)
            lttng_ust_field_integer(unsigned int, streamId, contextStreamId->streamId)
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaStreamSync_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            int, return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(int, return_val, return_val)
        )
)

/* for cudaMalloc event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMalloc_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            size_t, size
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(unsigned long int, size, (unsigned long int)(size))
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMalloc_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            void *, dev_ptr,
            int,    return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer_hex(unsigned long int, dev_ptr, (unsigned long int)(dev_ptr))
            lttng_ust_field_integer(int, return_val, return_val)
        )
)

/* for cudaFree event */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaFree_begin,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            void *, dev_ptr
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer_hex(unsigned long int, dev_ptr, (unsigned long int)(dev_ptr))
        )
)

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaFree_end,
        LTTNG_UST_TP_ARGS(
            COMMON_CUDA_ARG,
            int, return_val
        ),
        LTTNG_UST_TP_FIELDS(
            COMMON_LTTNG_UST_TP_FIELDS_MPI_OMP
            lttng_ust_field_integer(int, return_val, return_val)
        )
)

/* =================================================================
 * Activity API tracepoints — fired from activity_bufferCompleted().
 *
 * IMPORTANT: The LTTng event timestamp is the buffer delivery time,
 * NOT the actual GPU operation time.  Use start_gpu / end_gpu fields
 * for actual GPU timing.  Both are in CUPTI ns (same clock as the
 * cupti_timeStamp field in callback tracepoints).  Use correlationId
 * to link an activity record to its callback counterpart.
 *
 * Clock calibration: fired once at LTTNG_CUPTI_Init to record the
 * offset between CUPTI's clock and CLOCK_MONOTONIC so analysis tools
 * can align GPU and CPU timelines.
 * ================================================================= */

LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cuda_clock_calibration,
        LTTNG_UST_TP_ARGS(
            uint64_t, clock_monotonic_ns,
            uint64_t, cupti_timestamp_ns
        ),
        LTTNG_UST_TP_FIELDS(
            lttng_ust_field_integer(uint64_t, clock_monotonic_ns, clock_monotonic_ns)
            lttng_ust_field_integer(uint64_t, cupti_timestamp_ns, cupti_timestamp_ns)
        )
)

/* GPU-side memory transfer (CUpti_ActivityMemcpy6 on CUDA 13).
 * copyKind uses the same enum as cudaMemcpy callbacks. */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaMemcpyActivity,
        LTTNG_UST_TP_ARGS(
            uint32_t, devId,
            uint32_t, correlationId,
            uint64_t, start_gpu,
            uint64_t, end_gpu,
            uint64_t, bytes,
            int,      copyKind,
            uint32_t, contextId,
            uint32_t, streamId
        ),
        LTTNG_UST_TP_FIELDS(
            lttng_ust_field_integer(uint32_t, devId,          devId)
            lttng_ust_field_integer(uint32_t, correlationId,  correlationId)
            lttng_ust_field_integer(uint64_t, start_gpu,      start_gpu)
            lttng_ust_field_integer(uint64_t, end_gpu,        end_gpu)
            lttng_ust_field_integer(uint64_t, bytes,          bytes)
            lttng_ust_field_enum(cupti_pinsight_lttng_ust, cudaMemcpyKind_enum,
                                 int, cudaMemcpyKind, copyKind)
            lttng_ust_field_integer(uint32_t, contextId,      contextId)
            lttng_ust_field_integer(uint32_t, streamId,       streamId)
        )
)

/* GPU-side kernel execution (CUpti_ActivityKernel10 on CUDA 13).
 * Gives actual GPU execution window, not just the CPU-side launch time. */
LTTNG_UST_TRACEPOINT_EVENT(
        cupti_pinsight_lttng_ust,
        cudaKernelActivity,
        LTTNG_UST_TP_ARGS(
            uint32_t,    devId,
            uint32_t,    correlationId,
            uint64_t,    start_gpu,
            uint64_t,    end_gpu,
            uint32_t,    contextId,
            uint32_t,    streamId,
            const char*, kernelName
        ),
        LTTNG_UST_TP_FIELDS(
            lttng_ust_field_integer(uint32_t, devId,         devId)
            lttng_ust_field_integer(uint32_t, correlationId, correlationId)
            lttng_ust_field_integer(uint64_t, start_gpu,     start_gpu)
            lttng_ust_field_integer(uint64_t, end_gpu,       end_gpu)
            lttng_ust_field_integer(uint32_t, contextId,     contextId)
            lttng_ust_field_integer(uint32_t, streamId,      streamId)
            lttng_ust_field_string(kernelName, kernelName)
        )
)

#ifdef __cplusplus
}
#endif

#endif /* _CUPTI_LTTNG_UST_TRACEPOINT_H_ */

/* This part must be outside ifdef protection */
#include <lttng/tracepoint-event.h>
