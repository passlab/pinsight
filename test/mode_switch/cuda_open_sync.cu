/* For mode_switch_test.sh: a CUDA call that is open while the mode is
 * switched.
 *
 *   cuda_open_sync DIR K
 *
 * 1. Finds how long a kernel must loop to run a few seconds (a short
 *    kernel and a cudaDeviceSynchronize).
 * 2. Writes its process id to DIR/pid, launches the long kernel, creates
 *    DIR/in_sync and calls cudaDeviceSynchronize(), which blocks until the
 *    kernel ends: the test switches the mode while the thread is in it.
 * 3. Waits for DIR/go2, then calls cudaDeviceSynchronize() K times.
 *
 * So the program makes K + 2 calls of cudaDeviceSynchronize and launches 2
 * kernels. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

__global__ void spin(unsigned long long n, unsigned int *out) {
  unsigned int x = 1;
  for (unsigned long long i = 0; i < n; i++)
    x = x * 1664525u + 1013904223u;
  *out = x;
}

static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s DIR K\n", argv[0]);
    return 2;
  }
  const char *dir = argv[1];
  int k = atoi(argv[2]);
  char path[4096];
  unsigned int *out = NULL;
  if (cudaMalloc(&out, sizeof(*out)) != cudaSuccess) {
    fprintf(stderr, "no usable CUDA device\n");
    return 1;
  }
  const unsigned long long probe = 200000000ULL;
  double t0 = now_s();
  spin<<<1, 1>>>(probe, out);
  cudaDeviceSynchronize();
  double dt = now_s() - t0;
  unsigned long long n = (unsigned long long)(probe * (4.0 / dt));

  snprintf(path, sizeof(path), "%s/pid", dir);
  FILE *f = fopen(path, "w");
  if (!f)
    return 1;
  fprintf(f, "%d\n", (int)getpid());
  fclose(f);

  spin<<<1, 1>>>(n, out);
  snprintf(path, sizeof(path), "%s/in_sync", dir);
  f = fopen(path, "w"); /* the next CUDA call is the one that blocks */
  if (f)
    fclose(f);
  t0 = now_s();
  cudaDeviceSynchronize();
  printf("blocked %.1f s\n", now_s() - t0);

  snprintf(path, sizeof(path), "%s/go2", dir);
  for (int i = 0; access(path, F_OK) != 0; i++) {
    if (i > 3000) {
      fprintf(stderr, "cuda_open_sync: no %s\n", path);
      return 1;
    }
    usleep(20000);
  }
  for (int i = 0; i < k; i++)
    cudaDeviceSynchronize();
  printf("cuda_open_sync done\n");
  return 0;
}
