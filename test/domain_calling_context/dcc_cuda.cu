/* A program for the calling context of CUDA records
 * (domain_calling_context_test.sh).
 *
 *   dcc_cuda [steps]   `steps` times: solve() -> upload(), kernel_step(),
 *                      download(), twice; then checkpoint() -> download().
 *                      upload() and download() each have one cudaMemcpy,
 *                      kernel_step() launches a kernel and synchronizes.
 */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>

#define NOINLINE __attribute__((noinline))
#define N 4096
static float *h, *d;

__global__ void scale(float *x, int n, float a) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < n)
    x[i] *= a;
}

NOINLINE static void upload(void) {
  cudaMemcpy(d, h, N * sizeof(float), cudaMemcpyHostToDevice);
}

NOINLINE static void download(void) {
  cudaMemcpy(h, d, N * sizeof(float), cudaMemcpyDeviceToHost);
}

NOINLINE static void kernel_step(float a) {
  scale<<<N / 256, 256>>>(d, N, a);
  cudaDeviceSynchronize();
}

NOINLINE static void solve(int n) {
  for (int i = 0; i < n; i++) {
    upload();
    kernel_step(2.0f);
    download();
  }
}

NOINLINE static void checkpoint(void) { download(); }

int main(int argc, char **argv) {
  int steps = argc > 1 ? atoi(argv[1]) : 5;
  h = (float *)malloc(N * sizeof(float));
  for (int i = 0; i < N; i++)
    h[i] = 1;
  cudaMalloc(&d, N * sizeof(float));
  for (int s = 0; s < steps; s++) {
    solve(2);
    checkpoint();
  }
  cudaFree(d);
  printf("%g\n", h[0]);
  return 0;
}
