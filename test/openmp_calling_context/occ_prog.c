/* Programs for the calling context of OpenMP records
 * (openmp_calling_context_test.sh).
 *
 *   occ_prog basic [steps]      setup() once: a parallel region with an
 *                               orphaned loop in fill(), a masked construct
 *                               and a barrier. Then `steps` times:
 *                               precondition() -> relax(), and solve() ->
 *                               relax() three times. relax() has one
 *                               `parallel for` region, reached on two paths.
 *   occ_prog reload <file> [steps]  `basic` twice; in between the content of
 *                               <file> becomes the configuration (written to
 *                               $PINSIGHT_CONFIG_FILE, then SIGUSR1)
 *   occ_prog recur <depth> [times]  descend(depth): a parallel region of two
 *                               threads whose thread 0 calls descend(depth -
 *                               1): regions nested in themselves through the
 *                               runtime
 * Every region has 3 threads (recur: 2). */
#include <omp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define N 4000
static double a[N], b[N];
#define NOINLINE __attribute__((noinline))

/* an orphaned loop: it binds to the region of whoever calls fill() */
NOINLINE static void fill(double v) {
#pragma omp for
  for (int i = 0; i < N; i++)
    a[i] = v + i;
}

NOINLINE static void setup(void) {
#pragma omp parallel num_threads(3)
  {
    fill(1.0);
#pragma omp masked
    b[0] = 0;
#pragma omp barrier
  }
}

NOINLINE static void relax(void) {
#pragma omp parallel for num_threads(3)
  for (int i = 1; i < N - 1; i++)
    b[i] = 0.5 * (a[i - 1] + a[i + 1]);
}

NOINLINE static void solve(int sweeps) {
  for (int k = 0; k < sweeps; k++)
    relax();
}

NOINLINE static void precondition(void) { relax(); }

NOINLINE static void basic(int steps) {
  setup();
  for (int n = 0; n < steps; n++) {
    precondition();
    solve(3);
  }
}

static volatile long sink;
NOINLINE static void descend(int depth) {
#pragma omp parallel num_threads(2)
  {
    if (omp_get_thread_num() == 0 && depth > 0)
      descend(depth - 1);
#pragma omp atomic
    sink++;
  }
}

static void new_config(const char *from) {
  const char *config = getenv("PINSIGHT_CONFIG_FILE");
  char buf[4096];
  FILE *in = fopen(from, "r"), *out = config ? fopen(config, "w") : NULL;
  if (in == NULL || out == NULL)
    exit(2);
  size_t n = fread(buf, 1, sizeof(buf), in);
  fwrite(buf, 1, n, out);
  fclose(in);
  fclose(out);
  kill(getpid(), SIGUSR1);
  usleep(300000); /* PInsight's control thread reads the file */
}

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "basic";
  if (strcmp(mode, "basic") == 0) {
    basic(argc > 2 ? atoi(argv[2]) : 5);
  } else if (strcmp(mode, "reload") == 0 && argc > 2) {
    int steps = argc > 3 ? atoi(argv[3]) : 5;
    basic(steps);
    new_config(argv[2]);
    basic(steps);
  } else if (strcmp(mode, "recur") == 0 && argc > 2) {
    int times = argc > 3 ? atoi(argv[3]) : 1;
    omp_set_max_active_levels(64);
    for (int k = 0; k < times; k++)
      descend(atoi(argv[2]));
  } else {
    fprintf(stderr, "usage: occ_prog basic [steps] | reload <file> [steps] | "
                    "recur <depth> [times]\n");
    return 2;
  }
  printf("%g %ld\n", b[N / 2], sink);
  return 0;
}
