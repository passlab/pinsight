/* T7: the C side of a Python program that uses MPI, OpenMP and (when built
 * with -DWITH_CUDA) CUDA through one library, loaded by Python with ctypes.
 * MPI is used at the SERIALIZED level. */
#include <mpi.h>
#include <omp.h>
#include <stdlib.h>
#ifdef WITH_CUDA
#include <cuda_runtime_api.h>
#endif

static int self_exchange(int tag) {
  int out = tag, in = -1;
  MPI_Sendrecv(&out, 1, MPI_INT, 0, tag, &in, 1, MPI_INT, 0, tag, MPI_COMM_SELF, MPI_STATUS_IGNORE);
  return in;
}

int mix_init(void) {
  int provided, rank;
  MPI_Init_thread(NULL, NULL, MPI_THREAD_SERIALIZED, &provided);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  return rank;
}

void mix_cuda(void) { /* CUDA on the calling thread */
#ifdef WITH_CUDA
  size_t n = 1 << 16;
  void *d = NULL;
  char *h = calloc(n, 1);
  cudaMalloc(&d, n);
  cudaMemcpy(d, h, n, cudaMemcpyHostToDevice);
  cudaDeviceSynchronize();
  cudaFree(d);
  free(h);
#endif
}

int mix_mpi_self(int tag) { return self_exchange(tag); } /* MPI on the calling thread */

int mix_mpi_all(int v) { /* a collective: main thread only */
  int s = 0;
  MPI_Allreduce(&v, &s, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
  return s;
}

int mix_omp(void) { /* a parallel region; each thread also calls MPI and CUDA */
  int sum = 0;
#pragma omp parallel num_threads(2) reduction(+ : sum)
  {
#pragma omp critical
    {
      sum += self_exchange(omp_get_thread_num() + 1);
      mix_cuda();
    }
  }
  return sum;
}

void mix_fini(void) { MPI_Finalize(); }
