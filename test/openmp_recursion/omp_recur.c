/* The same parallel region nests in itself on one thread (recursion). */
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
static long work;
static void descend(int depth) {
  #pragma omp parallel num_threads(2)
  {
    #pragma omp atomic
    work++;
    if (depth > 1 && omp_get_thread_num() == 0)
      descend(depth - 1);
  }
}
int main(int argc, char **argv) {
  int depth = argc > 1 ? atoi(argv[1]) : 4, calls = argc > 2 ? atoi(argv[2]) : 30;
  omp_set_max_active_levels(depth + 1);
  for (int i = 0; i < calls; i++) descend(depth);
  printf("omp_recur depth %d calls %d work %ld\n", depth, calls, work);
  return 0;
}
