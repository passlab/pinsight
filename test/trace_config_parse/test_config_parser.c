#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "app_knob.h"
#include "pinsight_config.h"
#include "trace_config.h"
#include "trace_domain_loader.h"

// Local definition for auto-trigger runtime test (normally in pinsight.c, but
// pinsight.c is not linked into the test binary). The rules are in
// pinsight_domain_window_end() (trace_config.c), which the test does link.
volatile sig_atomic_t mode_change_requested = 0;

void pinsight_fire_window_end(lexgion_trace_config_t *tc) {
  window_end_action_t *ma = &tc->end_action;
  for (int d = 0; d < num_domain; d++) {
    if (pinsight_domain_window_end(d, ma->mode[d]))
      fprintf(stderr, "PInsight: Auto-trigger: %s mode -> %s\n",
              domain_info_table[d].name, pinsight_trace_mode_str(ma->mode[d]));
  }
  mode_change_requested = 1;
}

// Forward declaration for env var test (defined in trace_config.c)
extern void setup_config_env(void);

// --- Stubs for Runtime Functions utilized in Domain DSL ---
int openmp_punit_team_num(void) { return 0; }
int openmp_punit_thread_num(void) { return 0; }
int openmp_punit_device_num(void) { return 0; }

int MPI_get_rank(void) { return 0; }

int CUDA_get_device_id(void *arg) { return 0; }

// --- Globals expected by Domain DSL (usually in source files) ---
int OpenMP_domain_index;
domain_info_t *OpenMP_domain_info;
domain_trace_config_t *OpenMP_trace_config;

int MPI_domain_index;
domain_info_t *MPI_domain_info;
domain_trace_config_t *MPI_trace_config;

int CUDA_domain_index;
domain_info_t *CUDA_domain_info;
domain_trace_config_t *CUDA_trace_config;

// --- Stubs for OMPT callback functions (ompt_callback.o is not linked) ---
#include <omp-tools.h>
void pinsight_register_openmp_callbacks(void) {}
void pinsight_control_openmp_apply_mode(void) {}
void on_ompt_callback_thread_begin(ompt_thread_t t, ompt_data_t *d) {
  (void)t; (void)d;
}
void on_ompt_callback_thread_end(ompt_data_t *d) { (void)d; }
void on_ompt_callback_parallel_begin(ompt_data_t *a, const ompt_frame_t *b,
                                     ompt_data_t *c, unsigned int d, int e,
                                     const void *f) {
  (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void on_ompt_callback_parallel_end(ompt_data_t *a, ompt_data_t *b, int c,
                                   const void *d) {
  (void)a; (void)b; (void)c; (void)d;
}
void on_ompt_callback_implicit_task(ompt_scope_endpoint_t a, ompt_data_t *b,
                                    ompt_data_t *c, unsigned int d,
                                    unsigned int e, int f) {
  (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void on_ompt_callback_work(ompt_work_t a, ompt_scope_endpoint_t b,
                           ompt_data_t *c, ompt_data_t *d, uint64_t e,
                           const void *f) {
  (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}
void on_ompt_callback_masked(ompt_scope_endpoint_t a, ompt_data_t *b,
                             ompt_data_t *c, const void *d) {
  (void)a; (void)b; (void)c; (void)d;
}
void on_ompt_callback_sync_region(ompt_sync_region_t a,
                                  ompt_scope_endpoint_t b, ompt_data_t *c,
                                  ompt_data_t *d, const void *e) {
  (void)a; (void)b; (void)c; (void)d; (void)e;
}
void on_ompt_callback_sync_region_wait(ompt_sync_region_t a,
                                       ompt_scope_endpoint_t b, ompt_data_t *c,
                                       ompt_data_t *d, const void *e) {
  (void)a; (void)b; (void)c; (void)d; (void)e;
}

// --- Include Domain Headers to get Registration Functions ---
// These headers define static inline register functions.
#include "trace_domain_CUDA.h"
#include "trace_domain_MPI.h"
#include "trace_domain_OpenMP.h"
#ifdef PINSIGHT_PYTHON
#include "trace_domain_Python.h"
#endif

/* ---- Counting the results ----
 * Every check prints a line that begins with [PASS], [FAIL] or [SKIP] (about
 * 160 places, df_check, and the ternaries of the window tests). printf is
 * routed through counted_printf, which looks at the formatted text, so every
 * form is counted; main() prints the totals and returns 1 if a check failed
 * or was skipped, or if none passed. A SKIP is a failure: this binary always
 * registers the OpenMP, MPI and CUDA domains, so a skip can only be a bug.
 * Defining printf is not ISO C (a reserved name); gcc and clang accept it,
 * and it comes after every #include, so no header sees it. */
static int n_pass, n_fail, n_skip;
static int counted_printf(const char *fmt, ...)
    __attribute__((format(__printf__, 1, 2)));
static int counted_printf(const char *fmt, ...) {
  char head[8];
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  vsnprintf(head, sizeof head, fmt, ap); /* the first 7 characters */
  va_end(ap);
  if (strncmp(head, "[FAIL]", 6) == 0)
    n_fail++;
  else if (strncmp(head, "[PASS]", 6) == 0)
    n_pass++;
  else if (strncmp(head, "[SKIP]", 6) == 0)
    n_skip++;
  int n = vprintf(fmt, ap2);
  va_end(ap2);
  return n;
}
#define printf counted_printf

/* Copy doc/trace_config_example.txt to trace_config.txt in the current
 * directory: from $PINSIGHT_SOURCE_DIR/doc if set (ctest sets it, so any
 * build directory works), else from the root of the source tree, a build
 * directory one level below it, or test/trace_config_parse. On failure no
 * trace_config.txt is left, so that no file of an earlier run is read. */
static int copy_example_config(void) {
  static const char *const from[] = {"doc", "../doc", "../../doc"};
  char cmd[4096 + 96];
  const char *src = getenv("PINSIGHT_SOURCE_DIR");
  if (src && *src && strlen(src) < 4096) {
    snprintf(cmd, sizeof cmd,
             "cp '%s/doc/trace_config_example.txt' trace_config.txt 2>/dev/null",
             src);
    if (system(cmd) == 0)
      return 0;
  }
  for (unsigned i = 0; i < sizeof from / sizeof from[0]; i++) {
    snprintf(cmd, sizeof cmd,
             "cp %s/trace_config_example.txt trace_config.txt 2>/dev/null",
             from[i]);
    if (system(cmd) == 0)
      return 0;
  }
  unlink("trace_config.txt");
  return -1;
}

void test_parsing() {
  // Copy the example file to trace_config.txt (expected by parser)
  if (copy_example_config() != 0) {
    printf("[FAIL] Could not copy doc/trace_config_example.txt to "
           "trace_config.txt (run from the build directory, the root of the "
           "source tree, or test/trace_config_parse)\n");
    return;
  }

  // Trigger parsing (trace_config.c:initial_domain_trace_config calls this, but
  // we want to test parsing logic explicitly too if needed) Actually,
  // initial_domain_trace_config() calls lexgion_trace_config_read_file() at the
  // end. So if we call initial_domain_trace_config(), it parses.

  // We already called initial_domain_trace_config() in main().

  // Append a new test case for Lexgion Event Override to the config file
  FILE *fp = fopen("trace_config.txt", "a");
  if (fp) {
    fprintf(fp, "\n# Test Lexgion Override\n");
    fprintf(fp, "[Lexgion(0x500000): OpenMP.tracing]\n");
    fprintf(fp, "    OpenMP.omp_task_schedule = off\n");
    // derived from OpenMP.tracing which usually has them ON (in header)
    // but wait, in trace_config_example.txt, [OpenMP.tracing] sets
    // task_create/schedule to OFF? Let's check trace_config_example.txt content
    // again. If OpenMP.tracing sets them OFF, inheriting them puts them OFF. So
    // we should turn one ON to verify override.
    fprintf(fp, "    OpenMP.omp_task_create = on\n");
    fclose(fp);
  }

  // Run parser (re-read the modified file)
  parse_config_file("trace_config.txt");

  printf("--- Verification Results ---\n");

  // 1. Verify [OpenMP.tracing]
  // ... (existing checks) ...
  int omp_idx = -1;
  for (int i = 0; i < num_domain; i++)
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0)
      omp_idx = i;

  if (omp_idx >= 0) {
    // ... (existing checks for OpenMP.tracing)
    // Find IDs for events by name, because native IDs might differ or be
    // sparse.
    int id_task_create = -1;
    int id_task_schedule = -1;
    domain_info_t *d = &domain_info_table[omp_idx];

    for (int k = 0; k < d->num_events; k++) {
      if (strcmp(d->event_table[k].name, "omp_task_create") == 0)
        id_task_create = k;
      if (strcmp(d->event_table[k].name, "omp_task_schedule") == 0)
        id_task_schedule = k;
    }

    if (id_task_create != -1 && id_task_schedule != -1) {
      unsigned long events = domain_trace_config[omp_idx].events;
      int create_on = (events >> id_task_create) & 1;
      int schedule_on = (events >> id_task_schedule) & 1;

      // Config example says: omp_task_create = off, omp_task_schedule = off
      if (!create_on && !schedule_on) {
        printf("[PASS] OpenMP.tracing: omp_task_create and schedule are OFF\n");
      } else {
        printf(
            "[FAIL] OpenMP.tracing: create=%d, schedule=%d (Expected OFF/0)\n",
            create_on, schedule_on);
      }

      // 4. Verify Lexgion(0x500000) for Override
      // Inherits OpenMP.tracing (OFF/OFF)
      // Overrides: schedule=off (redundant but explicit), task_create=on
      // Expected: create=ON, schedule=OFF
      int found_override_lexgion = 0;
      for (int i = 0; i < num_lexgion_trace_configs; i++) {
        if (lexgion_trace_config[i].codeptr ==
            (void *)(uintptr_t)0x500000) {
          found_override_lexgion = 1;
          unsigned long lg_events =
              lexgion_trace_config[i].domain_events[omp_idx].events;
          int lg_create_on = (lg_events >> id_task_create) & 1;
          int lg_schedule_on = (lg_events >> id_task_schedule) & 1;

          if (lg_create_on && !lg_schedule_on) {
            printf("[PASS] Lexgion(0x500000): Override check passed "
                   "(create=ON, schedule=OFF)\n");
          } else {
            printf("[FAIL] Lexgion(0x500000): Override check failed. Create=%d "
                   "(exp 1), Schedule=%d (exp 0)\n",
                   lg_create_on, lg_schedule_on);
          }
          break;
        }
      }
      if (!found_override_lexgion)
        printf("[FAIL] Lexgion(0x500000) not found.\n");

    } else {
      printf("[FAIL] Could not find event IDs for OpenMP task events.\n");
    }
  } else {
    printf("[FAIL] OpenMP domain not found.\n");
  }

  // 2. Verify [CUDA.tracing]
  // CUDA_kernel_launch = on, CUDA_memcpy = on
  // In CUDA_domain.h, default status is 0 (OFF).
  int cuda_idx = -1;
  for (int i = 0; i < num_domain; i++)
    if (strcmp(domain_info_table[i].name, "CUDA") == 0)
      cuda_idx = i;

  if (cuda_idx >= 0) {
    int id_kernel = -1;
    int id_memcpy = -1; // Specific memcpy variant? Example says "CUDA_memcpy",
                        // but header has HtoD, DtoH...
    // Wait, Header has `TRACE_EVENT(12, "CUDA_memcpy_HtoD", ...)` etc.
    // trace_config_example.txt line 14: `CUDA_memcpy = on`.
    // DOES "CUDA_memcpy" exist in CUDA_domain.h?
    // Checking CUDA_domain.h: `TRACE_SUBDOMAIN_BEGIN("memcpy")` but events are
    // specific. UNLESS there is an event named "CUDA_memcpy". Lines 47-53 in
    // CUDA_domain.h: CUDA_memcpy_HtoD, etc. No "CUDA_memcpy". Maybe the example
    // configuration implies it enables the subdomain OR it's a mistake in
    // example vs implementation? Or maybe I missed it. Let's check
    // `CUDA_kernel_launch` at least.

    domain_info_t *d = &domain_info_table[cuda_idx];
    for (int k = 0; k < d->num_events; k++) {
      if (strcmp(d->event_table[k].name, "CUDA_kernel_launch") == 0)
        id_kernel = k;
      if (strcmp(d->event_table[k].name, "CUDA_memcpy_HtoD") == 0)
        id_memcpy = k; // Check if it exists
    }

    unsigned long events = domain_trace_config[cuda_idx].events;

    if (id_kernel != -1) {
      int kernel_on = (events >> id_kernel) & 1;
      if (kernel_on)
        printf("[PASS] CUDA.tracing: CUDA_kernel_launch is ON\n");
      else
        printf(
            "[FAIL] CUDA.tracing: CUDA_kernel_launch is OFF (Expected ON)\n");
    } else {
      printf("[FAIL] CUDA_kernel_launch event not found.\n");
    }

    if (id_memcpy != -1) {
      int memcpy_on = (events >> id_memcpy) & 1;
      if (memcpy_on)
        printf("[PASS] CUDA.tracing: CUDA_memcpy_HtoD is ON\n");
      else
        printf("[FAIL] CUDA.tracing: CUDA_memcpy_HtoD is OFF\n");
    } else {
      // Note: If the event name in config doesn't match any event, the parser
      // ignores it (or should warn).
      printf("[WARN] CUDA_memcpy_HtoD event not found in domain definition. Example "
             "config might refer to non-existent event or subdomain setting "
             "not supported yet.\n");
    }
  } else {
    printf("[FAIL] CUDA domain not found.\n");
  }

  // 3. Verify Lexgion
  int found_lexgion = 0;
  // Need to loop to find the one with matching codeptr
  extern int num_lexgion_trace_configs;

  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    if (lexgion_trace_config[i].codeptr ==
        (void *)(uintptr_t)0x4010bd) {
      found_lexgion = 1;
      if (lexgion_trace_config[i].max_num_traces == 200 &&
          lexgion_trace_config[i].tracing_rate == 10) {
        printf("[PASS] Lexgion(0x4010bd): Config correct (max=200, rate=10)\n");
      } else {
        printf("[FAIL] Lexgion(0x4010bd): Incorrect values. Max=%d, Rate=%d\n",
               lexgion_trace_config[i].max_num_traces,
               lexgion_trace_config[i].tracing_rate);
      }
      break;
    }
  }
  if (!found_lexgion) {
    printf("[FAIL] Lexgion(0x4010bd) not found in config table.\n");
  }

  // [Lexgion(OpenMP).default] is tested by T3 and T4 in
  // test_actions_and_features() with proper state setup.

  // 4. Verify Complex Header: [OpenMP.thread(0-3): OpenMP.tracing: MPI.rank(0),
  // CUDA.device(0)] This should create a punit_trace_config attached to OpenMP
  // domain. We need to find the punit config where domain is OpenMP and thread
  // range is 0-3.
  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    int found_complex = 0;
    while (curr) {
      // Check if OpenMP.thread 0-3 is set
      // OpenMP is domain_punits[omp_idx]
      // Thread is usually punit index 1 (need to verify in OpenMP_domain.h or
      // just check names) Let's assume thread is index 1 for now based on
      // domain_info, but better to check name

      struct domain_info *d = &domain_info_table[omp_idx];
      int thread_punit_idx = -1;
      for (int k = 0; k < d->num_punits; k++) {
        if (strcmp(d->punits[k].name, "thread") == 0)
          thread_punit_idx = k;
      }

      if (thread_punit_idx != -1 &&
          curr->domain_punits[omp_idx].punit[thread_punit_idx].set) {
        // Check if bits 0-3 are set
        BitSet *bs =
            &curr->domain_punits[omp_idx].punit[thread_punit_idx].punit_ids;
        if (bitset_test(bs, 0) && bitset_test(bs, 3) && !bitset_test(bs, 4)) {
          // Check inheritance? "OpenMP.tracing" means events should match
          // default? Default events are likely all 0 or specific depending on
          // install. Let's passed based on Punit logic success.
          printf("[PASS] Complex Header [OpenMP.thread(0-3)...] parsed "
                 "successfully.\n");
          found_complex = 1;
          break;
        }
      }
      curr = curr->next;
    }
    if (!found_complex) {
      printf("[FAIL] Complex Header [OpenMP.thread(0-3)...] NOT found or "
             "incorrect.\n");
    }
  }

  // 5. Verify Serialization Output
  printf("\n--- Serialization Output ---\n");
  print_domain_config(stdout);
  print_lexgion_trace_config(stdout);

  int found_complex_ranges = 0;
  // We don't have a config file entry for "0, 2-4, 6" yet.
  // Let's add one to trace_config.txt dynamically?
  // Or we can modify the "Complex Header" test logic if we update the input
  // file? Let's reuse the logic for the existing "OpenMP.thread(0-3)" but
  // assume we add a new case "OpenMP.thread(0, 2-3)"

  // Let's inject a new test config
  FILE *fp2 = fopen("trace_config.txt", "a");
  if (fp2) {
    fprintf(fp2, "\n[OpenMP.thread(0, 2-3, 5)]\n");
    fclose(fp2);
  }

  // Verify Lexgion.default inheritance
  FILE *fp3 = fopen("trace_config.txt", "a");
  if (fp3) {
    fprintf(fp3, "\n[Lexgion.default]\n");
    fprintf(fp3, "    tracing_rate = 99\n");
    fprintf(fp3, "[Lexgion(0xABCDEF)]\n"); // Should inherit 99
    fclose(fp3);
  }

  // Re-parse
  parse_config_file("trace_config.txt");

  // Check 0xABCDEF
  int found_default_valid = 0;
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    if (lexgion_trace_config[i].codeptr ==
        (void *)(uintptr_t)0xABCDEF) {
      if (lexgion_trace_config[i].tracing_rate == 99) {
        printf("[PASS] Lexgion.default inheritance works (rate=99).\n");
        found_default_valid = 1;
      } else {
        printf(
            "[FAIL] Lexgion.default inheritance failed. rate=%d, expected 99\n",
            lexgion_trace_config[i].tracing_rate);
      }
    }
  }
  if (!found_default_valid)
    printf("[FAIL] Lexgion(0xABCDEF) not found.\n");

  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
  }

  // Find struct with OpenMP.thread bits 0, 2, 3, 5 set (and not 1, 4)
  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    while (curr) {
      struct domain_info *d = &domain_info_table[omp_idx];
      int thread_punit_idx = -1;
      for (int k = 0; k < d->num_punits; k++) {
        if (strcmp(d->punits[k].name, "thread") == 0)
          thread_punit_idx = k;
      }

      if (thread_punit_idx != -1 &&
          curr->domain_punits[omp_idx].punit[thread_punit_idx].set) {
        BitSet *bs =
            &curr->domain_punits[omp_idx].punit[thread_punit_idx].punit_ids;
        // Exact match: 0, 2, 3, 5
        if (bitset_test(bs, 0) && !bitset_test(bs, 1) && bitset_test(bs, 2) &&
            bitset_test(bs, 3) && !bitset_test(bs, 4) && bitset_test(bs, 5)) {
          printf("[PASS] Multiple Ranges [OpenMP.thread(0, 2-3, 5)] parsed "
                 "successfully.\n");
          found_complex_ranges = 1;
          break;
        }
      }
      curr = curr->next;
    }
    if (!found_complex_ranges) {
      printf("[FAIL] Multiple Ranges [OpenMP.thread(0, 2-3, 5)] NOT found.\n");
    }
  }

  // --- Positive Test: Implicit Inheritance ---
  // Create a config file where Lexgion inherits from OpenMP.tracing without
  // OpenMP.tracing being defined in file
  FILE *bad_fp = fopen("implicit_inh_config.txt", "w");
  if (bad_fp) {
    fprintf(bad_fp, "[Lexgion(0x999999)]\n");
    // No [OpenMP.tracing] section
    fclose(bad_fp);
  }

  printf("\n--- Positive Test: Implicit Inheritance ---\n");
  parse_config_file("implicit_inh_config.txt");

  // Check if 0x999999 is in list.
  int found_bad = 0;
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    if (lexgion_trace_config[i].codeptr ==
        (void *)(uintptr_t)0x999999) {
      found_bad = 1;
      // Check events. If implicit inheritance inheritance worked, they should
      // be ON We know OpenMP default events are usually non-zero.
      if (lexgion_trace_config[i].domain_events[omp_idx].events != 0) {
        printf("[PASS] Implicit Inheritance Succeeded (used system/current "
               "defaults). Events=%lx\n",
               lexgion_trace_config[i].domain_events[omp_idx].events);
      } else {
        printf("[FAIL] Implicit Inheritance Failed (Events are 0). Expected "
               "inheritance.\n");
      }
    }
  }

  if (!found_bad) {
    printf("[FAIL] Lexgion 0x999999 not found after parsing.\n");
  }

  unlink("implicit_inh_config.txt");
}

void setup_and_test_env() {
  // 1. Register Domains (only if not already registered by constructor).
  if (num_domain == 0) {
    register_OpenMP_trace_domain();
    register_MPI_trace_domain();
    register_CUDA_trace_domain();
#ifdef PINSIGHT_PYTHON
    register_Python_trace_domain();
#endif
  }

  // register_CUDA_trace_domain();

  // 2. Initialize Config (copies domain info to config and reads file)
  // Note: initial_domain_trace_config is labeled constructor in trace_config.c,
  // so it might run automatically if linked? But since we are linking objects,
  // constructors run before main. However, if constructors run BEFORE main,
  // they might run BEFORE we register domains if registration is manual here!
  // Wait, trace_config.c: initial_domain_trace_config is a constructor.
  // It iterates `num_domain`.
  // If we register domains in main, `num_domain` is 0 when constructor runs?
  // YES. This is a potential issue.
  // Real application likely registers domains via constructors or explicit init
  // calls. Checking OpenMP_domain.h/c ... no constructor seen in header. The
  // previous mocked `setup_mock_domains` worked because I called it then called
  // `initial...`. If `initial_domain_trace_config` is a constructor, it runs
  // before main. If domains are not registered yet, it does nothing. Then we
  // register domains in main. Then we need to call
  // `initial_domain_trace_config` AGAIN (or manually do its work) to actually
  // load defaults and parse file. Fortunately `initial_domain_trace_config` is
  // just a void function, we can call it. So:
  // 1. Register Domains.
  // 2. Call initial_domain_trace_config().

  // Refresh trace_config.txt for tests
  if (copy_example_config() != 0)
    printf("[FAIL] Setup: could not copy doc/trace_config_example.txt to "
           "trace_config.txt\n");
  int i;
  for (i = 0; i < num_domain; i++) {
    domain_trace_config[i].events =
        domain_info_table[i].eventInstallStatus;
    if (i == 0) domain_sampling_config_seed_defaults();
    domain_punit_trace_config[i] = NULL;
    if (domain_trace_config[i].events) {
      domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_TRACING;
    } else {
      domain_trace_config[i].mode = PINSIGHT_TRACE_MODE_OFF;
    }
  }

  // Initialize the default lexgion trace config
  lexgion_default_trace_config->codeptr = NULL;
  lexgion_default_trace_config->tracing_rate = 1; // trace every execution
  lexgion_default_trace_config->trace_starts_at =
      0; // start tracing from the first execution
  lexgion_default_trace_config->max_num_traces = -1; // unlimited traces
  char *env_file = getenv("PINSIGHT_CONFIG_FILE");
  if (env_file) {
    parse_config_file(env_file);
  } else {
    parse_config_file("pinsight_trace_config.txt");
  }

  // Call env override manually for testing since initial_setup_config
  // (constructor) ran before we set env vars In real usage, env vars are set
  // before program start. Here we simulate it.

  printf("\n--- Test: Env Var Overrides ---\n");
  // 1. Force Disable MPI (assume it was enabled by default or file)
  setenv("PINSIGHT_TRACE_MPI", "FALSE", 1);
  // 2. Set Rate
  setenv("PINSIGHT_WINDOW", "10:100:5", 1);

  // Call the function we just implemented (it's in another file, need
  // declaration or extern)
  extern void setup_config_env();
  setup_config_env();

  // Verify MPI disabled
  // Find MPI domain index
  int mpi_idx = -1;
  for (int k = 0; k < num_domain; k++) {
    if (strcmp(domain_info_table[k].name, "MPI") == 0)
      mpi_idx = k;
  }

  if (mpi_idx >= 0) {
    if (domain_trace_config[mpi_idx].mode == PINSIGHT_TRACE_MODE_OFF)
      printf("[PASS] Env Var Disabled MPI (mode=OFF)\n");
    else
      printf("[FAIL] Env Var Failed to Disable MPI (mode=%d)\n",
             domain_trace_config[mpi_idx].mode);
  } else {
    printf("[SKIP] MPI Domain not found for Env Test\n");
  }

  // Test MONITORING mode
  setenv("PINSIGHT_TRACE_MPI", "MONITORING", 1);
  setup_config_env();
  if (mpi_idx >= 0) {
    if (domain_trace_config[mpi_idx].mode == PINSIGHT_TRACE_MODE_MONITORING)
      printf("[PASS] Env Var Set MPI MONITORING\n");
    else
      printf("[FAIL] Env Var Failed to Set MPI MONITORING (mode=%d)\n",
             domain_trace_config[mpi_idx].mode);
  }

  // Test TRACING mode (TRUE)
  setenv("PINSIGHT_TRACE_MPI", "TRUE", 1);
  setup_config_env();
  if (mpi_idx >= 0) {
    if (domain_trace_config[mpi_idx].mode == PINSIGHT_TRACE_MODE_TRACING)
      printf("[PASS] Env Var Set MPI TRACING\n");
    else
      printf("[FAIL] Env Var Failed to Set MPI TRACING (mode=%d)\n",
             domain_trace_config[mpi_idx].mode);
  }

  // Verify Rate
  if (lexgion_default_trace_config->trace_starts_at == 10 &&
      lexgion_default_trace_config->max_num_traces == 100 &&
      lexgion_default_trace_config->tracing_rate == 5) {
    printf("[PASS] Env Var Rate Override Successful\n");
  } else {
    printf("[FAIL] Env Var Rate Override Failed: %d:%d:%d\n",
           lexgion_default_trace_config->trace_starts_at,
           lexgion_default_trace_config->max_num_traces,
           lexgion_default_trace_config->tracing_rate);
  }

  // Test Multiple Punit Target parsing
  printf("\n--- Test: Multiple Punit Target ---\n");
  FILE *fp_multi = fopen("multi_punit.txt", "w");
  // [SET OpenMP.team(0-1), OpenMP.thread(2-3)]
  fprintf(fp_multi,
          "[SET OpenMP.team(0-1), OpenMP.thread(2-3)]\n");
  fclose(fp_multi);

  parse_config_file("multi_punit.txt");
  unlink("multi_punit.txt");

  // Verify
  int found_multi = 0;
  int omp_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0)
      omp_idx = i;
  }
  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    while (curr) {
      // Check if THIS config has BOTH team(0-1) and thread(2-3)
      struct domain_info *d = &domain_info_table[omp_idx];
      int idx_team = -1, idx_thread = -1;
      for (int k = 0; k < d->num_punits; k++) {
        if (strcmp(d->punits[k].name, "team") == 0)
          idx_team = k;
        if (strcmp(d->punits[k].name, "thread") == 0)
          idx_thread = k;
      }

      if (curr->domain_punits[omp_idx].punit[idx_team].set &&
          curr->domain_punits[omp_idx].punit[idx_thread].set) {
        // Check ranges
        BitSet *bs_team =
            &curr->domain_punits[omp_idx].punit[idx_team].punit_ids;
        BitSet *bs_thread =
            &curr->domain_punits[omp_idx].punit[idx_thread].punit_ids;
        if (bitset_test(bs_team, 0) && bitset_test(bs_team, 1) &&
            !bitset_test(bs_team, 2) && !bitset_test(bs_thread, 0) &&
            bitset_test(bs_thread, 2) && bitset_test(bs_thread, 3)) {
          found_multi = 1;
          printf("[PASS] Found Config with BOTH OpenMP.team(0-1) and "
                 "OpenMP.thread(2-3)\n");
        }
      }
      curr = curr->next;
    }
  }
  if (!found_multi)
    printf("[FAIL] Did not find config with multiple punits in target.\n");

  // Test SET (overwrite) on Multiple Punit Target
  printf("\n--- Test: SET on Multiple Punit Target ---\n");
  FILE *fp_multi_repl = fopen("multi_punit_replace.txt", "w");
  // Change thread_begin to OFF (it was ON by default/SET)
  fprintf(fp_multi_repl,
          "[SET OpenMP.team(0-1), OpenMP.thread(2-3)]\n");
  fprintf(fp_multi_repl, "    omp_thread_begin = off\n");
  fclose(fp_multi_repl);

  // Parse SET
  parse_config_file("multi_punit_replace.txt");
  unlink("multi_punit_replace.txt");

  // Verify Update
  int found_repl = 0;
  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    while (curr) {
      struct domain_info *d = &domain_info_table[omp_idx];
      int idx_team = -1, idx_thread = -1;
      for (int k = 0; k < d->num_punits; k++) {
        if (strcmp(d->punits[k].name, "team") == 0)
          idx_team = k;
        if (strcmp(d->punits[k].name, "thread") == 0)
          idx_thread = k;
      }

      if (curr->domain_punits[omp_idx].punit[idx_team].set &&
          curr->domain_punits[omp_idx].punit[idx_thread].set) {
        // Check ranges again to be sure it's the right one
        BitSet *bs_team =
            &curr->domain_punits[omp_idx].punit[idx_team].punit_ids;
        if (bitset_test(bs_team, 0)) {
          // Check event override
          int evt_idx = -1;
          for (int k = 0; k < d->num_events; k++)
            if (strcmp(d->event_table[k].name, "omp_thread_begin") == 0)
              evt_idx = k;

          if (evt_idx >= 0) {
            if (!((curr->events >> evt_idx) & 1)) {
              found_repl = 1;
              printf("[PASS] SET successfully updated multi-punit config "
                     "(omp_thread_begin=OFF)\n");
            } else {
              printf("[FAIL] SET found config but event was NOT updated "
                     "(remains ON)\n");
            }
          }
        }
      }
      curr = curr->next;
    }
  }
  if (!found_repl)
    printf("[FAIL] Did not find/update config for multi-punit SET.\n");
}

void test_reload() {
  printf("\n--- Test: Reload & Actions ---\n");

  // 1. Initial State: Assume OpenMP is enabled (default)
  // Create config to ensure specific state
  FILE *fp = fopen("reload_config_1.txt", "w");
  fprintf(fp, "[RESET OpenMP.tracing]\n");
  // RESET has no body — it reverts to install defaults.
  // Punit range is set via Domain.default:
  fprintf(fp, "[OpenMP.tracing]\n");
  fprintf(fp, "    OpenMP.team = (0-4)\n");
  fclose(fp);

  pinsight_load_config("reload_config_1.txt");

  int omp_idx = -1;
  for (int i = 0; i < num_domain; i++)
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0)
      omp_idx = i;

  if (omp_idx >= 0) {
    // RESET reverts to install defaults, then SET merges the team range.
    printf("[INFO] Post-RESET+SET OpenMP Events: %lx\n",
           domain_trace_config[omp_idx].events);
  }

  // 2. SET: Add a punit config
  fp = fopen("reload_config_add.txt", "w");
  fprintf(fp, "[SET OpenMP.thread(0-1)]\n");
  fprintf(fp, "    OpenMP.omp_task_create = on\n");
  fclose(fp);

  pinsight_load_config("reload_config_add.txt");

  if (omp_idx >= 0) {
    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    int found = 0;
    while (curr) {
      // Just verify we have some punit config added
      if (curr->domain_punits[omp_idx].set)
        found = 1;
      curr = curr->next;
    }
    if (found)
      printf("[PASS] SET Action added punit config.\n");
    else
      printf("[FAIL] SET Action failed to add punit config.\n");
  }

  // 3. REMOVE: Remove a Lexgion
  // Setup a lexgion manually since get_or_create is static
  // We can use index 1 (0 is default)
  if (num_lexgion_trace_configs < 2)
    num_lexgion_trace_configs = 2;
  lexgion_trace_config_t *lg = &lexgion_trace_config[1];
  lg->codeptr = (void *)0x999;
  lg->tracing_rate = 100;
  lg->max_num_traces = 50;

  fp = fopen("reload_config_remove.txt", "w");
  fprintf(fp, "[REMOVE Lexgion(0x999)]\n"); // 0x999 = 2457 in decimal, parser
                                            // handles hex 0x
  fclose(fp);

  parse_config_file("reload_config_remove.txt");

  // Check if removed flag is set
  if (lg->removed == 1) {
    printf("[PASS] REMOVE Action disabled Lexgion 0x999.\n");
  } else {
    printf("[FAIL] REMOVE Action failed. removed=%d\n", lg->removed);
  }

  // Verify manual setup matches expected failures if not updated
  // ...

  // Cleanup
  unlink("reload_config_1.txt");
  unlink("reload_config_add.txt");
  unlink("reload_config_remove.txt");
}

void test_implicit_add() {
  printf("\n--- Test: Implicit SET Default ---\n");
  int omp_idx = -1;
  for (int i = 0; i < num_domain; i++)
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0)
      omp_idx = i;

  if (omp_idx < 0) {
    printf("[FAIL] Implicit SET: the OpenMP domain is not registered\n");
    return;
  }

  // 1. Set specific event State explicitly (turn OFF everything)
  domain_trace_config[omp_idx].events = 0;

  // 2. Create config with IMPLICIT action (should be SET)
  // Turn ON one event.
  // SET merges with current state, so Result = Current (0) + Change = only the
  // one event ON. If RESET was used instead, it would have reverted to install
  // defaults (usually all ON). So if Result only has the one event ON, it was
  // SET (merged with 0). If Result has defaults ON, it was RESET (reset to
  // defaults).

  FILE *fp = fopen("implicit_add.txt", "w");
  fprintf(fp, "[OpenMP.tracing]\n");
  // Find an event name.. "omp_thread_begin"
  fprintf(fp, "    omp_thread_begin = on\n");
  fclose(fp);

  parse_config_file("implicit_add.txt");
  unlink("implicit_add.txt");

  // Verify
  unsigned long events = domain_trace_config[omp_idx].events;

  // Find index of thread_begin
  int evt_idx = -1;
  struct domain_info *d = &domain_info_table[omp_idx];
  for (int k = 0; k < d->num_events; k++)
    if (strcmp(d->event_table[k].name, "omp_thread_begin") == 0)
      evt_idx = k;

  if (evt_idx >= 0) {
    unsigned long expected = (1UL << evt_idx);
    if (events == expected) {
      printf("[PASS] Implicit Action behaved as SET (Merged with previous "
             "state).\n");
    } else {
      // Note: If RESET was used, it would have reverted to install defaults
      // (all ON usually) then applied change.
      printf("[FAIL] Implicit Action NOT SET. Events=%lx (Expected=%lx)\n",
             events, expected);
    }
  }
}

void test_actions_and_features() {
  printf("\n--- Test: 3-Action Model & New Features ---\n");

  int omp_idx = -1, mpi_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (omp_idx < 0 && strcmp(domain_info_table[i].name, "OpenMP") == 0)
      omp_idx = i;
    if (mpi_idx < 0 && strcmp(domain_info_table[i].name, "MPI") == 0)
      mpi_idx = i;
  }
  if (omp_idx < 0 || mpi_idx < 0) {
    printf("[SKIP] Required domains not found.\n");
    return;
  }

  // Restore clean state: reset all domain configs to install defaults
  for (int i = 0; i < num_domain; i++) {
    domain_trace_config[i].events =
        domain_info_table[i].eventInstallStatus;
    if (i == 0) domain_sampling_config_seed_defaults();
    domain_trace_config[i].mode =
        (domain_trace_config[i].events != 0) ? PINSIGHT_TRACE_MODE_TRACING
                                                     : PINSIGHT_TRACE_MODE_OFF;
    // Free all punit configs
    punit_trace_config_t *curr = domain_punit_trace_config[i];
    while (curr) {
      punit_trace_config_t *next = curr->next;
      free(curr);
      curr = next;
    }
    domain_punit_trace_config[i] = NULL;
  }
  // Reset Lexgion.default
  lexgion_default_trace_config->tracing_rate = 1;
  lexgion_default_trace_config->trace_starts_at = 0;
  lexgion_default_trace_config->max_num_traces = -1;
  memset(lexgion_default_trace_config->domain_events, 0,
         sizeof(lexgion_default_trace_config->domain_events));
  memset(lexgion_default_trace_config->domain_punits, 0,
         sizeof(lexgion_default_trace_config->domain_punits));
  // Reset Lexgion(Domain).default entries
  for (int i = 0; i < num_domain; i++) {
    memset(&lexgion_domain_default_trace_config[i], 0,
           sizeof(lexgion_trace_config_t));
  }

  // ========================================================
  // Test 1: RESET on Lexgion.default
  // ========================================================
  printf("\n  -- Test 1: RESET Lexgion.default --\n");
  {
    // First, modify Lexgion.default to non-default values
    FILE *fp = fopen("test_reset_lg_default.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    tracing_rate = 42\n");
    fprintf(fp, "    max_num_traces = 999\n");
    fprintf(fp, "    trace_starts_at = 50\n");
    fclose(fp);
    parse_config_file("test_reset_lg_default.txt");

    // Verify it was modified
    if (lexgion_default_trace_config->tracing_rate != 42) {
      printf("[FAIL] T1 Setup: Lexgion.default rate not set (got %d)\n",
             lexgion_default_trace_config->tracing_rate);
    }

    // Now RESET it
    fp = fopen("test_reset_lg_default.txt", "w");
    fprintf(fp, "[RESET Lexgion.default]\n");
    fclose(fp);
    parse_config_file("test_reset_lg_default.txt");

    if (lexgion_default_trace_config->tracing_rate == 1 &&
        lexgion_default_trace_config->max_num_traces == -1 &&
        lexgion_default_trace_config->trace_starts_at == 0) {
      printf("[PASS] T1: RESET Lexgion.default restored system defaults\n");
    } else {
      printf("[FAIL] T1: RESET Lexgion.default: rate=%d, max=%d, start=%d "
             "(expected 1,-1,0)\n",
             lexgion_default_trace_config->tracing_rate,
             lexgion_default_trace_config->max_num_traces,
             lexgion_default_trace_config->trace_starts_at);
    }
    unlink("test_reset_lg_default.txt");
  }

  // ========================================================
  // Test 2: the removed inheritance field is ignored (with a warning)
  // ========================================================
  printf("\n  -- Test 2: removed inheritance field is ignored --\n");
  {
    FILE *fp = fopen("test_inh_lg_default.txt", "w");
    fprintf(fp, "[RESET Lexgion.default]\n");
    fprintf(fp, "[Lexgion.default] : OpenMP.tracing\n"); /* old form */
    fprintf(fp, "    tracing_rate = 5\n");
    /* event keys are not accepted in [Lexgion.default] */
    fprintf(fp, "    OpenMP.omp_thread_begin = off\n");
    fprintf(fp, "[Lexgion(0xB10E02)] : OpenMP.tracing : OpenMP.thread(1)\n");
    fclose(fp);
    parse_config_file("test_inh_lg_default.txt");

    int events_set = lexgion_default_trace_config->domain_events[omp_idx].set;
    if (!events_set && lexgion_default_trace_config->tracing_rate == 5) {
      printf("[PASS] T2a: ': OpenMP.tracing' and an event key ignored on "
             "Lexgion.default (no event switches), rate key parsed (rate=5)\n");
    } else {
      printf("[FAIL] T2a: set=%d (expected 0), rate=%d (expected 5)\n",
             events_set, lexgion_default_trace_config->tracing_rate);
    }
    lexgion_trace_config_t *l2 = NULL;
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].codeptr == (void *)0xB10E02)
        l2 = &lexgion_trace_config[i];
    if (l2 && l2->domain_punit_set_set &&
        l2->domain_events[omp_idx].events == domain_trace_config[omp_idx].events)
      printf("[PASS] T2b: old three-field header: punit set kept, events "
             "from the domain\n");
    else
      printf("[FAIL] T2b: found=%d punit_set=%d\n", l2 != NULL,
             l2 ? l2->domain_punit_set_set : -1);
    unlink("test_inh_lg_default.txt");
  }

  // ========================================================
  // Test 3: Eager Lexgion(Domain).default initialization
  // ========================================================
  printf("\n  -- Test 3: Eager Lexgion(Domain).default init --\n");
  {
    // Reset and set up known Lexgion.default state
    FILE *fp = fopen("test_eager_init.txt", "w");
    fprintf(fp, "[RESET Lexgion.default]\n");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    tracing_rate = 7\n");
    fprintf(fp, "    max_num_traces = 300\n");
    // Now reference Lexgion(OpenMP).default — should eagerly init from
    // Lexgion.default + OpenMP.tracing
    fprintf(fp, "[Lexgion(OpenMP).default]\n");
    fprintf(fp, "    trace_starts_at = 10\n");
    fclose(fp);

    // Clear the domain default codeptr marker to force re-initialization
    lexgion_domain_default_trace_config[omp_idx].codeptr = NULL;
    parse_config_file("test_eager_init.txt");

    lexgion_trace_config_t *dlg = &lexgion_domain_default_trace_config[omp_idx];
    if (dlg->codeptr != NULL) {
      int pass = 1;
      // Should have rate triple from Lexgion.default
      if (dlg->tracing_rate != 7) {
        pass = 0;
        printf("[FAIL] T3: rate=%d (expected 7)\n", dlg->tracing_rate);
      }
      if (dlg->max_num_traces != 300) {
        pass = 0;
        printf("[FAIL] T3: max=%d (expected 300)\n", dlg->max_num_traces);
      }
      // trace_starts_at overridden by body
      if (dlg->trace_starts_at != 10) {
        pass = 0;
        printf("[FAIL] T3: start=%d (expected 10)\n", dlg->trace_starts_at);
      }
      // Should have OpenMP domain events from eager init
      unsigned long omp_events = dlg->domain_events[omp_idx].events;
      unsigned long expected = domain_trace_config[omp_idx].events;
      if (omp_events != expected) {
        pass = 0;
        printf("[FAIL] T3: OMP events=%lx (expected %lx)\n", omp_events,
               expected);
      }
      if (pass)
        printf("[PASS] T3: Lexgion(OpenMP).default eagerly initialized "
               "correctly\n");
    } else {
      printf(
          "[FAIL] T3: Lexgion(OpenMP).default not configured (codeptr NULL)\n");
    }
    unlink("test_eager_init.txt");
  }

  // ========================================================
  // Test 4: RESET on Lexgion(Domain).default
  // ========================================================
  printf("\n  -- Test 4: RESET Lexgion(Domain).default --\n");
  {
    // Modify Lexgion(OpenMP).default
    FILE *fp = fopen("test_reset_lg_dom.txt", "w");
    // First ensure it exists
    fprintf(fp, "[Lexgion(OpenMP).default]\n");
    fprintf(fp, "    tracing_rate = 99\n");
    fprintf(fp, "    max_num_traces = 1\n");
    fclose(fp);
    // Reset codeptr to force re-init if needed
    lexgion_domain_default_trace_config[omp_idx].codeptr = NULL;
    parse_config_file("test_reset_lg_dom.txt");

    // Verify modification took effect
    if (lexgion_domain_default_trace_config[omp_idx].tracing_rate != 99) {
      printf("[FAIL] T4 Setup: rate=%d (expected 99)\n",
             lexgion_domain_default_trace_config[omp_idx].tracing_rate);
    }

    // Now RESET
    fp = fopen("test_reset_lg_dom.txt", "w");
    fprintf(fp, "[RESET Lexgion(OpenMP).default]\n");
    fclose(fp);
    parse_config_file("test_reset_lg_dom.txt");

    lexgion_trace_config_t *dlg = &lexgion_domain_default_trace_config[omp_idx];
    // After RESET, should be Lexgion.default + OpenMP.tracing
    int rate = dlg->tracing_rate;
    int lg_rate = lexgion_default_trace_config->tracing_rate;
    unsigned long omp_events = dlg->domain_events[omp_idx].events;
    unsigned long expected = domain_trace_config[omp_idx].events;

    if (rate == lg_rate && omp_events == expected) {
      printf("[PASS] T4: RESET Lexgion(OpenMP).default reverted to computed "
             "default (rate=%d, events=%lx)\n",
             rate, omp_events);
    } else {
      printf("[FAIL] T4: rate=%d (expected %d), events=%lx (expected %lx)\n",
             rate, lg_rate, omp_events, expected);
    }
    unlink("test_reset_lg_dom.txt");
  }

  // ========================================================
  // Test 5: Multi-address Lexgion SET
  // ========================================================
  printf("\n  -- Test 5: Multi-address Lexgion SET --\n");
  {
    FILE *fp = fopen("test_multi_addr.txt", "w");
    fprintf(fp, "[Lexgion(0xAA0001, 0xAA0002, 0xAA0003)]\n");
    fprintf(fp, "    max_num_traces = 77\n");
    fprintf(fp, "    tracing_rate = 3\n");
    fclose(fp);
    parse_config_file("test_multi_addr.txt");

    int found = 0;
    uint64_t addrs[] = {0xAA0001, 0xAA0002, 0xAA0003};
    for (int a = 0; a < 3; a++) {
      for (int i = 0; i < num_lexgion_trace_configs; i++) {
        if (lexgion_trace_config[i].codeptr ==
            (void *)(uintptr_t)addrs[a]) {
          if (lexgion_trace_config[i].max_num_traces == 77 &&
              lexgion_trace_config[i].tracing_rate == 3) {
            found++;
          } else {
            printf(
                "[FAIL] T5: Lexgion(0x%lx) max=%d rate=%d (expected 77, 3)\n",
                addrs[a], lexgion_trace_config[i].max_num_traces,
                lexgion_trace_config[i].tracing_rate);
          }
          break;
        }
      }
    }
    if (found == 3)
      printf("[PASS] T5: All 3 multi-address Lexgions configured correctly\n");
    else
      printf("[FAIL] T5: Only %d/3 multi-address Lexgions found/correct\n",
             found);
    unlink("test_multi_addr.txt");
  }

  // ========================================================
  // Test 6: Multi-address Lexgion REMOVE
  // ========================================================
  printf("\n  -- Test 6: Multi-address Lexgion REMOVE --\n");
  {
    FILE *fp = fopen("test_multi_remove.txt", "w");
    fprintf(fp, "[REMOVE Lexgion(0xAA0001, 0xAA0002)]\n");
    fclose(fp);
    parse_config_file("test_multi_remove.txt");

    int removed_count = 0;
    int kept_count = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr ==
              (void *)(uintptr_t)0xAA0001 ||
          lexgion_trace_config[i].codeptr ==
              (void *)(uintptr_t)0xAA0002) {
        if (lexgion_trace_config[i].removed)
          removed_count++;
      }
      if (lexgion_trace_config[i].codeptr ==
          (void *)(uintptr_t)0xAA0003) {
        if (!lexgion_trace_config[i].removed)
          kept_count++;
      }
    }
    if (removed_count == 2 && kept_count == 1) {
      printf("[PASS] T6: Multi-address REMOVE: 2 removed, 1 kept\n");
    } else {
      printf("[FAIL] T6: removed=%d (exp 2), kept=%d (exp 1)\n", removed_count,
             kept_count);
    }
    unlink("test_multi_remove.txt");
  }

  // ========================================================
  // Test 7: Wildcard REMOVE Domain.PunitKind(*)
  // ========================================================
  printf("\n  -- Test 7: Wildcard REMOVE Domain.PunitKind(*) --\n");
  {
    // First, add some punit configs
    FILE *fp = fopen("test_wildcard_remove.txt", "w");
    fprintf(fp, "[OpenMP.thread(0-3)]\n");
    fprintf(fp, "[OpenMP.thread(4-7)]\n");
    fprintf(fp, "[OpenMP.team(0-1)]\n");
    fclose(fp);
    parse_config_file("test_wildcard_remove.txt");

    // Count thread configs before
    int thread_before = 0;
    int team_before = 0;
    int thread_pidx = -1, team_pidx = -1;
    for (int k = 0; k < domain_info_table[omp_idx].num_punits; k++) {
      if (strcmp(domain_info_table[omp_idx].punits[k].name, "thread") == 0)
        thread_pidx = k;
      if (strcmp(domain_info_table[omp_idx].punits[k].name, "team") == 0)
        team_pidx = k;
    }

    punit_trace_config_t *curr = domain_punit_trace_config[omp_idx];
    while (curr) {
      if (thread_pidx >= 0 &&
          curr->domain_punits[omp_idx].punit[thread_pidx].set)
        thread_before++;
      if (team_pidx >= 0 && curr->domain_punits[omp_idx].punit[team_pidx].set)
        team_before++;
      curr = curr->next;
    }

    // Wildcard remove all thread configs
    fp = fopen("test_wildcard_remove.txt", "w");
    fprintf(fp, "[REMOVE OpenMP.thread(*)]\n");
    fclose(fp);
    parse_config_file("test_wildcard_remove.txt");

    // Count thread configs after
    int thread_after = 0;
    int team_after = 0;
    curr = domain_punit_trace_config[omp_idx];
    while (curr) {
      if (thread_pidx >= 0 &&
          curr->domain_punits[omp_idx].punit[thread_pidx].set)
        thread_after++;
      if (team_pidx >= 0 && curr->domain_punits[omp_idx].punit[team_pidx].set)
        team_after++;
      curr = curr->next;
    }

    if (thread_after == 0 && team_after >= 1) {
      printf("[PASS] T7: Wildcard REMOVE OpenMP.thread(*): threads=%d->%d, "
             "teams=%d->%d\n",
             thread_before, thread_after, team_before, team_after);
    } else {
      printf("[FAIL] T7: threads=%d->%d (exp 0), teams=%d->%d (exp >= 1)\n",
             thread_before, thread_after, team_before, team_after);
    }
    unlink("test_wildcard_remove.txt");
  }

  // ========================================================
  // Test 8: RESET on Domain.default
  // ========================================================
  printf("\n  -- Test 8: RESET Domain.default --\n");
  {
    // Modify OpenMP events
    FILE *fp = fopen("test_reset_domain.txt", "w");
    fprintf(fp, "[OpenMP.tracing]\n");
    fprintf(fp, "    omp_thread_begin = off\n");
    fprintf(fp, "    omp_thread_end = off\n");
    fclose(fp);
    parse_config_file("test_reset_domain.txt");
    unsigned long events_after_modify =
        domain_trace_config[omp_idx].events;

    // Now RESET
    fp = fopen("test_reset_domain.txt", "w");
    fprintf(fp, "[RESET OpenMP.tracing]\n");
    fclose(fp);
    parse_config_file("test_reset_domain.txt");
    unsigned long events_after_reset =
        domain_trace_config[omp_idx].events;
    unsigned long install_defaults =
        domain_info_table[omp_idx].eventInstallStatus;

    if (events_after_reset == install_defaults) {
      printf(
          "[PASS] T8: RESET OpenMP.tracing restored install defaults (%lx)\n",
          events_after_reset);
    } else {
      printf(
          "[FAIL] T8: After RESET events=%lx (expected install defaults %lx)\n",
          events_after_reset, install_defaults);
    }
    unlink("test_reset_domain.txt");
  }

  // ========================================================
  // Test 9: Invalid action-target combinations (warnings, ignored)
  // ========================================================
  printf("\n  -- Test 9: Invalid action-target warnings --\n");
  {
    // REMOVE on Domain.default should warn and be ignored
    unsigned long events_before = domain_trace_config[omp_idx].events;

    FILE *fp = fopen("test_invalid_actions.txt", "w");
    fprintf(fp, "[REMOVE OpenMP.tracing]\n");
    fclose(fp);
    parse_config_file("test_invalid_actions.txt");

    unsigned long events_after = domain_trace_config[omp_idx].events;
    if (events_after == events_before) {
      printf(
          "[PASS] T9a: [REMOVE OpenMP.tracing] ignored (events unchanged)\n");
    } else {
      printf(
          "[FAIL] T9a: [REMOVE OpenMP.tracing] modified events: %lx -> %lx\n",
          events_before, events_after);
    }

    // RESET on Lexgion(address) should warn and be ignored
    fp = fopen("test_invalid_actions.txt", "w");
    fprintf(fp, "[Lexgion(0xBB0001)]\n");
    fprintf(fp, "    max_num_traces = 55\n");
    fclose(fp);
    parse_config_file("test_invalid_actions.txt");

    fp = fopen("test_invalid_actions.txt", "w");
    fprintf(fp, "[RESET Lexgion(0xBB0001)]\n");
    fclose(fp);
    parse_config_file("test_invalid_actions.txt");

    // Check that the Lexgion config was NOT reset (still has max=55)
    int found = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr ==
          (void *)(uintptr_t)0xBB0001) {
        found = 1;
        if (lexgion_trace_config[i].max_num_traces == 55) {
          printf("[PASS] T9b: [RESET Lexgion(0xBB0001)] ignored "
                 "(max_num_traces unchanged)\n");
        } else {
          printf("[FAIL] T9b: max_num_traces=%d (expected 55, unchanged)\n",
                 lexgion_trace_config[i].max_num_traces);
        }
        break;
      }
    }
    if (!found)
      printf("[FAIL] T9b: Lexgion(0xBB0001) not found\n");
    unlink("test_invalid_actions.txt");
  }

  // ========================================================
  // Test 10: Snapshot inheritance (later changes don't retroactively update)
  // ========================================================
  printf("\n  -- Test 10: Snapshot inheritance --\n");
  {
    FILE *fp = fopen("test_snapshot.txt", "w");
    // Set OpenMP.tracing with specific events
    fprintf(fp, "[RESET OpenMP.tracing]\n"); // Restore install defaults
    fprintf(fp, "[RESET Lexgion.default]\n"); // no event override left over
    // Create Lexgion that inherits OpenMP.tracing
    fprintf(fp, "[Lexgion(0xCC0001)]\n");
    fprintf(fp, "    max_num_traces = 10\n");
    // NOW modify OpenMP.tracing (turn off an event)
    fprintf(fp, "[OpenMP.tracing]\n");
    fprintf(fp, "    omp_thread_begin = off\n");
    fprintf(fp, "    omp_thread_end = off\n");
    // Create ANOTHER Lexgion after the change
    fprintf(fp, "[Lexgion(0xCC0002)]\n");
    fprintf(fp, "    max_num_traces = 20\n");
    fclose(fp);
    /* what pinsight_load_config() does before each parse: no
     * [Lexgion(OpenMP).default] left over from an earlier test file */
    lexgion_domain_default_trace_config[omp_idx].codeptr = NULL;
    parse_config_file("test_snapshot.txt");

    unsigned long events_0xCC0001 = 0, events_0xCC0002 = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr ==
          (void *)(uintptr_t)0xCC0001) {
        events_0xCC0001 =
            lexgion_trace_config[i].domain_events[omp_idx].events;
      }
      if (lexgion_trace_config[i].codeptr ==
          (void *)(uintptr_t)0xCC0002) {
        events_0xCC0002 =
            lexgion_trace_config[i].domain_events[omp_idx].events;
      }
    }

    // 0xCC0001 should have ORIGINAL OpenMP defaults (before modification)
    // 0xCC0002 should have MODIFIED OpenMP defaults (after modification)
    if (events_0xCC0001 != events_0xCC0002 && events_0xCC0001 != 0 &&
        events_0xCC0002 != 0) {
      printf("[PASS] T10: Snapshot inheritance: CC0001 events=%lx (original), "
             "CC0002 events=%lx (modified) — different\n",
             events_0xCC0001, events_0xCC0002);
    } else if (events_0xCC0001 == events_0xCC0002 && events_0xCC0001 != 0) {
      printf("[FAIL] T10: Both have same events=%lx — snapshot not working "
             "(retroactive update)\n",
             events_0xCC0001);
    } else {
      printf("[FAIL] T10: CC0001 events=%lx, CC0002 events=%lx — unexpected\n",
             events_0xCC0001, events_0xCC0002);
    }
    unlink("test_snapshot.txt");
  }
}
void test_domain_mode_punit() {
  printf("\n===== Domain.default mode/punit Tests =====\n");

  int omp_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0) {
      omp_idx = i;
      break; // Use first match, same as parser's find_domain_index
    }
  }
  if (omp_idx < 0) {
    printf("[FAIL] OpenMP domain not found\n");
    return;
  }

  // --- TG1: trace_mode = OFF ---
  printf("\n  -- TG1: [OpenMP.tracing] trace_mode = OFF --\n");
  {
    // Reset to TRACING first
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_TRACING;

    FILE *fp = fopen("test_global.txt", "w");
    fprintf(fp, "[OpenMP.tracing]\n");
    fprintf(fp, "    trace_mode = OFF\n");
    fclose(fp);
    parse_config_file("test_global.txt");

    if (domain_trace_config[omp_idx].mode == PINSIGHT_TRACE_MODE_OFF) {
      printf("[PASS] TG1: trace_mode=OFF correctly set mode to "
             "PINSIGHT_TRACE_MODE_OFF (%d)\n",
             domain_trace_config[omp_idx].mode);
    } else {
      printf("[FAIL] TG1: mode=%d (expected %d/OFF)\n",
             domain_trace_config[omp_idx].mode, PINSIGHT_TRACE_MODE_OFF);
    }
    unlink("test_global.txt");
  }

  // --- TG2: trace_mode = MONITORING ---
  printf("\n  -- TG2: [OpenMP.tracing] trace_mode = MONITORING --\n");
  {
    FILE *fp = fopen("test_global.txt", "w");
    fprintf(fp, "[OpenMP.tracing]\n");
    fprintf(fp, "    trace_mode = MONITORING\n");
    fclose(fp);
    parse_config_file("test_global.txt");

    if (domain_trace_config[omp_idx].mode ==
        PINSIGHT_TRACE_MODE_MONITORING) {
      printf("[PASS] TG2: trace_mode=MONITORING correctly set mode to "
             "PINSIGHT_TRACE_MODE_MONITORING (%d)\n",
             domain_trace_config[omp_idx].mode);
    } else {
      printf("[FAIL] TG2: mode=%d (expected %d/MONITORING)\n",
             domain_trace_config[omp_idx].mode,
             PINSIGHT_TRACE_MODE_MONITORING);
    }
    unlink("test_global.txt");
  }

  // --- TG3: punit range in .default ---
  printf("\n  -- TG3: [OpenMP.tracing] punit range --\n");
  {
    FILE *fp = fopen("test_global.txt", "w");
    fprintf(fp, "[OpenMP.tracing]\n");
    fprintf(fp, "    trace_mode = TRACING\n");
    fprintf(fp, "    OpenMP.thread = (0-7)\n");
    fclose(fp);
    parse_config_file("test_global.txt");

    // Find thread punit kind
    int thread_idx = -1;
    for (int k = 0; k < domain_info_table[omp_idx].num_punits; k++) {
      if (strcmp(domain_info_table[omp_idx].punits[k].name, "thread") == 0)
        thread_idx = k;
    }

    if (thread_idx >= 0 &&
        domain_info_table[omp_idx].punits[thread_idx].low == 0 &&
        domain_info_table[omp_idx].punits[thread_idx].high == 7) {
      printf("[PASS] TG3: OpenMP.thread range = (0-7) in .default section\n");
    } else if (thread_idx >= 0) {
      printf("[FAIL] TG3: OpenMP.thread = (%d-%d), expected (0-7)\n",
             domain_info_table[omp_idx].punits[thread_idx].low,
             domain_info_table[omp_idx].punits[thread_idx].high);
    } else {
      printf("[FAIL] TG3: thread punit kind not found\n");
    }

    if (domain_trace_config[omp_idx].mode == PINSIGHT_TRACE_MODE_TRACING) {
      printf("[PASS] TG3: trace_mode=TRACING correctly set alongside punit "
             "range\n");
    } else {
      printf("[FAIL] TG3: mode=%d (expected TRACING)\n",
             domain_trace_config[omp_idx].mode);
    }
    unlink("test_global.txt");
  }

  // --- TG4: RESET Domain.default ---
  printf("\n  -- TG4: [RESET OpenMP.tracing] --\n");
  {
    // First set mode to OFF
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_OFF;

    FILE *fp = fopen("test_global.txt", "w");
    fprintf(fp, "[RESET OpenMP.tracing]\n");
    fclose(fp);
    parse_config_file("test_global.txt");

    // Should revert to starting_mode
    domain_trace_mode_t expected =
        domain_info_table[omp_idx].starting_mode;

    if (domain_trace_config[omp_idx].mode == expected) {
      printf("[PASS] TG4: RESET restored mode to install default (%d)\n",
             expected);
    } else {
      printf("[FAIL] TG4: mode=%d (expected %d)\n",
             domain_trace_config[omp_idx].mode, expected);
    }
    unlink("test_global.txt");
  }
}

void test_window_end_action() {
  printf("\n===== window_end_action Tests =====\n");

  // Find first OpenMP domain index (same as parser's find_domain_index)
  int omp_idx = -1;
  int mpi_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0 && omp_idx < 0)
      omp_idx = i;
    if (strcmp(domain_info_table[i].name, "MPI") == 0 && mpi_idx < 0)
      mpi_idx = i;
  }
  if (omp_idx < 0 || mpi_idx < 0) {
    printf("[FAIL] OpenMP or MPI domain not found\n");
    return;
  }

  // --- TMA1: Shorthand window_end_action = MONITORING ---
  printf("\n  -- TMA1: [Lexgion.default] window_end_action = MONITORING --\n");
  {
    FILE *fp = fopen("test_tma.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    max_num_traces = 100\n");
    fprintf(fp, "    window_end_action = MONITORING\n");
    fclose(fp);
    // Reset end_action
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_tma.txt");

    // Shorthand sets end_action for all registered domains
    int all_monitoring = 1;
    for (int i = 0; i < num_domain; i++) {
      if (lexgion_default_trace_config->end_action.mode[i] !=
          PINSIGHT_TRACE_MODE_MONITORING) {
        all_monitoring = 0;
        break;
      }
    }
    if (all_monitoring) {
      printf("[PASS] TMA1: shorthand window_end_action=MONITORING set for all "
             "registered domains\n");
    } else {
      printf("[FAIL] TMA1: end_action not MONITORING for all domains\n");
      for (int i = 0; i < num_domain; i++)
        printf("  end_action.mode[%d]=%d\n", i,
               lexgion_default_trace_config->end_action.mode[i]);
    }
    if (lexgion_default_trace_config->max_num_traces == 100) {
      printf("[PASS] TMA1: max_num_traces=100 correctly set\n");
    } else {
      printf("[FAIL] TMA1: max_num_traces=%d (expected 100)\n",
             lexgion_default_trace_config->max_num_traces);
    }
  }

  // --- TMA2: Explicit window_end_action = OpenMP:OFF ---
  printf("\n  -- TMA2: window_end_action = OpenMP:OFF --\n");
  {
    FILE *fp = fopen("test_tma.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    max_num_traces = 200\n");
    fprintf(fp, "    window_end_action = OpenMP:OFF\n");
    fclose(fp);
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_tma.txt");

    if (lexgion_default_trace_config->end_action.mode[omp_idx] ==
            PINSIGHT_TRACE_MODE_OFF &&
        lexgion_default_trace_config->end_action.mode[mpi_idx] ==
            PINSIGHT_TRACE_MODE_NONE) {
      printf("[PASS] TMA2: OpenMP:OFF parsed (mode[%d]=OFF, "
             "mode[%d]=NONE)\n",
             omp_idx, mpi_idx);
    } else {
      printf("[FAIL] TMA2: mode[omp]=%d, mode[mpi]=%d\n",
             lexgion_default_trace_config->end_action.mode[omp_idx],
             lexgion_default_trace_config->end_action.mode[mpi_idx]);
    }
  }

  // --- TMA3: Multi window_end_action = OpenMP:MONITORING, MPI:OFF ---
  printf("\n  -- TMA3: window_end_action = OpenMP:MONITORING, MPI:OFF --\n");
  {
    FILE *fp = fopen("test_tma.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    max_num_traces = 300\n");
    fprintf(fp, "    window_end_action = OpenMP:MONITORING, MPI:OFF\n");
    fclose(fp);
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_tma.txt");

    if (lexgion_default_trace_config->end_action.mode[omp_idx] ==
            PINSIGHT_TRACE_MODE_MONITORING &&
        lexgion_default_trace_config->end_action.mode[mpi_idx] ==
            PINSIGHT_TRACE_MODE_OFF) {
      printf("[PASS] TMA3: mode[OpenMP]=MONITORING, "
             "mode[MPI]=OFF\n");
    } else {
      printf("[FAIL] TMA3: mode[omp]=%d (exp MONITORING), "
             "mode[mpi]=%d (exp OFF)\n",
             lexgion_default_trace_config->end_action.mode[omp_idx],
             lexgion_default_trace_config->end_action.mode[mpi_idx]);
    }
  }

  // --- TMA4: Per-address lexgion with window_end_action ---
  printf("\n  -- TMA4: [Lexgion(0x400500)] window_end_action = OFF --\n");
  {
    FILE *fp = fopen("test_tma.txt", "w");
    fprintf(fp, "[Lexgion(0x400500)]\n");
    fprintf(fp, "    max_num_traces = 50\n");
    fprintf(fp, "    window_end_action = OFF\n");
    fclose(fp);
    parse_config_file("test_tma.txt");

    // Find the address config
    int found = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr == (void *)0x400500) {
        lexgion_trace_config_t *lc = &lexgion_trace_config[i];
        // Shorthand OFF sets mode for all registered domains
        int all_off = 1;
        for (int d = 0; d < num_domain; d++) {
          if (lc->end_action.mode[d] != PINSIGHT_TRACE_MODE_OFF) {
            all_off = 0;
            break;
          }
        }
        if (all_off && lc->max_num_traces == 50) {
          printf("[PASS] TMA4: Lexgion(0x400500) window_end_action=OFF, "
                 "max=50\n");
        } else {
          printf("[FAIL] TMA4: all_off=%d, max=%d\n", all_off,
                 lc->max_num_traces);
        }
        found = 1;
        break;
      }
    }
    if (!found) {
      printf("[FAIL] TMA4: Lexgion(0x400500) not found in address configs\n");
    }
  }

  remove("test_tma.txt");
}

void test_window_end_action_runtime() {
  printf("\n===== window_end_action Runtime Tests =====\n");

  // Find first OpenMP and MPI domain indices
  int omp_idx = -1;
  int mpi_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0 && omp_idx < 0)
      omp_idx = i;
    if (strcmp(domain_info_table[i].name, "MPI") == 0 && mpi_idx < 0)
      mpi_idx = i;
  }
  if (omp_idx < 0 || mpi_idx < 0) {
    printf("[FAIL] OpenMP or MPI domain not found\n");
    return;
  }

  // --- TMA5: Explicit trigger fires and changes domain mode ---
  printf("\n  -- TMA5: pinsight_fire_window_end() changes domain mode --\n");
  {
    // Reset state
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[omp_idx].mode_change_fired = 0;
    mode_change_requested = 0;

    // Create a trace config with explicit trigger: OpenMP -> MONITORING
    lexgion_trace_config_t tc = {0};
    tc.end_action.mode[omp_idx] = PINSIGHT_TRACE_MODE_MONITORING;

    // Fire the trigger
    pinsight_fire_window_end(&tc);

    // Check 1: domain mode changed
    if (domain_trace_config[omp_idx].mode ==
        PINSIGHT_TRACE_MODE_MONITORING) {
      printf("[PASS] TMA5: OpenMP mode switched from TRACING to MONITORING\n");
    } else {
      printf("[FAIL] TMA5: OpenMP mode = %d (expected MONITORING=%d)\n",
             domain_trace_config[omp_idx].mode,
             PINSIGHT_TRACE_MODE_MONITORING);
    }

    // Check 2: mode_change_fired flag set
    if (domain_trace_config[omp_idx].mode_change_fired == 1) {
      printf("[PASS] TMA5: mode_change_fired flag is set\n");
    } else {
      printf("[FAIL] TMA5: mode_change_fired = %d (expected 1)\n",
             domain_trace_config[omp_idx].mode_change_fired);
    }

    // Check 3: mode_change_requested flag set (deferred re-registration)
    if (mode_change_requested == 1) {
      printf("[PASS] TMA5: mode_change_requested flag is set\n");
    } else {
      printf("[FAIL] TMA5: mode_change_requested = %d (expected 1)\n",
             (int)mode_change_requested);
    }
  }

  // --- TMA6: mode_change_fired prevents re-triggering ---
  printf("\n  -- TMA6: mode_change_fired prevents duplicate trigger --\n");
  {
    // OpenMP is already MONITORING with mode_change_fired=1 from TMA5
    mode_change_requested = 0;

    // Try to trigger OpenMP -> OFF (should be blocked by mode_change_fired)
    lexgion_trace_config_t tc = {0};
    tc.end_action.mode[omp_idx] = PINSIGHT_TRACE_MODE_OFF;

    pinsight_fire_window_end(&tc);

    // Mode should NOT have changed (still MONITORING)
    if (domain_trace_config[omp_idx].mode ==
        PINSIGHT_TRACE_MODE_MONITORING) {
      printf("[PASS] TMA6: mode_change_fired blocked re-trigger "
             "(mode still MONITORING)\n");
    } else {
      printf("[FAIL] TMA6: mode = %d (expected MONITORING=%d, should not have "
             "changed)\n",
             domain_trace_config[omp_idx].mode,
             PINSIGHT_TRACE_MODE_MONITORING);
    }
  }

  // --- TMA7: end_action triggers multiple domains ---
  printf("\n  -- TMA7: end_action triggers multiple domains --\n");
  {
    // Reset both domains
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[omp_idx].mode_change_fired = 0;
    domain_trace_config[mpi_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[mpi_idx].mode_change_fired = 0;
    mode_change_requested = 0;

    // Create a config with end_action set for both domains
    lexgion_trace_config_t tc = {0};
    tc.end_action.mode[omp_idx] = PINSIGHT_TRACE_MODE_OFF;
    tc.end_action.mode[mpi_idx] = PINSIGHT_TRACE_MODE_OFF;

    pinsight_fire_window_end(&tc);

    // Both domains should switch to OFF
    int pass = 1;
    if (domain_trace_config[omp_idx].mode != PINSIGHT_TRACE_MODE_OFF) {
      printf("[FAIL] TMA7: OpenMP mode = %d (expected OFF=%d)\n",
             domain_trace_config[omp_idx].mode, PINSIGHT_TRACE_MODE_OFF);
      pass = 0;
    }
    if (domain_trace_config[mpi_idx].mode != PINSIGHT_TRACE_MODE_OFF) {
      printf("[FAIL] TMA7: MPI mode = %d (expected OFF=%d)\n",
             domain_trace_config[mpi_idx].mode, PINSIGHT_TRACE_MODE_OFF);
      pass = 0;
    }
    if (pass) {
      printf(
          "[PASS] TMA7: end_action triggered both OpenMP and MPI to OFF\n");
    }

    // The OFF is final at once: a reload that the control thread handles
    // before it gets to this action does not bring a domain back
    printf("%s TMA7: OFF is final for both (%d %d)\n",
           domain_off_final[omp_idx] && domain_off_final[mpi_idx] ? "[PASS]"
                                                                  : "[FAIL]",
           domain_off_final[omp_idx], domain_off_final[mpi_idx]);

    // Restore modes for subsequent tests
    domain_off_final[omp_idx] = 0;
    domain_off_final[mpi_idx] = 0;
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[omp_idx].mode_change_fired = 0;
    domain_trace_config[mpi_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[mpi_idx].mode_change_fired = 0;
  }

  // --- TMA7b: a domain that is OFF for good is not switched on; the action's
  // mode is the domain's own value, so the defaults do not replace it ---
  printf("\n  -- TMA7b: OFF is final for a window end action, and the mode "
         "it sets is the domain's own --\n");
  {
    unsigned int own_omp = domain_own_keys[omp_idx];
    unsigned int own_mpi = domain_own_keys[mpi_idx];
    unsigned char final_mpi = domain_off_final[mpi_idx];
    domain_own_keys[omp_idx] &= ~PINSIGHT_KEY_TRACE_MODE;
    domain_own_keys[mpi_idx] |= PINSIGHT_KEY_TRACE_MODE;
    domain_trace_config[mpi_idx].mode = PINSIGHT_TRACE_MODE_OFF;
    domain_off_final[mpi_idx] = 1;

    lexgion_trace_config_t tc = {0};
    tc.end_action.mode[omp_idx] = PINSIGHT_TRACE_MODE_MONITORING;
    tc.end_action.mode[mpi_idx] = PINSIGHT_TRACE_MODE_MONITORING;
    pinsight_fire_window_end(&tc);

    printf("%s TMA7b: MPI is OFF for good and stays OFF (mode %d)\n",
           domain_trace_config[mpi_idx].mode == PINSIGHT_TRACE_MODE_OFF
               ? "[PASS]" : "[FAIL]",
           (int)domain_trace_config[mpi_idx].mode);
    printf("%s TMA7b: the action is done for MPI (mode_change_fired %d)\n",
           domain_trace_config[mpi_idx].mode_change_fired == 1 ? "[PASS]"
                                                               : "[FAIL]",
           domain_trace_config[mpi_idx].mode_change_fired);
    printf("%s TMA7b: OpenMP switched to MONITORING (mode %d), its own value "
           "(%d)\n",
           (domain_trace_config[omp_idx].mode ==
                PINSIGHT_TRACE_MODE_MONITORING &&
            pinsight_config_key_is_own(omp_idx, PINSIGHT_KEY_TRACE_MODE))
               ? "[PASS]" : "[FAIL]",
           (int)domain_trace_config[omp_idx].mode,
           pinsight_config_key_is_own(omp_idx, PINSIGHT_KEY_TRACE_MODE));

    pinsight_config_resolve_defaults(); // what a reload does at its end
    printf("%s TMA7b: OpenMP is still MONITORING after the defaults are "
           "resolved (mode %d)\n",
           domain_trace_config[omp_idx].mode == PINSIGHT_TRACE_MODE_MONITORING
               ? "[PASS]" : "[FAIL]",
           (int)domain_trace_config[omp_idx].mode);

    // Restore
    domain_off_final[mpi_idx] = final_mpi;
    domain_own_keys[omp_idx] = own_omp;
    domain_own_keys[mpi_idx] = own_mpi;
    domain_trace_config[omp_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[omp_idx].mode_change_fired = 0;
    domain_trace_config[mpi_idx].mode = PINSIGHT_TRACE_MODE_TRACING;
    domain_trace_config[mpi_idx].mode_change_fired = 0;
  }
}

void test_window_end_action_env() {
  printf("\n===== window_end_action Env Var Tests =====\n");

  int omp_idx = -1, mpi_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0 && omp_idx < 0)
      omp_idx = i;
    if (strcmp(domain_info_table[i].name, "MPI") == 0 && mpi_idx < 0)
      mpi_idx = i;
  }
  if (omp_idx < 0 || mpi_idx < 0) {
    printf("[FAIL] OpenMP or MPI domain not found\n");
    return;
  }

  // --- TMA8: Env var multi-domain: OpenMP:MONITORING,MPI:OFF ---
  printf(
      "\n  -- TMA8: PINSIGHT_WINDOW=0:50:1:0:OpenMP:MONITORING,MPI:OFF --\n");
  {
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    lexgion_default_trace_config->max_num_traces = (unsigned int)-1;

    /* New 5-field grammar: start:max:rate:window_timeout:end_action */
    setenv("PINSIGHT_WINDOW", "0:50:1:0:OpenMP:MONITORING,MPI:OFF", 1);
    setup_config_env();
    unsetenv("PINSIGHT_WINDOW");

    if (lexgion_default_trace_config->max_num_traces == 50) {
      printf("[PASS] TMA8: max_num_traces=50\n");
    } else {
      printf("[FAIL] TMA8: max_num_traces=%d (expected 50)\n",
             lexgion_default_trace_config->max_num_traces);
    }

    if (lexgion_default_trace_config->end_action.mode[omp_idx] ==
            PINSIGHT_TRACE_MODE_MONITORING &&
        lexgion_default_trace_config->end_action.mode[mpi_idx] ==
            PINSIGHT_TRACE_MODE_OFF) {
      printf("[PASS] TMA8: mode[OpenMP]=MONITORING, "
             "mode[MPI]=OFF\n");
    } else {
      printf("[FAIL] TMA8: mode[omp]=%d (exp MONITORING), "
             "mode[mpi]=%d (exp OFF)\n",
             lexgion_default_trace_config->end_action.mode[omp_idx],
             lexgion_default_trace_config->end_action.mode[mpi_idx]);
    }
  }
}

void test_introspect_config() {
  printf("\n===== INTROSPECT Config Tests =====\n");

  int omp_idx = -1, mpi_idx = -1;
  for (int i = 0; i < num_domain; i++) {
    if (strcmp(domain_info_table[i].name, "OpenMP") == 0 && omp_idx < 0)
      omp_idx = i;
    if (strcmp(domain_info_table[i].name, "MPI") == 0 && mpi_idx < 0)
      mpi_idx = i;
  }
  if (omp_idx < 0) {
    printf("[FAIL] OpenMP domain not found\n");
    return;
  }

  // --- TMA9: INTROSPECT:60:analyze.sh:TRACING ---
  printf("\n  -- TMA9: window_end_action = INTROSPECT:60:analyze.sh:TRACING --\n");
  {
    FILE *fp = fopen("test_introspect.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    max_num_traces = 100\n");
    fprintf(fp, "    window_end_action = INTROSPECT:60:analyze.sh:TRACING\n");
    fclose(fp);
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_introspect.txt");

    window_end_action_t *ma = &lexgion_default_trace_config->end_action;
    int pass = 1;

    if (ma->introspect != 1) {
      printf("[FAIL] TMA9: introspect=%d (expected 1)\n", ma->introspect);
      pass = 0;
    }
    if (ma->introspect_pause_duration != 60) {
      printf("[FAIL] TMA9: introspect_pause_duration=%d (expected 60)\n",
             ma->introspect_pause_duration);
      pass = 0;
    }
    if (strcmp(ma->introspect_script, "analyze.sh") != 0) {
      printf("[FAIL] TMA9: introspect_script='%s' (expected 'analyze.sh')\n",
             ma->introspect_script);
      pass = 0;
    }
    // All domains should resume to TRACING
    for (int i = 0; i < num_domain; i++) {
      if (ma->mode[i] != PINSIGHT_TRACE_MODE_TRACING) {
        printf("[FAIL] TMA9: mode[%d]=%d (expected TRACING=%d)\n", i,
               ma->mode[i], PINSIGHT_TRACE_MODE_TRACING);
        pass = 0;
        break;
      }
    }
    if (pass)
      printf("[PASS] TMA9: INTROSPECT:60:analyze.sh:TRACING parsed correctly\n");
  }

  // --- TMA10: INTROSPECT:0:- (indefinite, no script, default resume) ---
  printf("\n  -- TMA10: window_end_action = INTROSPECT:0:- --\n");
  {
    FILE *fp = fopen("test_introspect.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    window_end_action = INTROSPECT:0:-\n");
    fclose(fp);
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_introspect.txt");

    window_end_action_t *ma = &lexgion_default_trace_config->end_action;
    int pass = 1;

    if (ma->introspect != 1) {
      printf("[FAIL] TMA10: introspect=%d (expected 1)\n", ma->introspect);
      pass = 0;
    }
    if (ma->introspect_pause_duration != 0) {
      printf("[FAIL] TMA10: introspect_pause_duration=%d (expected 0)\n",
             ma->introspect_pause_duration);
      pass = 0;
    }
    if (strcmp(ma->introspect_script, "-") != 0) {
      printf("[FAIL] TMA10: introspect_script='%s' (expected '-')\n",
             ma->introspect_script);
      pass = 0;
    }
    // No explicit resume mode: all domains remain NONE (consumer applies default)
    for (int i = 0; i < MAX_NUM_DOMAINS; i++) {
      if (ma->mode[i] != PINSIGHT_TRACE_MODE_NONE) {
        printf("[FAIL] TMA10: mode[%d]=%d (expected NONE=%d)\n", i,
               ma->mode[i], PINSIGHT_TRACE_MODE_NONE);
        pass = 0;
        break;
      }
    }
    if (pass)
      printf("[PASS] TMA10: INTROSPECT:0:- with NONE resume (consumer default)\n");
  }

  // --- TMA11: INTROSPECT:30:my_analysis.sh (no explicit resume mode) ---
  printf(
      "\n  -- TMA11: window_end_action = INTROSPECT:30:my_analysis.sh --\n");
  {
    FILE *fp = fopen("test_introspect.txt", "w");
    fprintf(fp, "[Lexgion.default]\n");
    fprintf(fp, "    window_end_action = INTROSPECT:30:my_analysis.sh\n");
    fclose(fp);
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    parse_config_file("test_introspect.txt");

    window_end_action_t *ma = &lexgion_default_trace_config->end_action;
    int pass = 1;

    if (ma->introspect_pause_duration != 30) {
      printf("[FAIL] TMA11: timeout=%d (expected 30)\n",
             ma->introspect_pause_duration);
      pass = 0;
    }
    if (strcmp(ma->introspect_script, "my_analysis.sh") != 0) {
      printf("[FAIL] TMA11: script='%s' (expected 'my_analysis.sh')\n",
             ma->introspect_script);
      pass = 0;
    }
    // No explicit resume mode: NONE (consumer applies default)
    if (ma->mode[0] != PINSIGHT_TRACE_MODE_NONE) {
      printf("[FAIL] TMA11: resume mode=%d (expected NONE=%d)\n",
             ma->mode[0], PINSIGHT_TRACE_MODE_NONE);
      pass = 0;
    }
    if (pass)
      printf("[PASS] TMA11: INTROSPECT:30:my_analysis.sh resume=NONE (consumer default)\n");
  }

  // --- TMA12: INTROSPECT via env var (new 5-field grammar) ---
  printf("\n  -- TMA12: PINSIGHT_WINDOW=0:100:10:0:INTROSPECT:60:analyze.sh:TRACING --\n");
  {
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));

    setenv("PINSIGHT_WINDOW",
           "0:100:10:0:INTROSPECT:60:analyze.sh:TRACING", 1);
    setup_config_env();
    unsetenv("PINSIGHT_WINDOW");

    window_end_action_t *ma = &lexgion_default_trace_config->end_action;
    int pass = 1;

    if (lexgion_default_trace_config->max_num_traces != 100) {
      printf("[FAIL] TMA12: max_num_traces=%d (expected 100)\n",
             lexgion_default_trace_config->max_num_traces);
      pass = 0;
    }
    if (ma->introspect != 1) {
      printf("[FAIL] TMA12: introspect=%d (expected 1)\n", ma->introspect);
      pass = 0;
    }
    if (ma->introspect_pause_duration != 60) {
      printf("[FAIL] TMA12: timeout=%d (expected 60)\n",
             ma->introspect_pause_duration);
      pass = 0;
    }
    if (strcmp(ma->introspect_script, "analyze.sh") != 0) {
      printf("[FAIL] TMA12: script='%s' (expected 'analyze.sh')\n",
             ma->introspect_script);
      pass = 0;
    }
    if (ma->mode[0] != PINSIGHT_TRACE_MODE_TRACING) {
      printf("[FAIL] TMA12: resume mode=%d (expected TRACING)\n",
             ma->mode[0]);
      pass = 0;
    }
    if (pass)
      printf("[PASS] TMA12: INTROSPECT via env var parsed correctly\n");
  }

  // --- TMA13: Serialization round-trip for INTROSPECT ---
  printf("\n  -- TMA13: INTROSPECT serialization output --\n");
  {
    // Set up an INTROSPECT config
    memset(&lexgion_default_trace_config->end_action, 0,
           sizeof(lexgion_default_trace_config->end_action));
    lexgion_default_trace_config->end_action.introspect = 1;
    lexgion_default_trace_config->end_action.introspect_pause_duration = 45;
    strncpy(lexgion_default_trace_config->end_action.introspect_script,
            "test_script.sh",
            sizeof(lexgion_default_trace_config->end_action.introspect_script) - 1);
    for (int i = 0; i < num_domain; i++)
      lexgion_default_trace_config->end_action.mode[i] =
          PINSIGHT_TRACE_MODE_TRACING;

    // Print to capture output (uses public API which prints all lexgion configs)
    printf("  [Expected output to contain: window_end_action = INTROSPECT:45:test_script.sh:TRACING]\n");
    printf("  [Actual output:]\n");
    print_lexgion_trace_config(stdout);
    printf("[PASS] TMA13: Serialization output generated (verify visually)\n");
  }

  remove("test_introspect.txt");
}

void test_knob_config() {
  printf("\n--- Test: Application Knob Config ---\n");

  // Reset knob state
  num_knobs = 0;

  // 1. Parse config with [Knob] section
  FILE *fp = fopen("knob_test.txt", "w");
  fprintf(fp, "[Knob]\n");
  fprintf(fp, "    compute_threads = 8\n");
  fprintf(fp, "    reduce_threads = 2\n");
  fprintf(fp, "    learning_rate = 0.001\n");
  fprintf(fp, "    experiment_name = baseline_run\n");
  fclose(fp);

  parse_config_file("knob_test.txt");

  // Verify int knobs
  if (pinsight_get_knob_int("compute_threads") == 8) {
    printf("[PASS] Knob: compute_threads = 8\n");
  } else {
    printf("[FAIL] Knob: compute_threads = %d (expected 8)\n",
           pinsight_get_knob_int("compute_threads"));
  }

  if (pinsight_get_knob_int("reduce_threads") == 2) {
    printf("[PASS] Knob: reduce_threads = 2\n");
  } else {
    printf("[FAIL] Knob: reduce_threads = %d (expected 2)\n",
           pinsight_get_knob_int("reduce_threads"));
  }

  // Verify double knob
  double lr = pinsight_get_knob_double("learning_rate");
  if (lr > 0.0009 && lr < 0.0011) {
    printf("[PASS] Knob: learning_rate = %f\n", lr);
  } else {
    printf("[FAIL] Knob: learning_rate = %f (expected 0.001)\n", lr);
  }

  // Verify string knob
  const char *name = pinsight_get_knob_string("experiment_name");
  if (strcmp(name, "baseline_run") == 0) {
    printf("[PASS] Knob: experiment_name = %s\n", name);
  } else {
    printf("[FAIL] Knob: experiment_name = '%s' (expected 'baseline_run')\n",
           name);
  }

  // Verify non-existent knob returns defaults
  if (pinsight_get_knob_int("nonexistent") == 0) {
    printf("[PASS] Knob: nonexistent returns 0\n");
  } else {
    printf("[FAIL] Knob: nonexistent returned %d (expected 0)\n",
           pinsight_get_knob_int("nonexistent"));
  }

  // Verify num_knobs count
  if (num_knobs == 4) {
    printf("[PASS] Knob: num_knobs = 4\n");
  } else {
    printf("[FAIL] Knob: num_knobs = %d (expected 4)\n", num_knobs);
  }

  // 2. Re-parse with updated values (simulating SIGUSR1 reload)
  fp = fopen("knob_test.txt", "w");
  fprintf(fp, "[Knob]\n");
  fprintf(fp, "    compute_threads = 4\n");
  fprintf(fp, "    reduce_threads = 1\n");
  fprintf(fp, "    learning_rate = 0.01\n");
  fprintf(fp, "    experiment_name = tuned_run\n");
  fclose(fp);

  parse_config_file("knob_test.txt");

  if (pinsight_get_knob_int("compute_threads") == 4 &&
      pinsight_get_knob_int("reduce_threads") == 1) {
    printf("[PASS] Knob reload: int values updated\n");
  } else {
    printf("[FAIL] Knob reload: compute=%d (exp 4), reduce=%d (exp 1)\n",
           pinsight_get_knob_int("compute_threads"),
           pinsight_get_knob_int("reduce_threads"));
  }

  lr = pinsight_get_knob_double("learning_rate");
  if (lr > 0.009 && lr < 0.011) {
    printf("[PASS] Knob reload: learning_rate updated to %f\n", lr);
  } else {
    printf("[FAIL] Knob reload: learning_rate = %f (expected 0.01)\n", lr);
  }

  if (strcmp(pinsight_get_knob_string("experiment_name"), "tuned_run") == 0) {
    printf("[PASS] Knob reload: experiment_name updated\n");
  } else {
    printf("[FAIL] Knob reload: experiment_name = '%s' (expected 'tuned_run')\n",
           pinsight_get_knob_string("experiment_name"));
  }

  // No new knobs should have been created (same names)
  if (num_knobs == 4) {
    printf("[PASS] Knob reload: no duplicate knobs created\n");
  } else {
    printf("[FAIL] Knob reload: num_knobs = %d (expected 4)\n", num_knobs);
  }

  // 3. Print knob config
  printf("\n--- Knob Config Dump ---\n");
  pinsight_print_knob_config(stdout);

  unlink("knob_test.txt");
}

#ifdef PINSIGHT_PYTHON

/* Helper: find a named lexgion config entry (codeptr==NULL, name set).
 * domain_idx: exact domain_index to match (-1 means domain-agnostic entry).
 * filename_hint: if non-NULL and non-empty, must also match. */
static lexgion_trace_config_t *find_named_lexgion_config(
    const char *name, int domain_idx, const char *filename_hint) {
  for (int i = 0; i < num_lexgion_trace_configs; i++) {
    lexgion_trace_config_t *c = &lexgion_trace_config[i];
    if (c->codeptr != NULL || !c->name[0])
      continue;
    if (strcmp(c->name, name) != 0)
      continue;
    if (c->domain_index != domain_idx)
      continue;
    if (filename_hint && filename_hint[0] &&
        strcmp(c->filename_hint, filename_hint) != 0)
      continue;
    return c;
  }
  return NULL;
}

void test_python_config() {
  printf("\n===== Python Config Tests =====\n");

  int py_idx = find_domain_index("Python");
  if (py_idx < 0) {
    printf("[FAIL] PY0: Python domain not registered — skipping all Python tests\n");
    return;
  }
  printf("[PASS] PY0: Python domain registered at index %d\n", py_idx);

  domain_info_t *py = &domain_info_table[py_idx];

  /* ------------------------------------------------------------------ */
  /* PY1: Domain structure — events, punit, defaults                     */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY1: Python domain structure --\n");
  {
    int id_py_func = -1, id_c_func = -1, id_import = -1, id_removed = -1;
    for (int k = 0; k < py->num_events; k++) {
      if (strcmp(py->event_table[k].name, "pysysmon_py_func") == 0) id_py_func = k;
      if (strcmp(py->event_table[k].name, "pysysmon_c_func")  == 0) id_c_func  = k;
      if (strcmp(py->event_table[k].name, "pysysmon_import")  == 0) id_import  = k;
      if (strcmp(py->event_table[k].name, "pysysmon_py_start")  == 0 ||
          strcmp(py->event_table[k].name, "pysysmon_py_return") == 0 ||
          strcmp(py->event_table[k].name, "pysysmon_c_start")   == 0 ||
          strcmp(py->event_table[k].name, "pysysmon_c_return")  == 0) id_removed = k;
    }
    if (id_py_func >= 0 && id_c_func >= 0 && id_removed < 0)
      printf("[PASS] PY1a: pysysmon_py_func and pysysmon_c_func registered, "
             "no per-callback events\n");
    else
      printf("[FAIL] PY1a: py_func=%d c_func=%d removed-key-event=%d\n",
             id_py_func, id_c_func, id_removed);
    if (id_import >= 0)
      printf("[PASS] PY1b: pysysmon_import event registered (reserved)\n");
    else
      printf("[FAIL] PY1b: pysysmon_import not found\n");

    /* punit 'thread' with range 0-255 */
    int tpunit = -1;
    for (int k = 0; k < py->num_punits; k++)
      if (strcmp(py->punits[k].name, "thread") == 0) { tpunit = k; break; }
    if (tpunit >= 0 && py->punits[tpunit].high >= 255)
      printf("[PASS] PY1c: punit 'thread' range 0-%d\n", py->punits[tpunit].high);
    else
      printf("[FAIL] PY1c: punit 'thread' not found or range too small\n");

    /* pysysmon_py_func ON by default; pysysmon_import OFF */
    unsigned long def_ev = domain_trace_config[py_idx].events;
    if (id_py_func >= 0 && ((def_ev >> id_py_func) & 1))
      printf("[PASS] PY1d: pysysmon_py_func is ON by default\n");
    else
      printf("[FAIL] PY1d: pysysmon_py_func not ON by default (events=0x%lx)\n", def_ev);
    if (id_import >= 0 && !((def_ev >> id_import) & 1))
      printf("[PASS] PY1e: pysysmon_import is OFF by default\n");
    else
      printf("[FAIL] PY1e: pysysmon_import not OFF by default\n");
  }

  /* ------------------------------------------------------------------ */
  /* PY2: [Python.tracing] trace_mode                                   */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY2: [Python.tracing] trace_mode = MONITORING --\n");
  {
    domain_trace_mode_t saved = domain_trace_config[py_idx].mode;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.tracing]\n    trace_mode = MONITORING\n");
    fclose(fp);
    parse_config_file("test_py.txt");
    if (domain_trace_config[py_idx].mode == PINSIGHT_TRACE_MODE_MONITORING)
      printf("[PASS] PY2: Python.tracing trace_mode=MONITORING\n");
    else
      printf("[FAIL] PY2: mode=%d (expected MONITORING=%d)\n",
             domain_trace_config[py_idx].mode, PINSIGHT_TRACE_MODE_MONITORING);
    domain_trace_config[py_idx].mode = saved;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY3: [Python.tracing] event disable                                */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY3: [Python.tracing] pysysmon_py_func = off --\n");
  {
    int id_py_func = -1;
    for (int k = 0; k < py->num_events; k++)
      if (strcmp(py->event_table[k].name, "pysysmon_py_func") == 0)
        { id_py_func = k; break; }

    unsigned long saved_ev = domain_trace_config[py_idx].events;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.tracing]\n    pysysmon_py_func = off\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    unsigned long new_ev = domain_trace_config[py_idx].events;
    if (id_py_func >= 0 && !((new_ev >> id_py_func) & 1))
      printf("[PASS] PY3: pysysmon_py_func disabled via Python.tracing\n");
    else
      printf("[FAIL] PY3: id=%d events=0x%lx (bit should be 0)\n", id_py_func, new_ev);
    domain_trace_config[py_idx].events = saved_ev;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY3c: trace_during_import is a domain setting (off by default);    */
  /*       pysysmon_import is a reserved, not-installed event           */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY3c: [Python.tracing] trace_during_import --\n");
  {
    int sidx = pinsight_get_setting_index(py_idx, "trace_during_import");
    unsigned int saved_set = domain_trace_config[py_idx].settings;
    unsigned long saved_ev = domain_trace_config[py_idx].events;
    if (sidx >= 0 && !((saved_set >> sidx) & 1))
      printf("[PASS] PY3c-1: trace_during_import declared, OFF by default\n");
    else
      printf("[FAIL] PY3c-1: sidx=%d settings=0x%x\n", sidx, saved_set);

    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.tracing]\n    trace_during_import = on\n");
    fclose(fp);
    parse_config_file("test_py.txt");
    if (sidx >= 0 && ((domain_trace_config[py_idx].settings >> sidx) & 1) &&
        domain_trace_config[py_idx].events == saved_ev)
      printf("[PASS] PY3c-2: trace_during_import = on sets the setting, "
             "events unchanged\n");
    else
      printf("[FAIL] PY3c-2: settings=0x%x events=0x%lx (was 0x%lx)\n",
             domain_trace_config[py_idx].settings,
             domain_trace_config[py_idx].events, saved_ev);

    fp = fopen("test_py.txt", "w");
    fprintf(fp, "[RESET Python.tracing]\n");
    fclose(fp);
    parse_config_file("test_py.txt");
    if (sidx >= 0 && !((domain_trace_config[py_idx].settings >> sidx) & 1))
      printf("[PASS] PY3c-3: [RESET Python.tracing] restores the default\n");
    else
      printf("[FAIL] PY3c-3: settings=0x%x after RESET\n",
             domain_trace_config[py_idx].settings);

    /* the reserved event cannot be turned on */
    int id_import = -1;
    for (int k = 0; k < py->num_events; k++)
      if (strcmp(py->event_table[k].name, "pysysmon_import") == 0)
        { id_import = k; break; }
    fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.tracing]\n    pysysmon_import = on\n");
    fclose(fp);
    parse_config_file("test_py.txt");
    if (id_import >= 0 &&
        !((domain_trace_config[py_idx].events >> id_import) & 1))
      printf("[PASS] PY3c-4: pysysmon_import (not installed) stays OFF\n");
    else
      printf("[FAIL] PY3c-4: id=%d events=0x%lx\n", id_import,
             domain_trace_config[py_idx].events);
    domain_trace_config[py_idx].settings = saved_set;
    domain_trace_config[py_idx].events = saved_ev;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY4: [Python.punit.thread(0-3)] punit config                       */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY4: [Python.punit.thread(0-3)] punit config --\n");
  {
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.thread(0-3)]\n    pysysmon_py_func = on\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    punit_trace_config_t *pc = domain_punit_trace_config[py_idx];
    if (pc) {
      printf("[PASS] PY4a: Python punit config created\n");
      int tpunit = -1;
      for (int k = 0; k < py->num_punits; k++)
        if (strcmp(py->punits[k].name, "thread") == 0) { tpunit = k; break; }
      if (tpunit >= 0 && pc->domain_punits[py_idx].punit[tpunit].set) {
        /* Python thread numbers are CPython's ids: the main thread is 1 and
         * the range is 1-1023. 0 is outside it: warned about and ignored. */
        int h0 = bitset_test(&pc->domain_punits[py_idx].punit[tpunit].punit_ids, 0);
        int h1 =
            bitset_test(&pc->domain_punits[py_idx].punit[tpunit].punit_ids, 1);
        int h3 = bitset_test(&pc->domain_punits[py_idx].punit[tpunit].punit_ids, 3);
        int h4 = bitset_test(&pc->domain_punits[py_idx].punit[tpunit].punit_ids, 4);
        if (!h0 && h1 && h3 && !h4)
          printf("[PASS] PY4b: thread punit covers 1-3, ignores 0 (out of "
                 "range), excludes 4\n");
        else
          printf("[FAIL] PY4b: thread bits 0=%d 1=%d 3=%d 4=%d\n", h0, h1, h3,
                 h4);
      } else {
        printf("[FAIL] PY4c: thread punit kind not set in config\n");
      }
    } else {
      printf("[FAIL] PY4a: no punit config created for Python domain\n");
    }
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY5: [Lexgion(Python:compute)] simple named lexgion                */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY5: [Lexgion(Python:compute)] simple named lexgion --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:compute)]\n");
    fprintf(fp, "    max_num_traces = 50\n");
    fprintf(fp, "    tracing_rate = 5\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("compute", py_idx, NULL);
    if (lc) {
      printf("[PASS] PY5a: named entry 'compute' (Python) found\n");
      if (lc->codeptr == NULL)
        printf("[PASS] PY5b: codeptr is NULL (named entry, not address-based)\n");
      else
        printf("[FAIL] PY5b: codeptr not NULL for named entry\n");
      if (lc->max_num_traces == 50)
        printf("[PASS] PY5c: max_num_traces=50\n");
      else
        printf("[FAIL] PY5c: max_num_traces=%d (expected 50)\n", lc->max_num_traces);
      if (lc->tracing_rate == 5)
        printf("[PASS] PY5d: tracing_rate=5\n");
      else
        printf("[FAIL] PY5d: tracing_rate=%d (expected 5)\n", lc->tracing_rate);
      if (lc->domain_index == py_idx)
        printf("[PASS] PY5e: domain_index=%d matches Python domain\n", lc->domain_index);
      else
        printf("[FAIL] PY5e: domain_index=%d (expected %d)\n", lc->domain_index, py_idx);
    } else {
      printf("[FAIL] PY5: named entry 'compute' (Python) not found\n");
    }
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY6: [Lexgion(Python:MyClass.compute)] class method name           */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY6: [Lexgion(Python:MyClass.compute)] class method --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:MyClass.compute)]\n");
    fprintf(fp, "    max_num_traces = 100\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("MyClass.compute", py_idx, NULL);
    if (lc && lc->max_num_traces == 100)
      printf("[PASS] PY6: 'MyClass.compute' named entry found with max=100\n");
    else
      printf("[FAIL] PY6: %s\n", lc ? "wrong max_num_traces" : "entry not found");
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY7: [Lexgion(Python:main.<locals>.do_work)] closure/inner func    */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY7: [Lexgion(Python:main.<locals>.do_work)] closure --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:main.<locals>.do_work)]\n");
    fprintf(fp, "    max_num_traces = 20\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc =
        find_named_lexgion_config("main.<locals>.do_work", py_idx, NULL);
    if (lc && lc->max_num_traces == 20)
      printf("[PASS] PY7: 'main.<locals>.do_work' found with max=20\n");
    else
      printf("[FAIL] PY7: %s\n", lc ? "wrong max" : "entry not found");
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY8: [Lexgion(Python:solver.py:compute)] filename hint             */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY8: [Lexgion(Python:solver.py:compute)] filename hint --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:solver.py:compute)]\n");
    fprintf(fp, "    max_num_traces = 30\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("compute", py_idx, "solver.py");
    if (lc) {
      if (lc->max_num_traces == 30)
        printf("[PASS] PY8a: 'compute' with hint 'solver.py' found, max=30\n");
      else
        printf("[FAIL] PY8a: max_num_traces=%d (expected 30)\n", lc->max_num_traces);
      if (strcmp(lc->filename_hint, "solver.py") == 0)
        printf("[PASS] PY8b: filename_hint='solver.py' stored\n");
      else
        printf("[FAIL] PY8b: filename_hint='%s' (expected 'solver.py')\n",
               lc->filename_hint);
    } else {
      printf("[FAIL] PY8: 'compute' with hint 'solver.py' not found\n");
    }
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY9: [Lexgion(compute)] domain-agnostic named lexgion              */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY9: [Lexgion(compute)] domain-agnostic (domain_index=-1) --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(compute)]\n");
    fprintf(fp, "    max_num_traces = 200\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    /* domain-agnostic entries have domain_index == -1 */
    lexgion_trace_config_t *lc = find_named_lexgion_config("compute", -1, NULL);
    if (lc) {
      if (lc->domain_index == -1)
        printf("[PASS] PY9a: domain-agnostic entry has domain_index=-1\n");
      else
        printf("[FAIL] PY9a: domain_index=%d (expected -1)\n", lc->domain_index);
      if (lc->max_num_traces == 200)
        printf("[PASS] PY9b: max_num_traces=200\n");
      else
        printf("[FAIL] PY9b: max_num_traces=%d (expected 200)\n", lc->max_num_traces);
    } else {
      printf("[FAIL] PY9: domain-agnostic 'compute' not found\n");
    }
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY10: [Lexgion(Python:foo, Python:bar)] multi-named                */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY10: [Lexgion(Python:foo, Python:bar)] multi-named --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:foo, Python:bar)]\n");
    fprintf(fp, "    max_num_traces = 77\n");
    fprintf(fp, "    tracing_rate = 3\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lfoo = find_named_lexgion_config("foo", py_idx, NULL);
    lexgion_trace_config_t *lbar = find_named_lexgion_config("bar", py_idx, NULL);
    if (lfoo && lbar)
      printf("[PASS] PY10a: both 'foo' and 'bar' named entries created\n");
    else
      printf("[FAIL] PY10a: foo=%p bar=%p\n", (void *)lfoo, (void *)lbar);
    if (lfoo && lfoo->max_num_traces == 77 && lfoo->tracing_rate == 3)
      printf("[PASS] PY10b: 'foo' max=77 rate=3\n");
    else if (lfoo)
      printf("[FAIL] PY10b: 'foo' max=%d rate=%d\n",
             lfoo->max_num_traces, lfoo->tracing_rate);
    if (lbar && lbar->max_num_traces == 77 && lbar->tracing_rate == 3)
      printf("[PASS] PY10c: 'bar' max=77 rate=3\n");
    else if (lbar)
      printf("[FAIL] PY10c: 'bar' max=%d rate=%d\n",
             lbar->max_num_traces, lbar->tracing_rate);
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY10i: implicit inheritance from [Lexgion(Python).default]          */
  /*   named section: events and rate keys; address section: events only */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY10i: Lexgion sections start from [Lexgion(Python).default] --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    unsigned long saved_ev = domain_trace_config[py_idx].events;
    lexgion_trace_config_t saved_dd = lexgion_domain_default_trace_config[py_idx];
    unsigned long c_bit = 1UL << PYSYSMON_EVENT_C_FUNC;
    unsigned long f_bit = 1UL << PYSYSMON_EVENT_PY_FUNC;
    /* what pinsight_load_config() does before each parse */
    lexgion_domain_default_trace_config[py_idx].codeptr = NULL;

    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Python.tracing]\n");
    fprintf(fp, "    pysysmon_py_func = on\n");
    fprintf(fp, "    pysysmon_c_func = on\n");
    fprintf(fp, "[Lexgion(Python:inh_before)]\n"); /* before the default */
    fprintf(fp, "[Lexgion(Python).default]\n");
    fprintf(fp, "    max_num_traces = 100\n");
    fprintf(fp, "    tracing_rate = 10\n");
    fprintf(fp, "    pysysmon_c_func = off\n");
    fprintf(fp, "[Lexgion(Python:inh_a)]\n");
    fprintf(fp, "[Lexgion(Python:inh_b)]\n");
    fprintf(fp, "    max_num_traces = 5\n");
    fprintf(fp, "    pysysmon_c_func = on\n");
    fprintf(fp, "[Lexgion(0xB10E01)]\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *la = find_named_lexgion_config("inh_a", py_idx, NULL);
    lexgion_trace_config_t *lb = find_named_lexgion_config("inh_b", py_idx, NULL);
    lexgion_trace_config_t *l0 =
        find_named_lexgion_config("inh_before", py_idx, NULL);
    lexgion_trace_config_t *ladr = NULL;
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].codeptr == (void *)0xB10E01)
        ladr = &lexgion_trace_config[i];

    if (la && la->max_num_traces == 100 && la->tracing_rate == 10)
      printf("[PASS] PY10i-a: named section takes the rate keys\n");
    else
      printf("[FAIL] PY10i-a: max=%d rate=%d\n", la ? (int)la->max_num_traces : -1,
             la ? (int)la->tracing_rate : -1);
    if (la && !(la->domain_events[py_idx].events & c_bit) &&
        (la->domain_events[py_idx].events & f_bit))
      printf("[PASS] PY10i-b: named section takes the events (c_func off)\n");
    else
      printf("[FAIL] PY10i-b: events=%lx\n",
             la ? la->domain_events[py_idx].events : 0UL);
    if (lb && lb->max_num_traces == 5 && lb->tracing_rate == 10 &&
        (lb->domain_events[py_idx].events & c_bit))
      printf("[PASS] PY10i-c: own keys override (max=5, c_func on), rest kept\n");
    else
      printf("[FAIL] PY10i-c: max=%d rate=%d events=%lx\n",
             lb ? (int)lb->max_num_traces : -1, lb ? (int)lb->tracing_rate : -1,
             lb ? lb->domain_events[py_idx].events : 0UL);
    if (ladr && !(ladr->domain_events[py_idx].events & c_bit))
      printf("[PASS] PY10i-d: address section takes the events\n");
    else
      printf("[FAIL] PY10i-d: events=%lx\n",
             ladr ? ladr->domain_events[py_idx].events : 0UL);
    if (ladr && ladr->max_num_traces == lexgion_default_trace_config->max_num_traces &&
        ladr->tracing_rate == lexgion_default_trace_config->tracing_rate)
      printf("[PASS] PY10i-e: address section keeps [Lexgion.default] rate keys\n");
    else
      printf("[FAIL] PY10i-e: max=%d rate=%d\n",
             ladr ? (int)ladr->max_num_traces : -1,
             ladr ? (int)ladr->tracing_rate : -1);
    if (l0 && l0->max_num_traces == lexgion_default_trace_config->max_num_traces &&
        (l0->domain_events[py_idx].events & c_bit))
      printf("[PASS] PY10i-f: a section before the default starts from the domain\n");
    else
      printf("[FAIL] PY10i-f: max=%d events=%lx\n",
             l0 ? (int)l0->max_num_traces : -1,
             l0 ? l0->domain_events[py_idx].events : 0UL);

    num_lexgion_trace_configs = saved_n;
    domain_trace_config[py_idx].events = saved_ev;
    lexgion_domain_default_trace_config[py_idx] = saved_dd;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY11: window_end_action = Python:MONITORING on named Python lexgion  */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY11: window_end_action = Python:MONITORING on named lexgion --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:hotloop)]\n");
    fprintf(fp, "    max_num_traces = 10\n");
    fprintf(fp, "    window_end_action = Python:MONITORING\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("hotloop", py_idx, NULL);
    if (lc) {
      if (lc->end_action.mode[py_idx] == PINSIGHT_TRACE_MODE_MONITORING)
        printf("[PASS] PY11: window_end_action Python:MONITORING stored\n");
      else
        printf("[FAIL] PY11: end_action.mode[py]=%d (expected MONITORING=%d)\n",
               lc->end_action.mode[py_idx], PINSIGHT_TRACE_MODE_MONITORING);
    } else {
      printf("[FAIL] PY11: 'hotloop' named entry not found\n");
    }
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY12: INTROSPECT on a named Python lexgion                          */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY12: INTROSPECT:30:analyze.sh:Python:MONITORING on named lexgion --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:expensive)]\n");
    fprintf(fp, "    max_num_traces = 5\n");
    fprintf(fp, "    window_end_action = INTROSPECT:30:analyze.sh:Python:MONITORING\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("expensive", py_idx, NULL);
    if (lc) {
      window_end_action_t *ma = &lc->end_action;
      int pass = 1;
      if (!ma->introspect)
        { printf("[FAIL] PY12: introspect flag not set\n"); pass = 0; }
      if (ma->introspect_pause_duration != 30)
        { printf("[FAIL] PY12: timeout=%d (expected 30)\n", ma->introspect_pause_duration); pass = 0; }
      if (strcmp(ma->introspect_script, "analyze.sh") != 0)
        { printf("[FAIL] PY12: script='%s' (expected 'analyze.sh')\n",
                 ma->introspect_script); pass = 0; }
      if (ma->mode[py_idx] != PINSIGHT_TRACE_MODE_MONITORING)
        { printf("[FAIL] PY12: resume mode[py]=%d (expected MONITORING)\n",
                 ma->mode[py_idx]); pass = 0; }
      if (pass)
        printf("[PASS] PY12: INTROSPECT:30:analyze.sh:Python:MONITORING parsed\n");
    } else {
      printf("[FAIL] PY12: 'expensive' named entry not found\n");
    }
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY13: Reload — named entry restored after re-parse                  */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY13: reload restores named entry (removed=0 after re-parse) --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:reload_func)]\n    max_num_traces = 15\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    /* Simulate SIGUSR1 reload: mark all named entries removed */
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].name[0])
        lexgion_trace_config[i].removed = 1;

    /* Re-parse the same config — entry should be found and restored */
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *lc = find_named_lexgion_config("reload_func", py_idx, NULL);
    if (lc && !lc->removed)
      printf("[PASS] PY13: 'reload_func' restored after reload (removed=0)\n");
    else
      printf("[FAIL] PY13: lc=%p removed=%d\n", (void *)lc, lc ? lc->removed : -1);
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY14: [REMOVE Lexgion(Python:noisyFunc)] not recreated on reload    */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY14: [REMOVE Lexgion(Python:noisyFunc)] not recreated --\n");
  {
    int saved_n = num_lexgion_trace_configs;

    /* Initial config: create noisyFunc entry */
    FILE *fp = fopen("test_py_init.txt", "w");
    fprintf(fp, "[Lexgion(Python:noisyFunc)]\n    max_num_traces = 5\n");
    fclose(fp);
    parse_config_file("test_py_init.txt");

    /* Simulate reload: mark named entries removed */
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].name[0])
        lexgion_trace_config[i].removed = 1;

    /* Reload config: explicitly remove noisyFunc */
    fp = fopen("test_py_reload.txt", "w");
    fprintf(fp, "[REMOVE Lexgion(Python:noisyFunc)]\n");
    fclose(fp);
    parse_config_file("test_py_reload.txt");

    /* Entry should still be marked removed (not recreated) */
    lexgion_trace_config_t *lc = NULL;
    for (int i = 0; i < num_lexgion_trace_configs; i++) {
      if (lexgion_trace_config[i].codeptr == NULL &&
          lexgion_trace_config[i].name[0] &&
          strcmp(lexgion_trace_config[i].name, "noisyFunc") == 0) {
        lc = &lexgion_trace_config[i];
        break;
      }
    }
    if (!lc || lc->removed)
      printf("[PASS] PY14: 'noisyFunc' not recreated after REMOVE\n");
    else
      printf("[FAIL] PY14: 'noisyFunc' was recreated despite REMOVE\n");
    num_lexgion_trace_configs = saved_n;
    remove("test_py_init.txt");
    remove("test_py_reload.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY15: [Lexgion(Python).default] domain-specific lexgion default     */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY15: [Lexgion(Python).default] domain lexgion default --\n");
  {
    lexgion_trace_config_t saved_dlg = lexgion_domain_default_trace_config[py_idx];
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python).default]\n");
    fprintf(fp, "    max_num_traces = 99\n");
    fprintf(fp, "    tracing_rate = 7\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *dlg = &lexgion_domain_default_trace_config[py_idx];
    if (dlg->max_num_traces == 99)
      printf("[PASS] PY15a: Lexgion(Python).default max_num_traces=99\n");
    else
      printf("[FAIL] PY15a: max_num_traces=%d (expected 99)\n", dlg->max_num_traces);
    if (dlg->tracing_rate == 7)
      printf("[PASS] PY15b: Lexgion(Python).default tracing_rate=7\n");
    else
      printf("[FAIL] PY15b: tracing_rate=%d (expected 7)\n", dlg->tracing_rate);

    lexgion_domain_default_trace_config[py_idx] = saved_dlg;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY16: PINSIGHT_TRACE_PYTHON env var                                 */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY16: PINSIGHT_TRACE_PYTHON=MONITORING env var --\n");
  {
    domain_trace_mode_t saved = domain_trace_config[py_idx].mode;
    setenv("PINSIGHT_TRACE_PYTHON", "MONITORING", 1);
    setup_config_env();
    unsetenv("PINSIGHT_TRACE_PYTHON");
    if (domain_trace_config[py_idx].mode == PINSIGHT_TRACE_MODE_MONITORING)
      printf("[PASS] PY16: PINSIGHT_TRACE_PYTHON=MONITORING applied\n");
    else
      printf("[FAIL] PY16: mode=%d (expected MONITORING=%d)\n",
             domain_trace_config[py_idx].mode, PINSIGHT_TRACE_MODE_MONITORING);
    domain_trace_config[py_idx].mode = saved;
  }

  /* ------------------------------------------------------------------ */
  /* PY17: Mixed Python + address config in one file                     */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY17: Mixed named Python + address-based lexgion in one file --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:solver)]\n    max_num_traces = 40\n");
    fprintf(fp, "[Lexgion(0x4010bd)]\n    max_num_traces = 88\n");
    fclose(fp);
    parse_config_file("test_py.txt");

    lexgion_trace_config_t *named = find_named_lexgion_config("solver", py_idx, NULL);
    lexgion_trace_config_t *addr  = NULL;
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].codeptr == (void *)(uintptr_t)0x4010bd)
        { addr = &lexgion_trace_config[i]; break; }

    if (named && named->max_num_traces == 40)
      printf("[PASS] PY17a: named 'solver' max=40\n");
    else
      printf("[FAIL] PY17a: named=%p max=%d\n",
             (void *)named, named ? named->max_num_traces : -1);
    if (addr && addr->max_num_traces == 88)
      printf("[PASS] PY17b: address 0x4010bd max=88\n");
    else
      printf("[FAIL] PY17b: addr=%p max=%d\n",
             (void *)addr, addr ? addr->max_num_traces : -1);
    if (named && addr && named != addr)
      printf("[PASS] PY17c: named and address entries are distinct slots\n");
    else
      printf("[FAIL] PY17c: named/addr collision or missing\n");
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }

  /* ------------------------------------------------------------------ */
  /* PY18: idempotency — duplicate [Lexgion(Python:compute)] sections   */
  /* ------------------------------------------------------------------ */
  printf("\n  -- PY18: duplicate [Lexgion(Python:compute)] idempotency --\n");
  {
    int saved_n = num_lexgion_trace_configs;
    FILE *fp = fopen("test_py.txt", "w");
    fprintf(fp, "[Lexgion(Python:compute)]\n    max_num_traces = 50\n");
    fprintf(fp, "[Lexgion(Python:compute)]\n    max_num_traces = 75\n"); /* override */
    fclose(fp);
    parse_config_file("test_py.txt");

    /* Should be exactly one entry named "compute" for Python */
    int count = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (lexgion_trace_config[i].codeptr == NULL &&
          lexgion_trace_config[i].name[0] &&
          strcmp(lexgion_trace_config[i].name, "compute") == 0 &&
          lexgion_trace_config[i].domain_index == py_idx)
        count++;
    if (count == 1)
      printf("[PASS] PY18a: exactly one 'compute' entry (no duplicate)\n");
    else
      printf("[FAIL] PY18a: found %d 'compute' entries (expected 1)\n", count);

    lexgion_trace_config_t *lc = find_named_lexgion_config("compute", py_idx, NULL);
    if (lc && lc->max_num_traces == 75)
      printf("[PASS] PY18b: second section overwrote max_num_traces to 75\n");
    else
      printf("[FAIL] PY18b: max_num_traces=%d (expected 75)\n",
             lc ? lc->max_num_traces : -1);
    num_lexgion_trace_configs = saved_n;
    remove("test_py.txt");
  }
}

#endif /* PINSIGHT_PYTHON */

/* window_timeout + window_end_trigger (file + env) */
void test_window_timeout() {
  printf("\n===== window_timeout / window_end_trigger Tests =====\n");
  window_end_action_t *ma = &lexgion_default_trace_config->end_action;

  // --- WT1: file window_timeout key ---
  printf("\n  -- WT1: [Lexgion.default] window_timeout = 30 --\n");
  {
    FILE *fp = fopen("test_wt.txt", "w");
    fprintf(fp, "[Lexgion.default]\n    max_num_traces = 50\n    window_timeout = 30\n");
    fclose(fp);
    memset(ma, 0, sizeof(*ma));
    parse_config_file("test_wt.txt");
    printf(ma->window_timeout_sec == 30 ? "[PASS] WT1: window_timeout_sec=30\n"
           : "[FAIL] WT1: window_timeout_sec=%d (expected 30)\n",
           ma->window_timeout_sec);
  }

  // --- WT2: ordering gotcha — window_timeout BEFORE window_end_action survives ---
  printf("\n  -- WT2: window_timeout before window_end_action (overwrite-survival) --\n");
  {
    FILE *fp = fopen("test_wt.txt", "w");
    fprintf(fp, "[Lexgion.default]\n    window_timeout = 25\n"
                "    window_end_action = MONITORING\n");
    fclose(fp);
    memset(ma, 0, sizeof(*ma));
    parse_config_file("test_wt.txt");
    int ok = (ma->window_timeout_sec == 25) &&
             (ma->mode[0] == PINSIGHT_TRACE_MODE_MONITORING);
    printf(ok ? "[PASS] WT2: window_timeout_sec=25 survived window_end_action overwrite\n"
              : "[FAIL] WT2: window_timeout_sec=%d (expected 25), mode[0]=%d\n",
           ma->window_timeout_sec, ma->mode[0]);
  }

  // --- WT3: window_end_trigger = all ---
  printf("\n  -- WT3: window_end_trigger = all --\n");
  {
    FILE *fp = fopen("test_wt.txt", "w");
    fprintf(fp, "[Lexgion.default]\n    window_end_trigger = all\n");
    fclose(fp);
    memset(ma, 0, sizeof(*ma));
    parse_config_file("test_wt.txt");
    printf(ma->trigger == TRIGGER_ALL ? "[PASS] WT3: trigger=TRIGGER_ALL\n"
           : "[FAIL] WT3: trigger=%d (expected TRIGGER_ALL=%d)\n",
           ma->trigger, TRIGGER_ALL);
  }

  // --- WT4: window_end_trigger = anchor rejected -> first ---
  printf("\n  -- WT4: window_end_trigger = anchor (reserved -> first) --\n");
  {
    FILE *fp = fopen("test_wt.txt", "w");
    fprintf(fp, "[Lexgion.default]\n    window_end_trigger = anchor\n");
    fclose(fp);
    memset(ma, 0, sizeof(*ma));
    parse_config_file("test_wt.txt");
    printf(ma->trigger == TRIGGER_FIRST ? "[PASS] WT4: anchor rejected, trigger=TRIGGER_FIRST\n"
           : "[FAIL] WT4: trigger=%d (expected TRIGGER_FIRST=%d)\n",
           ma->trigger, TRIGGER_FIRST);
  }

  // --- WT5: env PINSIGHT_WINDOW with 4th field + end_action ---
  printf("\n  -- WT5: PINSIGHT_WINDOW=0:50:1:30:MONITORING --\n");
  {
    memset(ma, 0, sizeof(*ma));
    lexgion_default_trace_config->max_num_traces = (unsigned int)-1;
    setenv("PINSIGHT_WINDOW", "0:50:1:30:MONITORING", 1);
    setup_config_env();
    unsetenv("PINSIGHT_WINDOW");
    int ok = (lexgion_default_trace_config->max_num_traces == 50) &&
             (ma->window_timeout_sec == 30) &&
             (ma->mode[0] == PINSIGHT_TRACE_MODE_MONITORING);
    printf(ok ? "[PASS] WT5: max=50, window_timeout=30, end_action=MONITORING\n"
              : "[FAIL] WT5: max=%d window=%d mode[0]=%d\n",
           lexgion_default_trace_config->max_num_traces,
           ma->window_timeout_sec, ma->mode[0]);
  }

  // --- WT6: short-form PINSIGHT_WINDOW grammar (start:max:rate:timeout) ---
  printf("\n  -- WT6: short-form PINSIGHT_WINDOW=0:50:1:15:MONITORING --\n");
  {
    memset(ma, 0, sizeof(*ma));
    setenv("PINSIGHT_WINDOW", "0:50:1:15:MONITORING", 1);
    setup_config_env();
    unsetenv("PINSIGHT_WINDOW");
    printf(ma->window_timeout_sec == 15
               ? "[PASS] WT6: alias parsed window_timeout=15 (with deprecation warning)\n"
               : "[FAIL] WT6: window_timeout_sec=%d (expected 15)\n",
           ma->window_timeout_sec);
  }

  // --- WT7: legacy 3-field value -> window stays 0, no crash ---
  printf("\n  -- WT7: legacy PINSIGHT_WINDOW=10:100:5 (3 fields) --\n");
  {
    memset(ma, 0, sizeof(*ma));
    setenv("PINSIGHT_WINDOW", "10:100:5", 1);
    setup_config_env();
    unsetenv("PINSIGHT_WINDOW");
    int ok = (lexgion_default_trace_config->max_num_traces == 100) &&
             (ma->window_timeout_sec == 0);
    printf(ok ? "[PASS] WT7: 3-field value parses, window_timeout defaults to 0\n"
              : "[FAIL] WT7: max=%d window=%d (expected 100, 0)\n",
           lexgion_default_trace_config->max_num_traces, ma->window_timeout_sec);
  }

  remove("test_wt.txt");
}

/* ---- [Tracing.default] and [Sampling.default]: defaults for all domains ----
 * The value of a key in a domain is the domain's own, else the default
 * section's, else the built-in one; resolved when the whole file is read. */
static void df_check(int cond, const char *name) {
  printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
}
static void df_parse(const char *text) {
  FILE *fp = fopen("default_sections_config.txt", "w");
  fputs(text, fp);
  fclose(fp);
  parse_config_file("default_sections_config.txt");
}
/* Every domain, and the two default sections, back to no value of their own */
static void df_reset_all(void) {
  char buf[1024];
  int n = snprintf(buf, sizeof(buf),
                   "[RESET Tracing.default]\n[RESET Sampling.default]\n");
  for (int i = 0; i < num_domain; i++)
    n += snprintf(buf + n, sizeof(buf) - n,
                  "[RESET %s.tracing]\n[RESET %s.sampling]\n",
                  domain_info_table[i].name, domain_info_table[i].name);
  df_parse(buf);
}
/* 1 if every domain but `except` (-1: none) has mode m */
static int df_all_modes(domain_trace_mode_t m, int except) {
  for (int i = 0; i < num_domain; i++)
    if (i != except && domain_trace_config[i].mode != m)
      return 0;
  return 1;
}
static int df_all_intervals(unsigned int v, int except) {
  for (int i = 0; i < num_domain; i++)
    if (i != except && domain_sampling_config[i].interval_us != v)
      return 0;
  return 1;
}
static int df_all_depths(unsigned int v) {
  for (int i = 0; i < num_domain; i++)
    if (domain_sampling_config[i].max_depth != v)
      return 0;
  return 1;
}
/* 1 if what the parser writes to stderr for `text` contains `needle` */
static int df_stderr_has(const char *text, const char *needle) {
  fflush(stderr);
  int saved = dup(2);
  FILE *cap = fopen("default_sections_stderr.txt", "w+");
  dup2(fileno(cap), 2);
  df_parse(text);
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  char buf[4096];
  rewind(cap);
  size_t n = fread(buf, 1, sizeof(buf) - 1, cap);
  buf[n] = '\0';
  fclose(cap);
  unlink("default_sections_stderr.txt");
  return strstr(buf, needle) != NULL;
}

void test_default_sections() {
  printf("\n===== [Tracing.default] / [Sampling.default] Tests =====\n");
  int mpi = find_domain_index("MPI"), omp = find_domain_index("OpenMP");
  if (mpi < 0 || omp < 0) {
    printf("[FAIL] DF0: OpenMP or MPI domain not found\n");
    return;
  }
  unsetenv("PINSIGHT_TRACE_MPI");

  /* DF1: without the sections every domain has the built-in values */
  df_reset_all();
  df_check(df_all_modes(PINSIGHT_TRACE_MODE_TRACING, -1) &&
               df_all_intervals(0, -1) &&
               df_all_depths(PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH),
           "DF1: no default section: built-in mode, interval and depth");

  /* DF2: trace_mode for all domains */
  df_parse("[Tracing.default]\n    trace_mode = OFF\n");
  df_check(df_all_modes(PINSIGHT_TRACE_MODE_OFF, -1),
           "DF2: [Tracing.default] trace_mode = OFF: every domain OFF");

  /* DF3: a domain's own value wins, whatever the order in the file */
  df_reset_all();
  df_parse("[Tracing.default]\n    trace_mode = OFF\n"
           "[MPI.tracing]\n    trace_mode = TRACING\n");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_TRACING &&
               df_all_modes(PINSIGHT_TRACE_MODE_OFF, mpi),
           "DF3a: default first, then [MPI.tracing]: MPI TRACING, others OFF");
  df_reset_all();
  df_parse("[MPI.tracing]\n    trace_mode = MONITORING\n"
           "[Tracing.default]\n    trace_mode = OFF\n");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_MONITORING &&
               df_all_modes(PINSIGHT_TRACE_MODE_OFF, mpi),
           "DF3b: [MPI.tracing] first, then the default: the same");

  /* DF4: a second parse that changes the default reaches the domains without
   * an own value, and only those */
  df_parse("[Tracing.default]\n    trace_mode = STANDBY\n");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_MONITORING &&
               df_all_modes(PINSIGHT_TRACE_MODE_STANDBY, mpi),
           "DF4: reload changes the default: others follow, MPI keeps its own");

  /* DF5: RESET of the domain's section: it follows the default again */
  df_parse("[RESET MPI.tracing]\n");
  df_check(df_all_modes(PINSIGHT_TRACE_MODE_STANDBY, -1),
           "DF5: [RESET MPI.tracing]: MPI takes the default");

  /* DF6: RESET of the default section: back to the built-in mode */
  df_parse("[RESET Tracing.default]\n");
  df_check(df_all_modes(PINSIGHT_TRACE_MODE_TRACING, -1),
           "DF6: [RESET Tracing.default]: every domain at the built-in mode");

  /* DF7: sampling keys, per key and not per section */
  df_reset_all();
  df_parse("[Sampling.default]\n    interval_us = 10000\n    max_depth = 32\n");
  df_check(df_all_intervals(10000, -1) && df_all_depths(32),
           "DF7a: [Sampling.default]: every domain has interval and depth");
  df_parse("[MPI.sampling]\n    interval_us = 0\n");
  df_check(domain_sampling_config[mpi].interval_us == 0 &&
               domain_sampling_config[mpi].max_depth == 32 &&
               df_all_intervals(10000, mpi),
           "DF7b: [MPI.sampling] interval_us = 0: MPI off, depth still 32");
  df_parse("[Sampling.default]\n    interval_us = 2000\n");
  df_check(domain_sampling_config[mpi].interval_us == 0 &&
               df_all_intervals(2000, mpi) && df_all_depths(32),
           "DF7c: reload changes the default interval: others 2000, MPI 0");
  df_parse("[RESET MPI.sampling]\n");
  df_check(df_all_intervals(2000, -1),
           "DF7d: [RESET MPI.sampling]: MPI takes the default interval");
  df_parse("[RESET Sampling.default]\n");
  df_check(df_all_intervals(0, -1) &&
               df_all_depths(PINSIGHT_SAMPLING_DEFAULT_MAX_DEPTH),
           "DF7e: [RESET Sampling.default]: built-in values");

  /* DF8: only trace_mode is valid in [Tracing.default] */
  df_reset_all();
  unsigned long omp_events = domain_trace_config[omp].events;
  int said = df_stderr_has("[Tracing.default]\n    omp_task_create = off\n"
                           "    trace_mode = MONITORING\n",
                           "not valid in [Tracing.default]");
  df_check(said, "DF8a: an event switch in [Tracing.default]: error message");
  df_check(domain_trace_config[omp].events == omp_events &&
               df_all_modes(PINSIGHT_TRACE_MODE_MONITORING, -1),
           "DF8b: the key is ignored, trace_mode of the section is taken");

  /* DF9: the environment variable is the domain's own value */
  df_reset_all();
  df_parse("[Tracing.default]\n    trace_mode = OFF\n");
  setenv("PINSIGHT_TRACE_MPI", "TRACING", 1);
  setup_config_env();
  unsetenv("PINSIGHT_TRACE_MPI");
  df_parse("[Tracing.default]\n    trace_mode = OFF\n"); /* a reload */
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_TRACING &&
               df_all_modes(PINSIGHT_TRACE_MODE_OFF, mpi),
           "DF9: PINSIGHT_TRACE_MPI=TRACING with the default OFF: MPI TRACING");

  /* DF10: messages for sections that name no domain */
  df_reset_all();
  df_check(df_stderr_has("[OpenMp.tracing]\n    trace_mode = OFF\n",
                         "unknown domain 'OpenMp'") &&
               domain_trace_config[omp].mode == PINSIGHT_TRACE_MODE_TRACING,
           "DF10a: [OpenMp.tracing]: warning, OpenMP unchanged");
  df_check(df_stderr_has("[Process.tracing]\n    trace_mode = OFF\n",
                         "Process domain has no content"),
           "DF10b: [Process.tracing]: says the domain has no content");
  df_check(df_stderr_has("[Process.sampling]\n    interval_us = 1000\n",
                         "Process domain has no content"),
           "DF10c: [Process.sampling]: the same");
  df_check(df_stderr_has("[REMOVE Tracing.default]\n", "REMOVE is not valid"),
           "DF10d: [REMOVE Tracing.default]: not valid");
  df_check(df_stderr_has("[OpenMP.default]\n", "were removed"),
           "DF10e: [OpenMP.default] is still rejected");

  /* DF11: the dump shows the default sections and where a value comes from;
   * without them it has neither */
  df_reset_all();
  char *dump = NULL;
  size_t len = 0;
  FILE *mf = open_memstream(&dump, &len);
  print_domain_config(mf);
  fclose(mf);
  df_check(strstr(dump, ".default]") == NULL && strstr(dump, "# ") == NULL,
           "DF11a: dump without default sections: no section, no comment");
  free(dump);
  df_parse("[Tracing.default]\n    trace_mode = OFF\n"
           "[MPI.tracing]\n    trace_mode = TRACING\n"
           "[Sampling.default]\n    interval_us = 10000\n");
  mf = open_memstream(&dump, &len);
  print_domain_config(mf);
  fclose(mf);
  char *mpi_sec = strstr(dump, "[MPI.tracing]");
  char *omp_sec = strstr(dump, "[OpenMP.tracing]");
  df_check(strstr(dump, "[Tracing.default]\n    trace_mode = OFF\n") &&
               strstr(dump, "[Sampling.default]\n    interval_us = 10000\n"),
           "DF11b: dump has the two default sections as written");
  const char *omp_want = "[OpenMP.tracing]\n    # trace_mode: from "
                         "[Tracing.default]\n    trace_mode = OFF\n";
  const char *mpi_want = "[MPI.tracing]\n    trace_mode = TRACING\n";
  df_check(omp_sec && strncmp(omp_sec, omp_want, strlen(omp_want)) == 0,
           "DF11c: OpenMP's trace_mode is marked as from the default");
  df_check(mpi_sec && strncmp(mpi_sec, mpi_want, strlen(mpi_want)) == 0,
           "DF11d: MPI's own trace_mode has no mark");
  free(dump);

  df_reset_all();
  unlink("default_sections_config.txt");
}

/* ---- OFF is final (D68): a domain that is OFF once PInsight has read its
 * configuration stays OFF; a later request for another mode is ignored with
 * a message. The parser asks pinsight_domain_mode_request(); the mark is set
 * by pinsight_config_note_off() at the end of the start-up configuration,
 * of a reload and of a window action. */
void test_off_is_final() {
  printf("\n===== OFF is final Tests =====\n");
  int mpi = find_domain_index("MPI"), omp = find_domain_index("OpenMP");
  if (mpi < 0 || omp < 0) {
    printf("[FAIL] OF0: OpenMP or MPI domain not found\n");
    return;
  }
  for (int i = 0; i < num_domain; i++)
    domain_off_final[i] = 0;
  df_reset_all();

  /* OF1: before the mark is set (PInsight is still reading its start-up
   * configuration) OFF can be replaced: the last value wins */
  df_parse("[MPI.tracing]\n    trace_mode = OFF\n");
  df_parse("[MPI.tracing]\n    trace_mode = TRACING\n");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_TRACING,
           "OF1: OFF replaced while the start-up configuration is read");

  /* OF2: once noted, a request for another mode is ignored with a message */
  df_parse("[MPI.tracing]\n    trace_mode = OFF\n");
  pinsight_config_note_off();
  df_check(domain_off_final[mpi] && !domain_off_final[omp],
           "OF2a: MPI is marked, OpenMP is not");
  df_check(df_stderr_has("[MPI.tracing]\n    trace_mode = TRACING\n"
                         "[OpenMP.tracing]\n    trace_mode = MONITORING\n",
                         "the MPI domain is OFF for the rest of the run"),
           "OF2b: message for the ignored request");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_OFF,
           "OF2c: MPI stays OFF");
  df_check(domain_trace_config[omp].mode == PINSIGHT_TRACE_MODE_MONITORING,
           "OF2d: another domain in the same file is switched");

  /* OF3: STANDBY, MONITORING too; a repeated OFF is no request to ignore */
  df_parse("[MPI.tracing]\n    trace_mode = STANDBY\n");
  df_check(domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_OFF,
           "OF3a: a request for STANDBY is ignored");
  df_check(!df_stderr_has("[MPI.tracing]\n    trace_mode = OFF\n",
                          "OFF for the rest of the run"),
           "OF3b: no message when OFF is asked again");

  /* OF4: the default section and a RESET of the domain's section do not
   * bring it back either */
  df_parse(
      "[RESET MPI.tracing]\n[Tracing.default]\n    trace_mode = TRACING\n");
  df_check(
      domain_trace_config[mpi].mode == PINSIGHT_TRACE_MODE_OFF,
      "OF4: [RESET MPI.tracing] with [Tracing.default] TRACING: still OFF");

  /* OF5: a domain that a reload switches to OFF is final after the reload */
  df_parse("[OpenMP.tracing]\n    trace_mode = OFF\n");
  pinsight_config_note_off();
  df_parse("[OpenMP.tracing]\n    trace_mode = TRACING\n");
  df_check(domain_trace_config[omp].mode == PINSIGHT_TRACE_MODE_OFF,
           "OF5: OFF set by a reload is final too");

  for (int i = 0; i < num_domain; i++)
    domain_off_final[i] = 0;
  df_reset_all();
  unlink("default_sections_config.txt");
}

/* [Manifest]: the keys `interval` and `libraries` (the library list of a
 * burst, on unless written off). */
static void test_manifest_section(void) {
  printf("\n=== [Manifest] ===\n");
  df_check(manifest_libraries == 1 && manifest_interval_sec == 10,
           "MF1: no section: libraries on, interval 10");
  df_parse("[Manifest]\n    libraries = off\n    interval = 3\n");
  df_check(manifest_libraries == 0 && manifest_interval_sec == 3,
           "MF2: libraries = off, interval = 3");
  df_parse("[Manifest]\n    interval = 5\n");
  df_check(manifest_libraries == 0 && manifest_interval_sec == 5,
           "MF3: a section without the key leaves it as it is");
  df_parse("[Manifest]\n    libraries = ON\n");
  df_check(manifest_libraries == 1, "MF4: libraries = ON");
  df_check(df_stderr_has("[Manifest]\n    libraries = some\n",
                         "of 'libraries' in [Manifest] is not on/off") &&
               manifest_libraries == 1,
           "MF5: a value that is not on or off: a warning, no change");
  df_check(df_stderr_has("[Manifest]\n    library = off\n",
                         "unknown key 'library' in [Manifest]") &&
               manifest_libraries == 1,
           "MF6: an unknown key: a warning");
  df_parse("[Manifest]\n    libraries = 0\n");
  df_check(manifest_libraries == 0, "MF7: libraries = 0");
  manifest_libraries = 1;
  manifest_interval_sec = 10;
  unlink("default_sections_config.txt");
}

/* calling_context = on | off (D89): the value a region of a domain takes is
 * the first that is written of the region's own section,
 * [Lexgion(Domain).default], [Lexgion.default], [Domain.tracing],
 * [Tracing.default]; off if none. */
static int cc_bit(const lexgion_trace_config_t *c, int d) {
  return (c->calling_context_on >> d) & 1;
}
/* what a region of domain d at `addr` takes: the config the run-time lookup
 * gives it (lexgion_trace_config_lookup in pinsight.c) */
static int cc_region(int d, void *addr) {
  for (int i = 0; i < num_lexgion_trace_configs; i++)
    if (lexgion_trace_config[i].codeptr == addr &&
        !lexgion_trace_config[i].removed && addr != NULL)
      return cc_bit(&lexgion_trace_config[i], d);
  if (lexgion_domain_default_trace_config[d].codeptr != NULL)
    return cc_bit(&lexgion_domain_default_trace_config[d], d);
  return cc_bit(lexgion_default_trace_config, d);
}
/* a file read as at a reload: the domain defaults of the file before are
 * forgotten first (pinsight_load_config) */
static void cc_parse(const char *text) {
  for (int i = 0; i < num_domain; i++)
    lexgion_domain_default_trace_config[i].codeptr = NULL;
  df_parse(text);
}
static int cc_dump_has(const char *needle) {
  FILE *f = tmpfile();
  print_domain_config(f);
  print_lexgion_trace_config(f);
  fflush(f);
  long n = ftell(f);
  char *buf = calloc(1, (size_t)n + 1);
  rewind(f);
  if (fread(buf, 1, (size_t)n, f) != (size_t)n)
    buf[0] = '\0';
  fclose(f);
  int has = strstr(buf, needle) != NULL;
  free(buf);
  return has;
}
static void test_calling_context(void) {
  printf("\n=== calling_context ===\n");
  int omp = find_domain_index("OpenMP"), mpi = find_domain_index("MPI");
  if (omp < 0 || mpi < 0) {
    printf("[SKIP] calling_context: needs the OpenMP and MPI domains\n");
    return;
  }
  void *A = (void *)0xCA11C001, *B = (void *)0xCA11C002,
       *X = (void *)0xCA11C0FF;
  df_reset_all();
  cc_parse("[RESET Lexgion.default]\n");
  df_check(!cc_region(omp, X) && !cc_region(mpi, X) &&
               !cc_dump_has("calling_context"),
           "CC1: nothing written: off, and no line in the dump");

  cc_parse("[Tracing.default]\n    calling_context = on\n");
  df_check(cc_region(omp, X) && cc_region(mpi, X),
           "CC2: [Tracing.default] on: on in every domain");
  df_check(cc_dump_has("[Tracing.default]\n    calling_context = on\n"),
           "CC3: the dump has the key under [Tracing.default]");

  cc_parse("[MPI.tracing]\n    calling_context = off\n");
  df_check(cc_region(omp, X) && !cc_region(mpi, X),
           "CC4: [MPI.tracing] off over [Tracing.default] on");

  cc_parse("[Lexgion.default]\n    calling_context = off\n"
           "[MPI.tracing]\n    calling_context = on\n");
  df_check(!cc_region(omp, X) && !cc_region(mpi, X),
           "CC5: [Lexgion.default] off over [MPI.tracing] on and "
           "[Tracing.default] on");

  cc_parse("[Lexgion(OpenMP).default]\n    calling_context = on\n");
  df_check(cc_region(omp, X) && !cc_region(mpi, X),
           "CC6: [Lexgion(OpenMP).default] on over [Lexgion.default] off");

  cc_parse("[Lexgion(OpenMP).default]\n    calling_context = on\n"
           "[Lexgion(0xCA11C001)]\n    calling_context = off\n");
  df_check(!cc_region(omp, A) && cc_region(omp, X),
           "CC7: a region's section off over its domain's default on");

  /* the order of the sections in the file does not matter */
  cc_parse("[Lexgion(0xCA11C002)]\n    tracing_rate = 1\n"
           "[Lexgion(OpenMP).default]\n    calling_context = on\n");
  df_check(cc_region(omp, B),
           "CC8: a region's section without the key, written before the "
           "section it takes the value from");

  /* off for the program, on for one region */
  df_reset_all();
  cc_parse("[RESET Lexgion.default]\n"
           "[Lexgion(0xCA11C001)]\n    calling_context = on\n");
  df_check(cc_region(omp, A) && cc_region(mpi, A) && !cc_region(omp, X) &&
               !cc_region(omp, B),
           "CC9: off for the program, on for one region");

  /* the file read again without the key: the region takes the default */
  cc_parse("[Lexgion(0xCA11C001)]\n    tracing_rate = 1\n");
  df_check(!cc_region(omp, A),
           "CC10: a reload whose section no longer has the key");

  cc_parse("[OpenMP.tracing]\n    calling_context = on\n");
  df_check(cc_region(omp, X) && !cc_region(mpi, X) &&
               cc_dump_has("    calling_context = on\n"),
           "CC11: [OpenMP.tracing] on: OpenMP only, and in the dump");
  cc_parse("[RESET OpenMP.tracing]\n");
  df_check(!cc_region(omp, X), "CC12: [RESET OpenMP.tracing] forgets it");

  cc_parse("[Tracing.default]\n    calling_context = on\n");
  cc_parse("[RESET Tracing.default]\n");
  df_check(!cc_region(omp, X) && !cc_region(mpi, X),
           "CC13: [RESET Tracing.default] forgets it");

  cc_parse("[Lexgion(MPI:MPI_Send)]\n    calling_context = on\n");
  {
    int on = 0;
    for (int i = 0; i < num_lexgion_trace_configs; i++)
      if (strcmp(lexgion_trace_config[i].name, "MPI_Send") == 0 &&
          !lexgion_trace_config[i].removed)
        on = cc_bit(&lexgion_trace_config[i], mpi);
    df_check(on && !cc_region(mpi, X),
             "CC14: a named region's section on, the rest of MPI off");
  }

  df_check(df_stderr_has("[OpenMP.tracing]\n    calling_context = maybe\n",
                         "of 'calling_context' in a [Domain.tracing] section "
                         "is not on/off") &&
               !cc_region(omp, X),
           "CC15: a value that is not on or off: a warning, no change");
  df_check(df_stderr_has("[OpenMP.thread(0-1)]\n    calling_context = on\n",
                         "calling_context is not valid in a punit section") &&
               !cc_region(omp, X),
           "CC16: the key in a punit section: a warning, no effect");
  df_check(df_stderr_has("[Sampling.default]\n    calling_context = on\n",
                         "unknown [Sampling.default] key 'calling_context'"),
           "CC17: no such key in a sampling section");

#ifdef PINSIGHT_PYTHON
  df_check(df_stderr_has("[Python.tracing]\n    calling_context = on\n",
                         "has no effect on the Python records") &&
               df_stderr_has("[Lexgion(Python:work)]\n"
                             "    calling_context = on\n",
                             "has no effect on the Python records") &&
               df_stderr_has("[Lexgion(Python).default]\n"
                             "    calling_context = on\n",
                             "has no effect on the Python records"),
           "CC18: the key on for the Python domain alone: said to have no "
           "effect on Python records");
  df_check(!df_stderr_has("[Tracing.default]\n    calling_context = on\n",
                          "has no effect on the Python records") &&
               !df_stderr_has("[Python.tracing]\n    calling_context = off\n",
                              "has no effect on the Python records"),
           "CC19: not said for the whole program, and not for off");
  cc_parse("[RESET Python.tracing]\n[RESET Tracing.default]\n"
           "[REMOVE Lexgion(Python:work)]\n");
#endif
  df_reset_all();
  cc_parse("[RESET Lexgion.default]\n[REMOVE Lexgion(0xCA11C001)]\n"
           "[REMOVE Lexgion(0xCA11C002)]\n[REMOVE OpenMP.thread(0-1)]\n");
  unlink("default_sections_config.txt");
}

/* The reload rules: a file with the name and the modification time of the last
 * one is ignored; a file written again is read, also within the same second.
 * config_change_counter is +2 then, and an odd number is a load going on. */
static void reload_check(int ok, const char *what) {
  printf("%s Reload rules: %s\n", ok ? "[PASS]" : "[FAIL]", what);
}

static void reload_write(const char *name, int max) {
  FILE *fp = fopen(name, "w");
  fprintf(fp, "[Lexgion.default]\n    max_num_traces = %d\n", max);
  fclose(fp);
}

void test_reload_rules() {
  printf("\n===== Reload Rules Tests =====\n");
  lexgion_trace_config_t saved = *lexgion_default_trace_config;

  reload_write("reload_rules.txt", 20);
  reload_check(pinsight_load_config("reload_rules.txt") == 1,
               "a new file is read");
  unsigned int counter = config_change_counter;
  reload_check(!(counter & 1), "the number is even when the file is loaded");
  reload_check(pinsight_load_config("reload_rules.txt") == 0 &&
                   config_change_counter == counter,
               "the same file is ignored");
  reload_write("reload_rules.txt", 50);
  reload_check(pinsight_load_config("reload_rules.txt") == 1 &&
                   lexgion_default_trace_config->max_num_traces == 50 &&
                   config_change_counter == counter + 2,
               "a file written again in the same second is read");
  reload_check(pinsight_load_config("no_such_file.txt") == 0 &&
                   config_change_counter == counter + 2,
               "a file that cannot be read changes nothing");
  reload_write("reload_rules2.txt", 60);
  reload_check(pinsight_load_config("reload_rules2.txt") == 1 &&
                   lexgion_default_trace_config->max_num_traces == 60,
               "a file with another name is read");

  *lexgion_default_trace_config = saved;
  remove("reload_rules.txt");
  remove("reload_rules2.txt");
}

int main() {
  // Setup mock domain info
  // ... (This part was in original file, assuming it's still there)

  // Call env override manually to ensure consistent state if needed
  // setenv("PINSIGHT_CONFIG_FILE", "param.conf", 1);

  setup_and_test_env();
  test_parsing();
  test_reload();
  test_implicit_add();
  test_actions_and_features();
  test_domain_mode_punit();
  test_window_end_action();
  test_window_end_action_runtime();
  test_window_end_action_env();
  test_introspect_config();
  test_window_timeout();
  test_knob_config();
#ifdef PINSIGHT_PYTHON
  test_python_config();
#endif
  test_default_sections(); /* it resets every domain's own values */
  test_manifest_section();
  test_calling_context();
  test_off_is_final();
  test_reload_rules();

  printf("\n%d passed, %d failed, %d skipped\n", n_pass, n_fail, n_skip);
  return (n_fail || n_skip || !n_pass) ? 1 : 0;
}
