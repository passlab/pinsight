/* For mode_switch_test.sh: an MPI program whose mode is switched between
 * phases.
 *
 *   mpi_phases DIR PHASES K
 *
 * Writes its process id to DIR/pid. Each phase is K times MPI_Sendrecv of one
 * byte to itself. Before phase n (n >= 2) it waits until the file DIR/go<n>
 * exists: the test switches the mode, then creates the file. One rank. */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc != 4) {
    fprintf(stderr, "usage: %s DIR PHASES K\n", argv[0]);
    return 2;
  }
  const char *dir = argv[1];
  int phases = atoi(argv[2]), k = atoi(argv[3]), rank;
  char path[4096], out = 1, in = 0;
  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  snprintf(path, sizeof(path), "%s/pid", dir);
  FILE *f = fopen(path, "w");
  if (!f)
    return 1;
  fprintf(f, "%d\n", (int)getpid());
  fclose(f);
  for (int p = 1; p <= phases; p++) {
    if (p > 1) {
      snprintf(path, sizeof(path), "%s/go%d", dir, p);
      for (int i = 0; access(path, F_OK) != 0; i++) {
        if (i > 3000) { /* 60 s */
          fprintf(stderr, "mpi_phases: no %s\n", path);
          MPI_Abort(MPI_COMM_WORLD, 1);
        }
        usleep(20000);
      }
    }
    for (int i = 0; i < k; i++)
      MPI_Sendrecv(&out, 1, MPI_CHAR, rank, 0, &in, 1, MPI_CHAR, rank, 0,
                   MPI_COMM_WORLD, MPI_STATUS_IGNORE);
  }
  MPI_Finalize();
  printf("mpi_phases done\n");
  return 0;
}
