// T9: threads that exist before the session starts. A team of 4 runs a
// region every 0.1 s, ROUNDS times.
//   thread_late ROUNDS
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 30;
  long s = 0;
  for (int i = 0; i < rounds; i++) {
#pragma omp parallel num_threads(4)
    {
#pragma omp atomic
      s += omp_get_thread_num();
    }
    usleep(100000);
  }
  printf("thread_late %ld\n", s);
  return 0;
}
