/* A program that prints addresses of its code and loads a library while it
 * runs: for the test of the manifest's library list (manifest_library_test.sh).
 *   ml_prog <seconds per phase> [<library>]
 * It prints "main <address>" and "getpid <address>" (a function of libc),
 * waits one phase, and with a library: loads it, prints "late <address>"
 * (the library's function ml_late_fn), waits a phase, unloads it, prints
 * "closed" and waits a third phase. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void wait_s(double s) { /* a signal (the reload) does not shorten it */
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  t.tv_sec += (time_t)s;
  t.tv_nsec += (long)((s - (double)(time_t)s) * 1e9);
  if (t.tv_nsec >= 1000000000L) {
    t.tv_sec++;
    t.tv_nsec -= 1000000000L;
  }
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) != 0)
    ;
}

int main(int argc, char **argv) {
  double phase = argc > 1 ? atof(argv[1]) : 2.5;
  printf("main %p\n", (void *)main);
  printf("getpid %p\n", (void *)getpid);
  fflush(stdout);
  wait_s(phase);
  if (argc > 2) {
    void *h = dlopen(argv[2], RTLD_NOW);
    if (!h) {
      printf("dlopen failed: %s\n", dlerror());
      return 1;
    }
    void (*f)(void) = (void (*)(void))dlsym(h, "ml_late_fn");
    printf("late %p\n", (void *)f);
    fflush(stdout);
    f();
    wait_s(phase);
    dlclose(h);
    printf("closed\n");
    fflush(stdout);
    wait_s(phase);
  }
  return 0;
}
