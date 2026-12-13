/* Overhead unit program for the MPI domain (see overhead.py).
 *
 *   ov_mpi sendrecv N   N times MPI_Sendrecv of one byte from the rank to
 *                       itself; runs with one rank
 *
 * Prints the time of the loop:  OVERHEAD ns=<nanoseconds> n=<N>
 */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "sendrecv") != 0) {
    fprintf(stderr, "usage: %s sendrecv N\n", argv[0]);
    return 2;
  }
  long n = atol(argv[2]), sum = 0;
  int rank;
  char out = 1, in = 0;
  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  double t0 = now_ns();
  for (long i = 0; i < n; i++) {
    MPI_Sendrecv(&out, 1, MPI_CHAR, rank, 0, &in, 1, MPI_CHAR, rank, 0,
                 MPI_COMM_WORLD, MPI_STATUS_IGNORE);
    sum += in;
  }
  double t1 = now_ns();
  MPI_Finalize();
  if (sum != n) {
    fprintf(stderr, "sum %ld, expected %ld\n", sum, n);
    return 1;
  }
  printf("OVERHEAD ns=%.0f n=%ld\n", t1 - t0, n);
  return 0;
}
