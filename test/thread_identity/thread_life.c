// T10, T11: threads that come and go. N pthreads, BATCH of them alive at a
// time; each runs one OpenMP parallel region of 2 threads and ends. The main
// thread runs no OpenMP code.
//   thread_life N BATCH
#include <omp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static long total;

static void *work(void *arg) {
  (void)arg;
  long s = 0;
#pragma omp parallel num_threads(2)
  {
#pragma omp atomic
    s += omp_get_thread_num() + 1;
  }
  __atomic_fetch_add(&total, s, __ATOMIC_RELAXED);
  return NULL;
}

int main(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 100;
  int batch = argc > 2 ? atoi(argv[2]) : 8;
  if (batch < 1 || batch > 64)
    batch = 8;
  pthread_t th[64];
  for (int i = 0; i < n; i += batch) {
    int b = n - i < batch ? n - i : batch;
    for (int j = 0; j < b; j++)
      pthread_create(&th[j], NULL, work, NULL);
    for (int j = 0; j < b; j++)
      pthread_join(th[j], NULL);
  }
  printf("thread_life %ld\n", total);
  return 0;
}
