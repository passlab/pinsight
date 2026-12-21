/* Programs for the test of the calling context (calling_context_test.sh).
 * Each asks the library for the calling context at many places and prints,
 * per place, one line
 *     R <thread> <id> <depth> <ip> <ip> ...
 * with the id the library gave and the stack a walk of the whole stack saw
 * in the same call (outermost frame first; pinsight_calling_context_test).
 * The test builds the path of each id from the cct_node records of the
 * trace and compares it with the line.
 *
 *   cc_paths basic              deepen and regrow, recursion, two functions
 *                               in the same stack slot, the same chain of
 *                               calls from three places, a random call tree
 *                               called from two places
 *   cc_paths threads N          N threads at once, each a random tree, then
 *                               N more, one after the other
 *   cc_paths deep D             recursion D deep, records at the bottom
 *   cc_paths signal             records in a signal handler on its own
 *                               stack, and before and after it
 *   cc_paths sigstub            records in a signal handler on the thread's
 *                               own stack that returns through a stub
 *                               without CFI (as musl's)
 *   cc_paths run S              the random tree again and again for S
 *                               seconds, a record line for every record
 *   cc_paths frames             frames of each shape the unwinder knows: a
 *                               stack realigned two ways, alloca, in the
 *                               middle of a path (build it with -O0 and with
 *                               clang as well)
 *   cc_paths unload A B         calls through library A, unloads it, loads B
 *                               (cc_unload.S) and calls through it
 *   cc_paths repeat             the same places again and again: what a record
 *                               without a walk has to get right (with
 *                               PINSIGHT_CALLING_CONTEXT_TEST_AT the library's
 *                               test entry takes its caller's frame as known)
 *   cc_paths bench              ns per call, three patterns, three depths
 */
#define _GNU_SOURCE
#include <alloca.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

uint32_t pinsight_calling_context_test(uint64_t *ips, int max, int *depth);

#define MAX_IPS 512
static volatile int sink;
static int quiet; /* bench: no line per record */

__attribute__((noinline)) void rec(void) {
  if (quiet) {
    sink += (int)pinsight_calling_context_test(NULL, 0, NULL);
    return;
  }
  uint64_t ips[MAX_IPS];
  int depth = 0;
  uint32_t id = pinsight_calling_context_test(ips, MAX_IPS, &depth);
  char line[32 + 20 * MAX_IPS];
  int n = snprintf(line, sizeof line, "R %ld %u %d", syscall(SYS_gettid), id,
                   depth);
  int have = depth < MAX_IPS ? depth : MAX_IPS;
  for (int k = 0; k < have; k++)
    n += snprintf(line + n, sizeof line - (size_t)n, " %lx",
                  (unsigned long)ips[k]);
  line[n++] = '\n';
  fwrite(line, 1, (size_t)n,
         stdout); /* one call: lines of threads stay whole */
}

/* ---- deepen and regrow ---- */
__attribute__((noinline)) void leaf_a(int x) {
  sink += x;
  rec();
}
__attribute__((noinline)) void leaf_b(int x) {
  sink -= x;
  rec();
}
__attribute__((noinline)) void mid(int d) {
  if (d > 0)
    mid(d - 1);
  else {
    leaf_a(1);
    leaf_b(2);
  }
  sink++;
}

/* ---- recursion: the same address at many depths ---- */
__attribute__((noinline)) void recur(int d) {
  if (d == 3 || d == 7 || d == 11)
    rec();
  if (d > 0)
    recur(d - 1);
  sink++;
}

/* ---- two functions with the same frame size, one after the other ---- */
__attribute__((noinline)) void twin_f(void) {
  volatile long pad[4] = {0};
  sink += (int)pad[0];
  rec();
}
__attribute__((noinline)) void twin_g(void) {
  volatile long pad[4] = {0};
  sink -= (int)pad[0];
  rec();
}
__attribute__((noinline)) void twin_caller(void) {
  twin_f();
  twin_g();
}

/* ---- the same chain of calls from three places of one function: the
 * frames of the second chain lie where those of the first lay, with the
 * same return addresses; what differs is the caller's place ---- */
__attribute__((noinline)) void sc3(void) {
  rec();
  sink++;
}
__attribute__((noinline)) void sc2(void) {
  sc3();
  sink++;
}
__attribute__((noinline)) void sc1(void) {
  sc2();
  sink++;
}
__attribute__((noinline)) void sc0(void) {
  sc1();
  sink++;
}
__attribute__((noinline)) void same_chain(void) {
  sc0();
  sc0();
  sc0();
  sink++;
}

/* ---- a random call tree; alloca varies the frame sizes ---- */
static __thread unsigned rstate = 12345;
static unsigned rnd(void) {
  rstate = rstate * 1103515245u + 12345u;
  return (rstate >> 16) & 0x7fff;
}
__attribute__((noinline)) void tree(int depth, int budget) {
  char *pad = alloca(16 + (rnd() % 240));
  pad[0] = (char)depth;
  sink += pad[0];
  if (rnd() % 4 == 0)
    rec();
  if (rnd() % 3 == 0)
    rec();
  if (depth < 40 && budget > 0) {
    int kids = 1 + (int)(rnd() % 2);
    for (int i = 0; i < kids; i++)
      tree(depth + 1, budget / 2);
  }
  if (rnd() % 3 == 0)
    rec();
}

static void *thread_body(void *arg) {
  rstate = 999u + (unsigned)(uintptr_t)arg;
  tree(0, 2000);
  rec();
  return NULL;
}

/* ---- deep recursion ---- */
__attribute__((noinline)) void deep(int d) {
  if (d > 0)
    deep(d - 1);
  else {
    rec();
    rec();
  }
  sink++;
}

/* ---- a signal handler on a stack of its own ---- */
static void on_signal(int sig) {
  (void)sig;
  rec();
  leaf_a(3);
}
/* A signal-return stub without CFI, as musl's and some runtimes' are:
 * libgcc knows it by its bytes (mov $15, %rax; syscall) and unwinds through
 * the signal frame into the interrupted code. The nop: the unwinder looks
 * for the CFI of the byte before a return address. */
__asm__(".text\n"
        ".globl cc_sigstub\n"
        "  nop\n"
        "cc_sigstub:\n"
        "  mov $15, %rax\n"
        "  syscall\n");
void cc_sigstub(void);

__attribute__((noinline)) void signal_case(int d) {
  if (d > 0) {
    signal_case(d - 1);
    sink++;
    return;
  }
  rec();
  raise(SIGUSR2);
  rec();
  leaf_b(4);
  raise(SIGUSR2);
  rec();
}

/* ---- bench ---- */
static double now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}
__attribute__((noinline)) void churn_a(void) { rec(); }
__attribute__((noinline)) void churn_b(void) { rec(); }
__attribute__((noinline)) void body_steady(void) { rec(); }
__attribute__((noinline)) void body_churn(void) {
  churn_a();
  churn_b();
}
#define CHAIN(name, next)                                                      \
  __attribute__((noinline)) void name(void) {                                  \
    next();                                                                    \
    sink++;                                                                    \
  }
/* clang-format off */
CHAIN(da7, rec) CHAIN(da6, da7) CHAIN(da5, da6) CHAIN(da4, da5)
CHAIN(da3, da4) CHAIN(da2, da3) CHAIN(da1, da2) CHAIN(da0, da1)
CHAIN(db7, rec) CHAIN(db6, db7) CHAIN(db5, db6) CHAIN(db4, db5)
CHAIN(db3, db4) CHAIN(db2, db3) CHAIN(db1, db2) CHAIN(db0, db1)
    /* clang-format on */
    __attribute__((noinline)) void body_deep(void) {
  da0();
  db0();
}
#define REPS 200000
__attribute__((noinline)) static double
run_at_depth(int depth, void (*body)(void), int per_call) {
  if (depth > 0) {
    double r = run_at_depth(depth - 1, body, per_call);
    sink++;
    return r;
  }
  for (int i = 0; i < 1000; i++)
    body();
  double t0 = now_ns();
  for (int i = 0; i < REPS; i++)
    body();
  return (now_ns() - t0) / ((double)REPS * per_call);
}

/* ---- the same place again ---- */
/* A loop whose body is one call must stay one call site: a compiler that
 * unrolls it makes two sites that take turns, and then no call is "from the
 * same place as the last". */
#ifdef __clang__
#define ONE_CALL_SITE _Pragma("clang loop unroll(disable)")
#else
#define ONE_CALL_SITE _Pragma("GCC unroll 1")
#endif
__attribute__((noinline)) void rp_leaf(void) {
  rec();
  sink++;
}
__attribute__((noinline)) void rp_twice(void) { /* two places, one frame */
  rec();
  rec();
  sink++;
}
__attribute__((noinline)) void rp_loop(int n) { /* the callee entered again */
  ONE_CALL_SITE
  for (int i = 0; i < n; i++)
    rp_leaf();
  sink++;
}
__attribute__((noinline)) void rp_other(int n) { /* the same shape, another
                                                    function */
  ONE_CALL_SITE
  for (int i = 0; i < n; i++)
    rp_leaf();
  sink--;
}
__attribute__((noinline)) void rp_alt(void) { /* three places of one caller */
  rp_leaf();
  rp_twice();
  rp_leaf();
  sink++;
}
__attribute__((noinline)) void rp_pad(int k) { /* a frame of another size */
  volatile char *pad = alloca((size_t)(16 * k));
  pad[0] = 0;
  rp_leaf();
  sink += pad[0];
}

/* ---- frames of each shape the unwinder has a rule for (case C10), in the
 * middle of a path: a stack realigned with rbp as frame pointer, and one
 * realigned through another register, whose cfa gcc gives as the word at
 * rbp - 8 (an aligned local and an array of variable size) ---- */
__attribute__((noinline)) void al_plain(int d) {
  volatile char buf[64] __attribute__((aligned(64)));
  buf[0] = (char)d;
  mid(d);
  rec();
  sink += buf[0];
}
__attribute__((noinline)) void al_vla(int n) {
  volatile char buf[64] __attribute__((aligned(64)));
  volatile char v[n];
  buf[0] = 1;
  v[0] = 2;
  al_plain(n % 3);
  rec();
  sink += buf[0] + v[0];
}

/* ---- a library unloaded and another one loaded at its addresses (case
 * C11, cc_unload.S; build with -fno-omit-frame-pointer): other_ra is a
 * return address in other_place(), which library B leaves where library A's
 * rule looks for its return address ---- */
static void *other_ra;
__attribute__((noinline)) void grab_ra(void) {
  other_ra = __builtin_return_address(0);
}
__attribute__((noinline)) void other_place(void) {
  grab_ra();
  sink++;
}
typedef void (*unload_fn_t)(void (*)(void), void *);
__attribute__((noinline)) void through_lib(unload_fn_t f) {
  f(rec, other_ra);
  sink++;
}
static unload_fn_t load_unload_fn(const char *path, void **handle) {
  *handle = dlopen(path, RTLD_NOW);
  if (*handle == NULL) {
    fprintf(stderr, "%s\n", dlerror());
    return NULL;
  }
  return (unload_fn_t)dlsym(*handle, "cc_unload_f");
}

int main(int argc, char **argv) {
  const char *what = argc > 1 ? argv[1] : "basic";
  int n = argc > 2 ? atoi(argv[2]) : 0;
  if (!strcmp(what, "basic")) {
    for (int i = 0; i < 50; i++)
      mid(10 + (i % 5));
    for (int i = 0; i < 30; i++)
      recur(12);
    twin_caller();
    for (int i = 0; i < 10; i++)
      same_chain();
    rstate = 42;
    tree(0, 4000);
    rstate = 42;
    tree(0, 4000); /* the same tree from another place in main */
  } else if (!strcmp(what, "frames")) {
    for (int i = 0; i < 20; i++) {
      al_vla(8 + i % 5);
      al_plain(i % 4);
      rp_pad(i % 4 + 1);
    }
    twin_caller();
    same_chain();
  } else if (!strcmp(what, "unload") && argc > 3) {
    other_place();
    void *h;
    unload_fn_t fa = load_unload_fn(argv[2], &h);
    if (fa == NULL)
      return 1;
    for (int i = 0; i < 3; i++)
      through_lib(fa);
    dlclose(h);
    unload_fn_t fb = load_unload_fn(argv[3], &h);
    if (fb == NULL)
      return 1;
    fprintf(stderr, "SAME_ADDRESS %d\n", fa == fb);
    for (int i = 0; i < 3; i++)
      through_lib(fb);
    dlclose(h);
  } else if (!strcmp(what, "repeat")) {
    for (int i = 0; i < 200; i++) {
      rp_loop(5);
      rp_other(5);
      rp_loop(2);
      rp_alt();
      rp_pad(i % 4 + 1);
      twin_caller();
      same_chain();
      if (i % 20 == 0)
        recur(12);
    }
  } else if (!strcmp(what, "threads")) {
    pthread_t th[64];
    if (n > 64)
      n = 64;
    for (int i = 0; i < n; i++)
      pthread_create(&th[i], NULL, thread_body, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < n; i++)
      pthread_join(th[i], NULL);
    for (int i = 0; i < n; i++) { /* one at a time: each ends before the next */
      pthread_create(&th[0], NULL, thread_body, (void *)(uintptr_t)(100 + i));
      pthread_join(th[0], NULL);
    }
    rec();
  } else if (!strcmp(what, "deep")) {
    deep(n);
    deep(20);
    deep(n);
  } else if (!strcmp(what, "signal")) {
    stack_t ss;
    ss.ss_sp = malloc(1 << 16);
    ss.ss_size = 1 << 16;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_ONSTACK;
    sigaction(SIGUSR2, &sa, NULL);
    for (int i = 0; i < 20; i++)
      signal_case(5);
  } else if (!strcmp(what, "sigstub")) {
    /* the handler on the thread's own stack, returning through the stub */
    struct {
      void (*handler)(int);
      unsigned long flags;
      void (*restorer)(void);
      unsigned long mask;
    } ka = {on_signal, 0x04000000UL /* SA_RESTORER */, cc_sigstub, 0};
    if (syscall(SYS_rt_sigaction, SIGUSR2, &ka, NULL, 8) != 0)
      return 1;
    for (int i = 0; i < 20; i++)
      signal_case(5);
  } else if (!strcmp(what, "run")) {
    double end = now_ns() + (argc > 2 ? atof(argv[2]) : 3.0) * 1e9;
    unsigned seed = 1;
    while (now_ns() < end) {
      rstate = seed++ % 7; /* seven trees, again and again */
      tree(0, 500);
      struct timespec ts = {0, 20000000};
      nanosleep(&ts, NULL);
    }
  } else if (!strcmp(what, "bench")) {
    quiet = 1;
    int depths[] = {8, 32, 128};
    struct {
      const char *name;
      void (*body)(void);
      int per_call;
    } rows[] = {{"steady", body_steady, 1},
                {"2 frames change", body_churn, 2},
                {"8 frames change", body_deep, 2}};
    for (unsigned r = 0; r < 3; r++) {
      printf("%-18s", rows[r].name);
      for (unsigned d = 0; d < 3; d++)
        printf(" %8.0f",
               run_at_depth(depths[d], rows[r].body, rows[r].per_call));
      printf("\n");
    }
  }
  fflush(stdout);
  return 0;
}
