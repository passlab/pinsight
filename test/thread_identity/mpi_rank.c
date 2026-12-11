/* T15: an OpenMP parallel region in an MPI program, run three times with
 * two threads. Only the main thread calls MPI; the worker thread of the
 * region never does. Used to check that a filter on MPI.rank selects every
 * thread of the rank. */
#include <mpi.h>
#include <omp.h>
#include <stdio.h>

int main(int argc, char **argv) {
  int rank, n = 0;
  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  for (int i = 0; i < 3; i++) {
#pragma omp parallel num_threads(2) reduction(+ : n)
    {
      if (omp_get_thread_num() == 1)
        n += 1;
    }
  }
  printf("mpi_rank rank %d: %d\n", rank, n);
  MPI_Finalize();
  return 0;
}
