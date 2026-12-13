/* Overhead unit programs for the CUDA domain (see overhead.py).
 *
 *   ov_cuda sync N     N times cudaDeviceSynchronize() with nothing pending
 *   ov_cuda launch N   N times: launch of an empty kernel, then
 *                      cudaDeviceSynchronize()
 *
 * Prints the time of the loop:  OVERHEAD ns=<nanoseconds> n=<N>
 */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

__global__ void empty_kernel(void) {}

static double now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s sync|launch N\n", argv[0]);
    return 2;
  }
  long n = atol(argv[2]);
  double t0, t1;
  /* the context and the kernel exist before the timed loop */
  empty_kernel<<<1, 1>>>();
  if (cudaDeviceSynchronize() != cudaSuccess) {
    fprintf(stderr, "no usable CUDA device\n");
    return 1;
  }
  if (strcmp(argv[1], "sync") == 0) {
    t0 = now_ns();
    for (long i = 0; i < n; i++)
      cudaDeviceSynchronize();
    t1 = now_ns();
  } else if (strcmp(argv[1], "launch") == 0) {
    t0 = now_ns();
    for (long i = 0; i < n; i++) {
      empty_kernel<<<1, 1>>>();
      cudaDeviceSynchronize();
    }
    t1 = now_ns();
  } else {
    fprintf(stderr, "unknown unit %s\n", argv[1]);
    return 2;
  }
  if (cudaGetLastError() != cudaSuccess) {
    fprintf(stderr, "CUDA error\n");
    return 1;
  }
  printf("OVERHEAD ns=%.0f n=%ld\n", t1 - t0, n);
  return 0;
}
