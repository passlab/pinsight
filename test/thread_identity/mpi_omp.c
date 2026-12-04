/* T6: MPI and OpenMP in one program, and MPI on a thread that no other
 * domain knows (a plain pthread).
 *   - MPI calls on the main thread before any parallel region
 *   - MPI calls on every thread of a parallel region
 *   - MPI calls on a pthread created by the program
 * MPI is used at the SERIALIZED level: calls from several threads never
 * overlap (omp critical; the main thread waits for the pthread). */
#include <mpi.h>
#include <omp.h>
#include <pthread.h>
#include <stdio.h>

static int self_exchange(int tag) { /* point-to-point with oneself: no other rank involved */
  int out = tag, in = -1;
  MPI_Sendrecv(&out, 1, MPI_INT, 0, tag, &in, 1, MPI_INT, 0, tag, MPI_COMM_SELF, MPI_STATUS_IGNORE);
  return in;
}

static void *plain_thread(void *arg) {
  int r;
  MPI_Comm_rank(MPI_COMM_WORLD, &r);
  *(int *)arg = self_exchange(100);
  return NULL;
}

int main(int argc, char **argv) {
  int provided, rank, sum = 0, got = 0, v = 0;
  MPI_Init_thread(&argc, &argv, MPI_THREAD_SERIALIZED, &provided);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  MPI_Barrier(MPI_COMM_WORLD); /* main thread, OpenMP not used yet */
#pragma omp parallel num_threads(2) reduction(+ : sum)
  {
#pragma omp critical
    sum += self_exchange(omp_get_thread_num() + 1); /* MPI on each OpenMP thread */
  }
  pthread_t t;
  pthread_create(&t, NULL, plain_thread, &got);
  pthread_join(t, NULL);
  MPI_Allreduce(&rank, &v, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
  printf("mpi_omp rank %d: %d %d %d\n", rank, sum, got, v);
  MPI_Finalize();
  return 0;
}
