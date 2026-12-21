//
// Created by Yonghong Yan on 12/12/19.
// Restructured for full trace control (domain modes, rate control,
// introspection) — April 2026.
//

#include "pinsight.h"
#include "pinsight_control_thread.h"
#include "trace_config.h"
#include <cuda.h>
#include <cuda_runtime.h>
#include <cupti.h>
#include <cupti_activity.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int CUDA_domain_index;
#ifdef PINSIGHT_CALLING_CONTEXT
#include "calling_context.h"
/* The libraries between the program's call of a CUDA function and
 * PInsight's callback: the runtime, the driver and CUPTI. Their frames at
 * the innermost end of a walk are left out, so that a path ends at the
 * program's call. Looked up by name at the first walk, when all three are
 * loaded. */
static pinsight_cct_range_t cuda_runtime_range[3];
static int cuda_runtime_ranges = -1; /* -1: not looked up yet */
static __attribute__((noinline)) void cuda_runtime_ranges_init(void) {
  static const char *const name[] = {"libcupti.so", "libcuda.so",
                                     "libcudart.so"};
  int n = 0;
  for (int k = 0; k < 3; k++)
    if (pinsight_calling_context_library_named(name[k], &cuda_runtime_range[n]))
      n++;
  /* several threads can get here at once: they write the same values */
  __atomic_store_n(&cuda_runtime_ranges, n, __ATOMIC_RELEASE);
}
#endif
domain_info_t *CUDA_domain_info;
domain_trace_config_t *CUDA_trace_config;

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "cupti_lttng_ust_tracepoint.h"

/* ================================================================
 * Event ID constants — must match the dense IDs assigned by
 * TRACE_EVENT_ID_INTERNAL in trace_domain_CUDA.h's DSL definition.
 * Events are numbered 0..N-1 in declaration order.
 * ================================================================ */
#define CUDA_EVENT_DEVICE_RESET 3
#define CUDA_EVENT_DEVICE_SYNCHRONIZE 4
#define CUDA_EVENT_STREAM_CREATE 5
#define CUDA_EVENT_STREAM_SYNCHRONIZE 7
#define CUDA_EVENT_MEMCPY_HTOD 12
#define CUDA_EVENT_MEMCPY_DTOH 13
#define CUDA_EVENT_MEMCPY_DTOD 14
#define CUDA_EVENT_MEMCPY_HTOH 15
#define CUDA_EVENT_MEMCPY_ASYNC 16
#define CUDA_EVENT_MALLOC 18
#define CUDA_EVENT_FREE 19
#define CUDA_EVENT_KERNEL_LAUNCH 23

/* ================================================================
 * Helper functions
 * ================================================================ */

/* The getter of the CUDA.device punit (the rule is at TRACE_PUNIT in
 * trace_domain_dsl.h): the calling thread's current device; -1 on a thread
 * that has made no CUDA call, where cudaGetDevice() would answer 0. */
int CUDA_get_device_id(void *arg) {
  if (!pinsight_thread_is_bound(pinsight_thread_self(), CUDA_domain_index))
    return -1;
  int currentDevice;
  cudaGetDevice(&currentDevice);
  return currentDevice;
}

/**
 * Map cudaMemcpyKind to the corresponding CUDA domain event ID.
 */
static inline int cuda_memcpy_event_id(int kind) {
  switch (kind) {
  case cudaMemcpyHostToDevice:
    return CUDA_EVENT_MEMCPY_HTOD;
  case cudaMemcpyDeviceToHost:
    return CUDA_EVENT_MEMCPY_DTOH;
  case cudaMemcpyDeviceToDevice:
    return CUDA_EVENT_MEMCPY_DTOD;
  default:
    return CUDA_EVENT_MEMCPY_HTOH;
  }
}


/* ================================================================
 * Physical device mapping (CUDA counterpart of the ROCm fix in
 * roctracer_callback.c, commit 1f5b889)
 *
 * cudaGetDevice()/cuptiGetDeviceId() report the device ordinal
 * RELATIVE TO this process's CUDA_VISIBLE_DEVICES-masked view, which
 * is always 0 under one-GPU-per-rank launchers — regardless of which
 * physical GPU the rank is bound to.  Verified on matrix (Slurm,
 * 4×H100): all ranks traced devId=0 while actually bound to physical
 * GPUs 1,0,3,2 (job 283220; eva/Castro/results/matrix/devid_findings.md).
 *
 * The relative ordinal is an index into the CUDA_VISIBLE_DEVICES
 * token list, so we parse the list once and map ordinal -> token.
 * Unlike the ROCm first-token-offset approach, an explicit map is
 * also correct for non-contiguous and reordered lists (Slurm binds
 * ranks to scrambled physical indices).
 *
 * Identity fallback (map empty) when the list cannot be trusted:
 *   - variable unset/empty (no masking),
 *   - UUID/MIG tokens ("GPU-...", "MIG-..."),
 *   - malformed tokens,
 *   - cgroup-constrained jobs that renumber devices (Slurm
 *     --gpus-per-task): the env var names physical GPUs that are not
 *     the cgroup's renumbered ordinals — but in that configuration
 *     CUDA either fails to init (verified: CUDA error 100) or the
 *     env var is "0", so identity is the best available answer.
 * ================================================================ */
#define CUDA_MAX_VISIBLE_DEVICES 64
static int cuda_visible_map[CUDA_MAX_VISIBLE_DEVICES];
static int cuda_visible_count = 0; /* 0 = identity mapping */

/* Called once from pinsight_cuda_init(), before any callback fires. */
static void cuda_parse_visible_devices(void) {
  cuda_visible_count = 0;
  const char *v = getenv("CUDA_VISIBLE_DEVICES");
  if (!v || !*v)
    return;
  const char *p = v;
  int n = 0;
  while (n < CUDA_MAX_VISIBLE_DEVICES) {
    char *end;
    long d = strtol(p, &end, 10);
    if (end == p || d < 0 || (*end != ',' && *end != '\0'))
      return; /* non-integer or malformed token: keep identity */
    cuda_visible_map[n++] = (int)d;
    if (*end == '\0')
      break;
    p = end + 1;
  }
  cuda_visible_count = n;
}

/* Map a process-relative device ordinal to the physical device index.
 * Ordinals beyond the parsed list pass through unchanged. */
static inline unsigned int cuda_physical_devId(unsigned int devId) {
  return (devId < (unsigned int)cuda_visible_count)
             ? (unsigned int)cuda_visible_map[devId]
             : devId;
}

/* ================================================================
 * Per-thread CUDA context/device cache (Level 2 optimization)
 *
 * In multi-GPU MPI apps like Castro, each rank uses a single GPU.
 * cuptiGetContextId/DeviceId cost ~200ns each per call, adding up
 * to ~0.5s over 1M CUPTI callbacks.  Cache the mapping per thread so
 * the expensive CUPTI queries are done only once per thread.
 * The cached devId is the PHYSICAL device index (mapped above).
 *
 * The cache is the CUDA domain's per-thread state: one object in the CUDA
 * slot of the thread's object (t->domain[CUDA_domain_index].data), created
 * on the thread's first CUDA callback and freed by cuda_thread_exit() when
 * the thread exits. The callback reaches it from the `t` it already has, so
 * the CUDA domain has no thread-local variable of its own.
 * ================================================================ */
typedef struct pinsight_cuda_thread {
  CUcontext context; /* the context the two ids are of */
  unsigned int cxtId;
  unsigned int devId; /* physical device index */
  int cached;         /* the three members above are set */
} pinsight_cuda_thread_t;

static __attribute__((noinline)) pinsight_cuda_thread_t *
cuda_thread_state_create(pinsight_thread_t *t) {
  /* NULL if out of memory: the callback then asks CUPTI every time */
  pinsight_cuda_thread_t *cs = (pinsight_cuda_thread_t *)calloc(1, sizeof(*cs));
  t->domain[CUDA_domain_index].data = cs;
  return cs;
}

/* The CUDA state of the thread with object `t`, which is bound to CUDA
 * (cuda_thread()). */
static inline pinsight_cuda_thread_t *cuda_thread_state(pinsight_thread_t *t) {
  pinsight_cuda_thread_t *cs =
      (pinsight_cuda_thread_t *)t->domain[CUDA_domain_index].data;
  if (__builtin_expect(cs == NULL, 0))
    cs = cuda_thread_state_create(t);
  return cs;
}

/* Thread exit (registered with the thread registry): free the CUDA state. */
static void cuda_thread_exit(pinsight_thread_t *t) {
  free(t->domain[CUDA_domain_index].data);
}

static inline void cuda_cache_context_device(pinsight_cuda_thread_t *cs,
                                             CUcontext ctx, unsigned int *cxtId,
                                             unsigned int *devId) {
  if (__builtin_expect(cs != NULL && cs->cached && cs->context == ctx, 1)) {
    *cxtId = cs->cxtId;
    *devId = cs->devId;
    return;
  }
  cuptiGetContextId(ctx, cxtId);
  unsigned int relDevId;
  cuptiGetDeviceId(ctx, &relDevId);
  *devId = cuda_physical_devId(relDevId);
  if (cs != NULL) {
    cs->cxtId = *cxtId;
    cs->devId = *devId;
    cs->context = ctx;
    cs->cached = 1;
  }
}

/* ================================================================
 * Fast timestamp (Level 2 optimization)
 *
 * cuptiGetTimestamp() costs ~300ns (CUPTI driver call).
 * clock_gettime(CLOCK_MONOTONIC) costs ~25ns (vDSO, no syscall).
 * We record the offset between the two clocks once during clock
 * calibration, then use clock_gettime + offset for all subsequent
 * timestamps.  The clocks are both monotonic and tick at the same
 * rate, so the offset is constant for the process lifetime.
 * ================================================================ */
static int64_t cupti_clock_offset_ns = 0; /* cupti_ts - monotonic_ns */
/* Set once the first callback that has a CUDA context has run: the activity
 * setup and the clock calibration, which both need a callback, are done.
 * Until then every handled callback stays enabled (cupti_apply_callbacks). */
static int cuda_bootstrap_done = 0;
static int     clock_calibration_done = 0; /* plain int for __atomic builtins */

static inline uint64_t cuda_fast_timestamp(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t monotonic_ns =
      (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  return (uint64_t)((int64_t)monotonic_ns + cupti_clock_offset_ns);
}

/**
 * The calling thread's object, bound to CUDA on its first CUDA callback.
 * CUDA has no number of its own for a thread (local_id -1).
 */
static inline pinsight_thread_t *cuda_thread(void) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_thread_bind(t, CUDA_domain_index, -1);
  return t;
}

/* ================================================================
 * CUPTI subscriber and mode management
 * ================================================================ */

static CUpti_SubscriberHandle subscriber;

/* Forward declarations for activity buffer callbacks (defined below) */
static void CUPTIAPI activity_bufferRequested(uint8_t **buffer, size_t *size,
                                              size_t *maxNumRecords);
static void CUPTIAPI activity_bufferCompleted(CUcontext ctx, uint32_t streamId,
                                              uint8_t *buffer, size_t size,
                                              size_t validSize);

static _Atomic int activity_registered = 0;
static _Atomic int activity_init_done = 0;

/* Gate for emitting activity records in activity_bufferCompleted().  NOT the
 * live domain mode: CUPTI delivers buffers asynchronously (on buffer-full or at
 * a flush), so the mode at delivery time may differ from the mode when the
 * records were collected.  Instead this flag tracks "the records currently being
 * collected should be emitted", and pinsight_control_cuda_apply_mode() flushes
 * (blocking) at every MONITORING<->TRACING boundary *before* clearing it — so a
 * batch collected under TRACING is always emitted, and is never stranded for a
 * later MONITORING delivery to drop.  Set/cleared only by the control thread
 * (and the first-callback init); read in activity_bufferCompleted(). */
static volatile int cuda_activity_emit = 0;

/* Diagnostic: PINSIGHT_DEBUG_ACTIVITY=1 logs every activity-machinery action
 * with a monotonic timestamp + the (normally unchecked) CUPTI return codes.
 * CUDA mirror of hip_dbg_activity()/HIP_DBG in roctracer_callback.c.  Note the
 * CUPTI-specific extra: buffer deliveries are logged too, because CUPTI cannot
 * deregister its buffer callbacks (§6.9.2 asymmetry) — so buffers CAN still
 * arrive after a 1->0 transition, and only this knob makes that visible. */
static int cuda_dbg_activity(void) {
  static int on = -1;
  if (on < 0) {
    const char *v = getenv("PINSIGHT_DEBUG_ACTIVITY");
    on = (v && *v && *v != '0');
  }
  return on;
}
#define CUDA_DBG(...)                                                          \
  do {                                                                         \
    if (cuda_dbg_activity()) {                                                 \
      struct timespec _ts;                                                     \
      clock_gettime(CLOCK_MONOTONIC, &_ts);                                    \
      fprintf(stderr, "PINSIGHT_DBG t=%ld.%03ld pid=%d ", (long)_ts.tv_sec,    \
              _ts.tv_nsec / 1000000L, getpid());                               \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
    }                                                                          \
  } while (0)

/* Register the activity buffer callbacks exactly once.  This only installs
 * function pointers (no CUDA context required), so it is safe from any thread. */
static CUptiResult cupti_activity_register_once(void) {
  CUptiResult rc = CUPTI_SUCCESS;
  if (!activity_registered &&
      __atomic_exchange_n(&activity_registered, 1, __ATOMIC_SEQ_CST) == 0) {
    rc = cuptiActivityRegisterCallbacks(activity_bufferRequested,
                                        activity_bufferCompleted);
    CUDA_DBG("register_callbacks rc=%d", (int)rc);
  }
  return rc;
}

/* Start activity COLLECTION (kernel + memcpy).  cuptiActivityEnable requires the
 * CUDA driver to be initialized, so this must run from a context where CUDA is
 * live (a CUPTI callback, or the control thread while the app is actively using
 * CUDA).  Registration is ensured first. */
static CUptiResult cupti_activity_enable_collection(void) {
  CUptiResult rc_reg = cupti_activity_register_once();
  CUptiResult r_mcpy = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_MEMCPY);
  /* KERNEL and CONCURRENT_KERNEL are MUTUALLY EXCLUSIVE in CUPTI: with KERNEL
   * already enabled, enabling CONCURRENT_KERNEL returns CUPTI_ERROR_NOT_COMPATIBLE
   * (14) and is a no-op.  Enabling them in that order therefore left collection
   * pinned to the KERNEL kind, which SERIALIZES kernel execution for profiling —
   * inflating GPU time and overhead on any multi-stream workload, silently,
   * because the return codes were discarded.  Prefer CONCURRENT_KERNEL (does not
   * serialize; same CUpti_ActivityKernel9 record layout, already handled by the
   * shared case in activity_bufferCompleted) and fall back to KERNEL only if it
   * is genuinely unavailable. */
  CUptiResult r_ckrn = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL);
  CUptiResult r_krn = CUPTI_SUCCESS;
  if (r_ckrn != CUPTI_SUCCESS)
    r_krn = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_KERNEL);
  CUDA_DBG("enable reg_rc=%d memcpy_rc=%d conc_kernel_rc=%d kernel_fallback_rc=%d",
           (int)rc_reg, (int)r_mcpy, (int)r_ckrn, (int)r_krn);
  if (r_mcpy != CUPTI_SUCCESS)
    return r_mcpy;
  if (r_ckrn == CUPTI_SUCCESS)
    return CUPTI_SUCCESS;
  return r_krn;
}

/* Stop activity COLLECTION so MONITORING/STANDBY/OFF do not keep filling buffers
 * and firing bufferCompleted for records that are never emitted. */
static CUptiResult cupti_activity_disable_collection(void) {
  CUptiResult r_mcpy = cuptiActivityDisable(CUPTI_ACTIVITY_KIND_MEMCPY);
  CUptiResult r_krn = cuptiActivityDisable(CUPTI_ACTIVITY_KIND_KERNEL);
  CUptiResult r_ckrn =
      cuptiActivityDisable(CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL);
  CUDA_DBG("disable memcpy_rc=%d kernel_rc=%d conc_kernel_rc=%d", (int)r_mcpy,
           (int)r_krn, (int)r_ckrn);
  if (r_mcpy != CUPTI_SUCCESS)
    return r_mcpy;
  if (r_krn != CUPTI_SUCCESS)
    return r_krn;
  return r_ckrn;
}

/* ================================================================
 * Runtime-live activity gate (Phase 2 — design doc §6.9). CUDA mirror of the
 * HIP implementation in roctracer_callback.c: the collect decision is
 * evaluated LIVE, value changes (reload) and rotate boundaries re-toggle
 * collection; the election / selection method stays pinned per-run. Host
 * callbacks are never gated — only activity collection.
 * CUPTI asymmetry (§6.9.2): there is NO unregister API for the activity
 * buffer callbacks, so "off" = FlushAll + cuptiActivityDisable(all kinds);
 * disabled kinds generate no records and request no buffers — the dormant
 * registration is zero-cost.
 * ================================================================ */
static pinsight_nodepolicy_t cuda_pinned_method; /* valid iff cuda_method_pinned */
static int cuda_method_pinned = 0;
static int cuda_pinned_rotate_ms = 0;
static int cuda_method_warned = 0;
static int cuda_permanently_off; /* tentative decl; defined (=0) further down */

static inline int cuda_nodepolicy_idx(void) {
  static int idx = -2;
  if (idx == -2)
    idx = pinsight_get_nodepolicy_index(CUDA_domain_index, "device_activity");
  return idx;
}

static inline uint64_t cuda_mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Live per-rank collect decision:
 *   (trace_mode == TRACING) AND (device_activity selects this rank NOW). */
static int cuda_should_collect_now(void) {
  if (domain_trace_config[CUDA_domain_index].mode !=
      PINSIGHT_TRACE_MODE_TRACING)
    return 0;
  int idx = cuda_nodepolicy_idx();
  if (idx < 0)
    return 0;
  pinsight_nodepolicy_val_t v =
      domain_trace_config[CUDA_domain_index].nodepolicy[idx];
  switch (v.policy) {
  case PINSIGHT_NODEPOLICY_OFF:
    return 0;
  case PINSIGHT_NODEPOLICY_ON:
    return 1;
  default: /* ANYONE / LEADER / ROTATE */
    if (!cuda_method_pinned) {
      cuda_pinned_method = v.policy;
      cuda_pinned_rotate_ms = (v.param > 0) ? v.param : 1000;
      cuda_method_pinned = 1;
    } else if (v.policy != cuda_pinned_method && !cuda_method_warned) {
      fprintf(stderr,
              "PInsight: CUDA device_activity selection method changed at "
              "runtime (%s -> %s) — IGNORED, method is pinned per-run\n",
              pinsight_nodepolicy_str(cuda_pinned_method),
              pinsight_nodepolicy_str(v.policy));
      cuda_method_warned = 1;
    }
    if (cuda_pinned_method == PINSIGHT_NODEPOLICY_ROTATE_PER_NODE) {
      int lr = pinsight_local_rank();
      int n = pinsight_ranks_per_node();
      if (lr < 0 || n <= 0) /* unknown topology → degrade to leader */
        return pinsight_node_role("cuda_activity",
                                  PINSIGHT_NODEPOLICY_LEADER_PER_NODE);
      return (int)((cuda_mono_ms() / (uint64_t)cuda_pinned_rotate_ms) %
                   (uint64_t)n) == lr;
    }
    return pinsight_node_role("cuda_activity", cuda_pinned_method);
  }
}

/* >0 (period ms) iff the live policy is rotate in TRACING with known topology. */
int pinsight_control_cuda_rotate_period_ms(void) {
  if (cuda_permanently_off)
    return 0;
  if (domain_trace_config[CUDA_domain_index].mode !=
      PINSIGHT_TRACE_MODE_TRACING)
    return 0;
  int idx = cuda_nodepolicy_idx();
  if (idx < 0)
    return 0;
  pinsight_nodepolicy_val_t v =
      domain_trace_config[CUDA_domain_index].nodepolicy[idx];
  pinsight_nodepolicy_t m = cuda_method_pinned ? cuda_pinned_method : v.policy;
  if (m != PINSIGHT_NODEPOLICY_ROTATE_PER_NODE)
    return 0;
  if (v.policy == PINSIGHT_NODEPOLICY_OFF)
    return 0; /* rotation paused by a live off */
  if (pinsight_local_rank() < 0 || pinsight_ranks_per_node() <= 0)
    return 0; /* degraded to leader — no tick needed */
  return cuda_method_pinned ? cuda_pinned_rotate_ms
                            : ((v.param > 0) ? v.param : 1000);
}

/* Activity apply driver (Phase 2 §6.9.2), CUDA flavor. Control-thread-owned
 * (plus the first-callback init below). Idempotent. "off" cannot deregister
 * the buffer callbacks (CUPTI API limitation) — it flushes and disables all
 * activity kinds instead, which stops record generation entirely. */
static int cuda_collect_state = 0; /* last applied collect state */

void pinsight_control_cuda_apply_collect_state(void) {
  if (cuda_permanently_off)
    return;
  if (!activity_init_done)
    return; /* first CUPTI callback applies the initial state (needs a context) */
  int s = cuda_should_collect_now();
  if (s == cuda_collect_state)
    return;
  if (s) {
    CUptiResult rc_en = cupti_activity_enable_collection();
    cuda_activity_emit = 1;
    CUDA_DBG("apply 0->1 enable_rc=%d", (int)rc_en);
  } else {
    CUptiResult rc_fl = cuptiActivityFlushAll(1); /* emit==1 → tail emitted (blocking) */
    cuda_activity_emit = 0;
    CUptiResult rc_dis = cupti_activity_disable_collection();
    CUDA_DBG("apply 1->0 flush_rc=%d disable_rc=%d", (int)rc_fl, (int)rc_dis);
  }
  cuda_collect_state = s;
}

/* Deferred one-time activity setup, run from the first CUPTI callback (when a
 * CUDA context exists).  Registers the buffer callbacks always; the live gate
 * then decides whether collection starts (TRACING + this rank selected).
 * Runtime transitions are handled by the control thread. */
static void cupti_activity_init_once(void) {
  if (activity_init_done ||
      __atomic_exchange_n(&activity_init_done, 1, __ATOMIC_SEQ_CST) != 0)
    return;
  cupti_activity_register_once();
  int collect = cuda_should_collect_now();
  if (collect) {
    CUptiResult rc_en = cupti_activity_enable_collection();
    cuda_activity_emit = 1;
    cuda_collect_state = 1;
    CUDA_DBG("init_once deferred setup: collect=1 enable_rc=%d", (int)rc_en);
  } else {
    CUDA_DBG("init_once deferred setup: collect=0 (registered, not enabled)");
  }
}

/* Compute the CLOCK_MONOTONIC -> cuptiGetTimestamp offset and emit the
 * calibration anchor, exactly once, on the first callback.  Records both clocks
 * at the same instant so analysis tools can align GPU activity records with CPU
 * events.
 *
 * This MUST be deferred to a callback, not done at init: emitting a tracepoint
 * from a library constructor is unreliable (the LTTng provider may not be
 * registered yet) and cuptiGetTimestamp may not be valid before the CUDA
 * runtime initializes.  Both are ready by the first callback.  (Verified on the
 * HIP side that the analogous init-time approach drops the anchor and yields a
 * bogus offset.) */
static inline void cuda_calibrate_once(void) {
  /* Fast path: plain read, predicted taken once calibrated — no atomic cost.
   * A racing thread that still sees 0 is caught by the atomic exchange below,
   * so at most one thread ever does the calibration. */
  if (__builtin_expect(clock_calibration_done, 1))
    return;
  if (__atomic_exchange_n(&clock_calibration_done, 1, __ATOMIC_SEQ_CST) == 0) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t monotonic_ns =
        (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    uint64_t cupti_ts;
    cuptiGetTimestamp(&cupti_ts);
    cupti_clock_offset_ns = (int64_t)cupti_ts - (int64_t)monotonic_ns;
    lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cuda_clock_calibration,
                         monotonic_ns, cupti_ts);
  }
}

/* ================================================================
 * Main CUPTI callback — entry point for all runtime API events.
 *
 * Structure:
 *   1. Deferred reconfig handler (SIGUSR1, mode_change_requested)
 *   2. Domain mode check (OFF → return)
 *   3. Only handle CUPTI_CB_DOMAIN_RUNTIME_API
 *   4. Ensure thread initialization
 *   5. Extract common callback info (context, device, correlation)
 *   6. Per-cbid dispatch: lexgion begin/end + rate + trace
 * ================================================================ */

/* THE CALLING CONTEXT OF A CUDA RECORD (the field calling_context)
 * The enter of a runtime call walks the stack, if the call is recorded and
 * the configuration has calling_context on for its region
 * (lexgion_trace_config_t.calling_context_on); the exit record carries the
 * same node, kept in the call's lexgion record. The id goes to the record
 * through the thread's object: the events have no argument left, and it is
 * set at every enter, also to 0. The records of device activity, which
 * another thread writes later, have no calling context.
 *   A CUDA region is a runtime function or a kernel, not a call site, so the
 * calling context is what tells two calls of cudaMemcpy apart. */
#ifdef PINSIGHT_CALLING_CONTEXT
#define CUDA_CC_SET(t, cc) ((t)->calling_context_id = (cc))
static inline void cuda_calling_context(pinsight_thread_t *t,
                                        lexgion_record_t *record,
                                        const lexgion_t *lgp) {
  unsigned int cc = 0;
  if (record->trace_bit) {
    const lexgion_trace_config_t *tc = lgp->trace_config;
    if (tc != NULL && ((tc->calling_context_on >> CUDA_domain_index) & 1)) {
      if (__builtin_expect(
              __atomic_load_n(&cuda_runtime_ranges, __ATOMIC_ACQUIRE) < 0, 0))
        cuda_runtime_ranges_init();
      cc = pinsight_calling_context_ranges(t, cuda_runtime_range,
                                           cuda_runtime_ranges);
    }
  }
  record->calling_context = cc;
  CUDA_CC_SET(t, cc);
}
#else
#define CUDA_CC_SET(t, cc) ((void)0)
#define cuda_calling_context(t, record, lgp) ((void)0)
#endif

void CUPTIAPI CUPTI_callback_lttng(void *userdata, CUpti_CallbackDomain domain,
                                   CUpti_CallbackId cbid,
                                   const CUpti_CallbackData *cbInfo) {
  /* ----------------------------------------------------------
   * 0. Guard against internal CUDA init callbacks.
   *    CUPTI 12+ fires callbacks with NULL or invalid cbInfo during CUDA
   *    module/kernel registration at startup (before any user CUDA call).
   *    These have no valid callbackSite, context, or function name.
   *    Skip them immediately to prevent crashes in multi-GPU MPI runs.
   *
   *    One callback without a context is a real user call and is kept: the
   *    ENTER of the first CUDA runtime call of the process.  The runtime
   *    creates the context inside that call, so ENTER has none and EXIT has
   *    one.  It is told apart from the internal callbacks by being an ENTER
   *    with a function name.  Dropping it lost the first call of every
   *    process (its EXIT then had no begin to match).
   *
   *    Kernel launches are excluded: when a launch is the first call, its
   *    symbolName is not a valid pointer yet (0x100000001 seen with CUDA 13,
   *    at ENTER and at EXIT), and the launch cbids are the ones the internal
   *    registration callbacks use.  A launch that is the first CUDA call of
   *    the process is therefore still not recorded.
   * ---------------------------------------------------------- */
  if (!cbInfo)
    return;
  if (!cbInfo->context &&
      (cbInfo->callbackSite != CUPTI_API_ENTER || !cbInfo->functionName ||
       cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunch_v3020 ||
       cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernel_v7000
#if CUDART_VERSION >= 11060
       || cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_v11060 ||
       cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_ptsz_v11060
#endif
       ))
    return;

  /* ----------------------------------------------------------
   * 1. Check for app pause (introspection support)
   * ---------------------------------------------------------- */
  pinsight_check_pause();

  /* ----------------------------------------------------------
   * 2. The mode. The enter callback of a call is this thread's consistent
   *    point for the CUDA domain: no CUDA call is open on it. It reads the
   *    requested mode once (the control thread writes it), and the call
   *    keeps what was read. The exit callback does not read the mode: it
   *    obeys its enter, through the record the enter left on the thread.
   * ---------------------------------------------------------- */
  const int is_enter = cbInfo->callbackSite == CUPTI_API_ENTER;
  int tracing = 0; /* the call began in TRACING mode */
  if (is_enter) {
    domain_trace_mode_t mode = domain_trace_config[CUDA_domain_index].mode;
    if (!DOMAIN_TRACE_ACTIVE(mode))
      return;
    tracing = (mode == PINSIGHT_TRACE_MODE_TRACING);
  }

  /* 3. Only runtime API domain */
  if (domain != CUPTI_CB_DOMAIN_RUNTIME_API)
    return;

  pinsight_thread_t *t = cuda_thread();
  if (is_enter) {
    /* a record of an earlier call whose exit was never delivered (the
     * callbacks were disabled while it was open) */
    lexgion_drop_leftover(t, CUDA_domain_index);
  } else if (!lexgion_top_is_domain(t, CUDA_domain_index)) {
    return; /* the enter of this call was not recorded */
  } else {
    /* the exit record carries the calling context of the call's enter */
    CUDA_CC_SET(t, top_lexgion(t)->calling_context);
  }

  /* 4. Deferred Activity API init + one-shot clock calibration (first
   *    callback only).
   *    cupti_activity_init_once() is safe here: a CUDA context exists
   *    (this is a CUDA API callback), making cuptiActivityEnable valid. */
  pinsight_cuda_thread_t *cs = cuda_thread_state(t);
  if (cbInfo->context) /* cuptiActivityEnable needs a context */
    cupti_activity_init_once();
  cuda_calibrate_once();
  if (__builtin_expect(!cuda_bootstrap_done, 0) && cbInfo->context &&
      __atomic_exchange_n(&cuda_bootstrap_done, 1, __ATOMIC_SEQ_CST) == 0) {
    /* Setup that needs a callback is done: let the control thread turn off
     * the callbacks whose events are off (see cupti_apply_callbacks). */
    pinsight_control_thread_wakeup(PINSIGHT_WAKEUP_DOMAIN_APPLY);
  }

  /* ----------------------------------------------------------
   * 5. Extract common callback info
   *    Level 2: cached context/device IDs avoid 2 CUPTI calls/event
   * ---------------------------------------------------------- */
  const CUcontext context = cbInfo->context;
  unsigned int cxtId, devId;
  if (__builtin_expect(context != NULL, 1)) {
    cuda_cache_context_device(cs, context, &cxtId, &devId);
  } else if (cs != NULL && cs->cached) {
    cxtId = cs->cxtId;
    devId = cs->devId;
  } else {
    /* First call of the process, context not created yet: the call will use
     * the default device (ordinal 0).  The context id is not known; the end
     * record of this call carries the real device id. */
    cxtId = 0;
    devId = cuda_physical_devId(0);
  }
  unsigned int correlationId = cbInfo->correlationId;

  /* ----------------------------------------------------------
   * 6. Per-cbid dispatch
   * ---------------------------------------------------------- */

  /* ========== Kernel Launch ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunch_v3020 ||
      cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernel_v7000
#if CUDART_VERSION >= 11060
      || cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_v11060 ||
      cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_ptsz_v11060
#endif
  ) {

    /* Skip internal CUDA module registration callbacks that CUPTI
     * may fire with a kernel-launch cbid during CUDA init.
     * These have no valid symbolName or functionName. */
    if (!cbInfo->symbolName && !cbInfo->functionName)
      return;

    /* Use the kernel symbol name pointer as the lexgion code pointer.
     * Each unique kernel name maps to a unique lexgion, which is the
     * desired behavior for tracking per-kernel statistics.
     *
     * NOTE: __builtin_return_address(N) for large N (e.g., 11) is
     * UNSAFE in CUPTI callbacks — the call stack depth varies with
     * CUDA driver version and context (module registration vs actual
     * kernel launch).  Walking too deep segfaults.  Using symbolName
     * is robust, always valid, and gives better lexgion granularity. */
    const void *codeptr = (const void *)cbInfo->symbolName;
    const char *kernelName = cbInfo->symbolName;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, CUDA_EVENT_KERNEL_LAUNCH,
                        codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      /* Name resolution: cbInfo->symbolName is the kernel name (e.g. "vectorAdd").
       * CUPTI-owned, stable for the session lifetime — zero allocation. */
      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = cbInfo->symbolName;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      /* MONITORING: skip config resolution + rate decision.
       * Only lexgion_begin above (LRU + count) runs. */
      if (tracing && lexgion_trace_decision_domain_event(
                         lgp, CUDA_domain_index, CUDA_EVENT_KERNEL_LAUNCH)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        cudaStream_t stream;
        dim3 grid, block;
#if CUDART_VERSION >= 11060
        if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_v11060 ||
            cbid == CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_ptsz_v11060) {
          cudaLaunchKernelExC_v11060_params *p =
              (cudaLaunchKernelExC_v11060_params *)cbInfo->functionParams;
          stream = p->config->stream;
          grid = p->config->gridDim;
          block = p->config->blockDim;
        } else
#endif
        {
          cudaLaunchKernel_v7000_params *p =
              (cudaLaunchKernel_v7000_params *)cbInfo->functionParams;
          stream = p->stream;
          grid = p->gridDim;
          block = p->blockDim;
        }
        unsigned int streamId = 0;
        if (context)
          cuptiGetStreamIdEx(context, stream, 0, &streamId);
        struct contextStreamId_t ctxStreamId;
        ctxStreamId.contextId = cxtId;
        ctxStreamId.streamId = streamId;
        uint64_t timeStamp = cuda_fast_timestamp();
        struct dimension_t dim;
        dim.gridx = grid.x;
        dim.gridy = grid.y;
        dim.gridz = grid.z;
        dim.blockx = block.x;
        dim.blocky = block.y;
        dim.blockz = block.z;
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaKernelLaunch_begin,
                             devId, correlationId, timeStamp, codeptr,
                             kernelName, &ctxStreamId, &dim);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaKernelLaunch_end,
                             devId, correlationId, timeStamp, codeptr,
                             kernelName);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaMemcpy (synchronous) ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaMemcpy_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    cudaMemcpy_v3020_params *funcParams =
        (cudaMemcpy_v3020_params *)cbInfo->functionParams;
    int kind = funcParams->kind;
    int event_id = cuda_memcpy_event_id(kind);

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, event_id, codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      /* Name resolution: use CUDA event name from domain_info_table for
       * non-kernel API calls (e.g. "CUDA_cudaMemcpy"). Zero allocation. */
      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index].event_table[event_id].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing && lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                                         event_id)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        const char *funName = cbInfo->functionName;
        void *dst = funcParams->dst;
        const void *src = funcParams->src;
        unsigned int count = funcParams->count;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMemcpy_begin, devId,
                             correlationId, timeStamp, codeptr, funName, dst,
                             src, count, kind);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        int return_val = *((int *)cbInfo->functionReturnValue);
        const char *funName = cbInfo->functionName;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMemcpy_end, devId,
                             correlationId, timeStamp, codeptr, funName,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaMemcpyAsync ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaMemcpyAsync_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    cudaMemcpyAsync_v3020_params *p =
        (cudaMemcpyAsync_v3020_params *)cbInfo->functionParams;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      int kind = p->kind;
      int event_id = CUDA_EVENT_MEMCPY_ASYNC;

      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, event_id, codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index].event_table[event_id].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing && lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                                         event_id)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        const char *funName = cbInfo->functionName;
        void *dst = p->dst;
        const void *src = p->src;
        unsigned int count = p->count;
        cudaStream_t stream = p->stream;
        unsigned int streamId = 0;
        if (context)
          cuptiGetStreamIdEx(context, stream, 0, &streamId);
        struct contextStreamId_t ctxStreamId;
        ctxStreamId.contextId = cxtId;
        ctxStreamId.streamId = streamId;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMemcpyAsync_begin,
                             devId, correlationId, timeStamp, codeptr, funName,
                             dst, src, count, kind, &ctxStreamId);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        int return_val = *((int *)cbInfo->functionReturnValue);
        const char *funName = cbInfo->functionName;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMemcpyAsync_end,
                             devId, correlationId, timeStamp, codeptr, funName,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaMalloc ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaMalloc_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    const char *funName = cbInfo->functionName;
    cudaMalloc_v3020_params *p =
        (cudaMalloc_v3020_params *)cbInfo->functionParams;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, CUDA_EVENT_MALLOC, codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index]
                        .event_table[CUDA_EVENT_MALLOC].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing && lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                                         CUDA_EVENT_MALLOC)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        size_t size = p->size;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMalloc_begin, devId,
                             correlationId, timeStamp, codeptr, funName, size);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        /* At EXIT the device address has been written into *devPtr */
        void *dev_ptr = p->devPtr ? *(p->devPtr) : NULL;
        int return_val = *((int *)cbInfo->functionReturnValue);
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMalloc_end, devId,
                             correlationId, timeStamp, codeptr, funName, dev_ptr,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaFree ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaFree_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    const char *funName = cbInfo->functionName;
    cudaFree_v3020_params *p = (cudaFree_v3020_params *)cbInfo->functionParams;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, CUDA_EVENT_FREE, codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index]
                        .event_table[CUDA_EVENT_FREE].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing && lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                                         CUDA_EVENT_FREE)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        void *dev_ptr = p->devPtr;
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaFree_begin, devId,
                             correlationId, timeStamp, codeptr, funName,
                             dev_ptr);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        int return_val = *((int *)cbInfo->functionReturnValue);
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaFree_end, devId,
                             correlationId, timeStamp, codeptr, funName,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaDeviceSynchronize ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaDeviceSynchronize_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    const char *funName = cbInfo->functionName;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, CUDA_EVENT_DEVICE_SYNCHRONIZE,
                        codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index]
                        .event_table[CUDA_EVENT_DEVICE_SYNCHRONIZE].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing &&
          lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                              CUDA_EVENT_DEVICE_SYNCHRONIZE)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaDeviceSync_begin,
                             devId, correlationId, timeStamp, codeptr, funName);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        int return_val = *((int *)cbInfo->functionReturnValue);
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaDeviceSync_end,
                             devId, correlationId, timeStamp, codeptr, funName,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* ========== cudaStreamSynchronize ========== */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaStreamSynchronize_v3020) {
    const void *codeptr = (const void *)cbInfo->functionName;
    const char *funName = cbInfo->functionName;

    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      cudaStreamSynchronize_v3020_params *p =
          (cudaStreamSynchronize_v3020_params *)cbInfo->functionParams;
      cudaStream_t stream = p->stream;
      unsigned int streamId = 0;
      if (context)
        cuptiGetStreamIdEx(context, stream, 0, &streamId);
      struct contextStreamId_t ctxStreamId;
      ctxStreamId.contextId = cxtId;
      ctxStreamId.streamId = streamId;

      lexgion_record_t *record =
          lexgion_begin(t, CUDA_domain_index, CUDA_EVENT_STREAM_SYNCHRONIZE,
                        codeptr);
      if (record == NULL) /* lexgion-table overflow: skip this region */
        return;
      lexgion_t *lgp = record->lgp;

      if (lgp->name_resolved_gen != config_change_counter) {
        lgp->name = domain_info_table[CUDA_domain_index]
                        .event_table[CUDA_EVENT_STREAM_SYNCHRONIZE].name;
        lgp->filename_hint = NULL;
        lgp->name_resolved_gen = config_change_counter;
        lgp->config_change_counter = (unsigned int)-1;
      }

      if (tracing &&
          lexgion_trace_decision_domain_event(lgp, CUDA_domain_index,
                                              CUDA_EVENT_STREAM_SYNCHRONIZE)) {
        record->trace_bit = 1; /* the end reads it from this instance */
        lexgion_trace_commit(lgp);
      }
      cuda_calling_context(t, record, lgp);

      if (record->trace_bit) {
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaStreamSync_begin,
                             devId, correlationId, timeStamp, codeptr, funName,
                             &ctxStreamId);
      }
    } else if (cbInfo->callbackSite == CUPTI_API_EXIT) {
      unsigned int traced = 0; /* this instance's decision */
      lexgion_t *lgp = lexgion_end_top(t, CUDA_domain_index, codeptr, &traced);
      if (lgp && traced) {
        int return_val = *((int *)cbInfo->functionReturnValue);
        uint64_t timeStamp = cuda_fast_timestamp();
        lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaStreamSync_end,
                             devId, correlationId, timeStamp, codeptr, funName,
                             return_val);
        lexgion_post_trace_update(lgp);
      }
    }
    return;
  }

  /* cudaDeviceReset — flush all pending activity records before the
   * CUDA context is destroyed.  The blocking flag (1) waits for all
   * bufferCompleted callbacks to finish, ensuring GPU-side timing
   * records reach LTTng while the session is still active. */
  if (cbid == CUPTI_RUNTIME_TRACE_CBID_cudaDeviceReset_v3020) {
    if (cbInfo->callbackSite == CUPTI_API_ENTER) {
      cuptiActivityFlushAll(1); /* 1 = blocking */
    }
    return;
  }
}

/* ================================================================
 * Activity API — captures GPU-side timestamps for async operations.
 *
 * Design rationale (why both Callback and Activity APIs are needed):
 *   Callback API: provides codeptr (call-site) for lexgion identity,
 *                 rate control hooks, synchronous op timing.
 *   Activity API: provides actual GPU execution start/end timestamps
 *                 for async ops (cudaMemcpyAsync, kernel launch).
 *   They are linked by correlationId.
 *
 * CUDA 13 record types:
 *   CUpti_ActivityMemcpy6  — CUPTI_ACTIVITY_KIND_MEMCPY
 *   CUpti_ActivityKernel10 — CUPTI_ACTIVITY_KIND_KERNEL /
 *                            CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL
 * ================================================================ */

#define CUPTI_ACTIVITY_BUFFER_SIZE (8 * 1024 * 1024) /* 8 MB per buffer */
#define CUPTI_ACTIVITY_BUFFER_ALIGN 8

static void CUPTIAPI activity_bufferRequested(uint8_t **buffer, size_t *size,
                                              size_t *maxNumRecords) {
  *maxNumRecords = 0; /* unlimited */
  *size = CUPTI_ACTIVITY_BUFFER_SIZE;
  if (posix_memalign((void **)buffer, CUPTI_ACTIVITY_BUFFER_ALIGN,
                     CUPTI_ACTIVITY_BUFFER_SIZE) != 0)
    *buffer = NULL;
}

static void CUPTIAPI activity_bufferCompleted(CUcontext ctx, uint32_t streamId,
                                              uint8_t *buffer, size_t size,
                                              size_t validSize) {
  if (!buffer)
    return;
  /* Suppress in OFF/STANDBY/MONITORING.  Unlike the ROCTracer pool (which owns
   * its buffer), CUPTI hands us a buffer we allocated in activity_bufferRequested
   * — so we MUST free() it even when skipping, or leak 8 MB per buffer.  Only
   * async ops still in-flight at a TRACING->lower switch can leak/drop —
   * best-effort by design. */
  if (!cuda_activity_emit) {
    CUDA_DBG("buffer DROPPED (emit=0) validSize=%zu ctx=%p streamId=%u",
             validSize, (void *)ctx, streamId);
    free(buffer);
    return;
  }
  CUDA_DBG("buffer delivered validSize=%zu ctx=%p streamId=%u", validSize,
           (void *)ctx, streamId);
  CUpti_Activity *record = NULL;

  do {
    CUptiResult status = cuptiActivityGetNextRecord(buffer, validSize, &record);
    if (status != CUPTI_SUCCESS)
      break;

    switch (record->kind) {

    case CUPTI_ACTIVITY_KIND_MEMCPY: {
      /* GPU-side timing for both cudaMemcpy and cudaMemcpyAsync.
       * For synchronous cudaMemcpy, this duplicates the callback
       * tracepoint but confirms GPU-side timing — harmless.
       * For cudaMemcpyAsync, this is the only source of actual
       * transfer time. */
      CUpti_ActivityMemcpy5 *m = (CUpti_ActivityMemcpy5 *)record;
      /* Activity deviceId is the same process-relative ordinal as the
       * callback path (CUPTI numbers devices within this process's
       * visible set), so the same physical mapping applies. */
      lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaMemcpyActivity,
                           cuda_physical_devId(m->deviceId), m->correlationId,
                           m->start, m->end, m->bytes, (int)m->copyKind,
                           m->contextId, m->streamId);
      break;
    }

    case CUPTI_ACTIVITY_KIND_KERNEL:
    case CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL: {
      /* Actual GPU execution window — not just CPU-side launch time. */
      CUpti_ActivityKernel9 *k = (CUpti_ActivityKernel9 *)record;
      lttng_ust_tracepoint(cupti_pinsight_lttng_ust, cudaKernelActivity,
                           cuda_physical_devId(k->deviceId), k->correlationId,
                           k->start, k->end, k->contextId, k->streamId,
                           k->name ? k->name : "");
      break;
    }

    default:
      break;
    }
  } while (1);

  free(buffer);
}

/* ================================================================
 * Initialization and finalization
 * ================================================================ */

/* ================================================================
 * Which CUPTI callbacks are enabled.
 * ================================================================ */
/* The runtime callbacks PInsight handles, each with the CUDA events it serves.
 * Deprecated/no-op cbids (cudaConfigureCall, cudaThreadSynchronize,
 * cudaStreamCreate, cudaThreadExit) are never enabled.
 * AMReX/Castro on Hopper+ launches many kernels via cudaLaunchKernelExC
 * (launch attributes); without those cbids the launches are invisible
 * host-side while their GPU activity records still appear. */
#define CUDA_EV(e) (1UL << (e))
#define CUDA_CB_ALWAYS (~0UL) /* needed whatever the event switches say */
static const struct {
  CUpti_CallbackId cbid;
  unsigned long events;
} cuda_cb_table[] = {
    {CUPTI_RUNTIME_TRACE_CBID_cudaLaunch_v3020, CUDA_EV(CUDA_EVENT_KERNEL_LAUNCH)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernel_v7000, CUDA_EV(CUDA_EVENT_KERNEL_LAUNCH)},
#if CUDART_VERSION >= 11060
    {CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_v11060, CUDA_EV(CUDA_EVENT_KERNEL_LAUNCH)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaLaunchKernelExC_ptsz_v11060, CUDA_EV(CUDA_EVENT_KERNEL_LAUNCH)},
#endif
    {CUPTI_RUNTIME_TRACE_CBID_cudaStreamSynchronize_v3020, CUDA_EV(CUDA_EVENT_STREAM_SYNCHRONIZE)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaDeviceSynchronize_v3020, CUDA_EV(CUDA_EVENT_DEVICE_SYNCHRONIZE)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaMemcpy_v3020,
     CUDA_EV(CUDA_EVENT_MEMCPY_HTOD) | CUDA_EV(CUDA_EVENT_MEMCPY_DTOH) |
         CUDA_EV(CUDA_EVENT_MEMCPY_DTOD) | CUDA_EV(CUDA_EVENT_MEMCPY_HTOH)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaMemcpyAsync_v3020, CUDA_EV(CUDA_EVENT_MEMCPY_ASYNC)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaMalloc_v3020, CUDA_EV(CUDA_EVENT_MALLOC)},
    {CUPTI_RUNTIME_TRACE_CBID_cudaFree_v3020, CUDA_EV(CUDA_EVENT_FREE)},
    /* flushes the activity buffers before the context is destroyed */
    {CUPTI_RUNTIME_TRACE_CBID_cudaDeviceReset_v3020, CUDA_CB_ALWAYS},
};
#define CUDA_NUM_CB (sizeof(cuda_cb_table) / sizeof(cuda_cb_table[0]))
static signed char cuda_cb_state[CUDA_NUM_CB]; /* last applied: 0 off, 1 on */

/* Enable exactly the callbacks that are needed now, and disable the rest:
 *   - none when the domain is not active (STANDBY: subscriber stays alive);
 *   - otherwise those with at least one event on in [CUDA.tracing].  The
 *     domain's event switch is the master switch (a Lexgion section cannot
 *     turn on what the domain has off), so a callback whose events are all
 *     off can never produce a record and is not worth its dispatch cost;
 *   - all of them until the first callback with a context has run, because
 *     the activity setup and clock calibration happen in a callback and must
 *     not depend on which events the user left on.
 * Idempotent: only state changes reach CUPTI.  Called at init, by the control
 * thread on mode changes and config reloads, and once after the bootstrap.
 * cuptiEnableCallback is process-global and thread-safe. */
static void cupti_apply_callbacks(void) {
  int active = DOMAIN_TRACE_ACTIVE(domain_trace_config[CUDA_domain_index].mode);
  unsigned long events = domain_trace_config[CUDA_domain_index].events;
  int bootstrap = !cuda_bootstrap_done;
  for (unsigned i = 0; i < CUDA_NUM_CB; i++) {
    int want = active && (bootstrap || (cuda_cb_table[i].events & events) != 0);
    if (want == cuda_cb_state[i])
      continue;
    cuptiEnableCallback(want, subscriber, CUPTI_CB_DOMAIN_RUNTIME_API,
                        cuda_cb_table[i].cbid);
    cuda_cb_state[i] = (signed char)want;
  }
}

/**
 * Called by the control thread to apply CUDA domain mode changes.
 * 4-mode semantics:
 *   OFF:        cuptiUnsubscribe() — permanent teardown, irreversible.
 *   STANDBY:    cuptiEnableCallback(0) — dispatch off, subscriber alive.
 *   MONITORING: cuptiEnableCallback(1) — dispatch on, LRU+count only.
 *   TRACING:    cuptiEnableCallback(1) — dispatch on, full tracing.
 */
static int cuda_permanently_off = 0; /* Once set, never apply again */

/* Called once from LTTNG_CUPTI_Init before the control thread starts.
 * Subscribes and enables callbacks if the starting mode is active; skips
 * subscribe entirely if starting OFF (no overhead).
 * Sets last_mode = starting mode so apply_mode never sees NONE. */
static void pinsight_cuda_init(void) {
  domain_trace_mode_t mode =
      domain_trace_config[CUDA_domain_index].mode;

  /* Parse CUDA_VISIBLE_DEVICES once, before any callback can fire,
   * so cuda_physical_devId() is race-free (read-only afterwards). */
  cuda_parse_visible_devices();

  if (mode == PINSIGHT_TRACE_MODE_OFF) {
    cuda_permanently_off = 1;
    fprintf(stderr, "PInsight: CUDA domain starting OFF — not subscribing\n");
    domain_trace_config[CUDA_domain_index].last_mode = mode;
    return;
  }

  /* Subscribe once — safe before any CUDA context exists */
  cuptiSubscribe(&subscriber, (CUpti_CallbackFunc)CUPTI_callback_lttng, NULL);

  /* Clock calibration is deferred to the first callback (cuptiGetTimestamp and
   * the LTTng provider are not reliably ready at constructor time). */
  cupti_apply_callbacks();
  /* STANDBY: subscriber live, individual callbacks off */

  domain_trace_config[CUDA_domain_index].last_mode = mode;
}

/* Called by the control thread for runtime mode transitions.
 * Precondition: pinsight_cuda_init() has run, so last_mode is never NONE
 * and subscriber is always registered when we reach here (cuda_permanently_off
 * gate handles the OFF case). */
void pinsight_control_cuda_apply_mode(void) {
  if (cuda_permanently_off)
    return;

  domain_trace_mode_t mode =
      domain_trace_config[CUDA_domain_index].mode;
  domain_trace_mode_t last =
      domain_trace_config[CUDA_domain_index].last_mode;

  if (mode == last) {
    /* No mode change, but a config reload may have changed the event
     * switches, or the bootstrap may just have completed. */
    cupti_apply_callbacks();
    return;
  }

  /* Activity first: the live gate flushes + disables collection when the new
   * mode / collector selection says stop, and (re)enables when it says start
   * (Phase 2 §6.9 — collection exists only while TRACING AND this rank is the
   * selected collector). */
  pinsight_control_cuda_apply_collect_state();

  if (mode == PINSIGHT_TRACE_MODE_OFF) {
    if (DOMAIN_TRACE_ACTIVE(last))
      cuptiActivityFlushAll(1);
    /* Disable the callbacks before unsubscribing. cuptiUnsubscribe alone
     * leaves them enabled in CUPTI: nobody is called any more, but the CUDA
     * runtime keeps preparing every call for a callback (measured: about
     * 1,000 instructions per cudaDeviceSynchronize, against none after this
     * call). The mode is OFF, so cupti_apply_callbacks disables all.
     * cuptiFinalize after the unsubscribe was tried: no further gain. */
    cupti_apply_callbacks();
    cuptiUnsubscribe(subscriber);
    cuda_permanently_off = 1;
    cuda_activity_emit = 0;
    fprintf(stderr, "PInsight: CUDA domain permanently OFF\n");
  } else {
    /* STANDBY: all host callbacks off.  MONITORING/TRACING: those whose
     * events are on.  Activity handled above. */
    cupti_apply_callbacks();
  }
}

void LTTNG_CUPTI_Init(void) {
  /* frees a thread's CUDA state (the device cache) when the thread exits */
  pinsight_thread_set_exit_hook(CUDA_domain_index, cuda_thread_exit);
  pinsight_cuda_init();
  /* NOTE: Activity API (cuptiActivityEnable) requires an active CUDA
   * context and MUST NOT be called at library load time in multi-GPU
   * MPI runs where no context exists yet.  It is deferred to
   * cupti_activity_init_once(), called from the first CUPTI callback.
   * Clock calibration is likewise deferred to the first callback via
   * cuda_calibrate_once(). */
}

void LTTNG_CUPTI_Fini(void) {
  if (cuda_permanently_off)
    return; /* Already unsubscribed by OFF mode */
  /* Flush all pending activity records before unsubscribing.
   * Flag 1 = blocking: waits for all bufferCompleted callbacks to finish
   * before returning.  Critical for AMReX/Castro which does not call
   * cudaDeviceReset() — without this, GPU activity records may not be
   * delivered to LTTng before the session daemon stops.
   *
   * The final flush runs with cuda_activity_emit still reflecting the last mode,
   * so records collected while TRACING are emitted; if we ended in MONITORING/
   * STANDBY the gate frees buffers without emitting.  Collection is only on if
   * we ended in TRACING (emit==1) — disable it only then. */
  cuptiActivityFlushAll(1);
  if (cuda_activity_emit)
    cupti_activity_disable_collection();
  cuptiUnsubscribe(subscriber);
}
