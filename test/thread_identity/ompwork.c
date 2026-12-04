/* A small OpenMP library: one parallel region with two threads.
 * Loaded late (by Python through ctypes, or with dlopen), so that the OpenMP
 * runtime starts on a thread that another domain already uses. */
#include <omp.h>
long ompwork(int n) {
  long s = 0;
#pragma omp parallel num_threads(2) reduction(+ : s)
  {
    for (int i = 0; i < n; i++)
      s += i;
  }
  return s;
}
