/* T5: a plain OpenMP program.
 *   omp_threads          five parallel regions with four threads
 *   omp_threads nested   the same, then a parallel region with two threads in
 *                        which each thread, the worker too, starts a nested
 *                        parallel region */
#include <omp.h>
#include <stdio.h>

int main(int argc, char **argv) {
  long s = 0;
  for (int r = 0; r < 5; r++) {
#pragma omp parallel num_threads(4) reduction(+ : s)
    {
#pragma omp for
      for (int i = 0; i < 4000; i++) s += i;
    }
  }
  if (argc > 1) {
    omp_set_max_active_levels(2);
#pragma omp parallel num_threads(2) reduction(+ : s)
    {
#pragma omp parallel num_threads(2) reduction(+ : s)
      s += omp_get_thread_num();
    }
  }
  printf("omp_threads %ld\n", s);
  return 0;
}
