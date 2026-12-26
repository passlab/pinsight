#include "app_knob.h"
#include "trace_config.h"
#include "pinsight_config.h"
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <strings.h>
#ifdef PINSIGHT_MPI
#include "trace_domain_MPI.h"
#endif

#ifdef PINSIGHT_OPENMP
#include "trace_domain_OpenMP.h"
#endif

#ifdef PINSIGHT_CUDA
#include "trace_domain_CUDA.h"
#endif

#ifdef PINSIGHT_PYTHON
#include "trace_domain_Python.h"
#endif

#ifdef PINSIGHT_HIP
#include "trace_domain_HIP.h"
#endif

#ifdef PINSIGHT_LAYOUT_PAD
/* Layout-perturbation probe — see roctracer_callback.c twin. Shifts the
 * hot per-event-read config arrays below by PINSIGHT_LAYOUT_PAD bytes. */
__attribute__((used)) static char pinsight_layout_pad_cfg[PINSIGHT_LAYOUT_PAD] = {1};
#endif
struct domain_info domain_info_table[MAX_NUM_DOMAINS];
domain_trace_config_t domain_trace_config[MAX_NUM_DOMAINS];
domain_sampling_config_t domain_sampling_config[MAX_NUM_DOMAINS];

/* Seed [Domain.sampling] defaults for all domains ([Domain.sampling]
 * parsing overrides them). interval 0 = sampling disabled — opt-in by
 * design (hybrid design REV 10: a nonzero compiled default would make
 * default STANDBY runs sample). Called from initial_setup_config
 * and from test harnesses that bypass it. */
void domain_sampling_config_seed_defaults(void) {
  for (int i = 0; i < MAX_NUM_DOMAINS; i++) {
    domain_sampling_config[i].interval_us = 0;
    domain_sampling_config[i].sampler_thread_own = 0;
    domain_sampling_config[i].max_depth = PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH;
    domain_sampling_config[i].overhead_budget_pct = 0.0f;
    domain_sampling_config[i].output = PINSIGHT_SAMPLING_OUTPUT_RECORD;
    domain_sampling_config[i].process_fraction = 1.0f;
  }
}
punit_trace_config_t *domain_punit_trace_config[MAX_NUM_DOMAINS];
int num_domain = 0;

/* [Tracing.default] and [Sampling.default] (trace_config.h) */
pinsight_config_defaults_t config_defaults;
volatile unsigned int domain_own_keys[MAX_NUM_DOMAINS];

/* OFF is final (D68, see trace_config.h) */
unsigned char domain_off_final[MAX_NUM_DOMAINS];
static int config_initial_done = 0; /* the configuration at start is read */

int pinsight_domain_mode_request(int domain, domain_trace_mode_t mode) {
  if (!domain_off_final[domain] || mode == PINSIGHT_TRACE_MODE_OFF)
    return 1;
  fprintf(stderr,
          "PInsight: the %s domain is OFF for the rest of the run; the request "
          "for %s is ignored (use STANDBY for a domain that is to be switched "
          "on later)\n",
          domain_info_table[domain].name, pinsight_trace_mode_str(mode));
  return 0;
}

void pinsight_config_note_off(void) {
  for (int d = 0; d < num_domain; d++)
    if (domain_trace_config[d].mode == PINSIGHT_TRACE_MODE_OFF)
      domain_off_final[d] = 1;
}

int pinsight_domain_window_end(int domain, domain_trace_mode_t mode) {
  domain_trace_config_t *dc = &domain_trace_config[domain];
  domain_trace_mode_t old_mode = dc->mode;
  if (mode == PINSIGHT_TRACE_MODE_NONE || mode == old_mode ||
      dc->mode_change_fired)
    return 0;
  int switched = pinsight_domain_mode_request(domain, mode);
  if (switched) {
    /* the domain's own value from now on: a reload does not put the mode of
     * [Tracing.default] back */
    pinsight_config_own_keys_set(domain, PINSIGHT_KEY_TRACE_MODE);
    /* final now, not when the control thread notes it: a reload that is
     * handled together with this action runs before that */
    if (mode == PINSIGHT_TRACE_MODE_OFF)
      domain_off_final[domain] = 1;
    dc->last_mode = old_mode;
    __atomic_store_n(&dc->mode, mode, __ATOMIC_SEQ_CST);
  }
  /* The action is done for this domain, also when the domain is OFF for good:
   * the control thread, which runs after the program's thread, does not ask
   * again, and the window's timer sees that the window has ended. */
  dc->mode_change_fired = 1;
  return switched;
}

/* Set the value in effect of every key that is not the domain's own: the
 * default section's value if it wrote the key, the built-in value if not.
 * Called when a whole config file has been parsed. A changed mode is noted
 * like one written in the domain's own section, so the control thread
 * applies it the same way. */
void pinsight_config_resolve_defaults(void) {
  unsigned int w = config_defaults.written;
  const domain_sampling_config_t *ds = &config_defaults.sampling;
  for (int d = 0; d < num_domain; d++) {
    unsigned int own = domain_own_keys[d];
    if (!(own & PINSIGHT_KEY_TRACE_MODE)) {
      domain_trace_mode_t old_mode = domain_trace_config[d].mode;
      domain_trace_mode_t new_mode = (w & PINSIGHT_KEY_TRACE_MODE)
                                         ? config_defaults.trace_mode
                                         : domain_info_table[d].starting_mode;
      if (new_mode != old_mode && pinsight_domain_mode_request(d, new_mode)) {
        domain_trace_config[d].last_mode = old_mode;
        domain_trace_config[d].mode = new_mode;
      }
    }
    domain_sampling_config_t *sc = &domain_sampling_config[d];
    if (!(own & PINSIGHT_KEY_INTERVAL_US))
      sc->interval_us = (w & PINSIGHT_KEY_INTERVAL_US) ? ds->interval_us : 0;
    if (!(own & PINSIGHT_KEY_SAMPLER_THREAD))
      sc->sampler_thread_own =
          (w & PINSIGHT_KEY_SAMPLER_THREAD) ? ds->sampler_thread_own : 0;
    if (!(own & PINSIGHT_KEY_MAX_DEPTH))
      sc->max_depth = (w & PINSIGHT_KEY_MAX_DEPTH)
                          ? ds->max_depth
                          : PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH;
    if (!(own & PINSIGHT_KEY_OVERHEAD_BUDGET))
      sc->overhead_budget_pct =
          (w & PINSIGHT_KEY_OVERHEAD_BUDGET) ? ds->overhead_budget_pct : 0.0f;
    if (!(own & PINSIGHT_KEY_OUTPUT))
      sc->output = (w & PINSIGHT_KEY_OUTPUT) ? ds->output
                                             : PINSIGHT_SAMPLING_OUTPUT_RECORD;
    if (!(own & PINSIGHT_KEY_PROCESS_FRACTION))
      sc->process_fraction =
          (w & PINSIGHT_KEY_PROCESS_FRACTION) ? ds->process_fraction : 1.0f;
  }
}

/* The value of calling_context in effect, for every lexgion config and
 * every domain (trace_config.h, lexgion_trace_config_t). Called when a file
 * has been read, so the order of the sections in the file does not matter. */
void pinsight_config_resolve_calling_context(void) {
  /* what a region of domain d takes when no Lexgion section says anything */
  unsigned char base[MAX_NUM_DOMAINS];
  int any_on = 0;
  for (int d = 0; d < num_domain; d++) {
    if (domain_own_keys[d] & PINSIGHT_KEY_CALLING_CONTEXT)
      base[d] = domain_trace_config[d].calling_context;
    else if (config_defaults.written & PINSIGHT_KEY_CALLING_CONTEXT)
      base[d] = config_defaults.calling_context;
    else
      base[d] = 0;
    if (lexgion_default_trace_config->calling_context != PINSIGHT_CC_UNSET)
      base[d] =
          (lexgion_default_trace_config->calling_context == PINSIGHT_CC_ON);
  }
  unsigned int on = 0;
  for (int d = 0; d < num_domain; d++)
    on |= (unsigned int)base[d] << d;
  lexgion_default_trace_config->calling_context_on = on;
  any_on |= (on != 0);

  /* [Lexgion(d).default]: only bit d is read */
  unsigned int dflt = 0;
  for (int d = 0; d < num_domain; d++) {
    lexgion_trace_config_t *dl = &lexgion_domain_default_trace_config[d];
    unsigned int v =
        (dl->codeptr != NULL && dl->calling_context != PINSIGHT_CC_UNSET)
            ? (dl->calling_context == PINSIGHT_CC_ON)
            : base[d];
    dl->calling_context_on = v << d;
    dflt |= v << d;
  }
  any_on |= (dflt != 0);

  /* the sections of regions: their own value for every domain, else what
   * the domain's regions take */
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    lexgion_trace_config_t *lc = &lexgion_trace_config[i];
    if (lc->calling_context == PINSIGHT_CC_UNSET)
      lc->calling_context_on = dflt;
    else
      lc->calling_context_on =
          (lc->calling_context == PINSIGHT_CC_ON) ? ~0u : 0u;
    any_on |= (lc->calling_context_on != 0 && !lc->removed);
  }
#ifndef PINSIGHT_CALLING_CONTEXT
  static int warned = 0;
  if (any_on && !warned) {
    warned = 1;
    fprintf(stderr,
            "PInsight Warning: calling_context = on has no effect: "
            "this library is built without PINSIGHT_CALLING_CONTEXT.\n");
  }
#else
  (void)any_on;
#endif
}

lexgion_trace_config_t
    all_lexgion_trace_config[MAX_NUM_DOMAINS + MAX_NUM_LEXGIONS + 1];
lexgion_trace_config_t *lexgion_default_trace_config =
    &all_lexgion_trace_config[0];
lexgion_trace_config_t *lexgion_domain_default_trace_config =
    &all_lexgion_trace_config[1];
lexgion_trace_config_t *lexgion_trace_config =
    &all_lexgion_trace_config[1 + MAX_NUM_DOMAINS];
int num_lexgion_trace_configs = 0;
unsigned int config_change_counter = 2;

#ifdef PINSIGHT_CUDA
static inline int pinsight_cuda_runtime_available(void);
#endif
#ifdef PINSIGHT_HIP
static inline int pinsight_hip_runtime_available(void);
#endif

/**
 * Check whether the current execution punit id's are in the punit id set or not
 * of the domain_punit_set
 * @param domain_punit_set: the pointer to the domain_punit_set of all domains
 * (not just a single domain)
 * @return 1 if the current execution punit id's are in the punit id set or not
 * of the domain_punit_set, 0 otherwise
 */
int domain_punit_set_match(domain_punit_set_t *domain_punit_set) {
  int i;
  int match = 0;
  for (i = 0; i < num_domain; i++) {
    if (!domain_punit_set[i].set)
      continue;
    // check whether the current execution punit id is in the punit id set
    struct domain_info *d = &domain_info_table[i];
    domain_punit_set_t *dpst = &domain_punit_set[i];
    int k;
    for (k = 0; k < d->num_punits; k++) {
      if (!dpst->punit[k].set)
        continue; // this punit kind is not constrained in this trace config
      int punit_id;
      if (d->punits[k].num_arg == 0) {
        punit_id = d->punits[k].punit_id_func.func0();
      } else {
        punit_id = d->punits[k].punit_id_func.func1(d->punits[k].arg);
      }
      if (punit_id < d->punits[k].low || punit_id > d->punits[k].high ||
          !bitset_test(&dpst->punit[k].punit_ids, (size_t)punit_id)) {
        return 0;
      } else
        match = 1;
    }
  }
  return match;
}

/**
 * Given a codeptr, lookup a config struct object
 * @param codeptr the pointer to the codeptr
 * @return the pointer to the config struct object
 */
lexgion_trace_config_t *retrieve_lexgion_trace_config(const void *codeptr) {
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    lexgion_trace_config_t *config = &lexgion_trace_config[i];
    if (config->codeptr == codeptr) {
      if (config->removed) {
        return NULL;
      } else {
        return config;
      }
    }
  }
  return NULL;
}

void setup_config_env() {
  // 1. Override Domain Defaults
  for (int i = 0; i < num_domain; i++) {
    char env_var[256];
    struct domain_info *d = &domain_info_table[i];

    // Construct PINSIGHT_TRACE_<DOMAIN>
    snprintf(env_var, sizeof(env_var), "PINSIGHT_TRACE_%s", d->name);
    // Convert to uppercase "PINSIGHT_TRACE_" is 15 characters; thus start with
    // 15
    for (int j = 15; env_var[j]; j++)
      env_var[j] = toupper((unsigned char)env_var[j]);

    char *val = getenv(env_var);
    if (val) {
      /* the domain's own value: [Tracing.default] does not replace it */
      pinsight_config_own_keys_set(i, PINSIGHT_KEY_TRACE_MODE);
      if (strcasecmp(val, "OFF") == 0 || strcasecmp(val, "FALSE") == 0 ||
          strcmp(val, "0") == 0) {
        domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_OFF;
      } else if (strcasecmp(val, "STANDBY") == 0) {
        domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_STANDBY;
      } else if (strcasecmp(val, "MONITORING") == 0 ||
                 strcasecmp(val, "MONITOR") == 0) {
        domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_MONITORING;
      } else {
        /* ON, TRACING, TRUE, 1, or any unrecognized → full tracing */
        domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_TRACING;
      }
    }
  }

  // 1b. Sampling instrument: PINSIGHT_SAMPLING_<DOMAIN> = <interval_us>
  // (0 = disabled). Counterpart of PINSIGHT_TRACE_<DOMAIN> for the sample
  // path — env-only deployments can enable sampling without a config file.
  for (int i = 0; i < num_domain; i++) {
    char senv_var[256];
    struct domain_info *sd = &domain_info_table[i];
    snprintf(senv_var, sizeof(senv_var), "PINSIGHT_SAMPLING_%s", sd->name);
    for (int j = 18; senv_var[j]; j++) /* "PINSIGHT_SAMPLING_" = 18 chars */
      senv_var[j] = toupper((unsigned char)senv_var[j]);
    char *sval = getenv(senv_var);
    if (sval) {
      long v = atol(sval);
      if (v < 0) {
        fprintf(stderr, "PInsight Warning: %s='%s' invalid — sampling "
                        "disabled (0)\n", senv_var, sval);
        v = 0;
      }
      domain_sampling_config[i].interval_us = (unsigned int)v;
      pinsight_config_own_keys_set(i, PINSIGHT_KEY_INTERVAL_US);
    }
  }

  // 2. Override Lexgion Window
  // PINSIGHT_WINDOW=start:max:rate:window_timeout[:end_action_string]
  //   window_timeout = wall-clock seconds ending the window (0 = disabled)
  // end_action_string can be:
  //   MONITORING | OpenMP:MONITORING | OpenMP:MONITORING,MPI:OFF
  //   INTROSPECT:60:script.sh[:TRACING] | Python:sampling=1000
  // (the window is a cross-instrument concept — its action may flip
  // sampling — hence no TRACE word; renamed from PINSIGHT_TRACE_WINDOW,
  // all aliases removed 2026-10-14.)
  char *win_env = getenv("PINSIGHT_WINDOW");
  if (win_env) {
    // Parse first 4 numeric fields separated by ':'
    int start = 0, max = 0, rate = 0, window = 0;
    int count = sscanf(win_env, "%d:%d:%d:%d", &start, &max, &rate, &window);
    if (count >= 1)
      lexgion_default_trace_config->trace_starts_at = start;
    if (count >= 2)
      lexgion_default_trace_config->max_num_traces = max;
    if (count >= 3)
      lexgion_default_trace_config->tracing_rate = rate;
    if (count >= 4)
      lexgion_default_trace_config->end_action.window_timeout_sec = window;

    // Find the 5th field (end_action string): skip past the 4th ':'
    char *p = (char *)win_env;
    int colons = 0;
    while (*p && colons < 4) {
      if (*p == ':')
        colons++;
      p++;
    }
    // p now points to the start of the end_action string (or '\0')
    if (colons == 4 && *p) {
      parse_window_end_action(p, &lexgion_default_trace_config->end_action);
    }
  }
}

/* The last file loaded. The time in nanoseconds: a script may write the file
 * twice within a second. */
static char last_config_name[4096];
static struct timespec last_config_mtime;

/* Signal handler and config_reload_requested have been moved to
 * pinsight_control_thread.c. The control thread now handles all
 * config reloading and mode switching centrally. */

int pinsight_load_config(char *filepath) {
  if (!filepath) {
    /* PINSIGHT_CONFIG_FILE: the file configures BOTH instruments
     * (PINSIGHT_TRACE_CONFIG_FILE alias removed 2026-10-14). */
    filepath = getenv("PINSIGHT_CONFIG_FILE");
  }

  // Fallback: check default config file in current working directory
  int using_fallback = 0;
  if (!filepath) {
    filepath = "pinsight_trace_config.txt";
    using_fallback = 1;
  }

  /* opened first: NFS checks the file's attributes with the server then, and
   * stat alone may give the time of an earlier version */
  int loaded = 0;
  struct stat st;
  int fd = open(filepath, O_RDONLY);
  int err = (fd < 0 || fstat(fd, &st) != 0);
  if (fd >= 0)
    close(fd);
  if (err) {
    // Only warn if the user explicitly specified the file
    if (!using_fallback) {
      fprintf(stderr, "WARNING: Cannot stat config file '%s': %s\n", filepath,
              strerror(errno));
    }
  } else if (strcmp(filepath, last_config_name) == 0 &&
             st.st_mtim.tv_sec == last_config_mtime.tv_sec &&
             st.st_mtim.tv_nsec == last_config_mtime.tv_nsec) {
    return 0;
  } else {
    loaded = 1;
    snprintf(last_config_name, sizeof(last_config_name), "%s", filepath);
    last_config_mtime = st.st_mtim;
    /* odd while the sections are written. One writer, so no atomic add; the
     * fences keep the order (on x86-64 for the compiler only) */
    config_change_counter++;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    // Reset domain-default codeptr so the parser can eagerly re-initialize
    // [Lexgion(Domain).default] entries.  Domains without an explicit section
    // in the config file will remain NULL and be auto-filled below.
    for (int i = 0; i < num_domain; i++) {
      lexgion_domain_default_trace_config[i].codeptr = NULL;
    }
    /* Invalidate named lexgion configs before re-parsing. Named entries have
     * name[0]!='\0' and codeptr==NULL. Marking them removed here ensures stale
     * bindings are not used after reload. The name_resolved_gen mismatch caused
     * by config_change_counter++ below drives each callback to re-set
     * lgp->name, which then re-matches against the freshly parsed named entries. */
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].name[0])
        lexgion_trace_config[i].removed = 1;
    }
    parse_config_file(filepath);

    // Fill domain defaults: combine global lexgion default (rate triple) with
    // each domain's default event config for domains not explicitly configured
    // by the user via [Lexgion(Domain).default] sections.
    for (int i = 0; i < num_domain; i++) {
      lexgion_trace_config_t *dlg = &lexgion_domain_default_trace_config[i];
      if (dlg->codeptr != NULL) {
        // User provided a [Lexgion(Domain).default] for this domain
        // during parsing; do not overwrite.
        continue;
      }
      // Combine global lexgion default with domain event config
      lexgion_config_from_default(dlg, lexgion_default_trace_config);
      // Set non-NULL marker (convention: domain index + 1)
      dlg->codeptr = (void *)(uintptr_t)(i + 1);
      // Merge this domain's default event config
      dlg->domain_events[i].set = 1;
      dlg->domain_events[i].events = domain_trace_config[i].events;
    }
    /* the domain defaults are complete now */
    pinsight_config_resolve_calling_context();

    __atomic_thread_fence(__ATOMIC_RELEASE);
    config_change_counter++; /* even: the new configuration */
  }

  /* a domain that this reload switched to OFF stays OFF (at start the
   * environment variables are still to be read: initial_setup_config) */
  if (config_initial_done)
    pinsight_config_note_off();

  /* Refresh the effective-config dump cache unconditionally — covers the
   * initial load, reloads, and the no-file/defaults case. Cheap in-memory
   * formatting; deterministic (same state -> same hash). */
  pinsight_config_dump_refresh();
  return loaded;
}

/* ---- Effective-config dump cache (WS1 manifest — ws1_manifest_design.md
 * §2.8). Contract in trace_config.h: the buffer belongs to the load callers
 * (constructor / control thread, never concurrent); the hash is readable
 * from any thread via the atomic getter. ---- */
static char *config_dump_buf = NULL;
static size_t config_dump_len = 0;
static uint64_t config_dump_hash = 0; /* atomic access; 0 = not computed */

void pinsight_config_dump_refresh(void) {
  char *buf = NULL;
  size_t len = 0;
  FILE *f = open_memstream(&buf, &len);
  if (!f)
    return;
  print_domain_config(f);
  pinsight_print_knob_config(f);
  fclose(f);
  if (!buf)
    return;
  uint64_t h = 0xcbf29ce484222325ULL; /* FNV-1a 64 */
  for (size_t i = 0; i < len; i++)
    h = (h ^ (uint64_t)(unsigned char)buf[i]) * 0x100000001b3ULL;
  free(config_dump_buf);
  config_dump_buf = buf;
  config_dump_len = len;
  __atomic_store_n(&config_dump_hash, h, __ATOMIC_RELAXED);
}

uint64_t pinsight_config_hash_get(void) {
  return __atomic_load_n(&config_dump_hash, __ATOMIC_RELAXED);
}

const char *pinsight_config_dump_get(size_t *lenp) {
  if (lenp)
    *lenp = config_dump_len;
  return config_dump_buf;
}

void initial_setup_config() {
#ifdef PINSIGHT_OPENMP
  register_OpenMP_trace_domain();
  // OpenMP support is initialized by ompt_start_tool() callback that is
  // implemented in ompt_callback.c, thus we do not need to initialize here.
#endif
#ifdef PINSIGHT_MPI
  register_MPI_trace_domain();
#endif
#ifdef PINSIGHT_CUDA
  if (pinsight_cuda_runtime_available()) {
    register_CUDA_trace_domain();
  }
#endif
#ifdef PINSIGHT_PYTHON
  register_Python_trace_domain();
#endif
#ifdef PINSIGHT_HIP
  if (pinsight_hip_runtime_available()) {
    register_HIP_trace_domain();
  }
#endif

  // Initialize the default domain trace configs by copying from
  // domain_info_table that has the installed events and starting mode
  int i;
  for (i = 0; i < num_domain; i++) {
    domain_trace_config[i].events =
        domain_info_table[i].eventInstallStatus;
    domain_trace_config[i].mode_change_fired = 0;
    domain_trace_config[i].mode = domain_info_table[i].starting_mode;
    domain_trace_config[i].last_mode = PINSIGHT_TRACE_MODE_NONE;
    domain_off_final[i] = 0;
    // Seed node-policy values from the DSL-declared defaults ([Domain.tracing]
    // parsing overrides them).
    for (int k = 0; k < domain_info_table[i].num_nodepolicy_keys; k++) {
      domain_trace_config[i].nodepolicy[k].policy =
          domain_info_table[i].nodepolicy_keys[k].dflt;
      domain_trace_config[i].nodepolicy[k].param = 0;
    }
    domain_trace_config[i].settings = pinsight_default_settings(i);
  }
  domain_sampling_config_seed_defaults();

  // Initialize the default lexgion trace config
  lexgion_default_trace_config->codeptr = NULL;
  lexgion_default_trace_config->tracing_rate =
      DEFAULT_TRACE_RATE; // trace every execution
  lexgion_default_trace_config->trace_starts_at =
      DEFAULT_TRACE_START; // start tracing from the first execution
  lexgion_default_trace_config->max_num_traces =
      DEFAULT_TRACE_MAX; // unlimited traces
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));

  // Mark the default lexgion trace config for each domain as empty config
  // codeptr: NULL: empty config
  //          i+1: lexgion_default + domain_default
  //          i+2: overwritten by user specified lexgion domain default in the
  //          config file
  for (int i = 0; i < num_domain; i++) {
    lexgion_domain_default_trace_config[i].codeptr =
        NULL; // NULL for empty config
  }

  config_initial_done = 0;
  pinsight_load_config(NULL);
  setup_config_env();
  /* The modes PInsight starts with are known: a domain that is OFF now is OFF
   * for the rest of the run (D68). */
  pinsight_config_note_off();
  config_initial_done = 1;
  config_change_counter = 2; /* the first window */

  /* Never-fires guard: the 'all' count policy fires only once every region this
   * thread has seen has capped; if a region is rare/never re-reached the TRACING
   * window may never end. Recommend a window_timeout backstop. 'first' always
   * fires, so it needs no warning. (Warn only; do not error or inject a default.) */
  {
    window_end_action_t *ma = &lexgion_default_trace_config->end_action;
    if (ma->trigger == TRIGGER_ALL && ma->window_timeout_sec <= 0) {
      fprintf(stderr, "PInsight WARNING: window_end_trigger='all' with no "
                      "window_timeout — the tracing window may never end if a "
                      "region is rare or never re-reached. Consider setting "
                      "window_timeout.\n");
    }
  }

  /* NOTE: the Python domain is not held in STANDBY at startup. No
   * sys.monitoring callback is registered until the launcher's activate(),
   * so nothing can be recorded before then in any mode. Import activity after
   * activate() is skipped by the callbacks unless trace_during_import is on (see
   * "The trace_during_import setting" in pysysmon_callback.c). */

  /* Signal handler is now installed by pinsight_control_thread_start()
   * in enter_exit.c — no need to call pinsight_install_signal_handler() here. */

#ifdef PINSIGHT_PRINT_CONFIG
  // Print domain info
  for (int di = 0; di < num_domain; di++) {
    struct domain_info *d = &domain_info_table[di];
    dsl_print_domain_info(d);
  }
  print_domain_config(stdout);
  print_lexgion_trace_config(stdout);
  pinsight_print_knob_config(stdout);
#endif
}

#ifdef PINSIGHT_CUDA
static inline int pinsight_cuda_runtime_available(void) {
  static int cached = -1;
  if (cached != -1) {
    return cached;
  }
  void *handle = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (!handle) {
    handle = dlopen("libcuda.so", RTLD_LAZY | RTLD_LOCAL);
  }
  if (!handle) {
    fprintf(
        stderr,
        "[PInsight WARNING] CUDA support was compiled in, but libcuda.so is "
        "not available on this system. CUDA tracing will be disabled.\n");
    cached = 0;
    return 0;
  }
  dlclose(handle);
  cached = 1;
  return 1;
}
#endif

#ifdef PINSIGHT_HIP
static inline int pinsight_hip_runtime_available(void) {
  static int cached = -1;
  if (cached != -1) {
    return cached;
  }
  void *handle = dlopen("libroctracer64.so", RTLD_LAZY | RTLD_LOCAL);
  if (!handle) {
    handle = dlopen("libroctracer64.so.4", RTLD_LAZY | RTLD_LOCAL);
  }
  if (!handle) {
    fprintf(
        stderr,
        "[PInsight WARNING] HIP support was compiled in, but libroctracer64.so "
        "is not available on this system. HIP tracing will be disabled.\n");
    cached = 0;
    return 0;
  }
  dlclose(handle);
  cached = 1;
  return 1;
}
#endif

/*
 * Pretty-print a domain into a file:
 *      <domain>_trace_config.install
 */
void dsl_print_domain_info(struct domain_info *d) {
  if (!d)
    return;

  char filename[256];
  snprintf(filename, sizeof(filename), "%s_trace_config.install", d->name);

  FILE *fp = fopen(filename, "w");
  if (!fp) {
    fprintf(stderr, "dsl_print_domain_info: cannot open file %s\n", filename);
    return;
  }

  /* [Domain.default] section: trace_mode and punit ranges */
  const char *mode_str = pinsight_trace_mode_str(d->starting_mode);
  fprintf(fp, "[%s.default]\n", d->name);
  fprintf(fp, "    trace_mode = %s\n", mode_str);
  for (int i = 0; i < d->num_punits; ++i) {
    struct punit *p = &d->punits[i];
    fprintf(fp, "    %s.%s = (%u, %u)\n", d->name, p->name, p->low, p->high);
  }
  for (int i = 0; i < d->num_setting_keys; ++i)
    fprintf(fp, "    %s = %s\n", d->setting_keys[i].name,
            d->setting_keys[i].dflt ? "on" : "off");
  fprintf(fp, "\n");

  /* [Domain(subdomain).tracing] sections: events with on/off status
   * (informational — the parser does not consume subdomain sections) */
  for (int s = 0; s < d->num_subdomains; ++s) {
    struct subdomain *sub = &d->subdomains[s];

    fprintf(fp, "[%s(%s).tracing]\n", d->name, sub->name);

    for (int eid = 0; eid < d->event_id_upper; ++eid) {
      struct event *ev = &d->event_table[eid];
      if (!ev->valid)
        continue;
      if (ev->subdomain != s)
        continue;

      int enabled = (d->eventInstallStatus >> eid) & 1;
      fprintf(fp, "    %s = %s\n", ev->name, enabled ? "on" : "off");
    }

    fprintf(fp, "\n");
  }

  fclose(fp);
}

// Helper to print domain punit set
// filter_domain_idx: -1 for all.
// exclude_mode: 0 = include only filter_domain_idx, 1 = exclude
// filter_domain_idx
static void print_punit_set_filtered(FILE *out, domain_punit_set_t *set_array,
                                     int *first_printed, int filter_domain_idx,
                                     int exclude_mode) {
  for (int di = 0; di < num_domain; di++) {
    // Apply Filter
    if (filter_domain_idx >= 0) {
      if (exclude_mode && di == filter_domain_idx)
        continue;
      if (!exclude_mode && di != filter_domain_idx)
        continue;
    }

    if (set_array[di].set) {
      struct domain_info *target_domain = &domain_info_table[di];
      int has_punits = 0;
      for (int pi = 0; pi < target_domain->num_punits; pi++) {
        if (set_array[di].punit[pi].set) {
          has_punits = 1;
          if (*first_printed == 0) {
            *first_printed = 1;
          } else {
            fprintf(out, ", ");
          }

          BitSet *bs = &set_array[di].punit[pi].punit_ids;
          char *range_str = bitset_to_rangestring(bs);
          if (range_str) {
            fprintf(out, "%s.%s(%s)", target_domain->name,
                    target_domain->punits[pi].name, range_str);
            free(range_str);
          } else {
            fprintf(out, "%s.%s()", target_domain->name,
                    target_domain->punits[pi].name);
          }
        }
      }
    }
  }
}

void print_domain_config(FILE *out) {
  if (!out)
    return;

  /* The two default sections, as written: only the keys they have set.
   * Nothing is printed for a config without them, so its dump (and its
   * hash) is what it was before these sections existed. */
  unsigned int w = config_defaults.written;
  if (w & PINSIGHT_KEYS_TRACING) {
    fprintf(out, "[Tracing.default]\n");
    if (w & PINSIGHT_KEY_TRACE_MODE)
      fprintf(out, "    trace_mode = %s\n",
              pinsight_trace_mode_str(config_defaults.trace_mode));
    if (w & PINSIGHT_KEY_CALLING_CONTEXT)
      fprintf(out, "    calling_context = %s\n",
              config_defaults.calling_context ? "on" : "off");
    fprintf(out, "\n");
  }
  if (w & PINSIGHT_KEYS_SAMPLING) {
    const domain_sampling_config_t *ds = &config_defaults.sampling;
    fprintf(out, "[Sampling.default]\n");
    if (w & PINSIGHT_KEY_INTERVAL_US)
      fprintf(out, "    interval_us = %u\n", ds->interval_us);
    if (w & PINSIGHT_KEY_SAMPLER_THREAD)
      fprintf(out, "    sampler_thread = %s\n",
              ds->sampler_thread_own ? "own" : "shared");
    if (w & PINSIGHT_KEY_MAX_DEPTH)
      fprintf(out, "    max_depth = %u\n", ds->max_depth);
    if (w & PINSIGHT_KEY_OVERHEAD_BUDGET)
      fprintf(out, "    overhead_budget = %g%%\n",
              (double)ds->overhead_budget_pct);
    if (w & PINSIGHT_KEY_OUTPUT)
      fprintf(out, "    output = %s\n",
              ds->output == PINSIGHT_SAMPLING_OUTPUT_PROFILE ? "profile"
              : ds->output == PINSIGHT_SAMPLING_OUTPUT_BOTH  ? "both"
                                                             : "record");
    if (w & PINSIGHT_KEY_PROCESS_FRACTION)
      fprintf(out, "    process_fraction = %g\n", (double)ds->process_fraction);
    fprintf(out, "\n");
  }

  /* Each domain's sections show the values in effect. A key the domain
   * takes from a default section has a comment line above it. */
#define DUMP_FROM_DEFAULT(domain, key, name, section)                          \
  do {                                                                         \
    if (pinsight_config_key_from_default(domain, key))                         \
      fprintf(out, "    # %s: from [%s]\n", name, section);                    \
  } while (0)

  for (int i = 0; i < num_domain; i++) {
    struct domain_info *d = &domain_info_table[i];
    const char *mode_str = pinsight_trace_mode_str(domain_trace_config[i].mode);
    fprintf(out, "[%s.tracing]\n", d->name);
    DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_TRACE_MODE, "trace_mode",
                      "Tracing.default");
    fprintf(out, "    trace_mode = %s\n", mode_str);
    /* as written: a config without the key has the dump it had before */
    if (pinsight_config_key_is_own(i, PINSIGHT_KEY_CALLING_CONTEXT))
      fprintf(out, "    calling_context = %s\n",
              domain_trace_config[i].calling_context ? "on" : "off");
    for (int p = 0; p < d->num_punits; p++) {
      struct punit *pu = &d->punits[p];
      fprintf(out, "    %s.%s = (%u, %u)\n", d->name, pu->name, pu->low,
              pu->high);
    }
    unsigned long current_events = domain_trace_config[i].events;
    for (int k = 0; k < d->num_events; k++) {
      if (strlen(d->event_table[k].name) == 0)
        continue;
      if (k >= 64)
        break;
      int on = (current_events >> k) & 1;
      fprintf(out, "    %s = %s\n", d->event_table[k].name, on ? "on" : "off");
    }
    fprintf(out, "\n");

    /* [Domain.sampling] — the sampling instrument (independent of modes).
     * Always emitted so the WS1 config hash captures sampling settings. */
    domain_sampling_config_t *sc = &domain_sampling_config[i];
    fprintf(out, "[%s.sampling]\n", d->name);
    DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_INTERVAL_US, "interval_us",
                      "Sampling.default");
    fprintf(out, "    interval_us = %u\n", sc->interval_us);
    DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_SAMPLER_THREAD, "sampler_thread",
                      "Sampling.default");
    fprintf(out, "    sampler_thread = %s\n",
            sc->sampler_thread_own ? "own" : "shared");
    DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_MAX_DEPTH, "max_depth",
                      "Sampling.default");
    fprintf(out, "    max_depth = %u\n", sc->max_depth);
    if (sc->overhead_budget_pct > 0.0f) {
      DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_OVERHEAD_BUDGET, "overhead_budget",
                        "Sampling.default");
      fprintf(out, "    overhead_budget = %g%%\n",
              (double)sc->overhead_budget_pct);
    }
    DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_OUTPUT, "output", "Sampling.default");
    fprintf(out, "    output = %s\n",
            sc->output == PINSIGHT_SAMPLING_OUTPUT_PROFILE  ? "profile"
            : sc->output == PINSIGHT_SAMPLING_OUTPUT_BOTH   ? "both"
                                                            : "record");
    if (sc->process_fraction < 1.0f) {
      DUMP_FROM_DEFAULT(i, PINSIGHT_KEY_PROCESS_FRACTION, "process_fraction",
                        "Sampling.default");
      fprintf(out, "    process_fraction = %g\n", (double)sc->process_fraction);
    }
    fprintf(out, "\n");

    punit_trace_config_t *curr = domain_punit_trace_config[i];
    while (curr) {
      // Part 1: [Target]
      fprintf(out, "[");
      int first = 0;
      // Print ONLY the target domain punits
      print_punit_set_filtered(out, curr->domain_punits, &first, i, 0);
      fprintf(out, "]");

      // : PunitSet (constraints from other domains)
      first = 0;
      // Check if there are other domains to print
      // We can buffer it or just check if anything WOULD be printed, but
      // `print_punit_set` modifies stream. Let's use a temp buffer or just
      // print a separator if lexgion_set_top_trace_bitneeded? Simpler: Print
      // comma/colon logic inside? No. Let's check if others exist.
      int others_exist = 0;
      for (int k = 0; k < num_domain; k++) {
        if (k == i)
          continue;
        if (curr->domain_punits[k].set) {
          // Check if it has punits
          for (int p = 0; p < domain_info_table[k].num_punits; p++)
            if (curr->domain_punits[k].punit[p].set)
              others_exist = 1;
        }
      }

      if (others_exist) {
        fprintf(out, " : ");
        first = 0; // Reset for this section
        print_punit_set_filtered(out, curr->domain_punits, &first, i, 1);
      }

      fprintf(out, "\n");

      unsigned long p_events = curr->events;
      for (int k = 0; k < d->num_events; k++) {
        if (strlen(d->event_table[k].name) == 0)
          continue;
        if (k >= 64)
          break;
        int on = (p_events >> k) & 1;
        fprintf(out, "    %s = %s\n", d->event_table[k].name,
                on ? "on" : "off");
      }
      fprintf(out, "\n");
      curr = curr->next;
    }
  }
#undef DUMP_FROM_DEFAULT
}

// Helper to print a single lexgion config entry with the given header
static void print_single_lexgion_config(FILE *out, lexgion_trace_config_t *lg,
                                        const char *header) {
  fprintf(out, "%s\n", header);

  fprintf(out, "    trace_starts_at = %d\n", lg->trace_starts_at);
  fprintf(out, "    max_num_traces = %d\n", lg->max_num_traces);
  fprintf(out, "    tracing_rate = %d\n", lg->tracing_rate);
  if (lg->calling_context != PINSIGHT_CC_UNSET) /* as written */
    fprintf(out, "    calling_context = %s\n",
            lg->calling_context == PINSIGHT_CC_ON ? "on" : "off");
  {
    window_end_action_t *ma = &lg->end_action;
    if (ma->introspect) {
      fprintf(out, "    window_end_action = INTROSPECT:%d:%s",
              ma->introspect_pause_duration,
              ma->introspect_script[0] ? ma->introspect_script : "-");
      // Print resume mode (use first domain's mode as representative)
      int has_resume = 0;
      for (int d = 0; d < num_domain; d++) {
        if (ma->mode[d] != PINSIGHT_TRACE_MODE_NONE) {
          has_resume = 1;
          break;
        }
      }
      if (has_resume) {
        // Check if all domains have the same resume mode
        domain_trace_mode_t common = ma->mode[0];
        int all_same = 1;
        for (int d = 1; d < num_domain; d++) {
          if (ma->mode[d] != common) {
            all_same = 0;
            break;
          }
        }
        if (all_same && common != PINSIGHT_TRACE_MODE_NONE) {
          const char *mode_str = pinsight_trace_mode_str(common);
          fprintf(out, ":%s", mode_str);
        }
      }
      fprintf(out, "\n");
    } else {
      int has_end_action = 0;
      for (int d = 0; d < num_domain; d++) {
        if (ma->mode[d] != PINSIGHT_TRACE_MODE_NONE) {
          has_end_action = 1;
          break;
        }
      }
      if (has_end_action) {
        fprintf(out, "    window_end_action =");
        int first = 1;
        for (int d = 0; d < num_domain; d++) {
          if (ma->mode[d] != PINSIGHT_TRACE_MODE_NONE) {
            const char *mode_str = pinsight_trace_mode_str(ma->mode[d]);
            if (!first)
              fprintf(out, ",");
            fprintf(out, " %s:%s", domain_info_table[d].name, mode_str);
            first = 0;
          }
        }
        fprintf(out, "\n");
      }
    }
  }

  for (int di = 0; di < num_domain; di++) {
    if (lg->domain_events[di].set) {
      struct domain_info *d = &domain_info_table[di];
      unsigned long evt = lg->domain_events[di].events;
      for (int k = 0; k < d->num_events; k++) {
        if (strlen(d->event_table[k].name) == 0)
          continue;
        if (k >= 64)
          break;
        int on = (evt >> k) & 1;
        fprintf(out, "    %s.%s = %s\n", d->name, d->event_table[k].name,
                on ? "on" : "off");
      }
    }
  }
  fprintf(out, "\n");
}

void print_lexgion_trace_config(FILE *out) {
  if (!out)
    return;

  // 1. Print global Lexgion.default
  print_single_lexgion_config(out, lexgion_default_trace_config,
                              "[Lexgion.default]");

  // 2. Print domain-specific Lexgion(Domain).default for each configured domain
  for (int di = 0; di < num_domain; di++) {
    lexgion_trace_config_t *dlg = &lexgion_domain_default_trace_config[di];
    if (dlg->codeptr != NULL) { // Non-NULL marker means it was configured
      char header[128];
      snprintf(header, sizeof(header), "[Lexgion(%s).default]",
               domain_info_table[di].name);
      print_single_lexgion_config(out, dlg, header);
    }
  }

  // 3. Print address-specific lexgion configs
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    lexgion_trace_config_t *lg = &lexgion_trace_config[i];

    // Build the header: [Lexgion(addr)] or [Lexgion(addr)] : PunitSet
    fprintf(out, "[Lexgion(%p)]", lg->codeptr);

    int has_any_punits = 0;
    for (int di = 0; di < num_domain; di++) {
      if (lg->domain_punits[di].set) {
        struct domain_info *d = &domain_info_table[di];
        for (int p = 0; p < d->num_punits; p++) {
          if (lg->domain_punits[di].punit[p].set)
            has_any_punits = 1;
        }
      }
    }

    if (has_any_punits) {
      fprintf(out, " : ");
      int printed_p = 0;
      for (int di = 0; di < num_domain; di++) {
        if (lg->domain_punits[di].set) {
          struct domain_info *d = &domain_info_table[di];
          for (int pi = 0; pi < d->num_punits; pi++) {
            if (lg->domain_punits[di].punit[pi].set) {
              if (printed_p)
                fprintf(out, ", ");
              printed_p = 1;

              BitSet *bs = &lg->domain_punits[di].punit[pi].punit_ids;
              char *range = bitset_to_rangestring(bs);
              if (range) {
                fprintf(out, "%s.%s(%s)", d->name, d->punits[pi].name, range);
                free(range);
              } else {
                fprintf(out, "%s.%s()", d->name, d->punits[pi].name);
              }
            }
          }
        }
      }
    }

    fprintf(out, "\n");

    fprintf(out, "    trace_starts_at = %d\n", lg->trace_starts_at);
    fprintf(out, "    max_num_traces = %d\n", lg->max_num_traces);
    fprintf(out, "    tracing_rate = %d\n", lg->tracing_rate);
    if (lg->calling_context != PINSIGHT_CC_UNSET) /* as written */
      fprintf(out, "    calling_context = %s\n",
              lg->calling_context == PINSIGHT_CC_ON ? "on" : "off");

    for (int di = 0; di < num_domain; di++) {
      if (lg->domain_events[di].set) {
        struct domain_info *d = &domain_info_table[di];
        unsigned long evt = lg->domain_events[di].events;
        for (int k = 0; k < d->num_events; k++) {
          if (strlen(d->event_table[k].name) == 0)
            continue;
          if (k >= 64)
            break;
          int on = (evt >> k) & 1;
          fprintf(out, "    %s.%s = %s\n", d->name, d->event_table[k].name,
                  on ? "on" : "off");
        }
      }
    }
    fprintf(out, "\n");
  }
}

long env_get_long(const char *varname, long default_value) {
  const char *str = getenv(varname);
  long out = default_value;
  // strtol segfaults if given a NULL ptr. Check before use!
  if (str != NULL) {
    out = strtol(str, NULL, 0);
  }
  // Error occurred in parsing, return default value.
  if (errno == EINVAL || errno == ERANGE) {
    out = default_value;
  }
  return out;
}

unsigned long env_get_ulong(const char *varname, unsigned long default_value) {
  const char *str = getenv(varname);
  unsigned long out = default_value;
  // strtoul segfaults if given a NULL ptr. Check before use!
  if (str != NULL) {
    out = strtoul(str, NULL, 0);
  }
  // Error occurred in parsing, return default value.
  if (errno == EINVAL || errno == ERANGE) {
    out = default_value;
  }
  return out;
}

// ============================================================
// Node-policy resolution (device_activity / energy measure).
// Resolved once at startup (per-run). WHO measures; the domain mode / windowing
// is orthogonal. See doc/node_singleton_measurement_design.md.
// ============================================================

// Local rank within node, published by the MPI wrapper (§6.5); -1 if unknown.
int pinsight_mpi_local_rank = -1;
// Ranks per node, published by the MPI wrapper (§6.5); -1 if unknown.
int pinsight_mpi_ranks_per_node = -1;

// Energy node-singleton policy. Default OFF (2026-07-31): energy is an
// independent, opt-in collection subsystem ([Energy] measure or env
// PINSIGHT_MEASURE_ENERGY), so a preloaded process with all domains OFF stays
// fully dormant — no backend init, no ambient work.
// Defined here so the standalone config-parser test links without energy.c.
pinsight_nodepolicy_t energy_measure_policy = PINSIGHT_NODEPOLICY_OFF;

// [Manifest] interval seconds (WS1 §2.4): periodic manifest-burst cadence.
// Default 10; 0 = startup/transition-only. Periodic arming is additionally
// gated by the dormancy rule (any domain != OFF or energy measure != off),
// evaluated by the control thread. No on/off key — session-level provider
// enablement is the switch.
int manifest_interval_sec = 10;
// [Manifest] libraries = on | off: whether a burst lists the loaded objects
// (one manifest_library record each). Default on: a trace without the list
// cannot turn the addresses of code in shared libraries into names later.
int manifest_libraries = 1;

const char *pinsight_nodepolicy_str(pinsight_nodepolicy_t p) {
  switch (p) {
  case PINSIGHT_NODEPOLICY_OFF:            return "off";
  case PINSIGHT_NODEPOLICY_ON:             return "on";
  case PINSIGHT_NODEPOLICY_ANYONE_PER_NODE:return "anyone_per_node";
  case PINSIGHT_NODEPOLICY_LEADER_PER_NODE:return "leader_per_node";
  case PINSIGHT_NODEPOLICY_ROTATE_PER_NODE:return "rotate_per_node";
  default:                                 return "off";
  }
}

pinsight_nodepolicy_val_t
pinsight_parse_nodepolicy(const char *val, pinsight_nodepolicy_t dflt) {
  pinsight_nodepolicy_val_t r = {dflt, 0};
  if (!val) return r;
  while (*val == ' ' || *val == '\t') val++;
  const char *colon = strchr(val, ':');
  size_t n = colon ? (size_t)(colon - val) : strlen(val);
  char base[64];
  if (n >= sizeof(base)) n = sizeof(base) - 1;
  memcpy(base, val, n);
  base[n] = '\0';
  while (n > 0 && (base[n - 1] == ' ' || base[n - 1] == '\t' ||
                   base[n - 1] == '\r' || base[n - 1] == '\n'))
    base[--n] = '\0';

  if (strcasecmp(base, "off") == 0)
    r.policy = PINSIGHT_NODEPOLICY_OFF;
  else if (strcasecmp(base, "on") == 0)
    r.policy = PINSIGHT_NODEPOLICY_ON;
  else if (strcasecmp(base, "anyone_per_node") == 0)
    r.policy = PINSIGHT_NODEPOLICY_ANYONE_PER_NODE;
  else if (strcasecmp(base, "leader_per_node") == 0)
    r.policy = PINSIGHT_NODEPOLICY_LEADER_PER_NODE;
  else if (strcasecmp(base, "rotate_per_node") == 0) {
    r.policy = PINSIGHT_NODEPOLICY_ROTATE_PER_NODE;
    r.param = colon ? atoi(colon + 1) : 0;
    if (r.param <= 0) r.param = 1000; /* default period ms */
  } else {
    fprintf(stderr, "PInsight: unknown nodepolicy value '%s' — using '%s'\n",
            base, pinsight_nodepolicy_str(dflt));
    r.policy = dflt;
  }
  return r;
}

int pinsight_get_setting_index(int domain_index, const char *key) {
  if (domain_index < 0 || domain_index >= num_domain) return -1;
  domain_info_t *d = &domain_info_table[domain_index];
  for (int i = 0; i < d->num_setting_keys; i++)
    if (strcmp(d->setting_keys[i].name, key) == 0) return i;
  return -1;
}

/* The DSL-declared defaults of a domain's on/off settings, as a bit mask */
unsigned int pinsight_default_settings(int domain_index) {
  unsigned int mask = 0;
  if (domain_index < 0 || domain_index >= num_domain) return 0;
  domain_info_t *d = &domain_info_table[domain_index];
  for (int i = 0; i < d->num_setting_keys; i++)
    if (d->setting_keys[i].dflt) mask |= 1U << i;
  return mask;
}

int pinsight_get_nodepolicy_index(int domain_index, const char *key) {
  if (domain_index < 0 || domain_index >= num_domain) return -1;
  struct domain_info *d = &domain_info_table[domain_index];
  for (int i = 0; i < d->num_nodepolicy_keys; i++)
    if (strcmp(d->nodepolicy_keys[i].name, key) == 0) return i;
  return -1;
}

typedef enum { NODE_UNKNOWN = -1, NODE_NONLEADER = 0, NODE_LEADER = 1 }
    node_leader_status_t;

/* Node-topology environment, one row per launcher, in probe order.
 *
 * The two columns are counterparts and are consumed as a pair by the
 * rotate_per_node policies ((t/period) % ranks_per_node == local_rank), so keep
 * them together: adding a launcher means filling in BOTH cells, and a missing
 * cell is visible here rather than as a silently degraded policy.  That is how
 * the local-size column came to be missing entirely — local rank was read from
 * four launchers while local size was read only from Slurm, so a plain `mpirun`
 * run knew its rank but not the size and rotate_per_node quietly fell back to
 * leader_per_node.
 *
 * size == NULL means "this launcher's local-size variable is not known/verified"
 * (Flux: FLUX_TASK_LOCAL_ID exists, its size counterpart was not verified on
 * hardware, so Flux relies on the MPI-published value filled in at MPI_Init). */
static const struct {
  const char *rank;
  const char *size;
} launcher_topology_env[] = {
    {"FLUX_TASK_LOCAL_ID", NULL},
    {"SLURM_LOCALID", "SLURM_NTASKS_PER_NODE"},
    {"OMPI_COMM_WORLD_LOCAL_RANK", "OMPI_COMM_WORLD_LOCAL_SIZE"},
    {"MPI_LOCALRANKID", "MPI_LOCALNRANKS"},
};
#define N_LAUNCHER_ENV                                                         \
  (int)(sizeof(launcher_topology_env) / sizeof(launcher_topology_env[0]))

/* First variable in the column that is set and parses to >= min_valid; -1 if
 * none.  atoi() stops at '(', which handles Slurm's "4(x16)" form.  Values
 * below min_valid are skipped rather than returned, so one launcher's bogus
 * entry does not mask a good value from the next (local rank: min 0, since
 * rank 0 is valid; local size: min 1, since a zero-size node is not). */
static int topology_from_env(int want_size, int min_valid) {
  for (int i = 0; i < N_LAUNCHER_ENV; i++) {
    const char *name =
        want_size ? launcher_topology_env[i].size : launcher_topology_env[i].rank;
    if (!name)
      continue;
    const char *v = getenv(name);
    if (!v || !*v)
      continue;
    int n = atoi(v);
    if (n >= min_valid)
      return n;
  }
  return -1;
}

static int local_rank_from_env(void) {
  return topology_from_env(/*want_size=*/0, /*min_valid=*/0);
}

/* Public accessors (Phase 2 rotate needs these; leader election uses the same
 * sources internally). Env is authoritative-at-constructor; MPI-published
 * values fill in post-MPI_Init when no env var exists. */
int pinsight_local_rank(void) {
  int lr = local_rank_from_env();
  if (lr >= 0) return lr;
  return pinsight_mpi_local_rank; /* -1 if unknown */
}

/* NOTE: the env/MPI precedence here is the OPPOSITE of pinsight_local_rank()
 * above (env first, MPI second).  Left as-is deliberately for now -- see the
 * discussion of mixed-source pairs in the rotate policies -- but the two should
 * be reconciled; they are consumed together. */
int pinsight_ranks_per_node(void) {
  if (pinsight_mpi_ranks_per_node > 0) return pinsight_mpi_ranks_per_node;
  return topology_from_env(/*want_size=*/1, /*min_valid=*/1);
}

/* §4.3 chain: launcher env -> local-rank env -> MPI local rank -> UNKNOWN. */
static node_leader_status_t node_leader_status(void) {
  const char *v = getenv("PINSIGHT_NODE_LEADER");
  if (v && *v) return (atoi(v) == 1) ? NODE_LEADER : NODE_NONLEADER;
  int lr = local_rank_from_env();
  if (lr >= 0) return (lr == 0) ? NODE_LEADER : NODE_NONLEADER;
  if (pinsight_mpi_local_rank >= 0)
    return (pinsight_mpi_local_rank == 0) ? NODE_LEADER : NODE_NONLEADER;
  return NODE_UNKNOWN;
}

/* flock a node-local file; exactly one process/node wins & holds it. Cached. */
static int claim_node_singleton(const char *name) {
  static struct { char name[32]; int won; } cache[8];
  static int ncache = 0;
  for (int i = 0; i < ncache; i++)
    if (strcmp(cache[i].name, name) == 0) return cache[i].won;

  const char *user = getenv("USER");
  if (!user || !*user) user = "pinsight";
  char dir[256], path[400];
  snprintf(dir, sizeof(dir), "/tmp/%s", user);
  mkdir(dir, 0700); /* best-effort */
  snprintf(path, sizeof(path), "%s/pinsight_%s_singleton.lock", dir, name);

  int won = 0;
  int fd = open(path, O_CREAT | O_RDWR, 0600);
  if (fd >= 0) {
    won = (flock(fd, LOCK_EX | LOCK_NB) == 0) ? 1 : 0;
    if (!won) close(fd); /* winner keeps fd for process lifetime */
  }
  if (ncache < (int)(sizeof(cache) / sizeof(cache[0]))) {
    strncpy(cache[ncache].name, name, sizeof(cache[ncache].name) - 1);
    cache[ncache].won = won;
    ncache++;
  }
  return won;
}

int pinsight_node_role(const char *lockname, pinsight_nodepolicy_t policy) {
  static struct { char name[32]; int role; } cache[8];
  static int ncache = 0;
  for (int i = 0; i < ncache; i++)
    if (strcmp(cache[i].name, lockname) == 0) return cache[i].role;

  int role;
  switch (policy) {
  case PINSIGHT_NODEPOLICY_OFF:
    role = 0;
    break;
  case PINSIGHT_NODEPOLICY_ON:
    role = 1;
    break;
  case PINSIGHT_NODEPOLICY_ANYONE_PER_NODE:
    role = claim_node_singleton(lockname);
    break;
  case PINSIGHT_NODEPOLICY_LEADER_PER_NODE:
  case PINSIGHT_NODEPOLICY_ROTATE_PER_NODE: { /* Phase 1: rotate == leader */
    node_leader_status_t s = node_leader_status();
    role = (s == NODE_LEADER)      ? 1
           : (s == NODE_NONLEADER) ? 0
                                   : claim_node_singleton(lockname);
    break;
  }
  default:
    role = 0;
    break;
  }
  if (ncache < (int)(sizeof(cache) / sizeof(cache[0]))) {
    strncpy(cache[ncache].name, lockname, sizeof(cache[ncache].name) - 1);
    cache[ncache].role = role;
    ncache++;
  }
  return role;
}
