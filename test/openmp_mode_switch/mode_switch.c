/* The mode of the OpenMP domain is switched while the program runs, and more
 * regions are open than the lexgion stack holds.
 *
 * A switch takes effect where a thread begins a parallel region and is not
 * inside a region tree that is being traced. A tree that began in TRACING is
 * recorded to its end; a region that began in STANDBY stays out of the trace.
 *
 *   mode_switch phases M...  3 regions in the mode the program starts in; then
 *                         for each mode M: switch to M, 3 regions.
 *   mode_switch late      one region; switch OpenMP to STANDBY; inside the
 *                         next parallel region switch back to TRACING and
 *                         run for, single and masked constructs; the region
 *                         ends; then 3 more regions. The region that began in
 *                         STANDBY and its constructs stay out of the trace.
 *   mode_switch early N   N times: start a nested parallel region while
 *                         tracing, switch to STANDBY inside it and let it
 *                         end, switch back to TRACING and run one more
 *                         region. The regions that are open at the switch
 *                         are recorded to their end.
 *   mode_switch tree      a region; STANDBY is switched on inside it; then
 *                         each of its 2 threads begins a nested region: they
 *                         are inside a tree that is TRACING and are recorded.
 *                         One more region after the tree: not recorded.
 *   mode_switch inner     (started in STANDBY) a region; TRACING is switched
 *                         on inside it; then each of its 2 threads begins a
 *                         nested region. The outer region is not followed, so
 *                         the nested ones are not inside a traced tree: each
 *                         takes the mode at its begin and is recorded.
 *   mode_switch deep N    N parallel regions of one thread nested in each
 *                         other, with for and masked constructs in the
 *                         innermost: more open regions than the lexgion stack
 *                         holds.
 *   mode_switch inside    a single with a taskloop in it; STANDBY is switched
 *                         on after the single has begun and TRACING again
 *                         inside the taskloop. All of it is inside one tree
 *                         that is TRACING: single and taskloop are recorded,
 *                         begin and end.
 *   mode_switch nested    no switch: a single with a parallel region and a for
 *                         construct in it. The single is open on its thread
 *                         while the thread begins and ends the implicit task
 *                         of the nested region.
 *   mode_switch stale N   N times: a region with a masked construct in which
 *                         STANDBY is switched on, TRACING again after the
 *                         region; then one more region. The masked construct
 *                         is recorded to its end every time.
 *   mode_switch teams     a teams construct in TRACING, one in STANDBY, one in
 *                         TRACING again, and a region.
 *   mode_switch threads K R  K threads of the program, each running R
 *                         parallel regions of 2 threads, while the main
 *                         thread switches between STANDBY, TRACING and
 *                         MONITORING every 20 ms.
 *
 * The mode is switched by rewriting the config file and sending SIGUSR1 to
 * the process; PInsight's control thread applies it, and the program waits
 * 50 ms for that. */
#include <omp.h>
#include <pthread.h>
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

static volatile int threads_running;
static long thread_sum[64];
static void *regions_thread(void *arg) {
  long k = (long)arg, s = 0;
  int r = (int)thread_sum[k];
  for (int i = 0; i < r; i++) {
#pragma omp parallel num_threads(2) reduction(+ : s)
    {
#pragma omp for
      for (int j = 0; j < 4; j++)
        s += j;
    }
    usleep(1000);
  }
  thread_sum[k] = s; /* 6 * r */
  __atomic_fetch_sub(&threads_running, 1, __ATOMIC_SEQ_CST);
  return NULL;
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
  } else if (strcmp(what, "phases") == 0) {
    for (int r = 0; r < 3; r++)
      s += region();
    for (int a = 2; a < argc; a++) {
      set_mode(argv[a]);
      for (int r = 0; r < 3; r++)
        s += region();
    }
  } else if (strcmp(what, "tree") == 0 || strcmp(what, "inner") == 0) {
    omp_set_max_active_levels(2);
#pragma omp parallel num_threads(2) reduction(+ : s)
    {
#pragma omp masked
      set_mode(strcmp(what, "tree") == 0 ? "STANDBY" : "TRACING");
#pragma omp barrier
#pragma omp parallel num_threads(2) reduction(+ : s)
      {
#pragma omp for
        for (int i = 0; i < 4; i++)
          s += i;
      }
    }
    if (strcmp(what, "tree") == 0)
      s += region(); /* begins in STANDBY */
  } else if (strcmp(what, "teams") == 0) {
    for (int k = 0; k < 3; k++) {
      if (k > 0)
        set_mode(k == 1 ? "STANDBY" : "TRACING");
#pragma omp teams num_teams(2) reduction(+ : s)
      s += 1;
    }
    s += region();
  } else if (strcmp(what, "threads") == 0) {
    int k = n > 64 ? 64 : n, r = argc > 3 ? atoi(argv[3]) : 100;
    static const char *modes[] = {"STANDBY", "TRACING", "MONITORING",
                                  "TRACING"};
    pthread_t th[64];
    /* the OpenMP runtime loads PInsight at its first use: before that a
     * SIGUSR1 would end the program */
    s += region();
    threads_running = k;
    for (long i = 0; i < k; i++) {
      thread_sum[i] = r;
      pthread_create(&th[i], NULL, regions_thread, (void *)i);
    }
    for (int m = 0; threads_running > 0; m++) {
      FILE *f = fopen(getenv("PINSIGHT_CONFIG_FILE"), "w");
      fprintf(f, "[OpenMP.tracing]\n    trace_mode = %s\n", modes[m % 4]);
      fclose(f);
      kill(getpid(), SIGUSR1);
      usleep(20000);
    }
    for (int i = 0; i < k; i++) {
      pthread_join(th[i], NULL);
      s += thread_sum[i];
    }
  } else if (strcmp(what, "deep") == 0) {
    s += deep(n);
    s += region(); /* tracing goes on after the stack was full */
  }
  printf("mode_switch %ld\n", s);
  return 0;
}
