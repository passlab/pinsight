//
// Created by Yonghong Yan on 3/3/20.
//

#ifndef _PINSIGHT_COMMON_TP_FIELDS_GLOBAL_LTTNG_UST_TRACEPOINT_H_
#define _PINSIGHT_COMMON_TP_FIELDS_GLOBAL_LTTNG_UST_TRACEPOINT_H_

#include "pinsight.h" /* pinsight_thread: the calling thread's object */

extern unsigned int pid;
extern char hostname[];
#ifdef PINSIGHT_MPI
extern int mpirank; /* -1 until it is known (pmpi_mpi.c) */
#endif

/* What the records of every domain carry (decided 2026-12-10):
 *   pid      the process, in every record of every build;
 *   mpirank  the process's MPI rank, in every record of a build with MPI;
 *            -1 until it is known;
 *   tid      the OS thread id of the thread the record is about, in every
 *            record of every build.
 * The host name is not in these records: the manifest records of the process
 * carry it (with pid), and so do the enter/exit and energy records. A
 * domain's own fields are in its own records only, with one exception:
 * omp_thread_num is also in MPI, CUDA and HIP records in a build with OpenMP
 * (-1 on a thread that OpenMP has not used). It changes with every parallel
 * region, so it cannot be written once per thread, and the OpenMP records
 * that would give it are not written for a region that rate control skips. */
#ifdef PINSIGHT_MPI
#define COMMON_LTTNG_UST_TP_FIELDS_PROCESS \
            lttng_ust_field_integer(unsigned int, pid, pid) \
            lttng_ust_field_integer(int, mpirank, mpirank)
#else
#define COMMON_LTTNG_UST_TP_FIELDS_PROCESS \
            lttng_ust_field_integer(unsigned int, pid, pid)
#endif

/* For the events that do not take the thread's object as an argument (the
 * OpenMP events do, and read t->tid). */
#define COMMON_LTTNG_UST_TP_FIELDS_THREAD \
            lttng_ust_field_integer(int, tid, pinsight_thread->tid)

#ifdef PINSIGHT_OPENMP
#define COMMON_LTTNG_UST_TP_FIELDS_OMP_THREAD_NUM \
            lttng_ust_field_integer(int, omp_thread_num, pinsight_openmp_public(pinsight_thread)->thread_num)
#else
#define COMMON_LTTNG_UST_TP_FIELDS_OMP_THREAD_NUM
#endif

/* Host name and pid: for the records written once per process or per node
 * (manifest, enter/exit, energy), not for the records of events. */
#define COMMON_LTTNG_UST_TP_FIELDS_GLOBAL \
            lttng_ust_field_string(hostname, hostname) \
            lttng_ust_field_integer(unsigned int, pid, pid)

#endif //_PINSIGHT_COMMON_TP_FIELDS_GLOBAL_LTTNG_UST_TRACEPOINT_H_

