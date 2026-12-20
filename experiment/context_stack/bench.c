/*
 * bench.c — cost per record: full glibc backtrace() (what the removed
 * PINSIGHT_BACKTRACE option did) vs full step-wise _Unwind walk vs the
 * connect (early stop at the cached stack), at several stack depths,
 * steady-state and churn patterns; the delta variant without and with its
 * periodic full stack, and the tree variant (a node id per record).
 */
#define _GNU_SOURCE
#include "context_connect.h"

#include <execinfo.h>
#include <stdio.h>
#include <time.h>

static volatile int sink;
#define REPS 200000

static unsigned long long now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

/* bodies, each registered as a tool frame so the connect's steady state is
 * clean (their frames would otherwise churn per record) */
__attribute__((noinline)) void body_backtrace(void) {
  void *buf[CTX_MAX_FRAMES];
  sink += backtrace(buf, CTX_MAX_FRAMES);
}
__attribute__((noinline)) void body_fullwalk(void) {
  ctx_frame_t buf[CTX_MAX_FRAMES];
  sink += ctx_full_walk(buf, CTX_MAX_FRAMES);
}
__attribute__((noinline)) void body_connect(void) {
  ctx_delta_t d;
  ctx_connect(&d);
  sink += d.n_entered;
}
/* churn: two distinct leaves between records -> 1-2 frames change each time */
__attribute__((noinline)) void churn_a(void) { body_connect(); }
__attribute__((noinline)) void churn_b(void) { body_connect(); }
__attribute__((noinline)) void body_churn(void) {
  churn_a();
  churn_b();
}

/* deep churn: two chains of 8 frames below the common point, one record
 * each: 8 frames leave and 8 enter at every record */
#define CHAIN(name, next)                                                      \
  __attribute__((noinline)) void name(void) {                                  \
    next();                                                                    \
    sink++;                                                                    \
  }
/* clang-format off */
CHAIN(da7, body_connect) CHAIN(da6, da7) CHAIN(da5, da6) CHAIN(da4, da5)
CHAIN(da3, da4) CHAIN(da2, da3) CHAIN(da1, da2) CHAIN(da0, da1)
CHAIN(db7, body_connect) CHAIN(db6, db7) CHAIN(db5, db6) CHAIN(db4, db5)
CHAIN(db3, db4) CHAIN(db2, db3) CHAIN(db1, db2) CHAIN(db0, db1)
    /* clang-format on */
    __attribute__((noinline)) void body_deep(void) {
  da0();
  db0();
}

/* the tree variant: the same three patterns */
static unsigned long defs_written;
__attribute__((noinline)) void body_node(void) {
  ctx_defs_t d;
  sink += ctx_connect_node(&d);
  defs_written += d.n;
}
__attribute__((noinline)) void nchurn_a(void) { body_node(); }
__attribute__((noinline)) void nchurn_b(void) { body_node(); }
__attribute__((noinline)) void body_nchurn(void) {
  nchurn_a();
  nchurn_b();
}
/* clang-format off */
CHAIN(na7, body_node) CHAIN(na6, na7) CHAIN(na5, na6) CHAIN(na4, na5)
CHAIN(na3, na4) CHAIN(na2, na3) CHAIN(na1, na2) CHAIN(na0, na1)
CHAIN(nb7, body_node) CHAIN(nb6, nb7) CHAIN(nb5, nb6) CHAIN(nb4, nb5)
CHAIN(nb3, nb4) CHAIN(nb2, nb3) CHAIN(nb1, nb2) CHAIN(nb0, nb1)
    /* clang-format on */
    __attribute__((noinline)) void body_ndeep(void) {
  na0();
  nb0();
}

typedef void (*body_t)(void);

__attribute__((noinline)) static double run_at_depth(int depth, body_t body,
                                                     int records_per_call) {
  if (depth > 0)
    return run_at_depth(depth - 1, body, records_per_call);
  unsigned long long t0 = now_ns();
  for (int i = 0; i < REPS; i++)
    body();
  unsigned long long t1 = now_ns();
  return (double)(t1 - t0) / ((double)REPS * records_per_call);
}

int main(void) {
  /* tool frames: the connect machinery + harness bodies. churn_a/churn_b are
   * deliberately NOT tools — they are the app-level frames that churn. */
  ctx_register_tool_fn((void *)ctx_connect);
  ctx_register_tool_fn((void *)body_connect);
  ctx_register_tool_fn((void *)ctx_full_walk);
  ctx_register_tool_fn((void *)ctx_connect_node);
  ctx_register_tool_fn((void *)body_node);

  int depths[] = {8, 32, 128};
  printf("%-30s %10s %10s %10s\n", "ns/record", "depth 8", "depth 32",
         "depth 128");
  struct {
    const char *name;
    body_t body;
    int per_call;
    unsigned reinit; /* resync period of the delta variant; 0 = no init */
  } rows[] = {
      {"glibc backtrace (full copy)", body_backtrace, 1, 0},
      {"full _Unwind walk", body_fullwalk, 1, 0},
      {"delta, steady, no full stack", body_connect, 1, 1u << 30},
      {"delta, steady, N=256", body_connect, 1, 256},
      {"delta, steady, N=32", body_connect, 1, 32},
      {"delta, 2-frame churn, N=32", body_churn, 2, 32},
      {"delta, 8-frame churn, N=32", body_deep, 2, 32},
      {"tree, steady", body_node, 1, 1u << 30},
      {"tree, 2-frame churn", body_nchurn, 2, 1u << 30},
      {"tree, 8-frame churn", body_ndeep, 2, 1u << 30},
  };
  for (unsigned r = 0; r < sizeof rows / sizeof rows[0]; r++) {
    printf("%-30s", rows[r].name);
    for (unsigned di = 0; di < 3; di++) {
      if (rows[r].reinit)
        ctx_thread_init(rows[r].reinit);
      double ns = run_at_depth(depths[di], rows[r].body, rows[r].per_call);
      printf(" %9.0f ", ns);
    }
    printf("\n");
  }
  const ctx_stats_t *st = ctx_stats();
  printf("\n[connect stats, last run] records=%lu unwind_steps/record=%.2f "
         "popped/record=%.3f entered/record=%.3f\n",
         st->records, (double)st->unwind_steps / st->records,
         (double)st->popped_total / st->records,
         (double)st->entered_total / st->records);
  printf("[tree] nodes=%lu definitions written=%lu children looked at per "
         "lookup=%.2f\n",
         ctx_node_count(), defs_written, ctx_lookup_steps());
  return 0;
}
