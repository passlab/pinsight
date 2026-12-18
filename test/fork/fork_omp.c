/* fork_omp [depth]: a parallel region, a fork, three parallel regions in the
 * child, one more in the parent. The child's regions must run and leave no
 * record, and the child must end with status 0. With depth 2 the child forks
 * again after its regions and the grandchild does the same. */
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static int region(void) {
  int sum = 0;
#pragma omp parallel num_threads(2) reduction(+ : sum)
  sum += omp_get_thread_num() + 1;
  return sum;
}

/* forks; returns in the parent only, after the child has ended */
static void fork_level(int depth) {
  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    int c = 0;
    for (int i = 0; i < 3; i++)
      c += region();
    printf("child sum %d\n", c);
    if (depth > 1)
      fork_level(depth - 1);
    fflush(stdout);
    exit(0);
  }
  int st;
  waitpid(p, &st, 0);
  printf("child %d status %d\n", (int)p, st);
}

int main(int argc, char **argv) {
  int s = region();
  fork_level(argc > 1 ? atoi(argv[1]) : 1);
  s += region();
  printf("parent sum %d\nfork_omp done\n", s);
  return 0;
}
