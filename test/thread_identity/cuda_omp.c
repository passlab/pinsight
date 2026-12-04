/* T3: CUDA first, then OpenMP starts late on the same thread (the OpenMP
 * library is loaded with dlopen), then CUDA again. */
#include <cuda_runtime_api.h>
#include <dlfcn.h>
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

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: cuda_omp libompwork.so\n"); return 2; }
  for (int i = 0; i < 3; i++) cuda_round(); /* before OpenMP exists */
  void *lib = dlopen(argv[1], RTLD_NOW);
  if (!lib) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
  long (*ompwork)(int) = (long (*)(int))dlsym(lib, "ompwork");
  long s = ompwork(1000); /* the OpenMP runtime starts here */
  for (int i = 0; i < 3; i++) cuda_round(); /* after */
  printf("cuda_omp %ld\n", s);
  return 0;
}
