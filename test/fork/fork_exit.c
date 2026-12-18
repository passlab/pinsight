/* fork_exit N [_exit]: N times, fork a child that ends at once, through
 * exit() (the library's destructor runs in the child) or, with a second
 * argument, through _exit(). Prints the child process ids and "done". */
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 1;
  for (int i = 0; i < n; i++) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
      if (argc > 2)
        _exit(0);
      return 0;
    }
    int st;
    waitpid(p, &st, 0);
    printf("child %d status %d\n", (int)p, st);
  }
  printf("fork_exit done\n");
  return 0;
}
