/* A program for the calling context of MPI records
 * (domain_calling_context_test.sh). One process; every message goes to the
 * process itself.
 *
 *   dcc_mpi [steps]    `steps` times: precondition() -> exchange(), and
 *                      solve() -> exchange() and norm() three times.
 *                      exchange() calls halo() at two places; halo() has the
 *                      one MPI_Sendrecv of the program, norm() an
 *                      MPI_Allreduce. Then burst(): halo() 20 times from one
 *                      place. Then threaded(): an OpenMP region of two
 *                      threads, each calls halo() (if the MPI library allows
 *                      MPI calls on other threads).
 */
#include <mpi.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>

#define NOINLINE __attribute__((noinline))
/* a loop whose body is one call stays one call site (see cc_paths.c) */
#ifdef __clang__
#define ONE_CALL_SITE _Pragma("clang loop unroll(disable)")
#else
#define ONE_CALL_SITE _Pragma("GCC unroll 1")
#endif

static int rank;

NOINLINE static void halo(int tag) {
  char a = 1, b = 0;
  MPI_Sendrecv(&a, 1, MPI_CHAR, rank, tag, &b, 1, MPI_CHAR, rank, tag,
               MPI_COMM_WORLD, MPI_STATUS_IGNORE);
}

NOINLINE static void exchange(void) {
  halo(1);
  halo(2);
}

NOINLINE static double norm(void) {
  double x = 1, y = 0;
  MPI_Allreduce(&x, &y, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
  return y;
}

NOINLINE static void solve(int n) {
  for (int i = 0; i < n; i++) {
    exchange();
    norm();
  }
}

NOINLINE static void precondition(void) { exchange(); }

NOINLINE static void burst(int n) {
  ONE_CALL_SITE
  for (int i = 0; i < n; i++)
    halo(3);
}

NOINLINE static void threaded(void) {
#pragma omp parallel num_threads(2)
  {
#pragma omp critical
    halo(10 + omp_get_thread_num());
  }
}

int main(int argc, char **argv) {
  int provided;
  MPI_Init_thread(&argc, &argv, MPI_THREAD_SERIALIZED, &provided);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  int steps = argc > 1 ? atoi(argv[1]) : 5;
  for (int s = 0; s < steps; s++) {
    precondition();
    solve(3);
  }
  burst(20);
  if (provided >= MPI_THREAD_SERIALIZED)
    threaded();
  printf("threads %d\n", provided >= MPI_THREAD_SERIALIZED);
  MPI_Finalize();
  return 0;
}
