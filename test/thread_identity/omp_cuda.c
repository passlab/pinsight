/* T2: OpenMP first, then CUDA on threads OpenMP already knows.
 * CUDA runtime calls only (no kernel), so a C compiler with OpenMP is enough. */
#include <cuda_runtime_api.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>

static void cuda_round(void) {
  size_t n = 1 << 16;
  void *d = NULL;
  char *h = malloc(n);
  for (size_t i = 0; i < n; i++) h[i] = (char)i;
  cudaMalloc(&d, n);
  cudaMemcpy(d, h, n, cudaMemcpyHostToDevice);
  cudaDeviceSynchronize();
  cudaFree(d);
  free(h);
}

int main(void) {
  long s = 0;
#pragma omp parallel num_threads(2) reduction(+ : s)
  s += omp_get_thread_num() + 1; /* OpenMP sees both threads first */
  cuda_round(); /* CUDA on the main thread */
#pragma omp parallel num_threads(2)
  {
    if (omp_get_thread_num() == 1)
      cuda_round(); /* CUDA on a worker thread, inside a parallel region */
  }
  printf("omp_cuda %ld\n", s);
  return 0;
}
