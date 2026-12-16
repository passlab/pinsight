/* For mode_switch_test.sh: a CUDA program whose mode is switched between
 * phases.
 *
 *   cuda_phases DIR PHASES K [K2]
 *
 * Writes its process id to DIR/pid. Each phase is K times
 * cudaDeviceSynchronize() (K2 times in the phases after the first, if given).
 * Before phase n (n >= 2) it waits until the file DIR/go<n> exists: the test
 * switches the mode, then creates the file. Prints the time per call of each
 * phase. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv) {
  if (argc != 4 && argc != 5) {
    fprintf(stderr, "usage: %s DIR PHASES K [K2]\n", argv[0]);
    return 2;
  }
  const char *dir = argv[1];
  int phases = atoi(argv[2]), k1 = atoi(argv[3]);
  int k2 = argc == 5 ? atoi(argv[4]) : k1;
  char path[4096];
  int *p = NULL; /* the first CUDA call: creates the context */
  if (cudaMalloc(&p, sizeof(int)) != cudaSuccess) {
    fprintf(stderr, "no usable CUDA device\n");
    return 1;
  }
  snprintf(path, sizeof(path), "%s/pid", dir);
  FILE *f = fopen(path, "w");
  if (!f)
    return 1;
  fprintf(f, "%d\n", (int)getpid());
  fclose(f);
  for (int ph = 1; ph <= phases; ph++) {
    if (ph > 1) {
      snprintf(path, sizeof(path), "%s/go%d", dir, ph);
      for (int i = 0; access(path, F_OK) != 0; i++) {
        if (i > 3000) { /* 60 s */
          fprintf(stderr, "cuda_phases: no %s\n", path);
          return 1;
        }
        usleep(20000);
      }
    }
    int k = ph == 1 ? k1 : k2;
    double t0 = now_ns();
    for (int i = 0; i < k; i++)
      cudaDeviceSynchronize();
    printf("phase %d: %.0f ns per call\n", ph, (now_ns() - t0) / k);
  }
  printf("cuda_phases done\n");
  return 0;
}
