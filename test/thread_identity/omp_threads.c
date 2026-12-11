/* T5: a plain OpenMP program.
 *   omp_threads          five parallel regions with four threads
 *   omp_threads nested   the same, then a parallel region with two threads in
 *                        which each thread, the worker too, starts a nested
 *                        parallel region
 *   omp_threads serial   the same, with worksharing, single, masked, sections
 *                        and barrier constructs outside any parallel region
 *                        before and after
 *   omp_threads nested N the five regions, then N times the nested case
 *   omp_threads taskloop N  the five regions, then N parallel regions with
 *                        two threads, each with a single around a taskloop
 *   omp_threads threadnum  the five regions, then a parallel region with two
 *                        threads in which each thread starts a nested
 *                        parallel region, then one from inside a task, and
 *                        then runs a sections construct */
#include <omp.h>
#include <stdio.h>

#include <stdlib.h>
#include <string.h>

/* constructs that bind to the initial (implicit) parallel region */
static long outside_parallel(void) {
  long s = 0;
#pragma omp for
  for (int i = 0; i < 4; i++) s += i;
#pragma omp single
  s++;
#pragma omp masked
  s++;
#pragma omp sections
  {
#pragma omp section
    s++;
#pragma omp section
    s++;
  }
#pragma omp barrier
  return s; /* 10 */
}

int main(int argc, char **argv) {
  long s = 0;
  int serial = argc > 1 && strcmp(argv[1], "serial") == 0;
  int nested = argc > 1 && strcmp(argv[1], "nested") == 0;
  int taskloop = argc > 1 && strcmp(argv[1], "taskloop") == 0;
  int threadnum = argc > 1 && strcmp(argv[1], "threadnum") == 0;
  int repeat = ((nested || taskloop) && argc > 2) ? atoi(argv[2]) : 1;
  if (serial)
    s += outside_parallel();
  for (int r = 0; r < 5; r++) {
#pragma omp parallel num_threads(4) reduction(+ : s)
    {
#pragma omp for
      for (int i = 0; i < 4000; i++) s += i;
    }
  }
  if (serial)
    s += outside_parallel();
  if (nested) {
    omp_set_max_active_levels(2);
    for (int k = 0; k < repeat; k++) {
#pragma omp parallel num_threads(2) reduction(+ : s)
      {
#pragma omp parallel num_threads(2) reduction(+ : s)
        s += omp_get_thread_num();
      }
    }
  }
  if (taskloop) {
    /* Two work constructs open on one thread at the same time: the single,
     * and inside it the taskloop, whose end comes first. */
    for (int k = 0; k < repeat; k++) {
#pragma omp parallel num_threads(2)
      {
#pragma omp single
        {
#pragma omp taskloop num_tasks(2) reduction(+ : s)
          for (int i = 0; i < 4; i++) s += i;
        }
      }
    }
  }
  if (threadnum) {
    /* After a region it began has ended, a thread has the number it had in
     * its team before: the worker of the outer team is thread 1 again in the
     * sections construct, not thread 0 of the nested teams. */
    long in_sections = 0;
    omp_set_max_active_levels(2);
#pragma omp parallel num_threads(2) reduction(+ : s)
    {
      long l = 0;
#pragma omp parallel num_threads(2) reduction(+ : l)
      l += 1;
#pragma omp task if (0) shared(l)
      {
#pragma omp parallel num_threads(2) reduction(+ : l)
        l += 1;
      }
      s += l; /* 4 on each thread */
#pragma omp barrier
#pragma omp sections
      {
#pragma omp section
#pragma omp atomic
        in_sections++;
#pragma omp section
#pragma omp atomic
        in_sections++;
      }
    }
    s += in_sections; /* 2 */
  }
  printf("omp_threads %ld\n", s);
  return 0;
}
