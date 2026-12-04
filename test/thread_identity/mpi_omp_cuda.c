/* T8: a native MPI + OpenMP + CUDA program, two ranks.
 *   - CUDA and MPI on the main thread before any parallel region
 *   - MPI and CUDA on every thread of a parallel region
 *   - CUDA and MPI on the main thread afterwards
 * CUDA runtime calls only (no kernel). MPI at the SERIALIZED level. */
#include <cuda_runtime_api.h>
#include <mpi.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>

static void cuda_round(void) {
  size_t n = 1 << 16;
  void *d = NULL;
  char *h = calloc(n, 1);
  cudaMalloc(&d, n);
  cudaMemcpy(d, h, n, cudaMemcpyHostToDevice);
  cudaDeviceSynchronize();
  cudaFree(d);
  free(h);
}

static int self_exchange(int tag) {
  int out = tag, in = -1;
  MPI_Sendrecv(&out, 1, MPI_INT, 0, tag, &in, 1, MPI_INT, 0, tag, MPI_COMM_SELF, MPI_STATUS_IGNORE);
  return in;
}

int main(int argc, char **argv) {
  int provided, rank, sum = 0, v = 0;
  MPI_Init_thread(&argc, &argv, MPI_THREAD_SERIALIZED, &provided);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  cuda_round(); /* main thread, OpenMP not used yet */
  MPI_Barrier(MPI_COMM_WORLD);
#pragma omp parallel num_threads(2) reduction(+ : sum)
  {
#pragma omp critical
    {
      sum += self_exchange(omp_get_thread_num() + 1);
      cuda_round();
    }
  }
  cuda_round();
  MPI_Allreduce(&rank, &v, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
  printf("mpi_omp_cuda rank %d: %d %d\n", rank, sum, v);
  MPI_Finalize();
  return 0;
}
