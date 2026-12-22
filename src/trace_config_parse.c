#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_knob.h"
#include "bitset.h"
#include "trace_config.h"

// Forward declarations
static int process_line(char *line);

/* Parse-pass counter, bumped at the start of every parse_config_file(). */
static unsigned int config_parse_gen = 0;
static int parse_section_header(char *line);
static void parse_key_value(char *line);
static int parse_domain_punit_spec(char *spec, int *domain_idx,
                                   int *punit_kind_idx, unsigned int *low,
                                   unsigned int *high);
static int parse_range_string(const char *range_str, unsigned int *low,
                              unsigned int *high, BitSet *range_mask);
static lexgion_trace_config_t *alloc_lexgion_config(void);
static lexgion_trace_config_t *get_or_create_address_lexgion_config(void *codeptr);
static lexgion_trace_config_t *get_or_create_named_lexgion_config(
    int domain_idx, const char *name, const char *filename_hint);
static punit_trace_config_t *
get_or_create_punit_config(int domain_idx, BitSet *punit_mask, int punit_kind,
                           unsigned int low, unsigned int high);

// State variables for parsing context of the four kinds of sections
typedef enum {
  SECTION_NONE,
  SECTION_DOMAIN_TRACING,
  SECTION_DOMAIN_SAMPLING,  /* [Domain.sampling] — the sampling instrument */
  SECTION_TRACING_DEFAULT,  /* [Tracing.default]: trace_mode for all domains */
  SECTION_SAMPLING_DEFAULT, /* [Sampling.default]: sampling keys for all */
  SECTION_DOMAIN_TRACING_PUNIT,
  SECTION_LEXGION_ADDRESS_NAME,
  SECTION_LEXGION_DEFAULT,
  SECTION_LEXGION_DOMAIN_DEFAULT,
  SECTION_KNOB,
  SECTION_ENERGY,  /* [Energy] — minimal: only `measure` for now */
  SECTION_MANIFEST /* [Manifest] — `interval`, `libraries` (WS1 §2.4; no
                      on/off key for the manifest as a whole) */
} SectionType;

typedef enum {
  ACTION_SET,   // Default: merge new settings with existing (or create new)
  ACTION_RESET, // Revert to computed/system defaults (*.default sections only,
                // no body)
  ACTION_REMOVE // Delete/disable config (Domain.punit and Lexgion(address)
                // only, no body)
} ConfigAction;

static SectionType current_section_type = SECTION_NONE;
static int current_domain_idx = -1;
static punit_trace_config_t *current_punit_config = NULL;
static lexgion_trace_config_t *current_lexgion_config = NULL;

// Multi-address Lexgion support: Lexgion(addr1, addr2, ...)
#define MAX_MULTI_LEXGION 64
static lexgion_trace_config_t *current_lexgion_configs[MAX_MULTI_LEXGION];
static int num_current_lexgion_configs = 0;

#define MAX_LINE_LENGTH 1024

// --- Utility Functions ---

static domain_trace_mode_t parse_trace_mode_value(const char *val) {
  if (strcasecmp(val, "OFF") == 0)
    return PINSIGHT_TRACE_MODE_OFF;
  if (strcasecmp(val, "STANDBY") == 0)
    return PINSIGHT_TRACE_MODE_STANDBY;
  if (strcasecmp(val, "MONITORING") == 0 || strcasecmp(val, "MONITOR") == 0)
    return PINSIGHT_TRACE_MODE_MONITORING;
  return PINSIGHT_TRACE_MODE_TRACING;
}

/**
 * Unified parser for window_end_action values.
 * Format: [INTROSPECT:<timeout>:<script>:][OFF|STANDBY|MONITOR|TRACE|<domain>:<mode>[,...]]
 *
 * Examples:
 *   "MONITORING"                                    -> mode[*]=MONITORING
 *   "OpenMP:OFF, MPI:MONITORING"                    -> per-domain modes
 *   "INTROSPECT:60:script.sh"                       -> introspect=1, modes unset (NONE)
 *   "INTROSPECT:60:script.sh:TRACING"               -> introspect=1, resume all TRACING
 *   "INTROSPECT:60:script.sh:OpenMP:STANDBY,CUDA:TRACE" -> introspect=1, per-domain resume
 *   "INTROSPECT:0:-"                                -> introspect indefinitely, no script
 *
 * Unspecified domains remain PINSIGHT_TRACE_MODE_NONE. The consumer is responsible
 * for applying a default policy (e.g., MONITORING) when mode[d] == NONE.
 *
 * Returns 0 on success, -1 on error.
 */
int parse_window_end_action(const char *val, window_end_action_t *out) {
  /* Parser only writes fields that the user explicitly specifies.
   * Caller is responsible for initializing the struct (e.g., = {0}). */

  const char *mode_str = val;  // points to the mode list portion

  if (strncasecmp(val, "INTROSPECT:", 11) == 0) {
    // INTROSPECT:timeout:script[:resume_modes]
    out->introspect = 1;
    const char *p = val + 11;

    // Parse timeout
    char *endptr;
    long timeout = strtol(p, &endptr, 10);
    out->introspect_pause_duration = (int)timeout; /* >0: timed, 0: no pause, <0: indefinite */

    // Expect ':' after timeout
    if (*endptr != ':') {
      fprintf(stderr, "PInsight config: invalid INTROSPECT syntax '%s', "
                      "expected INTROSPECT:timeout:script[:mode]\n", val);
      return -1;
    }
    p = endptr + 1;

    // Parse script (up to next ':' or end of string)
    const char *colon = strchr(p, ':');
    size_t len = colon ? (size_t)(colon - p) : strlen(p);
    if (len >= sizeof(out->introspect_script))
      len = sizeof(out->introspect_script) - 1;
    strncpy(out->introspect_script, p, len);
    out->introspect_script[len] = '\0';

    // Advance to resume mode string (or NULL if none)
    mode_str = colon ? colon + 1 : NULL;
  }

  // Parse mode list: shorthand ("MONITORING") or per-domain ("OpenMP:OFF,MPI:MONITORING")
  if (mode_str) {
    char val_copy[MAX_LINE_LENGTH];
    strncpy(val_copy, mode_str, sizeof(val_copy) - 1);
    val_copy[sizeof(val_copy) - 1] = '\0';

    char *saveptr;
    char *token = strtok_r(val_copy, ",", &saveptr);
    while (token) {
      char *trimmed = token;
      while (*trimmed == ' ') trimmed++;

      char *colon = strchr(trimmed, ':');
      if (colon) {
        // Explicit: "OpenMP:MONITORING"
        *colon = '\0';
        char *domain_name = trimmed;
        char *end = domain_name + strlen(domain_name) - 1;
        while (end > domain_name && *end == ' ') *end-- = '\0';

        char *ms = colon + 1;
        while (*ms == ' ') ms++;

        int d_idx = find_domain_index(domain_name);
        if (d_idx >= 0) {
          if (strncasecmp(ms, "device_activity=", 16) == 0) {
            /* Phase 2 §6.9.6: activity-only target — leaves trace_mode alone
             * so host tracing stays on (the state trace_mode can't express). */
            if (pinsight_get_nodepolicy_index(d_idx, "device_activity") >= 0) {
              out->np_target[d_idx] =
                  pinsight_parse_nodepolicy(ms + 16, PINSIGHT_NODEPOLICY_OFF);
              out->np_set[d_idx] = 1;
            } else {
              fprintf(stderr, "PInsight config: domain '%s' has no "
                              "device_activity key (window_end_action)\n",
                      domain_name);
            }
          } else if (strncasecmp(ms, "sampling=", 9) == 0) {
            /* Sampler plan B.4: numeric interval_us ONLY (0 disables).
             * Deliberately no "sampling=off" keyword — OFF is a trace_mode
             * word; two different "off" semantics in one action string
             * would mislead. */
            const char *num = ms + 9;
            char *endp;
            long v = strtol(num, &endp, 10);
            if (endp == num || *endp != '\0' || v < 0) {
              fprintf(stderr,
                      "PInsight config: invalid sampling target '%s' in "
                      "window_end_action (numeric interval_us only; 0 "
                      "disables)\n", ms);
            } else {
              out->sampling_target[d_idx] = (unsigned int)v;
              out->sampling_set[d_idx] = 1;
            }
          } else {
            out->mode[d_idx] = parse_trace_mode_value(ms);
          }
        } else {
          fprintf(stderr, "PInsight config: unknown domain '%s' in "
                          "window_end_action\n", domain_name);
        }
      } else {
        // Shorthand: "MONITORING" -> apply to all registered domains
        char *end = trimmed + strlen(trimmed) - 1;
        while (end > trimmed && *end == ' ') *end-- = '\0';

        domain_trace_mode_t m = parse_trace_mode_value(trimmed);
        for (int i = 0; i < num_domain; i++)
          out->mode[i] = m;
      }
      token = strtok_r(NULL, ",", &saveptr);
    }
  }

  /* Contradictory combo: an activity target only matters in TRACING; pairing it
   * with a mode change away from TRACING for the same domain is moot. */
  for (int d = 0; d < num_domain; d++) {
    if (out->np_set[d] && out->mode[d] != PINSIGHT_TRACE_MODE_NONE &&
        out->mode[d] != PINSIGHT_TRACE_MODE_TRACING) {
      fprintf(stderr,
              "PInsight config Warning: window_end_action sets both %s mode=%s "
              "and device_activity — the activity target has no effect outside "
              "TRACING\n",
              domain_info_table[d].name, pinsight_trace_mode_str(out->mode[d]));
    }
  }

  return 0;
}

static char *trim_whitespace(char *str) {
  char *end;
  while (isspace((unsigned char)*str))
    str++;
  if (*str == 0)
    return str;
  end = str + strlen(str) - 1;
  while (end > str && isspace((unsigned char)*end))
    end--;
  *(end + 1) = 0;
  return str;
}

// Parses "4, 6, 8-12" into a BitSet. Only relevant if we were using bitsets for
// single punit check, but the current struct punit_trace_config uses a BitSet
// for punit_ids. Returns 0 on success.
static int parse_range_list(const char *str, BitSet *mask) {
  return bitset_parse_ranges(mask, str);
}

// --- Parsing Logic ---

void parse_config_file(char *filename) {
  FILE *fp = fopen(filename, "r");
  if (!fp) {
    fprintf(stderr, "PInSight: Could not open trace configuration file %s.\n",
            filename);
    return;
  }

  // New parse pass: lexgion sections re-take the domain event switches the
  // first time they are seen in this pass (see lexgion_config_inherit_events).
  config_parse_gen++;

  // Reset parser state to avoid leaking state from previous calls
  current_section_type = SECTION_NONE;
  current_domain_idx = -1;
  current_lexgion_config = NULL;
  current_punit_config = NULL;
  num_current_lexgion_configs = 0;

  char line[MAX_LINE_LENGTH];
  int line_num = 0;
  while (fgets(line, sizeof(line), fp)) {
    line_num++;
    if (process_line(line) != 0) {
      fprintf(stderr, "PInSight: Error parsing config file %s at line %d: %s",
              filename, line_num, line);
      break;
    }
  }

  fclose(fp);

  /* The whole file is read: give every key that is not a domain's own the
   * value of [Tracing.default] / [Sampling.default], or the built-in one. */
  pinsight_config_resolve_defaults();
  /* (again in pinsight_load_config, once the domain defaults are filled) */
  pinsight_config_resolve_calling_context();
}

/* calling_context = on written for the Python domain alone: said once per
 * file. The Python records carry no calling context: at the rate of Python
 * function calls a stack walk per record is not affordable, and the context
 * of a Python function is the function records around it. The key is still
 * taken, so that a file written for a later version is read. */
static void warn_python_calling_context(int domain_idx, int on,
                                        const char *where) {
  static unsigned int warned_gen;
  if (!on || domain_idx < 0 ||
      strcmp(domain_info_table[domain_idx].name, "Python") != 0 ||
      warned_gen == config_parse_gen)
    return;
  warned_gen = config_parse_gen;
  fprintf(stderr,
          "PInsight Warning: calling_context = on in %s has no effect on the "
          "Python records, which carry no calling context: the context of a "
          "Python function is the function records around it. The OpenMP, "
          "MPI and CUDA records of a Python thread have theirs when the key "
          "is on for them.\n",
          where);
}

/* on | off | 1 | 0 -> 1, 0; -1 and a message for anything else */
static int parse_on_off(const char *key, const char *val, const char *where) {
  if (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0)
    return 1;
  if (strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0)
    return 0;
  fprintf(stderr,
          "PInsight Warning: value '%s' of '%s' in %s is not on/off. "
          "Ignoring.\n",
          val, key, where);
  return -1;
}

static int process_line(char *line) {
  char *trimmed = trim_whitespace(line);
  if (strlen(trimmed) == 0 || trimmed[0] == '#')
    return 0;

  if (trimmed[0] == '[') {
    return parse_section_header(trimmed);
  } else {
    parse_key_value(trimmed);
    return 0;
  }
}

// --- Helper Structs for Punit Parsing ---
// --- Forward Declarations ---
int find_domain_index(const char *name);
static int find_punit_kind_index(int domain_idx, const char *punit_name);

/* Index of the event called `name` in domain `d_idx`, or -1. The index is
 * the event's bit position in the domain's event mask. */
static int find_event_index(int d_idx, const char *name) {
  struct domain_info *d = &domain_info_table[d_idx];
  for (int k = 0; k < d->num_events; k++)
    if (strcmp(d->event_table[k].name, name) == 0)
      return k;
  return -1;
}

static int parse_punit_set_string(char *spec_str,
                                  domain_punit_set_t *set_array);
static void reset_domain_trace_config(int domain_idx);
static void reset_domain_sampling_config(int domain_idx);
static void reset_lexgion_config(lexgion_trace_config_t *lg);
static punit_trace_config_t *
find_exact_punit_config(int domain_idx, domain_punit_set_t *target_set);

// Section header: [ACTION Target] : PunitSet
// Target: Lexgion(...) or Domain.PunitKind(Set)
// The former inheritance field ([Target] : Domain.tracing : PunitSet) was
// removed 2026-12-02: what a section starts from is fixed by the implicit
// rule (see lexgion_config_inherit_events). A header that still has it gets
// a warning and the field is ignored.
/* A [Name.tracing] or [Name.sampling] section whose domain is not in the
 * domain table. `Process` is a planned domain (threads, locks, libc calls,
 * native stack sampling) that is registered when it gets its first content;
 * until then its sections are named as such, not as a misspelling. */
static void warn_no_such_domain(const char *name, const char *kind) {
  if (strcmp(name, "Process") == 0)
    fprintf(stderr,
            "PInsight: the Process domain has no content in this version; "
            "section [Process.%s] is ignored.\n",
            kind);
  else
    fprintf(stderr,
            "PInsight Warning: unknown domain '%s' in [%s.%s] (not a domain "
            "name, or the domain is not in this build or not available on "
            "this machine). Ignoring section.\n",
            name, name, kind);
}

static int target_has_suffix(const char *t, const char *suf) {
  size_t lt = strlen(t), ls = strlen(suf);
  return lt > ls && strcmp(t + lt - ls, suf) == 0;
}

static int parse_section_header(char *line) {
  // 1. Locate closing bracket ']'
  char *close_bracket = strchr(line, ']');
  if (!close_bracket)
    return -1;

  *close_bracket = '\0';
  char *inside_brackets = line + 1;
  char *outside_brackets = close_bracket + 1;

  // 2. Parse Action and Target from inside brackets
  ConfigAction action = ACTION_SET; // Default
  char *target = inside_brackets;

  // Check for prefixes
  if (strncasecmp(inside_brackets, "SET ", 4) == 0) {
    action = ACTION_SET;
    target = inside_brackets + 4;
  } else if (strncasecmp(inside_brackets, "RESET ", 6) == 0) {
    action = ACTION_RESET;
    target = inside_brackets + 6;
  } else if (strncasecmp(inside_brackets, "REMOVE ", 7) == 0) {
    action = ACTION_REMOVE;
    target = inside_brackets + 7;
  }
  target = trim_whitespace(target);

  // 3. Parse the PunitSet from outside the brackets
  char *punit_str = NULL;
  {
    char *ptr = outside_brackets;
    while (isspace((unsigned char)*ptr))
      ptr++;
    if (*ptr == ':') {
      ptr++; // Skip colon
      char *fields[2] = {NULL, NULL};
      int nfields = 0;
      char *token = strtok(ptr, ":");
      while (token && nfields < 2) {
        fields[nfields++] = trim_whitespace(token);
        token = strtok(NULL, ":");
      }
      /* A punit set always has parentheses (Domain.kind(range)); the removed
       * inheritance field never had. */
      char *old_inheritance = NULL;
      if (nfields == 2) {
        old_inheritance = fields[0];
        punit_str = fields[1];
      } else if (nfields == 1) {
        if (strchr(fields[0], '('))
          punit_str = fields[0];
        else
          old_inheritance = fields[0];
      }
      if (old_inheritance && *old_inheritance)
        fprintf(stderr,
                "PInsight Warning: section [%s]: the inheritance field "
                "': %s' is no longer supported and is ignored. Write "
                "[Target] or [Target] : PunitSet.\n",
                target, old_inheritance);
      if (punit_str && !*punit_str)
        punit_str = NULL;
    }
  }

  // --- Process Target ---
  current_section_type = SECTION_NONE;
  current_domain_idx = -1;
  current_lexgion_config = NULL;
  current_punit_config = NULL;

  // --- Determine if this is a default-kind section (for action validation) ---
  int is_default_section = 0;

  // Case 1: Lexgion.default, Lexgion(Domain).default, or Lexgion(address/name)
  if (strncmp(target, "Lexgion", 7) == 0) {
    lexgion_trace_config_t *lg = NULL;
    if (strcmp(target, "Lexgion.default") == 0) {
      current_section_type = SECTION_LEXGION_DEFAULT;
      is_default_section = 1;
      lg = lexgion_default_trace_config;
    } else if (strncmp(target, "Lexgion(", 8) == 0) {
      // Check for Lexgion(Domain).default pattern, e.g. Lexgion(OpenMP).default
      char *ptr_start = strchr(target, '(');
      char *ptr_end = strchr(target, ')');
      if (ptr_start && ptr_end) {
        // Check if ".default" follows the closing paren
        if (strcmp(ptr_end + 1, ".default") == 0) {
          // Extract domain name
          *ptr_end = '\0';
          char *domain_name = ptr_start + 1;
          int d_idx = find_domain_index(domain_name);
          if (d_idx >= 0) {
            current_section_type = SECTION_LEXGION_DOMAIN_DEFAULT;
            current_domain_idx = d_idx;
            is_default_section = 1;
            lg = &lexgion_domain_default_trace_config[d_idx];
            // Initialize from Lexgion.default + Domain.default so user
            // key-values apply on top of the correct base.  Also marks
            // codeptr non-NULL so the fill loop in
            // pinsight_load_config() skips this entry.
            lexgion_config_from_default(lg, lexgion_default_trace_config);
            lg->codeptr = (void *)(uintptr_t)(d_idx + 2);
            lg->domain_events[d_idx].set = 1;
            lg->domain_events[d_idx].events =
                domain_trace_config[d_idx].events;
          }
        } else {
          /* Lexgion(0x...) or Lexgion(Name) or Lexgion(Domain:name, ...).
           * Tokens starting with "0x" are address-based; everything else
           * is a named lexgion config. */
          current_section_type = SECTION_LEXGION_ADDRESS_NAME;
          *ptr_end = '\0';
          char *addr_list = ptr_start + 1;

          num_current_lexgion_configs = 0;
          char *saveptr = NULL;
          char *token = strtok_r(addr_list, ",", &saveptr);
          while (token && num_current_lexgion_configs < MAX_MULTI_LEXGION) {
            char *trimmed = trim_whitespace(token);
            if (*trimmed) {
              if (strncasecmp(trimmed, "0x", 2) == 0) {
                /* ── Address-based ──────────────────────────────── */
                void *codeptr =
                    (void *)(uintptr_t)strtoull(trimmed, NULL, 16);
                lexgion_trace_config_t *lc =
                    get_or_create_address_lexgion_config(codeptr);
                lc->removed = 0;
                current_lexgion_configs[num_current_lexgion_configs++] = lc;
              } else {
                /* ── Named lexgion ──────────────────────────────── */
                if (action == ACTION_REMOVE) {
                  /* Named entries were already cleared at reload start;
                   * REMOVE means "don't recreate" — nothing to do. */
                  token = strtok_r(NULL, ",", &saveptr);
                  continue;
                }

                /* Parse up to three colon-delimited parts:
                 *   "name"               → d=-1, name="name"
                 *   "Domain:name"        → d=Domain, name="name"
                 *   "Domain:file:name"   → d=Domain, hint="file", name="name"
                 *   "file:name"          → d=-1, hint="file", name="name"  */
                char buf[256];
                strncpy(buf, trimmed, sizeof(buf) - 1);
                buf[sizeof(buf) - 1] = '\0';
                char *parts[3] = {buf, NULL, NULL};
                int nparts = 1;
                for (char *p = buf; *p && nparts < 3; p++) {
                  if (*p == ':') { *p = '\0'; parts[nparts++] = p + 1; }
                }

                int d_idx = -1;
                const char *filename_hint = NULL;
                const char *name_part = NULL;

                if (nparts == 1) {
                  name_part = parts[0];
                } else if (nparts == 2) {
                  int d = find_domain_index(parts[0]);
                  if (d >= 0) { d_idx = d; name_part = parts[1]; }
                  else        { filename_hint = parts[0]; name_part = parts[1]; }
                } else { /* nparts == 3 */
                  d_idx = find_domain_index(parts[0]);
                  if (d_idx < 0) {
                    fprintf(stderr,
                            "PInsight: unknown domain '%s' in Lexgion spec\n",
                            parts[0]);
                    token = strtok_r(NULL, ",", &saveptr);
                    continue;
                  }
                  filename_hint = parts[1];
                  name_part     = parts[2];
                }

                lexgion_trace_config_t *lc =
                    get_or_create_named_lexgion_config(d_idx, name_part,
                                                       filename_hint);
                if (lc)
                  current_lexgion_configs[num_current_lexgion_configs++] = lc;
              }
            }
            token = strtok_r(NULL, ",", &saveptr);
          }
          // Set lg to first config for default-section validation path
          if (num_current_lexgion_configs > 0) {
            lg = current_lexgion_configs[0];
          }
        }
      }
    }

    if (lg) {
      current_lexgion_config = lg;

      // Validate action-target combinations
      if (action == ACTION_REMOVE && is_default_section) {
        fprintf(stderr,
                "PInsight Warning: REMOVE is not valid for default sections. "
                "Use RESET instead. Ignoring [REMOVE %s].\n",
                target);
        current_section_type = SECTION_NONE;
        return 0;
      }
      if (action == ACTION_RESET && !is_default_section) {
        fprintf(stderr,
                "PInsight Warning: RESET is only valid for *.default sections. "
                "Use REMOVE instead. Ignoring [RESET %s].\n",
                target);
        current_section_type = SECTION_NONE;
        return 0;
      }

      // RESET: revert to computed defaults (no body expected)
      if (action == ACTION_RESET) {
        if (current_section_type == SECTION_LEXGION_DEFAULT) {
          // Reset entire object, then set non-zero system defaults
          memset(lg, 0, sizeof(*lg));
          lg->tracing_rate = DEFAULT_TRACE_RATE;
          lg->trace_starts_at = DEFAULT_TRACE_START;
          lg->max_num_traces = DEFAULT_TRACE_MAX;
        }
        current_section_type = SECTION_NONE; // No body for RESET
        return 0;
      }

      // REMOVE: only for Lexgion(address)
      if (action == ACTION_REMOVE) {
        for (int i = 0; i < num_current_lexgion_configs; i++) {
          current_lexgion_configs[i]->removed = 1;
        }
        current_section_type = SECTION_NONE; // Stop parsing body
        return 0;
      }

      // SET: Apply PunitSet (only for Lexgion(address))
      if (punit_str && current_section_type == SECTION_LEXGION_ADDRESS_NAME) {
        for (int i = 0; i < num_current_lexgion_configs; i++) {
          if (parse_punit_set_string(punit_str,
                                 current_lexgion_configs[i]->domain_punits) == 0) {
            current_lexgion_configs[i]->domain_punit_set_set = 1;
          }
        }
      }
    }
  }
  // Case 2a: Knob section
  else if (strcmp(target, "Knob") == 0) {
    current_section_type = SECTION_KNOB;
  }
  // Case 2a': Energy section (minimal — only `measure` for now; the full
  // [Energy]/[Power] struct + masks are future work in the energy plan).
  else if (strcmp(target, "Energy") == 0) {
    current_section_type = SECTION_ENERGY;
  }
  // Case 2a'': Manifest section (WS1 §2.4 — `interval` and `libraries`;
  // deliberately no on/off key for the manifest as a whole: session-level
  // provider enablement is the switch).
  else if (strcmp(target, "Manifest") == 0) {
    current_section_type = SECTION_MANIFEST;
  }
  // Case 2a-default: [Tracing.default] and [Sampling.default], the values
  // every domain starts from: trace_mode, and the sampling keys. Like
  // [Lexgion.default] they are not sections of a domain. The values take
  // effect when the whole file is read (pinsight_config_resolve_defaults),
  // for the keys a domain has not written itself.
  else if (strcmp(target, "Tracing.default") == 0 ||
           strcmp(target, "Sampling.default") == 0) {
    int tracing = (target[0] == 'T');
    if (action == ACTION_REMOVE) {
      fprintf(stderr,
              "PInsight Warning: REMOVE is not valid for [%s]. Use RESET "
              "instead. Ignoring.\n",
              target);
      current_section_type = SECTION_NONE;
      return 0;
    }
    if (action == ACTION_RESET) {
      /* forget the section's values: the domains that took them go back to
       * the built-in ones */
      config_defaults.written &=
          tracing ? ~PINSIGHT_KEYS_TRACING : ~PINSIGHT_KEYS_SAMPLING;
      current_section_type = SECTION_NONE;
      return 0;
    }
    if (punit_str)
      fprintf(stderr,
              "PInsight Warning: [%s] takes no punit set; ': %s' is "
              "ignored.\n",
              target, punit_str);
    current_section_type =
        tracing ? SECTION_TRACING_DEFAULT : SECTION_SAMPLING_DEFAULT;
  }
  // Case 2b0: [Domain.sampling] — per-domain sampling-instrument section
  // (sampler plan S1a/B.5). Independent of the trace-mode ladder; never an
  // inheritance base for Lexgion sections.
  else if (target_has_suffix(target, ".sampling")) {
    char *dot = strrchr(target, '.');
    *dot = '\0';
    int idx = find_domain_index(target);
    if (idx < 0) {
      warn_no_such_domain(target, "sampling");
      current_section_type = SECTION_NONE;
      return 0;
    }
    current_domain_idx = idx;
    if (action == ACTION_REMOVE) {
      fprintf(stderr, "PInsight Warning: REMOVE is not valid for "
                      "Domain.sampling. Use RESET instead. Ignoring.\n");
      current_section_type = SECTION_NONE;
      return 0;
    }
    if (action == ACTION_RESET) {
      reset_domain_sampling_config(idx);
      current_section_type = SECTION_NONE;
      return 0;
    }
    current_section_type = SECTION_DOMAIN_SAMPLING;
  }
  // Case 2b-reject: [*.default] domain sections REMOVED 2026-10-14 (no
  // alias) — canonical is [Domain.tracing]. Explicit error so old config
  // files fail loudly with guidance, not silently.
  // (Lexgion.default / Lexgion(Domain).default were consumed by Case 1
  // above — those names are kept: tracing-only, scope-marker 'default'.)
  else if (target_has_suffix(target, ".default")) {
    fprintf(stderr,
            "PInsight ERROR: section [%s] — '.default' domain sections were "
            "removed; use [<Domain>.tracing] (event path) or "
            "[<Domain>.sampling] (sample path). Ignoring section.\n",
            target);
    current_section_type = SECTION_NONE;
    return 0;
  }
  // Case 2b: Domain.tracing (the event-path/tracing-instrument section)
  else if (target_has_suffix(target, ".tracing")) {
    current_section_type = SECTION_DOMAIN_TRACING;
    is_default_section = 1;
    char *dot = strchr(target, '.');
    if (dot) {
      *dot = '\0';
      int idx = find_domain_index(target);
      if (idx >= 0) {
        current_domain_idx = idx;

        // Validate action
        if (action == ACTION_REMOVE) {
          fprintf(stderr, "PInsight Warning: REMOVE is not valid for "
                          "Domain.tracing. Use RESET instead. Ignoring.\n");
          current_section_type = SECTION_NONE;
          return 0;
        }

        // RESET: revert to system install defaults (no body)
        if (action == ACTION_RESET) {
          reset_domain_trace_config(idx);
          current_section_type = SECTION_NONE; // No body for RESET
          return 0;
        }

        // SET: proceed to parse body (merge with existing)
      } else {
        /* was ignored without a message: a misspelled domain name
         * ([OpenMp.tracing]) went unnoticed */
        warn_no_such_domain(target, "tracing");
        current_section_type = SECTION_NONE;
        return 0;
      }
    }
  }
  // Case 3: Domain.punit specification
  else {
    current_section_type = SECTION_DOMAIN_TRACING_PUNIT;

    // Validate action: RESET not valid for punit sections
    if (action == ACTION_RESET) {
      fprintf(stderr, "PInsight Warning: RESET is only valid for *.default "
                      "sections. Use REMOVE for punit sections. Ignoring.\n");
      current_section_type = SECTION_NONE;
      return 0;
    }

    // Check for wildcard REMOVE: [REMOVE Domain.punitKind(*)]
    char *open_paren = strchr(target, '(');
    char *close_paren = open_paren ? strchr(open_paren, ')') : NULL;
    if (action == ACTION_REMOVE && open_paren && close_paren) {
      // Check if the content between parens is "*"
      char *inner = open_paren + 1;
      while (isspace((unsigned char)*inner))
        inner++;
      if (*inner == '*') {
        // Wildcard REMOVE: Domain.punitKind(*)
        *open_paren = '\0'; // Truncate to "Domain.punitKind"
        char *dot = strchr(target, '.');
        int d_idx = -1;
        int punit_kind_idx = -1;

        if (dot) {
          *dot = '\0';
          d_idx = find_domain_index(target);
          if (d_idx >= 0) {
            punit_kind_idx = find_punit_kind_index(d_idx, dot + 1);
          }
        }

        if (d_idx >= 0 && punit_kind_idx >= 0) {
          // Free all punit configs that have this specific punit kind set
          punit_trace_config_t *prev = NULL;
          punit_trace_config_t *curr = domain_punit_trace_config[d_idx];
          int removed_count = 0;

          while (curr) {
            punit_trace_config_t *next = curr->next;

            if (curr->domain_punits[d_idx].punit[punit_kind_idx].set) {
              // Free bitsets
              for (int i = 0; i < num_domain; i++) {
                if (curr->domain_punits[i].set) {
                  for (int k = 0; k < MAX_NUM_PUNIT_KINDS; k++) {
                    if (curr->domain_punits[i].punit[k].set) {
                      bitset_free(&curr->domain_punits[i].punit[k].punit_ids);
                    }
                  }
                }
              }
              // Unlink and free
              if (prev) {
                prev->next = next;
              } else {
                domain_punit_trace_config[d_idx] = next;
              }
              free(curr);
              removed_count++;
            } else {
              prev = curr;
            }
            curr = next;
          }

          if (removed_count > 0) {
            fprintf(stderr,
                    "PInsight: Removed %d punit config(s) for %s.%s(*).\n",
                    removed_count, domain_info_table[d_idx].name,
                    domain_info_table[d_idx].punits[punit_kind_idx].name);
          }
        }
        current_section_type = SECTION_NONE;
        return 0;
      }
    }

    // Normal punit parsing: Domain.Kind(Set)
    // We need to parse this into a temp domain_punit_set_t to use for
    // matching/creating
    domain_punit_set_t temp_set[MAX_NUM_DOMAINS];
    memset(temp_set, 0, sizeof(temp_set)); // Important!

    if (parse_punit_set_string(target, temp_set) == 0) {
      // Find which domain is set (should be exactly one for the main target)
      int d_idx = -1;
      for (int i = 0; i < num_domain; i++) {
        if (temp_set[i].set) {
          d_idx = i;
          break;
        }
      }

      if (d_idx >= 0) {
        current_domain_idx = d_idx;

        // Find existing exact match
        punit_trace_config_t *existing =
            find_exact_punit_config(d_idx, &temp_set[d_idx]);
        punit_trace_config_t *config = NULL;

        if (existing) {
          config = existing;
          // REMOVE: clear events (effectively disable this punit config)
          if (action == ACTION_REMOVE) {
            config->events = 0;
            memset(config->domain_punits, 0, sizeof(config->domain_punits));
            // Re-apply the target constraint (it was cleared by memset)
            config->domain_punits[d_idx] = temp_set[d_idx];
          }
          // SET: merge — existing config stays, body will override specific
          // fields
        } else {
          // Create new if not found
          if (action != ACTION_REMOVE) {
            config = malloc(sizeof(punit_trace_config_t));
            memset(config, 0, sizeof(punit_trace_config_t));

            // Move temp_set to config
            config->domain_punits[d_idx] = temp_set[d_idx];

            // Link to the linked list of punit trace configs for this domain
            config->next = NULL;
            if (domain_punit_trace_config[d_idx] == NULL) {
              domain_punit_trace_config[d_idx] = config;
            } else {
              punit_trace_config_t *curr = domain_punit_trace_config[d_idx];
              while (curr->next)
                curr = curr->next;
              curr->next = config;
            }
          }
        }

        if (config) {
          current_punit_config = config;
          if (action == ACTION_REMOVE) {
            current_section_type = SECTION_NONE;
            // Events cleared above; no body to parse
            return 0;
          }

          // Implicit start: the section's event switches start from its own
          // domain's [Domain.tracing] switches as set so far in the file,
          // once per parse pass (a second section for the same punit set in
          // the same file merges onto the first).
          if (config->inherit_gen != config_parse_gen) {
            config->events = domain_trace_config[d_idx].events;
            config->inherit_gen = config_parse_gen;
          }

          // Constraints from other domains
          if (punit_str) {
            parse_punit_set_string(punit_str, config->domain_punits);
          }
        }
      }
    }
  }

  return 0;
}

static void parse_key_value(char *line) {
  char *eq = strchr(line, '=');
  if (!eq)
    return;

  *eq = '\0';
  char *key = trim_whitespace(line);
  char *val = trim_whitespace(eq + 1);

  if ((current_section_type == SECTION_LEXGION_ADDRESS_NAME ||
       current_section_type == SECTION_LEXGION_DEFAULT ||
       current_section_type == SECTION_LEXGION_DOMAIN_DEFAULT) &&
      current_lexgion_config) {
    // Determine how many configs to update
    int cfg_count = 1;
    lexgion_trace_config_t **cfgs = &current_lexgion_config;
    if (current_section_type == SECTION_LEXGION_ADDRESS_NAME &&
        num_current_lexgion_configs > 0) {
      cfg_count = num_current_lexgion_configs;
      cfgs = current_lexgion_configs;
    }

    // Parse the value once
    if (strcmp(key, "trace_starts_at") == 0) {
      int v = atoi(val);
      for (int ci = 0; ci < cfg_count; ci++)
        cfgs[ci]->trace_starts_at = v;
    } else if (strcmp(key, "max_num_traces") == 0) {
      int v = atoi(val);
      for (int ci = 0; ci < cfg_count; ci++)
        cfgs[ci]->max_num_traces = v;
    } else if (strcmp(key, "tracing_rate") == 0) {
      int v = atoi(val);
      for (int ci = 0; ci < cfg_count; ci++)
        cfgs[ci]->tracing_rate = v;
    } else if (strcmp(key, "window_end_action") == 0) {
      // Unified parsing for all window_end_action values (including INTROSPECT)
      window_end_action_t parsed = {0};
      parse_window_end_action(val, &parsed);
      for (int ci = 0; ci < cfg_count; ci++) {
        /* Preserve runtime cycling state (generation, fired) across reload.
         * These fields are incremented/reset by the control thread during
         * cyclic INTROSPECT; resetting them on re-parse would break the
         * generation-based counter reset that drives each new cycle.
         * Also preserve the config sub-fields set by their OWN keys
         * (window_timeout, window_end_trigger) so this full-struct overwrite
         * stays order-independent w.r.t. those keys within the same section. */
        parsed.generation         = cfgs[ci]->end_action.generation;
        parsed.fired              = cfgs[ci]->end_action.fired;
        parsed.window_timeout_sec = cfgs[ci]->end_action.window_timeout_sec;
        parsed.trigger            = cfgs[ci]->end_action.trigger;
        cfgs[ci]->end_action = parsed;
      }
    } else if (strcmp(key, "window_timeout") == 0) {
      /* Wall-clock deadline (seconds) ending the TRACING window. 0/absent/<0
       * = disabled. Lives in end_action; preserved across the window_end_action
       * overwrite above. */
      int v = atoi(val);
      for (int ci = 0; ci < cfg_count; ci++)
        cfgs[ci]->end_action.window_timeout_sec = v;
    } else if (strcmp(key, "window_end_trigger") == 0) {
      /* Count-policy: first (default) | all | anchor(reserved). */
      window_end_trigger_t trig = TRIGGER_FIRST;
      if (strcasecmp(val, "all") == 0) {
        trig = TRIGGER_ALL;
      } else if (strcasecmp(val, "anchor") == 0) {
        fprintf(stderr, "PInsight config: window_end_trigger='anchor' is not yet "
                        "implemented; using 'first'\n");
      } else if (strcasecmp(val, "first") != 0) {
        fprintf(stderr, "PInsight config: unknown window_end_trigger='%s' "
                        "(expected first|all); using 'first'\n", val);
      }
      for (int ci = 0; ci < cfg_count; ci++)
        cfgs[ci]->end_action.trigger = trig;
    } else if (strcmp(key, "calling_context") == 0) {
      /* the records of the region(s) carry their calling context, or not;
       * the value in effect is set when the file is read
       * (pinsight_config_resolve_calling_context) */
      int v = parse_on_off(key, val, "a Lexgion section");
      for (int ci = 0; v >= 0 && ci < cfg_count; ci++)
        cfgs[ci]->calling_context = v ? PINSIGHT_CC_ON : PINSIGHT_CC_OFF;
      /* a section of the Python domain alone */
      if (current_section_type == SECTION_LEXGION_DOMAIN_DEFAULT)
        warn_python_calling_context(current_domain_idx, v,
                                    "[Lexgion(Python).default]");
      else if (current_section_type == SECTION_LEXGION_ADDRESS_NAME)
        warn_python_calling_context(cfgs[0]->domain_index, v,
                                    "a [Lexgion(Python:name)] section");
    } else {
      /* Event switch. Two spellings:
       *   Domain.EventName = on|off   (any lexgion section)
       *   EventName        = on|off   (bare, as in [Domain.tracing]): the
       *     domain is the section's own domain when it has one
       *     (Lexgion(Domain).default, Lexgion(Domain:name)); otherwise the
       *     event name must be unique across the registered domains.
       * Anything else is reported instead of being dropped silently. */
      int d_idx = -1, eid = -1;
      char *dot = strchr(key, '.');
      if (dot) {
        *dot = '\0';
        d_idx = find_domain_index(key);
        if (d_idx >= 0)
          eid = find_event_index(d_idx, dot + 1);
        *dot = '.'; // restore
      } else {
        int sect_domain = -1;
        if (current_section_type == SECTION_LEXGION_DOMAIN_DEFAULT)
          sect_domain = current_domain_idx;
        else if (current_section_type == SECTION_LEXGION_ADDRESS_NAME)
          sect_domain = cfgs[0]->domain_index;
        if (sect_domain >= 0) {
          d_idx = sect_domain;
          eid = find_event_index(d_idx, key);
        } else {
          int matches = 0;
          for (int d = 0; d < num_domain; d++) {
            int e = find_event_index(d, key);
            if (e >= 0) {
              matches++;
              d_idx = d;
              eid = e;
            }
          }
          if (matches > 1) {
            fprintf(stderr,
                    "PInsight Warning: event '%s' exists in more than one "
                    "domain; write it as Domain.%s in this section. "
                    "Ignoring.\n", key, key);
            return;
          }
        }
      }

      if (d_idx < 0 || eid < 0) {
        fprintf(stderr,
                "PInsight Warning: unrecognized key '%s' in a Lexgion "
                "section (not a rate/window key and not a known event). "
                "Ignoring.\n", key);
        return;
      }

      struct domain_info *d = &domain_info_table[d_idx];

      /* [Lexgion.default] holds rate keys and the window action only: events
       * always belong to a domain, and a lexgion without a section of its
       * own never read an event switch from here. */
      if (current_section_type == SECTION_LEXGION_DEFAULT) {
        fprintf(stderr,
                "PInsight Warning: event key '%s' is not accepted in "
                "[Lexgion.default] and is ignored. Write it in [%s.tracing] "
                "(all regions) or [Lexgion(%s).default] (regions without a "
                "section of their own).\n",
                key, d->name, d->name);
        return;
      }

      int enable = (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0);

      // Check installation status
      int installed = (d->eventInstallStatus >> eid) & 1;
      if (enable && !installed) {
        fprintf(stderr,
                "PInSight Warning: Event '%s.%s' is enabled but not "
                "installed (implemented). Ignoring and setting to OFF.\n",
                d->name, d->event_table[eid].name);
        enable = 0;
      }

      // The domain's switch is the master switch: the run-time checks test
      // it before the lexgion's (lexgion_set_top_trace_bit_domain_event), so
      // turning on here an event the domain has off has no effect. The
      // section is still stored as written. Compared with the domain's
      // switch as set so far in the file, not with the copied bit, which may
      // come from a Lexgion default section.
      if (enable && !((domain_trace_config[d_idx].events >> eid) & 1))
        fprintf(stderr,
                "PInsight Warning: '%s = on' in a Lexgion section has no "
                "effect: the event is off in [%s.tracing], which is the "
                "master switch.\n",
                d->event_table[eid].name, d->name);

      for (int ci = 0; ci < cfg_count; ci++) {
        cfgs[ci]->domain_punits[d_idx].set = 1;
        cfgs[ci]->domain_events[d_idx].set = 1;
        if (enable)
          cfgs[ci]->domain_events[d_idx].events |= (1UL << eid);
        else
          cfgs[ci]->domain_events[d_idx].events &= ~(1UL << eid);
      }
    }
  } else if (current_section_type == SECTION_TRACING_DEFAULT) {
    /* --- [Tracing.default]: trace_mode only --- */
    if (strcmp(key, "trace_mode") == 0) {
      config_defaults.trace_mode = parse_trace_mode_value(val);
      config_defaults.written |= PINSIGHT_KEY_TRACE_MODE;
    } else if (strcmp(key, "calling_context") == 0) {
      int v = parse_on_off(key, val, "[Tracing.default]");
      if (v >= 0) {
        config_defaults.calling_context = (unsigned char)v;
        config_defaults.written |= PINSIGHT_KEY_CALLING_CONTEXT;
      }
    } else {
      /* an event switch, a punit range or a domain setting exists in one
       * domain only */
      fprintf(stderr,
              "PInsight ERROR: '%s' is not valid in [Tracing.default], which "
              "takes trace_mode and calling_context. An event switch, a "
              "punit range or a "
              "domain setting belongs to one domain: write it in that "
              "domain's [<Domain>.tracing] section. Ignoring the key.\n",
              key);
    }
  } else if ((current_section_type == SECTION_DOMAIN_SAMPLING &&
              current_domain_idx >= 0) ||
             current_section_type == SECTION_SAMPLING_DEFAULT) {
    /* --- [Domain.sampling] key-value parsing (sampler plan S1a) ---
     * ALL keys parse from S1 (parse-day-one policy); inactive ones warn
     * once. interval_us/max_depth are hot-reloadable volatiles;
     * sampler_thread/process_fraction are latched at probe start (the
     * framework warns if a reload changes them while live). */
    /* The same keys in a domain's section and in [Sampling.default]. `sc`
     * is where the value goes; the key's bit goes to the domain's own keys,
     * or to the keys the default section has written. */
    int is_default = (current_section_type == SECTION_SAMPLING_DEFAULT);
    domain_sampling_config_t *sc =
        is_default ? &config_defaults.sampling
                   : &domain_sampling_config[current_domain_idx];
    unsigned int key_bit = 0;
    static int warned_budget = 0, warned_output = 0;
    if (strcmp(key, "interval_us") == 0) {
      key_bit = PINSIGHT_KEY_INTERVAL_US;
      long v = atol(val);
      if (v < 0) {
        fprintf(stderr, "PInsight Warning: negative interval_us '%s' — "
                        "using 0 (sampling disabled)\n", val);
        v = 0;
      }
      sc->interval_us = (unsigned int)v;
    } else if (strcmp(key, "sampler_thread") == 0) {
      key_bit = PINSIGHT_KEY_SAMPLER_THREAD;
      if (strcasecmp(val, "own") == 0)
        sc->sampler_thread_own = 1;
      else if (strcasecmp(val, "shared") == 0)
        sc->sampler_thread_own = 0;
      else {
        fprintf(stderr, "PInsight Warning: sampler_thread must be "
                        "'shared' or 'own', got '%s'. Ignoring.\n", val);
        key_bit = 0;
      }
    } else if (strcmp(key, "max_depth") == 0) {
      key_bit = PINSIGHT_KEY_MAX_DEPTH;
      long v = atol(val);
      if (v <= 0) {
        fprintf(stderr, "PInsight Warning: invalid max_depth '%s' — using "
                        "default %d\n", val, PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH);
        v = PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH;
      }
      sc->max_depth = (unsigned int)v;
    } else if (strcmp(key, "overhead_budget") == 0) {
      key_bit = PINSIGHT_KEY_OVERHEAD_BUDGET;
      sc->overhead_budget_pct = (float)atof(val); /* '%' suffix stops atof */
      if (!warned_budget) {
        fprintf(stderr, "PInsight: overhead_budget parsed but not yet "
                        "active (lands with overhead-self-estimation O4)\n");
        warned_budget = 1;
      }
    } else if (strcmp(key, "output") == 0) {
      key_bit = PINSIGHT_KEY_OUTPUT;
      if (strcasecmp(val, "record") == 0)
        sc->output = PINSIGHT_SAMPLING_OUTPUT_RECORD;
      else if (strcasecmp(val, "profile") == 0)
        sc->output = PINSIGHT_SAMPLING_OUTPUT_PROFILE;
      else if (strcasecmp(val, "both") == 0)
        sc->output = PINSIGHT_SAMPLING_OUTPUT_BOTH;
      else {
        fprintf(stderr, "PInsight Warning: output must be record|profile|"
                        "both, got '%s'. Ignoring.\n", val);
        key_bit = 0;
      }
      if (sc->output != PINSIGHT_SAMPLING_OUTPUT_RECORD && !warned_output) {
        fprintf(stderr, "PInsight: sampling output=profile parsed but not "
                        "yet active (lands with A1); emitting sample "
                        "records\n");
        warned_output = 1;
      }
    } else if (strcmp(key, "process_fraction") == 0) {
      key_bit = PINSIGHT_KEY_PROCESS_FRACTION;
      float f = (float)atof(val);
      if (f <= 0.0f || f > 1.0f) {
        fprintf(stderr, "PInsight Warning: process_fraction must be in "
                        "(0,1], got '%s'. Using 1.0.\n", val);
        f = 1.0f;
      }
      sc->process_fraction = f;
    } else if (strcmp(key, "clock") == 0) {
      fprintf(stderr, "PInsight Warning: sampling 'clock' is not supported "
                      "yet (G4, [Process.sampling] only). Ignoring.\n");
    } else {
      if (is_default)
        fprintf(stderr,
                "PInsight Warning: unknown [Sampling.default] key "
                "'%s'. Ignoring.\n",
                key);
      else
        fprintf(stderr,
                "PInsight Warning: unknown [%s.sampling] key '%s'. "
                "Ignoring.\n",
                domain_info_table[current_domain_idx].name, key);
    }
    if (is_default)
      config_defaults.written |= key_bit;
    else
      pinsight_config_own_keys_set(current_domain_idx, key_bit);
  } else if (((current_section_type == SECTION_DOMAIN_TRACING &&
               current_domain_idx >= 0) ||
              (current_section_type == SECTION_DOMAIN_TRACING_PUNIT &&
               current_punit_config)) &&
             current_domain_idx >= 0) {
    // --- Domain.default and Domain.punit key-value parsing ---
    // Both accept: EventName = on/off
    struct domain_info *d = &domain_info_table[current_domain_idx];

    // trace_mode: domain-wide operating mode — [Domain.default] only
    // (a punit subset cannot have its own mode).
    if (strcmp(key, "trace_mode") == 0) {
      if (current_section_type != SECTION_DOMAIN_TRACING) {
        fprintf(stderr,
                "PInsight Warning: trace_mode is domain-wide and only valid "
                "in [%s.default]. Ignoring.\n",
                d->name);
      } else {
        domain_trace_mode_t old_mode =
            domain_trace_config[current_domain_idx].mode;
        domain_trace_mode_t new_mode = parse_trace_mode_value(val);
        /* a domain that is OFF stays OFF: the request is ignored (D68) */
        if (pinsight_domain_mode_request(current_domain_idx, new_mode)) {
          domain_trace_config[current_domain_idx].last_mode = old_mode;
          domain_trace_config[current_domain_idx].mode = new_mode;
          /* the domain's own value: [Tracing.default] does not replace it */
          pinsight_config_own_keys_set(current_domain_idx,
                                       PINSIGHT_KEY_TRACE_MODE);
          /* Re-arm auto-trigger only when the mode actually changed */
          if (new_mode != old_mode)
            domain_trace_config[current_domain_idx].mode_change_fired = 0;
        }
      }
      d = NULL; // handled; skip event lookup below
    }

    // calling_context: the domain's value, [Domain.tracing] only
    if (d && strcmp(key, "calling_context") == 0) {
      if (current_section_type != SECTION_DOMAIN_TRACING) {
        fprintf(stderr,
                "PInsight Warning: calling_context is not valid in a punit "
                "section of [%s.tracing]. Ignoring.\n",
                d->name);
      } else {
        int v = parse_on_off(key, val, "a [Domain.tracing] section");
        if (v >= 0) {
          domain_trace_config[current_domain_idx].calling_context =
              (unsigned char)v;
          pinsight_config_own_keys_set(current_domain_idx,
                                       PINSIGHT_KEY_CALLING_CONTEXT);
          warn_python_calling_context(current_domain_idx, v,
                                      "[Python.tracing]");
        }
      }
      d = NULL; // handled; skip event lookup below
    }

    // Domain.PunitKind = (Range) punit scope, e.g. OpenMP.thread = (0-64) —
    // [Domain.default] only. Event names contain no dots, so a dotted key
    // here is unambiguously a punit-range key.
    if (d && current_section_type == SECTION_DOMAIN_TRACING &&
        strchr(key, '.')) {
      char *dot = strchr(key, '.');
      *dot = '\0';
      char *domain_name = key;
      char *punit_name = dot + 1;

      if (strcmp(d->name, domain_name) == 0) {
        int p_idx = find_punit_kind_index(current_domain_idx, punit_name);
        if (p_idx >= 0) {
          // Parse value: (0, 128) or (0-128)
          char *p = val;
          while (*p && (*p == '(' || isspace((unsigned char)*p)))
            p++;

          char *end_ptr;
          long low = strtol(p, &end_ptr, 0);
          long high = low;

          // Check separator
          while (isspace((unsigned char)*end_ptr))
            end_ptr++;
          if (*end_ptr == ',' || *end_ptr == '-') {
            high = strtol(end_ptr + 1, NULL, 0);
          }

          d->punits[p_idx].low = (int)low;
          d->punits[p_idx].high = (int)high;
        } else {
          punit_name = NULL; // unknown punit kind
        }
      } else {
        punit_name = NULL; // not this section's domain
      }
      *dot = '.'; // restore
      if (punit_name == NULL)
        fprintf(stderr,
                "PInsight Warning: unrecognized key '%s' in a [%s.tracing] "
                "section (not a punit range of this domain). Ignoring.\n",
                key, d->name);
      d = NULL;   // handled (or unknown dotted key); skip event lookup below
    }

    // Node-policy key (e.g. HIP/CUDA "device_activity") — [Domain.default] only.
    // Only HIP/CUDA declare such keys via TRACE_NODEPOLICY, so this is a no-op
    // (npidx<0) for other domains, enforcing the "HIP/CUDA + energy only" scope.
    if (d && current_section_type == SECTION_DOMAIN_TRACING) {
      int npidx = pinsight_get_nodepolicy_index(current_domain_idx, key);
      if (npidx >= 0) {
        pinsight_nodepolicy_val_t nv = pinsight_parse_nodepolicy(
            val, d->nodepolicy_keys[npidx].dflt);
        domain_trace_config[current_domain_idx].nodepolicy[npidx] = nv;
        d = NULL; // handled as nodepolicy; skip event lookup below
      }
    }

    // On/off setting of the domain (e.g. Python "trace_during_import"),
    // declared via TRACE_SETTING — [Domain.tracing] only.
    if (d && current_section_type == SECTION_DOMAIN_TRACING) {
      int sidx = pinsight_get_setting_index(current_domain_idx, key);
      if (sidx >= 0) {
        if (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0)
          domain_trace_config[current_domain_idx].settings |= 1U << sidx;
        else if (strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0)
          domain_trace_config[current_domain_idx].settings &= ~(1U << sidx);
        else
          fprintf(stderr,
                  "PInsight Warning: value '%s' of setting '%s' in a [%s] "
                  "tracing section is not on/off. Ignoring.\n",
                  val, key, d->name);
        d = NULL; // handled as a setting; skip event lookup below
      }
    }

    int eid = -1;
    for (int k = 0; d && k < d->num_events; k++) { // d==NULL if handled above
      if (strcmp(d->event_table[k].name, key) == 0) {
        eid = k;
        break;
      }
    }
    if (eid != -1) {
      int enable = (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0);

      // Check installation status
      int installed = (d->eventInstallStatus >> eid) & 1;
      if (enable && !installed) {
        fprintf(stderr,
                "PInSight Warning: Event '%s.%s' is enabled but not "
                "installed (implemented). Ignoring and setting to OFF.\n",
                d->name, d->event_table[eid].name);
        enable = 0;
      }

      // Update the appropriate bitmask
      volatile unsigned long *events_ptr;
      if (current_section_type == SECTION_DOMAIN_TRACING_PUNIT) {
        volatile punit_trace_config_t *pcfg =
            (volatile punit_trace_config_t *)current_punit_config;
        events_ptr = &pcfg->events;
      } else {
        events_ptr = &domain_trace_config[current_domain_idx].events;
      }

      if (enable)
        *events_ptr |= (1UL << eid);
      else
        *events_ptr &= ~(1UL << eid);
    } else if (d) {
      /* d != NULL here means no handler above took the key. */
      fprintf(stderr,
              "PInsight Warning: unrecognized key '%s' in a [%s] tracing "
              "section (not a known event or setting of this domain). "
              "Ignoring.\n",
              key, d->name);
    }
  } else if (current_section_type == SECTION_KNOB) {
    // --- Knob key-value parsing ---
    // Auto-detect type: try integer, then double, then string
    char *endptr;
    long lval = strtol(val, &endptr, 0);
    if (*endptr == '\0' && endptr != val) {
      // Integer value
      int idx = pinsight_find_or_create_knob(key, KNOB_TYPE_INT);
      if (idx >= 0)
        pinsight_set_knob_int(idx, (int)lval);
    } else {
      double dval = strtod(val, &endptr);
      if (*endptr == '\0' && endptr != val) {
        // Double value
        int idx = pinsight_find_or_create_knob(key, KNOB_TYPE_DOUBLE);
        if (idx >= 0)
          pinsight_set_knob_double(idx, dval);
      } else {
        // String value
        int idx = pinsight_find_or_create_knob(key, KNOB_TYPE_STRING);
        if (idx >= 0)
          pinsight_set_knob_string(idx, val);
      }
    }
  } else if (current_section_type == SECTION_ENERGY) {
    // --- [Energy] key-value parsing (minimal: only `measure`) ---
    // NOTE: env PINSIGHT_MEASURE_ENERGY overrides this at energy init.
    if (strcmp(key, "measure") == 0) {
      energy_measure_policy = pinsight_parse_nodepolicy(val, energy_measure_policy).policy;
    }
    // (per-platform enables + socket/device masks are future work — ignored.)
  } else if (current_section_type == SECTION_MANIFEST) {
    // --- [Manifest] key-value parsing: `interval` (seconds; 0 = no
    // periodic bursts) and `libraries` (on/off: the library list of a
    // burst). Reloadable: the control thread re-evaluates its manifest
    // deadline after every reload, and a burst reads `libraries` when it
    // is written. ---
    if (strcmp(key, "interval") == 0) {
      manifest_interval_sec = atoi(val);
    } else if (strcmp(key, "libraries") == 0) {
      // whether a burst lists the loaded objects (manifest_library)
      if (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0)
        manifest_libraries = 1;
      else if (strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0)
        manifest_libraries = 0;
      else
        fprintf(stderr,
                "PInsight Warning: value '%s' of 'libraries' in [Manifest] "
                "is not on/off. Ignoring.\n",
                val);
    } else {
      fprintf(stderr,
              "PInsight Warning: unknown key '%s' in [Manifest]. Ignoring.\n",
              key);
    }
  }
}

// --- Helper Implementations ---

/* [RESET Domain.sampling]: revert the SAMPLING instrument's config to
 * compiled defaults (sampler_thread/process_fraction are latched at probe
 * start — the framework warns and keeps the running values if live). */
static void reset_domain_sampling_config(int domain_idx) {
  domain_sampling_config_t *sc = &domain_sampling_config[domain_idx];
  sc->interval_us = 0;
  sc->max_depth = PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH;
  sc->overhead_budget_pct = 0.0f;
  sc->output = PINSIGHT_SAMPLING_OUTPUT_RECORD;
  sc->sampler_thread_own = 0;
  sc->process_fraction = 1.0f;
  /* no own value left: the domain takes [Sampling.default] again, when the
   * file has been read */
  pinsight_config_own_keys_clear(domain_idx, PINSIGHT_KEYS_SAMPLING);
}

/* [RESET Domain.tracing]: revert the TRACING instrument's config to
 * install defaults. Does NOT touch [Domain.sampling] state. */
static void reset_domain_trace_config(int domain_idx) {
  if (domain_idx < 0 || domain_idx >= num_domain)
    return;

  // Reset events to installed defaults
  domain_trace_config[domain_idx].events =
      domain_info_table[domain_idx].eventInstallStatus;
  domain_trace_config[domain_idx].last_mode =
      domain_trace_config[domain_idx].mode;
  /* a domain that is OFF stays OFF (D68) */
  if (pinsight_domain_mode_request(domain_idx,
                                   domain_info_table[domain_idx].starting_mode))
    domain_trace_config[domain_idx].mode =
        domain_info_table[domain_idx].starting_mode;
  domain_trace_config[domain_idx].mode_change_fired = 0;
  domain_trace_config[domain_idx].settings =
      pinsight_default_settings(domain_idx);
  /* no own trace_mode left: the domain takes [Tracing.default] again, when
   * the file has been read */
  pinsight_config_own_keys_clear(domain_idx, PINSIGHT_KEYS_TRACING);
}

static void reset_lexgion_config(lexgion_trace_config_t *lg) {
  if (!lg)
    return;
  void *saved_ptr = lg->codeptr;
  // Copy defaults from global lexgion default
  lexgion_config_from_default(lg, lexgion_default_trace_config);
  lg->codeptr = saved_ptr; // Restore codeptr
}

static punit_trace_config_t *
find_exact_punit_config(int domain_idx, domain_punit_set_t *target_set) {
  punit_trace_config_t *curr = domain_punit_trace_config[domain_idx];
  while (curr) {
    // Identity Match: Same Domain (implicit by list), Same Punit Kind, Exact
    // Punit Set Check ONLY the primary domain constraint (domain_idx)
    if (curr->domain_punits[domain_idx].set && target_set[domain_idx].set) {
      // Check kinds
      int match = 1;
      for (int k = 0; k < MAX_NUM_PUNIT_KINDS; k++) {
        int s1 = curr->domain_punits[domain_idx].punit[k].set;
        int s2 = target_set[domain_idx].punit[k].set;

        if (s1 != s2) {
          match = 0;
          break;
        }
        if (s1) {
          if (!bitset_equal(&curr->domain_punits[domain_idx].punit[k].punit_ids,
                            &target_set[domain_idx].punit[k].punit_ids)) {
            match = 0;
            break;
          }
        }
      }
      if (match)
        return curr;
    }
    curr = curr->next;
  }
  return NULL;
}

int find_domain_index(const char *name) {
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, name) == 0)
      return i;
  }
  return -1;
}

static int find_punit_kind_index(int domain_idx, const char *punit_name) {
  struct domain_info *d = &domain_info_table[domain_idx];
  for (int i = 0; i < d->num_punits; i++) {
    if (strcmp(d->punits[i].name, punit_name) == 0)
      return i;
  }
  return -1;
}

// punit string format is "domain.punit(1, 3, 4-10, 12, 15-18),
// domain2.punit2(1, 3, 4-10, 12, 15-18)"
static int parse_punit_set_string(char *spec_str,
                                  domain_punit_set_t *set_array) {
  char *ptr = spec_str;
  while (*ptr) {
    // Skip leading dots/spaces
    while (*ptr == '.' || isspace((unsigned char)*ptr))
      ptr++;
    if (!*ptr)
      break;

    // Parse Domain
    char domain_name[32];
    char *dot = strchr(ptr, '.');
    if (!dot)
      return -1;

    int len = dot - ptr;
    if (len >= sizeof(domain_name))
      len = sizeof(domain_name) - 1;
    strncpy(domain_name, ptr, len);
    domain_name[len] = '\0';
    ptr = dot + 1;

    // Find Domain Index
    int d_idx = find_domain_index(domain_name);

    // Parse Punit Kind
    char punit_kind[32];
    char *paren = strchr(ptr, '(');
    if (!paren)
      return -1;

    len = paren - ptr;
    if (len >= sizeof(punit_kind))
      len = sizeof(punit_kind) - 1;
    strncpy(punit_kind, ptr, len);
    punit_kind[len] = '\0';
    ptr = paren + 1;

    // Find Punit Kind Index
    int p_idx = -1;
    if (d_idx >= 0) {
      p_idx = find_punit_kind_index(d_idx, punit_kind);
    }

    // Parse Range String inside (...)
    char *paren_end = strchr(ptr, ')');
    if (!paren_end)
      return -1;
    *paren_end = '\0';

    // Ptr now points to "1, 3, 4-10..."

    // Populate Struct
    if (d_idx >= 0 && p_idx >= 0) {

      // Initialize bitset only if not already set (to avoid leak)
      if (!set_array[d_idx].punit[p_idx].set) {
        bitset_init(&set_array[d_idx].punit[p_idx].punit_ids, 1024);
      }

      set_array[d_idx].set = 1;
      set_array[d_idx].punit[p_idx].set = 1;

      // Parse ranges into the bitset
      if (bitset_parse_ranges(&set_array[d_idx].punit[p_idx].punit_ids, ptr) !=
          0) {
        fprintf(stderr,
                "PInSight Error: Invalid punit range specification: %s\n", ptr);
        return -1;
      }

      // Validate Punit Range
      struct domain_info *d = &domain_info_table[d_idx];
      int limit_low = d->punits[p_idx].low;
      int limit_high = d->punits[p_idx].high;

      // Check max set bit
      int max_bit = -1;
      // bitset doesn't implement get_max_set_bit inefficiently traverse?
      // Actually, we can check during iteration or just rely on the fact that
      // if a bit is set > limit, it's bad. Simplified check: iterate checking
      // bits? Better: modify bitset.c or just iterate high-low if possible.
      // Given bitset structure isn't fully visible here (opaque pointers
      // usually), we rely on public API. pinsight.h defines bitset as struct
      // with 'size' and 'bits'. If visible: But we can check if any bit < low
      // or > high is set. Since bitset_parse_ranges handles formatting, we just
      // need to validate constraints. ActuallyYou can, `bitset_parse_ranges`
      // might not check limits? "If a punit specified ... must be within range
      // ... If out of range, report warning and ignore." Ignoring means
      // unsetting the bit?

      // Let's implement a simple check loop using proper API
      // Assuming max range isn't huge (usually < 1024 as per init).
      for (int k = 0; k < 1024; k++) { // Max bitset size
        if (bitset_test(&set_array[d_idx].punit[p_idx].punit_ids, k)) {
          if (k < limit_low || k > limit_high) {
            fprintf(stderr,
                    "PInSight Warning: Punit ID %d for %s.%s is out of valid "
                    "range (%d-%d). Ignoring.\n",
                    k, d->name, d->punits[p_idx].name, limit_low, limit_high);
            // Unset it
            bitset_clear(&set_array[d_idx].punit[p_idx].punit_ids, k);
          }
        }
      }
    }

    *paren_end = ')'; // restore
    ptr = paren_end + 1;

    // Skip comma if present
    while (isspace((unsigned char)*ptr))
      ptr++;
    if (*ptr == ',')
      ptr++;
    else if (*ptr != '\0') {
      // Garbage or invalid format found, e.g. .thread without domain
      return -1;
    }
  }
  return 0;
}

/* Has this parse pass seen a [Lexgion(D).default] header? pinsight_load_config
 * resets codeptr to NULL before each parse and the header sets the marker
 * d + 2 (d + 1 marks an entry auto-filled after an earlier parse). */
static int lexgion_domain_default_written(int d) {
  return lexgion_domain_default_trace_config[d].codeptr ==
         (void *)(uintptr_t)(d + 2);
}

/**
 * Implicit inheritance for [Lexgion(address)] / [Lexgion(Domain:name)]
 * sections. There is one rule and no other parent:
 *
 *   Event switches, for EVERY domain D: start from [Lexgion(D).default] if
 *   the file has written one before this section, otherwise from
 *   [D.tracing]. ([Lexgion.default] holds no event switches.)
 *
 *   Rate keys: a named section with a domain (Lexgion(D:name)) starts from
 *   [Lexgion(D).default] if written before it, otherwise from
 *   [Lexgion.default] (see lexgion_config_inherit_rates). An address section,
 *   or a name without a domain, always starts from [Lexgion.default]: its
 *   domain is not known at parse time and a config holds one set of rate
 *   keys.
 *
 * So giving a lexgion its own section does not change what it traces until a
 * key in that section says so. The section may turn on an event that
 * [Lexgion(D).default] has off; it cannot turn on one that [D.tracing] has
 * off (the domain switch is the master switch, tested first at run time).
 * All domains are taken because an address section's domain is not known at
 * parse time; each domain only ever reads its own slot, so this cannot leak
 * one domain's switches into another.
 *
 * This is a snapshot at the point the section header is parsed: a parent
 * section must be written before the sections that inherit from it. It is
 * taken once per parse pass per entry (first encounter), so that a config
 * reload picks up changed parents while a second section for the same
 * lexgion in the same file still merges onto the first.
 */
static void lexgion_config_inherit_events(lexgion_trace_config_t *lc) {
  if (lc == NULL || lc->inherit_gen == config_parse_gen)
    return;
  for (int d = 0; d < num_domain; d++) {
    if (lexgion_domain_default_written(d)) {
      lc->domain_events[d] =
          lexgion_domain_default_trace_config[d].domain_events[d];
    } else {
      lc->domain_events[d].set = 1;
      lc->domain_events[d].events = domain_trace_config[d].events;
    }
  }
  /* calling_context is taken as this file writes it in the section */
  lc->calling_context = PINSIGHT_CC_UNSET;
  lc->inherit_gen = config_parse_gen;
}

/* Rate keys of a named section with a domain: from [Lexgion(D).default] when
 * the file has written one before this section. Call once per parse pass per
 * entry, after domain_index is set. */
static void lexgion_config_inherit_rates(lexgion_trace_config_t *lc) {
  if (lc == NULL || lc->domain_index < 0 || lc->domain_index >= num_domain)
    return;
  const lexgion_trace_config_t *dl =
      &lexgion_domain_default_trace_config[lc->domain_index];
  if (!lexgion_domain_default_written(lc->domain_index))
    return;
  lc->trace_starts_at = dl->trace_starts_at;
  lc->max_num_traces = dl->max_num_traces;
  lc->tracing_rate = dl->tracing_rate;
}

static lexgion_trace_config_t *alloc_lexgion_config(void) {
  if (num_lexgion_trace_configs >= MAX_NUM_LEXGIONS) {
    fprintf(stderr, "PInsight: lexgion config table full\n");
    return NULL;
  }
  lexgion_trace_config_t *lc = &lexgion_trace_config[num_lexgion_trace_configs++];
  lexgion_config_from_default(lc, lexgion_default_trace_config);
  lc->removed = 0;
  lc->inherit_gen = 0; /* force the default inheritance below */
  lexgion_config_inherit_events(lc);
  return lc;
}

static lexgion_trace_config_t *get_or_create_address_lexgion_config(void *codeptr) {
  for (int i = 0; i < num_lexgion_trace_configs; i++)
    if (lexgion_trace_config[i].codeptr == codeptr) {
      lexgion_config_inherit_events(&lexgion_trace_config[i]);
      return &lexgion_trace_config[i];
    }
  lexgion_trace_config_t *lc = alloc_lexgion_config();
  if (lc) lc->codeptr = codeptr;
  return lc;
}

/* Find or create a named lexgion config entry in lexgion_trace_config[].
 * Named entries have codeptr==NULL, name[0]!='\0', and are matched at runtime
 * by lgp->name.  domain_idx==-1 matches any domain. */
static lexgion_trace_config_t *get_or_create_named_lexgion_config(
    int domain_idx, const char *name, const char *filename_hint) {
  if (!name || !name[0]) return NULL;

  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    lexgion_trace_config_t *c = &lexgion_trace_config[i];
    if (c->codeptr != NULL || !c->name[0]) continue;
    if (c->domain_index == domain_idx && strcmp(c->name, name) == 0) {
      c->removed = 0; /* restore on re-parse after reload */
      int first_in_pass = (c->inherit_gen != config_parse_gen);
      lexgion_config_inherit_events(c);
      if (first_in_pass)
        lexgion_config_inherit_rates(c);
      return c;
    }
  }

  lexgion_trace_config_t *lc = alloc_lexgion_config();
  if (!lc) return NULL;
  lc->codeptr = NULL;
  strncpy(lc->name, name, sizeof(lc->name) - 1);
  lc->name[sizeof(lc->name) - 1] = '\0';
  if (filename_hint && filename_hint[0]) {
    strncpy(lc->filename_hint, filename_hint, sizeof(lc->filename_hint) - 1);
    lc->filename_hint[sizeof(lc->filename_hint) - 1] = '\0';
  }
  lc->domain_index = domain_idx;
  lexgion_config_inherit_rates(lc);
  return lc;
}
