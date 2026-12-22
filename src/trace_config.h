#ifndef CONFIG_TRACE_CONFIG_H
#define CONFIG_TRACE_CONFIG_H
/**
 * Runtime configuration and reconfiguration of tracing is critical to truly
 * enable dynamic, region-specific and low-overhead tracing. To support this
 * feature, the design needs to consider 1) config/reconfig scope, i.e. what
 * can/should be reconfigured, 2) what configuration options can be used for
 * each scope, 3) when the reconfiguration should be applied, 4) how the
 * reconfiguration should be specified, and 5) how to support efficient
 * implementation
 *
 * For what can/should be configured, there are four scopes, from high level to
 * low level, that tracing configuration can be applied to:
 *   1. Domain scope, e.g. MPI, OMP, CUDA and Energy can be
 * reconfigured completely
 *   2. Event scope, i.e. specific event within a domain, e.g. OMP barrier,
 * MPI_Bcast, CUDA Memcpy, etc can be reconfigured
 *   3. TPD scope, TPD stands for thread/process/device. For this scope, we can
 * configure tracing for specific threads, processes or accelerator devices
 *   4. Lexgion scope, which is a specific code region identified via codeptr
 * that can be add2lined to sourceFile:lineNumber. A lexgion can have multiple
 * events from the same or different domains.
 *
 * For configuration options:
 * For the first three scopes, the option is either enabled or disabled. For the
 * lexgion scope, the options are disabled, counted tracing, and uncounted
 * tracing. Counted tracing allows trace only specific amount of traces for a
 * code region, thus reducing the redundant tracing and overhead. Counted
 * tracing requires internal book-keeping (for counting) that involves array
 * lookup, thus overhead is high compared with uncounted tracing. But
 * controlling the amount of tracing often reduces much more overhead than the
 * overhead introduced by counting. Uncounted tracing, which is by tracing all
 * the events of the lexgion without internal book-keeping for lookup and
 * counting, is simple to implement and has low overhead of tracing.
 *
 * Thus for each scope, the options that are available are:
 *   1. Domain scope:  disabled and enabled
 *   2. Event scope:   disabled and enabled
 *   3. TPD scope:     Specified by numbers
 *   4. Lexgion scope: disabled, counted and uncounted
 *
 * For when to apply reconfiguration, considering the following points of
 * execution of a program:
 *    1. When the program starts,
 *    2. pre-defined reconfiguration point, e.g. counted tracing will need to
 * change the configuration when traces reach max count
 *    3. through signal handler, and
 *    4. debug breakpoint
 *
 * For how the configuration should be specified, the following two options can
 * be used to provide configuration setting:
 *    1. via environment variable, and
 *    2. via config file.
 *
 * For implementation, we need to consider the following:
 *    1. Data structure for storing the configuration object,
 *    2. Functions for updating the configuration object, and
 *    3. Functions for apply the configuration.
 *    4. Knobs (functions) for initiate configuration/reconfiguration
 *    5. For the order of checking configuration, inside a tracing function,
 * e.g.  an OMP callback, it should first check domain configuration, then TPD
 * configuration, and the event configuration, and then lexgion configuration
 *    6. Tracing configuration takes effects on per process/thread-basis such
 * that every thread process tracing control by itself. But configuration
 * setting are applied globally.
 */

#include "bitset.h"
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PINSIGHT_DEBUG "PINSIGHT_DEBUG"
#define PINSIGHT_DEBUG_DEFAULT 0

// DOMAINS: MPI, OpenMP, CUDA, OPENCL, HIP, PYTHON, ENERGY
#define MAX_NUM_DOMAINS 8
// We use the term punit (parallel unit) to denote the smallest schedulable and
// traceable execution entity—e.g., an MPI rank, an OpenMP thread, or a CUDA
// device. A punit is numbered starting from 0 to N-1, where N is the total
// number of punits PUNIT KINDS: process_rank, team, thread, device, number of
// punit kinds each domian can have max
#define MAX_NUM_PUNIT_KINDS 4
// MAX 64 events per domain because we use a 64-bit BitSet to store event config
#define MAX_NUM_DOMAIN_EVENTS 64
#define MAX_EVENT_ID (MAX_NUM_DOMAIN_EVENTS - 1) /* 63 */
// Max node-policy keys a domain can declare (e.g. HIP/CUDA "device_activity").
#define MAX_NUM_NODEPOLICY_KEYS 4
#define MAX_NUM_SETTING_KEYS 8
// Each domain has its own multiple subdomains, e.g. OpenMP domain can have
// parallel, tasking, synchronization subdomain For MPI, we have p2p, collective
// communication, async communication. In the tracing, we do not differentiate
// events between subdomains to reduce the complexity and overhead of checking
// multiple subdomain configs. We however keep the event/subdomain info in the
// domain_info_table
#ifndef MAX_NUM_LEXGIONS /* overridable: cc -DMAX_NUM_LEXGIONS=<n> */
#define MAX_NUM_LEXGIONS 512
#endif

/**
 * We use a single bit (ON/OFF) to enable/disable the tracing of an event. For
 * each domain, we allow to have max 63 events, with bit 63 as a global flag for
 * enabling/disabling the domain
 */
/**
 * This is per domain-punit trace config, for each domain-punit, we can
 configure the event tracing (ON/OFF) and the lexgion rate tracing.
 * The configuration can be constrained by the specific punit specified as a
 range, e.g. from thread 0 to thread 3
 *
 * a trace config can be applied to a specified list of punit of a specific
 punit kind, e.g. OpenMP thread 0,1,2,3, then it can
 * be constrained by multiple punits of multiple punit kinds of other domains.
 *
 * trace config hierarchy/priority: global domain enable/disable ->punit
 enable/disable ->
 *                                  event enable/disable -> lexgion rate tracing
 * The global domain enable/disable config has the highest priority, if the
 domain is disabled, then no tracing is performed.
 * The global domain setting must be checked against the installation status of
 each domain/event when a config is read or reconfigured.
 *
 * We use the term punit (parallel unit) to denote the smallest schedulable and
 traceable
 * execution entity—e.g., an MPI rank, an OpenMP thread, or a CUDA thread/warp.

 * Consider three kinds of tracing options:
 * 1) domain trace config where we only configure which events will be traced
 *    with punit constraints, e.g. OpenMP thread 0,1,2,3, then it can
 *    be constrained by multiple punits of multiple punit kinds of other
 domains.
 *    With this, it is pure flat tracing of the selected events for the selected
 punits. The only way to
 *    enable selective tracing is by using a timer, e.g. we only tracing for a
 certain period of time
 * 2) lexgion trace config where we configure the tracing rate for a specific
 code region, thus achieving
 *    selective tracing of the selected events for the selected punits. The
 event and punit constraints
 *    can be applied by either with the domain trace config or specified in the
 lexgion trace config.
 */

// The punit set for a domain
typedef struct domain_punit_set {
  int set; // The flag to indicate whether this domain's punit constraint is set
  struct {
    int set; // The flag to indicate whether this punit kind constraint is set
    BitSet punit_ids;
  } punit[MAX_NUM_PUNIT_KINDS];
} domain_punit_set_t;

/**
 * The punit trace config that specifies the events on/off for the domain,
 * constrained by the given punit sets of all domains if supplied.
 */
typedef struct punit_trace_config {
  domain_punit_set_t domain_punits[MAX_NUM_DOMAINS];
  // domain/punit range for adding constrains on which punits the trace config
  // should be applied to, e.g. trace MPI_Send/Recv events only MPI process rank
  // from 0 to 3, trace parallel_begin/end only for OpenMP thread 0 and MPI
  // process rank 4
  unsigned long int events; // The event config for the this punit set

  /* Parser bookkeeping: the parse pass in which events were last initialised
   * from the domain's switches. Not used at runtime. */
  unsigned int inherit_gen;

  struct punit_trace_config *next; // The link list pointer to the next
                                   // punit_trace_config of the same domain
} punit_trace_config_t;

/**
 * Domain tracing operating modes for fine-grained overhead control.
 *
 * The mode ladder governs the EVENT tracing path (push instrumentation) only.
 * The SAMPLE path (pull: periodic probes) is an independent instrument
 * controlled per domain by [Domain.sampling] interval_us — see
 * domain_sampling_config_t below; neither instrument gates the other.
 *
 * OFF:        Permanent teardown — callbacks deregistered/finalized,
 *             zero per-event overhead, irreversible.
 * STANDBY:    Callback-ready but immediate return — near-zero overhead,
 *             reversible. Tool infrastructure stays alive.
 * MONITORING: LRU lookup + count only — no config resolution, no LTTng
 *             event emission (sample records are independent of modes).
 * TRACING:    Full tracing with LTTng output (default).
 */
typedef enum {
  PINSIGHT_TRACE_MODE_NONE = 0, /* No mode specified (only for window_end_action) */
  PINSIGHT_TRACE_MODE_OFF = 1,  /* Permanent teardown */
  PINSIGHT_TRACE_MODE_STANDBY = 2,    /* Callback-ready, immediate return */
  PINSIGHT_TRACE_MODE_MONITORING = 3, /* LRU lookup + count, no LTTng */
  PINSIGHT_TRACE_MODE_TRACING = 4,    /* Full tracing (default) */
} domain_trace_mode_t;

/* Node-policy — WHICH ranks perform a per-node capability measurement of the node
 * (HIP/CUDA GPU-activity pool, energy). Resolved once per run (at startup;
 * energy: at first arm). See doc/node_singleton_measurement_design.md. */
typedef enum {
  PINSIGHT_NODEPOLICY_OFF = 0,         /* skip everywhere                          */
  PINSIGHT_NODEPOLICY_ON,              /* every rank measures/collects             */
  PINSIGHT_NODEPOLICY_ANYONE_PER_NODE, /* 1 arbitrary rank/node (lock-file)        */
  PINSIGHT_NODEPOLICY_LEADER_PER_NODE, /* 1 deterministic leader rank/node         */
  PINSIGHT_NODEPOLICY_ROTATE_PER_NODE, /* 1 rotating collector/node (Phase 3; HIP/CUDA) */
} pinsight_nodepolicy_t;

/* Runtime value = policy + optional param (rotate period ms; 0 unless ROTATE). */
typedef struct {
  pinsight_nodepolicy_t policy;
  int param;
} pinsight_nodepolicy_val_t;

/* A domain that is OFF stays OFF for the rest of the run (decision D68):
 * OFF means PInsight's hooks into the domain's runtime are removed as far as
 * that runtime allows (not attached to OpenMP, not subscribed to CUPTI, no
 * callbacks in Python), and a domain cannot be attached again later in every
 * runtime. STANDBY is the mode for a domain that is to be switched on later.
 *
 * domain_off_final[d] is set once PInsight has read its configuration at
 * start, and after every reload, for each domain whose mode is OFF then, and
 * by a window end action that sets a domain to OFF. Every place that writes a mode asks
 * pinsight_domain_mode_request() first: it returns 0, with one message, when
 * the domain is OFF for good and the new mode is another one. */
extern unsigned char domain_off_final[MAX_NUM_DOMAINS];
extern int pinsight_domain_mode_request(int domain, domain_trace_mode_t mode);
extern void pinsight_config_note_off(void);
/* A window end action sets domain d's mode: the one place for both callers,
 * the control thread and the program's thread whose region reached
 * max_num_traces. @return 1 if the mode was switched. */
extern int pinsight_domain_window_end(int domain, domain_trace_mode_t mode);

/* True if domain is active (MONITORING or TRACING — does lexgion work) */
#define DOMAIN_TRACE_ACTIVE(mode) ((mode) >= PINSIGHT_TRACE_MODE_MONITORING)
/* True if domain should emit LTTng tracepoints */
#define PINSIGHT_SHOULD_TRACE(domain)                                          \
  (domain_trace_config[domain].mode == PINSIGHT_TRACE_MODE_TRACING)
/* True if tool is alive (STANDBY, MONITORING, or TRACING — can be activated) */
#define DOMAIN_TRACE_ALIVE(mode) ((mode) >= PINSIGHT_TRACE_MODE_STANDBY)

/* Convert mode enum to string — eliminates scattered ternary chains */
static inline const char *pinsight_trace_mode_str(domain_trace_mode_t mode) {
  switch (mode) {
  case PINSIGHT_TRACE_MODE_OFF:
    return "OFF";
  case PINSIGHT_TRACE_MODE_STANDBY:
    return "STANDBY";
  case PINSIGHT_TRACE_MODE_MONITORING:
    return "MONITORING";
  case PINSIGHT_TRACE_MODE_TRACING:
    return "TRACING";
  default:
    return "NONE";
  }
}

/* ---- Sampling instrument config — [Domain.sampling] sections -------------
 * (sampler_impl_plan.md S1a; hybrid design REV 10/12.) One per domain,
 * independent of the trace-mode ladder above. All keys parse from S1;
 * `output` and `overhead_budget` are stored but inactive until A1/O4.
 * `sampler_thread` and `process_fraction` are LATCHED at probe start —
 * not hot-reloadable; a reload that changes them warns and keeps the
 * running values. */
typedef enum {
  PINSIGHT_SAMPLING_OUTPUT_RECORD = 0, /* emit sample records (default) */
  PINSIGHT_SAMPLING_OUTPUT_PROFILE = 1, /* A1: in-memory aggregation */
  PINSIGHT_SAMPLING_OUTPUT_BOTH = 2,
} domain_sampling_output_t;

typedef struct pinsight_sampling_config {
  volatile unsigned int interval_us; /* THE switch: 0 = disabled (default) */
  int sampler_thread_own;            /* 0 = shared (default), 1 = own */
  volatile unsigned int max_depth;   /* stack-walk cap, default 128 */
  volatile float overhead_budget_pct; /* 0 = unset; O4 control loop */
  volatile int output;               /* domain_sampling_output_t */
  float process_fraction;            /* (0,1], default 1.0; one draw at start */
} domain_sampling_config_t;
extern domain_sampling_config_t domain_sampling_config[MAX_NUM_DOMAINS];
extern void domain_sampling_config_seed_defaults(void);
#define PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH 128

/**
 * The domain trace config that specifies the events on/off for the
 * domain
 */
typedef struct domain_trace_config { // The trace config for a domain
  volatile domain_trace_mode_t
      mode; // Domain operating mode (OFF/STANDBY/MONITORING/TRACING)
  volatile domain_trace_mode_t
      last_mode; // Previous mode (for transition detection, zero-init = NONE)
  volatile unsigned long int
      events; // The default event config for the domain, initially copied from
              // domain_info->events
  volatile int mode_change_fired; // Once-per-domain latch: set when a window
                                  // end action has set the mode (or was
                                  // refused, the domain being OFF for good);
                                  // reset by a reload that changes the mode
                                  // or has [RESET Domain.tracing], and at the
                                  // end of an action that sets a TRACING mode
                                  // (a new window begins)
  // Parsed node-policy values, indexed the same as domain_info.nodepolicy_keys[].
  // Set from [Domain.tracing]; defaults copied from the DSL-declared defaults.
  volatile pinsight_nodepolicy_val_t nodepolicy[MAX_NUM_NODEPOLICY_KEYS];
  // On/off settings, bit i = domain_info.setting_keys[i]. Set from
  // [Domain.tracing]; defaults from the DSL-declared defaults.
  volatile unsigned int settings;
  // calling_context of [Domain.tracing], 1 = on; holds only while the key is
  // the domain's own (PINSIGHT_KEY_CALLING_CONTEXT). What a record takes is
  // lexgion_trace_config_t.calling_context_on.
  unsigned char calling_context;
} domain_trace_config_t;
extern domain_trace_config_t domain_trace_config[MAX_NUM_DOMAINS];
extern punit_trace_config_t *domain_punit_trace_config[MAX_NUM_DOMAINS];

/* ---- Defaults for all domains: [Tracing.default], [Sampling.default] -----
 * The value of a key in a domain is, in this order: the domain's own (written
 * in [Domain.tracing] / [Domain.sampling], by PINSIGHT_TRACE_<DOMAIN> /
 * PINSIGHT_SAMPLING_<DOMAIN>, or by a window end action that names the
 * domain); the value written in the default section of the same kind; the
 * built-in value.
 *
 * The value in effect stays where every reader finds it today,
 * domain_trace_config[d].mode and domain_sampling_config[d]. What is added
 * is which keys are a domain's own, the values of the two default sections,
 * and pinsight_config_resolve_defaults(), which sets the value in effect of
 * each key that is not the domain's own. It runs after a whole file is
 * parsed, so the order of the sections in the file does not matter.
 *
 * The keys this holds for, one bit each: */
#define PINSIGHT_KEY_TRACE_MODE (1u << 0)
#define PINSIGHT_KEY_INTERVAL_US (1u << 1)
#define PINSIGHT_KEY_SAMPLER_THREAD (1u << 2)
#define PINSIGHT_KEY_MAX_DEPTH (1u << 3)
#define PINSIGHT_KEY_OVERHEAD_BUDGET (1u << 4)
#define PINSIGHT_KEY_OUTPUT (1u << 5)
#define PINSIGHT_KEY_PROCESS_FRACTION (1u << 6)
#define PINSIGHT_KEY_CALLING_CONTEXT (1u << 7)
#define PINSIGHT_KEYS_TRACING                                                  \
  (PINSIGHT_KEY_TRACE_MODE | PINSIGHT_KEY_CALLING_CONTEXT)
#define PINSIGHT_KEYS_SAMPLING                                                 \
  (PINSIGHT_KEY_INTERVAL_US | PINSIGHT_KEY_SAMPLER_THREAD |                    \
   PINSIGHT_KEY_MAX_DEPTH | PINSIGHT_KEY_OVERHEAD_BUDGET |                     \
   PINSIGHT_KEY_OUTPUT | PINSIGHT_KEY_PROCESS_FRACTION)

typedef struct pinsight_config_defaults {
  unsigned int written;           /* the keys the two sections have written */
  domain_trace_mode_t trace_mode; /* [Tracing.default] */
  unsigned char calling_context;  /* [Tracing.default], 1 = on */
  domain_sampling_config_t sampling; /* [Sampling.default] */
} pinsight_config_defaults_t;
extern pinsight_config_defaults_t config_defaults;

/* The keys that are domain d's own. Written by the control thread (reload,
 * window end action) and by a thread of the program whose region ends a window
 * (pinsight_domain_window_end), so each write is one atomic operation; the
 * sampler threads read one bit (pinsight_config_key_is_own). */
extern volatile unsigned int domain_own_keys[MAX_NUM_DOMAINS];
static inline void pinsight_config_own_keys_set(int domain, unsigned int keys) {
  __atomic_or_fetch(&domain_own_keys[domain], keys, __ATOMIC_RELAXED);
}
static inline void pinsight_config_own_keys_clear(int domain,
                                                  unsigned int keys) {
  __atomic_and_fetch(&domain_own_keys[domain], ~keys, __ATOMIC_RELAXED);
}
static inline int pinsight_config_key_is_own(int domain, unsigned int key) {
  return (domain_own_keys[domain] & key) != 0;
}
/* 1 if domain d's value of `key` comes from the default section. */
static inline int pinsight_config_key_from_default(int domain,
                                                   unsigned int key) {
  return !(domain_own_keys[domain] & key) && (config_defaults.written & key);
}
void pinsight_config_resolve_defaults(void);

/* Count-trigger policy that ends a TRACING window via max_num_traces.
 *   first  = the first region to reach its cap fires (default; today's behavior).
 *   all    = fire when every region THIS THREAD has seen has capped (per-thread;
 *            the first thread to satisfy it trips the global latch).
 *   anchor = reserved, NOT yet implemented (a user-named region caps). The parser
 *            rejects this keyword for now. Enum so adding it later is additive. */
typedef enum window_end_trigger {
  TRIGGER_FIRST  = 0, /* default (zero-initialized) */
  TRIGGER_ALL    = 1,
  TRIGGER_ANCHOR = 2, /* reserved */
} window_end_trigger_t;

/**
 * Unified window_end_action action: handles both regular mode switching
 * (e.g. MONITORING, OpenMP:OFF) and INTROSPECT with timeout/script.
 *
 * For non-INTROSPECT: mode[] specifies per-domain target modes, introspect == 0
 * For INTROSPECT:     introspect == 1, introspect_pause_duration/introspect_script
 * set, mode[] specifies per-domain resume modes after introspection.
 */
typedef struct window_end_action {
  domain_trace_mode_t mode[MAX_NUM_DOMAINS]; // target mode per domain
                                                // (NONE = no change)
  int introspect;              // 1 = introspect before switching modes
  int introspect_pause_duration;      // >0: pause N seconds, 0: no pause, <0: wait
                               // indefinitely for SIGUSR1
  char introspect_script[256]; // script to invoke ("-" or "" = none)
  volatile int fired;          // latch: set by first lexgion to fire,
                               // prevents duplicate triggers in same cycle
  volatile unsigned int generation; // incremented each cyclic INTROSPECT cycle;
                                    // lexgions compare against their local
                                    // introspect_gen to auto-reset trace_counter
  window_end_trigger_t trigger;     // count-policy for the count trigger
                                    // (default TRIGGER_FIRST = 0)
  int window_timeout_sec;           // >0: wall-clock deadline (sec) ending the
                                    // TRACING window; 0/absent = disabled (default)
  // Phase 2 §6.9.6: per-domain device_activity target at window end
  // ("HIP:device_activity=off"). np_set[d]=1 → write np_target[d] into the
  // domain's device_activity nodepolicy value; trace_mode is left untouched
  // (that is the point: host-on / activity-off per window).
  pinsight_nodepolicy_val_t np_target[MAX_NUM_DOMAINS];
  unsigned char np_set[MAX_NUM_DOMAINS];
  // Sampler plan B.4: per-domain sampling-interval target at window end
  // ("Python:sampling=1000"; numeric only, 0 disables — no "off" keyword).
  // sampling_set[d]=1 → write sampling_target[d] into the domain's
  // [Domain.sampling] interval_us and kick the sampler framework.
  unsigned int sampling_target[MAX_NUM_DOMAINS];
  unsigned char sampling_set[MAX_NUM_DOMAINS];
} window_end_action_t;

/**
 * A lexgion trace config includes the triple (trace_starts_at, max_num_traces,
 * tracing_rate) for rate-limit tracing, and the event on/off config for each
 * domain constrained by the given punit sets of one or multiple domains.
 */
typedef struct lexgion_trace_config {
  int domain_punit_set_set; // The flag to indicate whether the domain_punits is
                            // set
  domain_punit_set_t
      domain_punits[MAX_NUM_DOMAINS]; // The punit set for this trace config
  struct { // The event setting for each domain of this lexgion
    int set;
    unsigned long int events;
  } domain_events[MAX_NUM_DOMAINS];

  // rate trace config triple: trace_starts_at, max_num_traces, tracing_rate
  unsigned int trace_starts_at; // integer: the number of execution of the
                                // region before tracing starts.
  unsigned int max_num_traces;  // integer: total number of traces to be
                                // collected
  unsigned int tracing_rate; // integer: the rate an execution is traced, e.g.
                             // 10 for 1 trace per 10 execution of the region.
  void *codeptr;
  int removed; // The flag to indicate whether this lexgion(address) trace
               // config is removed.
               //  When it is removed , the object may still exist in the array
               //  but should not be used.

  /* Named lexgion fields. Empty name ("") means address-based config.
   * Named configs have codeptr==NULL and name[0]!='\0'. domain_index==-1
   * means match any domain; otherwise the config only matches that domain. */
  char name[128];         /* co_qualname, kernel name, MPI func, or "" */
  char filename_hint[64]; /* optional: source file basename for disambiguation */
  int domain_index;       /* -1 = any domain; else must match lexgion class */

  /* Parser bookkeeping: the parse pass (see config_parse_gen in
   * trace_config_parse.c) in which this entry's event switches were last
   * initialised from the domain switches. Not used at runtime. */
  unsigned int inherit_gen;

  // Auto-trigger: switch domain modes when max_num_traces is reached
  window_end_action_t end_action;

  /* calling_context = on | off: whether the records of a region carry the
   * node of their calling context (calling_context.h).
   * `calling_context` is what this section has written, one of
   * PINSIGHT_CC_UNSET, _OFF, _ON. `calling_context_on` is the value in
   * effect: bit d is the value for a region of domain d that takes this
   * config. It is set for every config when a file has been read
   * (pinsight_config_resolve_calling_context), from the first that has
   * written the key of: the region's own section, [Lexgion(Domain).default],
   * [Lexgion.default], [Domain.tracing], [Tracing.default]; off if none has.
   * The more specific section wins in both directions, which differs from an
   * event switch, where the domain is the master. */
  unsigned char calling_context;
  unsigned int calling_context_on;
} lexgion_trace_config_t;
#define PINSIGHT_CC_UNSET 0
#define PINSIGHT_CC_OFF 1
#define PINSIGHT_CC_ON 2
void pinsight_config_resolve_calling_context(void);
/* A copy of [Lexgion.default] is the start of every other lexgion config;
 * what that section wrote for calling_context is not part of the start. */
static inline void
lexgion_config_from_default(lexgion_trace_config_t *lc,
                            const lexgion_trace_config_t *def) {
  *lc = *def;
  lc->calling_context = PINSIGHT_CC_UNSET;
  lc->calling_context_on = 0;
}

// Default rate trace config: trace every execution,
// no limit on the number of traces, start from the first execution
#define DEFAULT_TRACE_START 0
#define DEFAULT_TRACE_MAX -1
#define DEFAULT_TRACE_RATE 1

extern lexgion_trace_config_t all_lexgion_trace_config[];
extern lexgion_trace_config_t *lexgion_default_trace_config;
extern lexgion_trace_config_t *lexgion_domain_default_trace_config;
extern lexgion_trace_config_t *lexgion_trace_config;
extern int num_lexgion_trace_configs;
extern unsigned int
    config_change_counter; /* bumped on every reconfig to invalidate
                                cached trace_config in lexgions */
extern void pinsight_load_config(char *filepath);
void parse_config_file(char *filename);
extern int find_domain_index(const char *name);

// Unified parser for window_end_action values:
// "MONITORING", "OpenMP:OFF,MPI:MONITORING",
// "INTROSPECT:60:script.sh[:TRACING]"
extern int parse_window_end_action(const char *val, window_end_action_t *out);

// Check whether the current execution punit id's match the domain_punit_set
// constraints
extern int domain_punit_set_match(domain_punit_set_t *domain_punit_set);

// Data structure for storing domain info, event info, punit info
typedef struct domain_info {
  char name[16];
  struct subdomain {
    char name[16];
    unsigned long int events; // The events that are categorized into this
                              // subdomain (a big map to specify which events)
  } subdomains[16];           // Max 16 subdomains
  int num_subdomains;

  struct event {
    int native_id; // The id that is mapped to the native ID of the event for
                   // each domain
    char name[64];
    int subdomain; // Events can be categorized into subdomains, such as MPI
                   // p2p, collective, sync, etc; or OpenMP parallel, task,
                   // target, etc
    void *callback;
    unsigned char valid; /* 1 if this event_table slot is valid, 0 if unused
                            (sparse IDs) */
  } event_table[MAX_NUM_DOMAIN_EVENTS]; // max 63 events (b.c. the BitSet we use
                                        // for event config
  int num_events;     /* number of events declared (dense count) */
  int event_id_upper; /* iteration upper bound: max_event_id + 1 */

  unsigned long int
      eventInstallStatus; // For setting whether the event is enabled or not

  domain_trace_mode_t starting_mode;
  struct punit {
    char name[16];
    unsigned int low; // should be 0
    unsigned int high;
    union {
      int (*func0)(void);   // function pointer to get the current punit id
      int (*func1)(void *); // function pointer to get the current punit id
    } punit_id_func;
    void *arg;   // argument to be passed to the punit_id_func.func1
    int num_arg; // 0 or 1 argument for the punit_id_func,
  } punits[MAX_NUM_PUNIT_KINDS]; // max 4 punit kinds
  int num_punits;
  // Node-policy keys this domain declares via TRACE_NODEPOLICY (e.g. HIP/CUDA
  // "device_activity"). Name + DSL-declared default; the runtime value lives in
  // domain_trace_config_t.nodepolicy[] at the same index.
  struct nodepolicy_key {
    char name[32];
    pinsight_nodepolicy_t dflt;
  } nodepolicy_keys[MAX_NUM_NODEPOLICY_KEYS];
  int num_nodepolicy_keys;
  // On/off settings this domain declares via TRACE_SETTING (e.g. Python
  // "trace_during_import"). Name + DSL-declared default; the runtime value is
  // bit <index> of domain_trace_config_t.settings.
  struct setting_key {
    char name[32];
    int dflt;
  } setting_keys[MAX_NUM_SETTING_KEYS];
  int num_setting_keys;
} domain_info_t;
extern int num_domain;
extern struct domain_info domain_info_table[MAX_NUM_DOMAINS];

// Serialization functions
extern void dsl_print_domain_info(struct domain_info *d);
extern void print_domain_info(FILE *out);
extern void print_domain_config(FILE *out);
extern void print_lexgion_trace_config(FILE *out);
extern void pinsight_load_config(char *filepath);
extern void pinsight_invalidate_config_mtime(void);

// ---- Effective-config dump cache (WS1 manifest — ws1_manifest_design.md §2.8)
// Round-trippable in-memory dump of the EFFECTIVE config (domain config + app
// knobs; NOT the file bytes) and its FNV-1a 64 hash. Refreshed automatically
// at the end of EVERY pinsight_load_config (initial load and reloads).
// SWMR: the buffer belongs to the load callers (constructor, control thread);
// any thread may read the hash via the atomic getter (relaxed — a plain mov).
extern void pinsight_config_dump_refresh(void);
// Published hash; 0 = not yet computed. Emitted as `pinsight.config_hash`.
extern uint64_t pinsight_config_hash_get(void);
// Cached dump buffer (content of pinsight_config.<hash>.txt). WRITER SIDE
// ONLY (control-thread file flush) — never call from burst/app threads.
extern const char *pinsight_config_dump_get(size_t *lenp);

// ---- Node-policy (device_activity / energy measure) ---------------------
// Parse "off|on|anyone_per_node|leader_per_node|rotate_per_node[:<ms>]"
// (case-insensitive). Unknown/NULL -> {dflt, 0}. rotate suffix -> {ROTATE, ms}.
extern pinsight_nodepolicy_val_t
pinsight_parse_nodepolicy(const char *val, pinsight_nodepolicy_t dflt);
extern const char *pinsight_nodepolicy_str(pinsight_nodepolicy_t p);
// Index of nodepolicy key <key> in domain <domain_index>, or -1. Parser/init use.
extern int pinsight_get_nodepolicy_index(int domain_index, const char *key);
extern int pinsight_get_setting_index(int domain_index, const char *key);
extern unsigned int pinsight_default_settings(int domain_index);
// Does THIS process perform measurement <lockname> under <policy>? 1=yes, 0=skip.
// Handles OFF/ON/ANYONE/LEADER (ROTATE falls back to LEADER in Phase 1). Cached
// per <lockname> (incl. any held flock fd).
extern int pinsight_node_role(const char *lockname, pinsight_nodepolicy_t policy);
// Local rank within node, published by the MPI wrapper (-1 until set / no MPI).
extern int pinsight_mpi_local_rank;
// Ranks per node (node-local comm size), published by the MPI wrapper (-1 unknown).
extern int pinsight_mpi_ranks_per_node;
// Local rank of THIS process within its node: launcher env chain
// (FLUX_TASK_LOCAL_ID/SLURM_LOCALID/...) -> MPI-published value -> -1 unknown.
extern int pinsight_local_rank(void);
// Ranks per node: MPI-published -> env (SLURM_NTASKS_PER_NODE) -> -1 unknown.
extern int pinsight_ranks_per_node(void);
// Energy node-singleton policy (default OFF — energy is opt-in, 2026-07-31).
// Set by env PINSIGHT_MEASURE_ENERGY or [Energy] measure; read by energy.c
// (off<->armed reloadable; variant latched at first arm). Defined here (not
// energy.c) so the standalone config-parser test links without energy.c.
extern pinsight_nodepolicy_t energy_measure_policy;
// [Manifest] interval seconds (WS1 §2.4); default 10, 0 = no periodic bursts.
extern int manifest_interval_sec;
// [Manifest] libraries = on | off; default on. Read at every burst.
extern int manifest_libraries;

// --------------------------------------------------------
// Safe environment variable query functions
extern long env_get_long(const char *varname, long default_value);
unsigned long env_get_ulong(const char *varname, unsigned long default_value);

#endif // CONFIG_TRACE_CONFIG_H
