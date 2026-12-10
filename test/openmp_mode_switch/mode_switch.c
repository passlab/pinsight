/* OpenMP callbacks whose other half PInsight does not see, or cannot record.
 *
 *   mode_switch late      one region; switch OpenMP to STANDBY; inside the
 *                         next parallel region switch back to TRACING and
 *                         run for, single and masked constructs; the region
 *                         ends; then 3 more regions. PInsight sees the end of
 *                         a region, and constructs in it, whose begin it did
 *                         not see.
 *   mode_switch early N   N times: start a nested parallel region while
 *                         tracing, switch to STANDBY inside it and let it
 *                         end, switch back to TRACING and run one more
 *                         region. PInsight sees begins whose end it does not
 *                         see.
 *   mode_switch deep N    N parallel regions of one thread nested in each
 *                         other, with for and masked constructs in the
 *                         innermost: more open regions than the lexgion stack
 *                         holds.
 *   mode_switch inside    a single with a taskloop in it; STANDBY is switched
 *                         on after the single has begun and TRACING again
 *                         inside the taskloop. PInsight sees the end of the
 *                         taskloop, whose begin it did not see, while the
 *                         single is open.
 *   mode_switch nested    no switch: a single with a parallel region and a for
 *                         construct in it. The single is open on its thread
 *                         while the thread begins and ends the implicit task
 *                         of the nested region.
 *   mode_switch stale N   N times: a region with a masked construct in which
 *                         STANDBY is switched on, TRACING again after the
 *                         region; then one more region. PInsight sees N
 *                         construct begins on the first thread whose end it
 *                         does not see.
 *
 * The mode is switched by rewriting the config file and sending SIGUSR1 to
 * the process; PInsight's control thread applies it, and the program waits
 * 50 ms for that. */
#include <omp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void set_mode(const char *mode) {
  FILE *f = fopen(getenv("PINSIGHT_CONFIG_FILE"), "w");
  if (f == NULL)
    exit(2);
  fprintf(f, "[OpenMP.tracing]\n    trace_mode = %s\n", mode);
  fclose(f);
  kill(getpid(), SIGUSR1);
  usleep(50000);
}

static long region(void) {
  long s = 0;
#pragma omp parallel num_threads(4) reduction(+ : s)
  {
#pragma omp for
    for (int i = 0; i < 400; i++) s += i;
  }
  return s; /* 79800 */
}

static long deep(int level) {
  long s = 0;
#pragma omp parallel num_threads(1) reduction(+ : s)
  {
    if (level > 1) {
      s += deep(level - 1);
    } else {
#pragma omp for
      for (int i = 0; i < 4; i++) s += i;
#pragma omp masked
      s += 1;
    }
  }
  return s; /* 7 */
}

int main(int argc, char **argv) {
  long s = 0;
  const char *what = argc > 1 ? argv[1] : "";
  int n = argc > 2 ? atoi(argv[2]) : 1;
  if (strcmp(what, "late") == 0) {
    s += region(); /* the runtime and its threads start while tracing */
    set_mode("STANDBY");
#pragma omp parallel num_threads(4) reduction(+ : s)
    {
#pragma omp masked
      set_mode("TRACING");
#pragma omp barrier
#pragma omp for
      for (int i = 0; i < 400; i++) s += i;
#pragma omp single
      s += 1;
#pragma omp masked
      s += 1;
    }
    for (int r = 0; r < 3; r++) s += region();
  } else if (strcmp(what, "early") == 0) {
    omp_set_max_active_levels(2);
    for (int k = 0; k < n; k++) {
#pragma omp parallel num_threads(2) reduction(+ : s)
      {
#pragma omp parallel num_threads(2) reduction(+ : s)
        {
          if (omp_get_ancestor_thread_num(1) == 0 && omp_get_thread_num() == 0)
            set_mode("STANDBY");
#pragma omp barrier
          s += 1;
        }
      }
      set_mode("TRACING");
      s += region();
    }
  } else if (strcmp(what, "inside") == 0) {
#pragma omp parallel num_threads(2) reduction(+ : s)
#pragma omp single
    {
      set_mode("STANDBY");
#pragma omp taskloop if (0) num_tasks(1) reduction(+ : s)
      for (int i = 0; i < 4; i++) {
        if (i == 0)
          set_mode("TRACING");
        s += i;
      }
    }
    s += region();
  } else if (strcmp(what, "nested") == 0) {
    omp_set_max_active_levels(2);
#pragma omp parallel num_threads(2) reduction(+ : s)
#pragma omp single
    {
#pragma omp parallel num_threads(2) reduction(+ : s)
      {
#pragma omp for
        for (int i = 0; i < 4; i++) s += i;
      }
    }
    s += region();
  } else if (strcmp(what, "stale") == 0) {
    for (int k = 0; k < n; k++) {
#pragma omp parallel num_threads(2) reduction(+ : s)
      {
#pragma omp masked
        set_mode("STANDBY");
        s += 1;
      }
      set_mode("TRACING");
    }
    s += region();
  } else if (strcmp(what, "deep") == 0) {
    s += deep(n);
    s += region(); /* tracing goes on after the stack was full */
  }
  printf("mode_switch %ld\n", s);
  return 0;
}
