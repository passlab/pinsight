/* For mode_switch_test.sh: an MPI call that is open while the mode is
 * switched.
 *
 *   mpirun -np 2 mpi_open_recv DIR
 *
 * Each rank writes its process id to DIR/pid.<rank>. Rank 1 calls MPI_Recv
 * and blocks in it, because rank 0 sends only when the file DIR/go exists:
 * the test switches the mode while rank 1 is inside MPI_Recv, then creates
 * the file. */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s DIR\n", argv[0]);
    return 2;
  }
  int rank;
  char path[4096], c = 7;
  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  snprintf(path, sizeof(path), "%s/pid.%d", argv[1], rank);
  FILE *f = fopen(path, "w");
  if (!f)
    return 1;
  fprintf(f, "%d\n", (int)getpid());
  fclose(f);
  if (rank == 1) {
    snprintf(path, sizeof(path), "%s/in_recv", argv[1]);
    f = fopen(path, "w"); /* the next MPI call is the receive */
    if (f)
      fclose(f);
    MPI_Recv(&c, 1, MPI_CHAR, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
  } else if (rank == 0) {
    snprintf(path, sizeof(path), "%s/go", argv[1]);
    for (int i = 0; access(path, F_OK) != 0; i++) {
      if (i > 3000) {
        fprintf(stderr, "mpi_open_recv: no %s\n", path);
        MPI_Abort(MPI_COMM_WORLD, 1);
      }
      usleep(20000);
    }
    MPI_Send(&c, 1, MPI_CHAR, 1, 0, MPI_COMM_WORLD);
  }
  MPI_Finalize();
  printf("mpi_open_recv rank %d done\n", rank);
  return 0;
}
