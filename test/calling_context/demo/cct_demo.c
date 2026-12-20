/* A demonstration of the calling context (src/calling_context.c).
 *
 * A small program in the shape of a time-stepping solver. The work is done
 * in three places: kernel(), send_halo() and write_file(). Each of them
 * writes one record when it is done: what it was, how long it took, and the
 * calling context, a node number that libpinsight gives. kernel() is called
 * from four places (assemble, smooth, the recursive refine, and smooth again
 * on two worker threads); the records of all of them are the same but for
 * the node number.
 *
 * The library writes a cct_node record (id, parent, return address) for each
 * node the first time a record uses it. show_tree.py builds the call tree
 * from those records and the names from the library list of the trace.
 *
 * No domain of PInsight asks for the calling context yet (step 4.2), so this
 * program asks through the library's test entry and writes a record of its
 * own. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "cct_demo_tp.h"

uint32_t pinsight_calling_context_test(uint64_t *ips, int max, int *depth);

#define NOINLINE __attribute__((noinline))

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* About `units` times 20 microseconds of arithmetic (on the machine this
 * was written on). */
static double spin(int units) {
  volatile double x = 1.0;
  for (int i = 0; i < units * 6000; i++)
    x = x * 1.0000001 + 1e-9;
  return x;
}

/* The record: inlined into the function that did the work, so the innermost
 * frame of the calling context is that function. */
static inline __attribute__((always_inline)) void record(const char *what,
                                                         uint64_t t0) {
  uint64_t ns = now_ns() - t0;
  uint32_t node = pinsight_calling_context_test(NULL, 0, NULL);
  lttng_ust_tracepoint(cct_demo_lttng_ust, work, what, ns, node);
}

/* ---- the three places where work is done ------------------------------- */
NOINLINE static void kernel(int units) {
  uint64_t t0 = now_ns();
  spin(units);
  record("kernel", t0);
}

NOINLINE static void send_halo(void) {
  uint64_t t0 = now_ns();
  spin(1);
  record("send", t0);
}

NOINLINE static void write_file(void) {
  uint64_t t0 = now_ns();
  spin(20);
  record("io", t0);
}

/* ---- the program ------------------------------------------------------- */
NOINLINE static void assemble(void) { kernel(4); }

NOINLINE static void smooth(int sweeps) {
  for (int i = 0; i < sweeps; i++)
    kernel(1);
}

NOINLINE static void refine(int level) {
  if (level > 0)
    refine(level - 1);
  else
    kernel(8);
}

NOINLINE static void exchange(void) {
  send_halo();
  send_halo();
}

NOINLINE static void checkpoint(void) { write_file(); }

NOINLINE static void step(int n) {
  assemble();
  smooth(3);
  if (n % 5 == 0)
    refine(n % 10 == 0 ? 3 : 1);
  exchange();
  if (n % 25 == 0)
    checkpoint();
}

NOINLINE static void *worker(void *arg) {
  int steps = *(int *)arg;
  for (int n = 0; n < steps; n++)
    smooth(2);
  return NULL;
}

int main(int argc, char **argv) {
  int steps = argc > 1 ? atoi(argv[1]) : 1000;
  pthread_t th[2];
  for (int i = 0; i < 2; i++)
    pthread_create(&th[i], NULL, worker, &steps);
  for (int n = 1; n <= steps; n++)
    step(n);
  for (int i = 0; i < 2; i++)
    pthread_join(th[i], NULL);
  checkpoint();
  return 0;
}
