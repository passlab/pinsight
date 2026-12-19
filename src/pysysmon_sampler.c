/*
 * pysysmon_sampler.c — the Python interpreter-stack probe (S1).
 *
 * First plugin of the generic sampler framework (pinsight_sampler.c).
 * All Python C-API use is confined to this extension (two-library split:
 * libpinsight.so never links libpython).
 *
 * Mechanism (hybrid design §4.1): a PULLED probe — the framework sampler
 * thread calls pysysmon_stack_probe() on its cadence; one
 * PyGILState_Ensure() per tick walks EVERY PyThreadState of the main
 * interpreter with the official strong-ref accessors
 * (PyThreadState_GetFrame → PyFrame_GetBack → PyFrame_GetCode), giving a
 * consistent whole-process snapshot. The GIL is held for the walk and the
 * writing of the records: a thread's code-object pointers are copied to a
 * private buffer and its stack_sample is written before the next thread is
 * walked, so no Python thread runs between a walk and its record (see "The
 * sample buffer"). Discipline
 * (survey REV 11, the dd-trace-py #13567 lesson): hold the GIL across the
 * entire walk; official C-API strong refs only; never carry frame pointers
 * across a GIL release.
 *
 * Thread identity: a sample is written by the sampler thread about another
 * thread. Both numbers of the sampled thread come from the interpreter, from
 * the thread state that is walked: tid is its OS thread id
 * (PyThreadState.native_thread_id) and python_thread_id CPython's own id of
 * the state (PyThreadState_GetID). No table, no lookup: for a thread started
 * by Python they are the tid and python_thread_id of the thread's function
 * records (pysysmon_callback.c, "Per-thread Python state").
 *
 * The sampler thread keeps ONE thread state of its own while the probe runs
 * (probe_tstate). A native thread that takes the GIL with
 * PyGILState_Ensure and has no thread state gets a new one, and CPython gives
 * every new thread state the next id: taking the GIL that way at every tick
 * used up one id per tick, so the ids of the application's threads depended
 * on the sampling rate (a thread started 1 s into a run sampled every 10 ms
 * had id 104, not 4). The state is given back by pysysmon_stack_probe_fini,
 * which the framework calls on the sampler thread when the probe is
 * unregistered.
 *
 * Sampling is INDEPENDENT of the trace-mode ladder (REV 10): this file
 * never consults domain modes; the framework's enable predicate
 * (interval_us > 0) is the only switch.
 *
 * Scope: the MAIN interpreter only (PyInterpreterState_Main) —
 * subinterpreters are not walked; acceptable for every target workload.
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "pinsight_sampler.h"
#include "trace_domain_Python.h"

/* provider is compiled in pysysmon_callback.c (TRACEPOINT_DEFINE there);
 * here we only reference it. */
#include "pysysmon_lttng_ust_tracepoint.h"

/* ================================================================
 * The names of the sampled code objects (code_manifest)
 *
 * A sample holds the addresses of the code objects on a stack. The name,
 * file and first line of a code object are written apart, in a
 * code_manifest record, and a reader joins the two by the address. The
 * probe writes the record when it meets a code object whose record of
 * PInsight (pysysmon_callback.c, pysysmon_code_manifest_mark) does not
 * carry the current number, manifest_now, and only while a session records
 * the event. The number moves
 *   - at every manifest burst (pinsight_manifest_burst_count; the periodic
 *     one comes every 10 s by default, also in a run that only samples), and
 *   - at every tick of the first 100 ms after the probe found that a session
 *     records the event and none did at the tick before.
 * So a code object is written at its first samples in a session and once
 * more after every burst:
 *   - a session that starts after the program gets the names of what is
 *     sampled from its first tick on (until 2026-12 a code object was marked
 *     as written when it was first seen, session or not, and a late session
 *     had samples without names);
 *   - a session that begins while another one records, and a part of a
 *     trace that is read alone (a rotated chunk, a live reader), have the
 *     names after the next burst;
 *   - a code object that is freed takes its record with it. One that is
 *     created at the same address has a new record and is written with its
 *     own name (the probe kept a set of addresses that never forgot one:
 *     code made by exec, as dataclasses and namedtuple make it, could get
 *     the name of the code that had the address before).
 * Why 100 ms and not the one tick: LTTng reports an event as recorded a
 * little before the session records (about 100 us, measured: of 80 sessions
 * started during a run sampled every 5 ms, 2 lost every name that was
 * written at their first tick). What is written in that time is lost and
 * cannot be told from what is recorded, so the names are written again at
 * the ticks that follow. The samples of the one tick in which a session
 * begins can therefore come before their names.
 *
 * For a reader: an address can have more than one code_manifest in a trace; the
 * one that holds for a sample is the last one written before the sample, or
 * the first one after it if there is none before.
 *
 * A code object without a record (no memory, no slot in the code object) is
 * written at the first tick of every number only.
 *
 * Only the sampler thread uses this state, and the marks under the GIL.
 * ================================================================ */
extern unsigned int *pysysmon_code_manifest_mark(PyObject *code);
extern unsigned int pinsight_manifest_burst_count(void);

#define MANIFEST_SETTLE_NS 100000000ULL     /* 100 ms */
static unsigned int manifest_session_ticks; /* moved at every tick of the first
                                             * 100 ms in which a session records
                                             * code_manifest */
static int manifest_was_recorded;           /* at the tick before */
static unsigned long long manifest_settle_until; /* mono_ns() */
static unsigned int manifest_last; /* manifest_now of the last tick that
                                    * wrote */
static unsigned long manifests_written;

static __attribute__((noinline)) void code_manifest_write(PyCodeObject *code) {
  PyObject *qn = PyObject_GetAttrString((PyObject *)code, "co_qualname");
  PyObject *fn = PyObject_GetAttrString((PyObject *)code, "co_filename");
  PyObject *ln = PyObject_GetAttrString((PyObject *)code, "co_firstlineno");
  const char *qname = qn ? PyUnicode_AsUTF8(qn) : NULL;
  const char *fname = fn ? PyUnicode_AsUTF8(fn) : NULL;
  int lineno = ln ? (int)PyLong_AsLong(ln) : 0;
  lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, code_manifest,
                       (unsigned long)code, qname ? qname : "<unknown>",
                       fname ? fname : "<unknown>", lineno);
  Py_XDECREF(qn);
  Py_XDECREF(fn);
  Py_XDECREF(ln);
  PyErr_Clear();
  manifests_written++;
}

/* ================================================================
 * The sample buffer — heap, owned by the probe (single-threaded use)
 *
 * A thread's sample is written as soon as its stack is walked, while the
 * sampler still holds the GIL. Its place in the trace is then the place
 * where it was taken: no Python thread runs between the walk and the write,
 * so the function records before the sample are the ones of the stack it
 * shows. (Until 2026-12 the samples of a tick were kept and written after
 * the GIL was released; a thread that got the GIL at once could write
 * records before its own sample: 3 of 100 samples at 1.3 million function
 * records per second, test/sampler T9.) The price is the time of one record
 * per sampled thread under the GIL. Measured 2026-12-19 at a tick every
 * 10 ms, the sampler on the cores of the program: 6 to 7 us for the first
 * record of a tick (the tracer's code and buffers are cold after the wait)
 * and 0.7 us for each further one; the time under the GIL per tick went
 * from 10 to 17 us with one thread of 7 frames, from 19 to 26 us with one
 * of 126 frames, from 40 to 53 us with 9 threads and from 108 to 136 us
 * with 33 threads.
 * ================================================================ */
#define MAX_SAMPLED_THREADS 128 /* per tick: bounds the time under the GIL */
#define MAX_SUPPORTED_DEPTH 512 /* buffer cap; config max_depth <= this */

static unsigned long *sample_ids; /* [MAX_SUPPORTED_DEPTH] */

/* Probe-side cost split (framework stats can't see inside the tick): the
 * wait for the GIL, and the time under it. The wait is BLOCKED time (~zero
 * CPU; bounded by sys.setswitchinterval when a Python thread is running,
 * worse under multi-thread pure-Python convoy). The time under the GIL is
 * the real work, and what the program's Python threads wait for: the walk of
 * the stacks and the writing of the code_manifest and stack_sample
 * records. */
static unsigned long long gil_wait_ns_total, gil_wait_ns_max;
static unsigned long long walk_ns_total, walk_ns_max;
static unsigned long probe_ticks;
static unsigned long trunc_ticks; /* review F4: ticks where >MAX_SAMPLED_THREADS
                                   * threads had frames — self-honesty stat */

static inline unsigned long long mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000000000ULL +
         (unsigned long long)ts.tv_nsec;
}

/* ================================================================
 * The sampler thread's own thread state (see the head of this file)
 * ================================================================ */
static PyThreadState *probe_tstate;     /* NULL: none */
static PyGILState_STATE probe_gilstate; /* of the call that created it */
static int probe_tstate_owner;          /* tid of the thread it belongs to */

/* Take the GIL on the sampler thread. The first tick creates the thread's
 * state; later ticks attach the same one. A state that belongs to another
 * thread (the probe moved to a new sampler thread, or this is the child of a
 * fork, where CPython has deleted it) is not touched: this thread gets its
 * own. */
static void probe_gil_take(void) {
  int me = pinsight_thread_self()->tid;
  if (probe_tstate != NULL && probe_tstate_owner == me) {
    PyEval_RestoreThread(probe_tstate);
  } else {
    probe_gilstate = PyGILState_Ensure();
    probe_tstate_owner = me;
  }
}

/* Release the GIL and keep the thread state. */
static void probe_gil_release(void) { probe_tstate = PyEval_SaveThread(); }

/* The framework calls this on the sampler thread when the probe is
 * unregistered: give the thread state back. */
static void pysysmon_stack_probe_fini(void *arg) {
  (void)arg;
  if (probe_tstate == NULL || !Py_IsInitialized() ||
      probe_tstate_owner != pinsight_thread_self()->tid)
    return;
  PyEval_RestoreThread(probe_tstate);
  probe_tstate = NULL;
  PyGILState_Release(probe_gilstate); /* deletes the state, releases the GIL */
}

/* ================================================================
 * The probe
 * ================================================================ */
static void pysysmon_stack_probe(void *arg) {
  (void)arg;
  if (!Py_IsInitialized())
    return;

  unsigned int max_depth =
      domain_sampling_config[Python_domain_index].max_depth;
  if (max_depth == 0 || max_depth > MAX_SUPPORTED_DEPTH)
    max_depth = MAX_SUPPORTED_DEPTH;

  int nrec = 0;

  unsigned long long t_req = mono_ns();
  probe_gil_take();
  unsigned long long t_have = mono_ns();

  /* the names: see "The names of the sampled code objects". Read here and
   * not before the wait for the GIL, which can take the switch interval
   * (5 ms): a session that began in that time got samples without names. */
  int manifest_recorded =
      lttng_ust_tracepoint_enabled(pysysmon_pinsight_lttng_ust, code_manifest);
  if (manifest_recorded && !manifest_was_recorded)
    manifest_settle_until = t_have + MANIFEST_SETTLE_NS;
  manifest_was_recorded = manifest_recorded;
  if (manifest_recorded && t_have < manifest_settle_until)
    manifest_session_ticks++; /* a session began: every tick writes the names */
  /* never 0, which is the mark of a code object that was never written */
  unsigned int manifest_now =
      pinsight_manifest_burst_count() + manifest_session_ticks + 1;
  int manifest_first_tick = (manifest_now != manifest_last);
  if (manifest_recorded)
    manifest_last = manifest_now;
  PyThreadState *self_ts = PyThreadState_Get();
  PyInterpreterState *interp = PyInterpreterState_Main();

  for (PyThreadState *ts = PyInterpreterState_ThreadHead(interp);
       ts != NULL; ts = PyThreadState_Next(ts)) {
    if (ts == self_ts)
      continue; /* the sampler's own thread state */
    if (nrec >= MAX_SAMPLED_THREADS) {
      trunc_ticks++; /* review F4: count the tick, don't silently drop */
      break;
    }

    PyFrameObject *frame = PyThreadState_GetFrame(ts); /* strong ref | NULL */
    if (!frame)
      continue; /* no Python frame (idle/native-only thread) */

    unsigned long *ids = sample_ids;
    unsigned int depth = 0;
    int truncated = 0;

    while (frame) {
      if (depth >= max_depth) {
        truncated = 1;
        Py_DECREF(frame);
        break;
      }
      PyCodeObject *code = PyFrame_GetCode(frame); /* strong ref, != NULL */
      ids[depth++] = (unsigned long)code;

      if (manifest_recorded) {
        unsigned int *mark = pysysmon_code_manifest_mark((PyObject *)code);
        if (mark != NULL ? *mark != manifest_now : manifest_first_tick) {
          code_manifest_write(code);
          if (mark != NULL)
            *mark = manifest_now;
        }
      }
      Py_DECREF(code);

      PyFrameObject *back = PyFrame_GetBack(frame); /* strong ref | NULL */
      Py_DECREF(frame);
      frame = back;
    }

    if (depth > 0) {
      /* written here, under the GIL: see "The sample buffer" */
      lttng_ust_tracepoint(pysysmon_pinsight_lttng_ust, stack_sample,
                           (int)ts->native_thread_id,
                           (int)PyThreadState_GetID(ts), (unsigned long)ts,
                           depth, truncated, ids);
      nrec++;
    }
  }
  probe_gil_release();
  unsigned long long t_done = mono_ns();
  probe_ticks++;
  unsigned long long w = t_have - t_req;
  gil_wait_ns_total += w;
  if (w > gil_wait_ns_max) gil_wait_ns_max = w;
  unsigned long long k = t_done - t_have;
  walk_ns_total += k;
  if (k > walk_ns_max)
    walk_ns_max = k;
}

/* ================================================================
 * Probe lifecycle (called from module methods in pysysmon_callback.c)
 * ================================================================ */
static pinsight_probe_t python_stack_probe = {
    .name = "python_stack",
    .probe = pysysmon_stack_probe,
    .fini = pysysmon_stack_probe_fini,
    .arg = NULL,
    /* For a sample the probe takes the interpreter's lock, and a thread that
     * holds it gives it up after CPython's switch interval (5 ms by
     * default). Measured with four busy Python threads: 57, 118 and 251
     * samples per second at intervals of 10 ms, 1 ms and 100 us, with 75,
     * 1,732 and 20,013 missed ticks in 2 s. An interval below 5 ms taken
     * from [Sampling.default] is raised to it; [Python.sampling] can still
     * set a shorter one. */
    .min_interval_us = 5000,
    .infra_min_trace_mode =
        PINSIGHT_TRACE_MODE_NONE, /* independent of event path */
};
static int probe_registered = 0;

int pysysmon_sampler_start(void) {
  if (probe_registered)
    return 0;
  /* review F6: a restart reports its own numbers — reset the probe-side
   * stats. The marks of the code objects stay: what was written is in the
   * trace. */
  gil_wait_ns_total = gil_wait_ns_max = 0;
  walk_ns_total = walk_ns_max = 0;
  probe_ticks = 0;
  trunc_ticks = 0;
  manifests_written = 0;
  if (!sample_ids) {
    sample_ids = malloc((size_t)MAX_SUPPORTED_DEPTH * sizeof(unsigned long));
    if (!sample_ids) {
      fprintf(stderr, "PInsight sampler: sample buffer allocation failed\n");
      return -1;
    }
  }
  python_stack_probe.domain_index = Python_domain_index;
  if (pinsight_probe_register(&python_stack_probe) != 0)
    return -1;
  probe_registered = 1;
  return 0;
}

/* Must be called BEFORE interpreter finalization: the framework joins the
 * sampler thread, so no PyGILState_Ensure can be in flight afterwards. */
void pysysmon_sampler_stop(void) {
  if (!probe_registered)
    return;
  pinsight_probe_unregister(&python_stack_probe);
  probe_registered = 0;
  if (probe_ticks > 0 && !pinsight_forked_child) {
    fprintf(stderr,
            "PInsight sampler: python_stack split: gil-wait ns mean/max = "
            "%llu/%llu (blocked, ~0 CPU), under the GIL ns mean/max = "
            "%llu/%llu (walk and records), code_manifest records written = "
            "%lu, truncated ticks = %lu\n",
            gil_wait_ns_total / probe_ticks, gil_wait_ns_max,
            walk_ns_total / probe_ticks, walk_ns_max, manifests_written,
            trunc_ticks);
  }
}
