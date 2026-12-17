/* Overhead unit programs for the OpenMP domain (see overhead.py).
 *
 *   ov_openmp parallel N   N parallel regions, each thread adds one to its own
 *                          counter (an empty region would be removed by the
 *                          compiler)
 *   ov_openmp for N        one parallel region; N worksharing loops of one
 *                          iteration in it. The records of a loop follow the
 *                          region's execution, so the region first runs
 *                          ENCLOSING_RUNS times with one loop: with a quota
 *                          (max_num_traces) below that, the timed execution is
 *                          one that is no longer traced
 *
 * With OV_SWITCH_TO=<mode> in the environment the program switches the OpenMP
 * domain to <mode> after its first regions and before the timed loop (it
 * rewrites PINSIGHT_CONFIG_FILE and sends itself SIGUSR1): the case "TRACING,
 * then STANDBY".
 *
 * The number of threads is OMP_NUM_THREADS. Prints the time of the loop:
 *   OVERHEAD ns=<nanoseconds> n=<N>
 */
#include <omp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_THREADS 256
static struct {
  volatile long v;
  char pad[56];
} count[MAX_THREADS];

static double now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

#define ENCLOSING_RUNS 20

/* Switch the OpenMP domain to $OV_SWITCH_TO, if set, and give PInsight's
 * control thread time to read the new config. */
static void switch_mode(void) {
  const char *mode = getenv("OV_SWITCH_TO");
  const char *config = getenv("PINSIGHT_CONFIG_FILE");
  if (mode == NULL || config == NULL)
    return;
  FILE *f = fopen(config, "w");
  if (f == NULL)
    exit(2);
  fprintf(f, "[OpenMP.tracing]\n    trace_mode = %s\n", mode);
  fclose(f);
  kill(getpid(), SIGUSR1);
  usleep(200000);
}

/* One parallel region with n worksharing loops; returns the time of the
 * loops. Not inlined: every call must be the same region (one address). */
__attribute__((noinline)) static double for_loops(long n) {
  double t0 = 0, t1 = 0;
#pragma omp parallel
  {
    int me = omp_get_thread_num();
#pragma omp master
    t0 = now_ns();
    for (long i = 0; i < n; i++) {
#pragma omp for schedule(static)
      for (int j = 0; j < 1; j++)
        count[me].v++;
    }
#pragma omp master
    t1 = now_ns();
  }
  return t1 - t0;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s parallel|for N\n", argv[0]);
    return 2;
  }
  long n = atol(argv[2]), expected = n;
  double ns;
#pragma omp parallel /* the threads exist before the timed loop */
  count[omp_get_thread_num()].v = 0;

  if (strcmp(argv[1], "parallel") == 0) {
    switch_mode();
    double t0 = now_ns();
    for (long i = 0; i < n; i++) {
#pragma omp parallel
      count[omp_get_thread_num()].v++;
    }
    ns = now_ns() - t0;
  } else if (strcmp(argv[1], "for") == 0) {
    for (int i = 0; i < ENCLOSING_RUNS; i++)
      for_loops(1);
    switch_mode();
    ns = for_loops(n);
    expected = n + ENCLOSING_RUNS;
  } else {
    fprintf(stderr, "unknown unit %s\n", argv[1]);
    return 2;
  }
  if (count[0].v != expected) {
    fprintf(stderr, "count %ld, expected %ld\n", count[0].v, expected);
    return 1;
  }
  printf("OVERHEAD ns=%.0f n=%ld\n", ns, n);
  return 0;
}
