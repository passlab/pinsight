/*
 * Test of the thread registry (src/pinsight_thread.c) on its own: this
 * program is linked with that one file only, no LTTng and no domain.
 *
 * Built and run by thread_registry_test.sh.
 */
#define _GNU_SOURCE
#include "pinsight.h"
#include "pinsight_thread.h"
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* Under the thread sanitizer a call in the last round of exit functions
 * crashes in the sanitizer, which has dropped its own per-thread state by
 * then. That one check is left out there. */
#if defined(__SANITIZE_THREAD__)
#define UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define UNDER_TSAN 1
#endif
#endif
#ifndef UNDER_TSAN
#define UNDER_TSAN 0
#endif

/* The address-space check is meaningless under a sanitizer, which keeps
 * memory of its own for every thread. */
#if UNDER_TSAN || defined(__SANITIZE_ADDRESS__)
#define UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define UNDER_SANITIZER 1
#endif
#endif
#ifndef UNDER_SANITIZER
#define UNDER_SANITIZER 0
#endif

static int checks, fails;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      fails++;                                                                 \
      printf("  FAIL line %d: ", __LINE__);                                    \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while (0)
#define COUNT(counter) __atomic_add_fetch(&(counter), 1, __ATOMIC_RELAXED)

#define NUM_WORKERS 6
#define TEST_DOMAIN 2 /* any domain index */

static int my_tid(void) { return (int)syscall(SYS_gettid); }

static pthread_barrier_t barrier;
static sem_t hold;
static pinsight_thread_t *worker_thread[NUM_WORKERS];
static int worker_tid[NUM_WORKERS];
static int worker_errors;

/* ---- the exit hook of TEST_DOMAIN ----
 * The domain owns its data: it allocated it and frees it here. It leaves the
 * pointer set, so that the test sees the registry clear it after the hook.
 * A leak (the registry no longer freeing, the hook not called) is reported
 * by the address sanitizer build. */
static int hook_calls, hook_saw_data, hook_on_wrong_thread;
static void exit_hook(pinsight_thread_t *t) {
  COUNT(hook_calls);
  if (t->domain[TEST_DOMAIN].data != NULL &&
      strcmp(t->domain[TEST_DOMAIN].data, "state") == 0)
    COUNT(hook_saw_data);
  if (t != pinsight_thread_self())
    COUNT(hook_on_wrong_thread);
  free(t->domain[TEST_DOMAIN].data);
}

/* ---- stands for another library's exit function on the same thread (an
 * OpenMP runtime reporting the end of a thread). It is called in rounds 1
 * to 4. In round 1 the thread must still be whole. In round 4, after the
 * registry has done its exit work, a call into PInsight must give the
 * thread an object that carries its own thread id and an empty stack. ---- */
static pthread_key_t other_key;
static int other_found_thread_whole, late_call_ok;
static void other_library_exit(void *arg) {
  long round = (long)arg;
  int last_round = UNDER_TSAN ? 3 : 4;
  pinsight_thread_t *t = pinsight_thread_self();
  if (round == 1 && pinsight_thread_state(t) == PINSIGHT_THREAD_LIVE &&
      t->tid == my_tid() && t->domain[TEST_DOMAIN].data != NULL &&
      t->stack_top == 3)
    COUNT(other_found_thread_whole);
  if (round == 4 && t->tid == my_tid() &&
      pinsight_thread_state(t) == PINSIGHT_THREAD_LIVE && t->stack_top == -1 &&
      t->bound == 0)
    COUNT(late_call_ok);
  if (round < last_round)
    pthread_setspecific(other_key, (void *)(round + 1));
}

/* Registers, binds, uses the domain slot and both arrays, then stays alive
 * until the main thread has looked at it. */
static void *worker(void *arg) {
  long k = (long)arg;
  pthread_barrier_wait(&barrier); /* all workers register at once */
  pinsight_thread_t *t = pinsight_thread_self();
  worker_thread[k] = t;
  worker_tid[k] = my_tid();
  if (t != pinsight_thread_self())
    COUNT(worker_errors);
  if (pinsight_thread_bind(t, TEST_DOMAIN, 100 + k) != 1)
    COUNT(worker_errors);
  if (pinsight_thread_bind(t, TEST_DOMAIN, 999) != 0) /* no effect */
    COUNT(worker_errors);
  t->domain[TEST_DOMAIN].data = strdup("state");
  t->stack_top = 3;
  t->lexgion_stack[3].record_id = 7;
  t->num_lexgions = 300;
  t->lexgions[299].codeptr_ra = (void *)0x1234;
  t->lexgions[5].name = "x";
  pthread_setspecific(other_key, (void *)1L);
  pthread_barrier_wait(&barrier); /* all workers are registered */
  sem_wait(&hold);
  return NULL;
}

static void count_live(pinsight_thread_t *t, void *arg) {
  (void)t;
  (*(int *)arg)++;
}
static int live_threads(void) {
  int live = 0;
  pinsight_thread_foreach(count_live, &live);
  return live;
}

/* Registers as an application thread and reports its object. */
static void *register_and_exit(void *arg) {
  pinsight_thread_t *t = pinsight_thread_self();
  *(pinsight_thread_t **)arg = t;
  return (void *)(long)(t->tid == my_tid() &&
                        pinsight_thread_state(t) == PINSIGHT_THREAD_LIVE);
}

/* Registers and stays alive until `hold` is posted. */
static void *register_and_hold(void *arg) {
  *(pinsight_thread_t **)arg = pinsight_thread_self();
  pthread_barrier_wait(&barrier);
  sem_wait(&hold);
  return NULL;
}

static long run_thread(void *(*fn)(void *), void *arg) {
  pthread_t th;
  void *ret;
  pthread_create(&th, NULL, fn, arg);
  pthread_join(th, &ret);
  return (long)ret;
}

static void test_main_thread(pinsight_thread_t **main_thread) {
  CHECK(live_threads() == 0, "live threads before any registration");
  pinsight_thread_t *m = pinsight_thread_self();
  *main_thread = m;
  CHECK(m->tid == getpid() && m->is_main &&
            pinsight_thread_state(m) == PINSIGHT_THREAD_LIVE &&
            m->role == PINSIGHT_THREAD_APPLICATION,
        "main thread identity: tid %d, pid %d", m->tid, (int)getpid());
  CHECK(m->stack_top == -1 && m->recent_lexgion == -1 && m->num_lexgions == 0 &&
            m->bound == 0 && m->domain[3].local_id == -1 &&
            m->domain[3].data == NULL,
        "main thread initial fields");
  CHECK(pinsight_thread_register(PINSIGHT_THREAD_APPLICATION) == m &&
            pinsight_thread_self() == m,
        "second registration returns the same object");
  CHECK(((uintptr_t)m & (uintptr_t)(sysconf(_SC_PAGESIZE) - 1)) == 0,
        "object starts on a page boundary");
  CHECK(live_threads() == 1, "live threads: %d", live_threads());
}

/* Many threads register at the same moment while no exited object exists,
 * so every one maps a new object and puts it on the list. None may be lost
 * from the list. Must run before any thread has exited. */
#define NEW_THREADS 64
static pinsight_thread_t *new_thread[NEW_THREADS];
static pthread_barrier_t new_start;
static void *new_register(void *arg) {
  long k = (long)arg;
  pthread_barrier_wait(&new_start); /* all at once */
  new_thread[k] = pinsight_thread_self();
  pthread_barrier_wait(&barrier); /* all are registered */
  sem_wait(&hold);
  return NULL;
}
static void test_many_new_at_once(void) {
  pthread_t th[NEW_THREADS];
  pthread_barrier_init(&new_start, NULL, NEW_THREADS);
  pthread_barrier_init(&barrier, NULL, NEW_THREADS + 1);
  for (long k = 0; k < NEW_THREADS; k++)
    pthread_create(&th[k], NULL, new_register, (void *)k);
  pthread_barrier_wait(&barrier);
  int shared = 0;
  for (int k = 0; k < NEW_THREADS; k++)
    for (int j = 0; j < k; j++)
      if (new_thread[j] == new_thread[k])
        shared++;
  CHECK(shared == 0, "%d new threads at once: %d objects shared", NEW_THREADS,
        shared);
  CHECK(live_threads() == NEW_THREADS + 1,
        "%d threads alive, all with a new object: %d on the list",
        NEW_THREADS + 1, live_threads());
  for (int k = 0; k < NEW_THREADS; k++)
    sem_post(&hold);
  for (int k = 0; k < NEW_THREADS; k++)
    pthread_join(th[k], NULL);
  pthread_barrier_destroy(&new_start);
  pthread_barrier_destroy(&barrier);
  CHECK(live_threads() == 1, "live threads after they exited: %d",
        live_threads());
}

static void test_workers(void) {
  pthread_t th[NUM_WORKERS];
  pthread_barrier_init(&barrier, NULL, NUM_WORKERS + 1);
  for (long k = 0; k < NUM_WORKERS; k++)
    pthread_create(&th[k], NULL, worker, (void *)k);
  pthread_barrier_wait(&barrier);
  pthread_barrier_wait(&barrier);

  /* while they are alive */
  for (int k = 0; k < NUM_WORKERS; k++) {
    pinsight_thread_t *t = worker_thread[k];
    int shared = 0;
    for (int j = 0; j < k; j++)
      if (worker_thread[j] == t)
        shared++;
    CHECK(shared == 0, "worker %d has an object of its own", k);
    CHECK(t->tid == worker_tid[k] && !t->is_main &&
              pinsight_thread_state(t) == PINSIGHT_THREAD_LIVE,
          "worker %d identity: tid %d, expected %d", k, t->tid, worker_tid[k]);
    CHECK(pinsight_thread_is_bound(t, TEST_DOMAIN) &&
              !pinsight_thread_is_bound(t, 1) &&
              t->domain[TEST_DOMAIN].local_id == 100 + k,
          "worker %d binding", k);
  }
  CHECK(worker_errors == 0, "errors seen by the workers: %d", worker_errors);
  CHECK(live_threads() == NUM_WORKERS + 1, "live threads %d", live_threads());

  for (int k = 0; k < NUM_WORKERS; k++)
    sem_post(&hold);
  for (int k = 0; k < NUM_WORKERS; k++)
    pthread_join(th[k], NULL);
  pthread_barrier_destroy(&barrier);

  /* after they have exited */
  CHECK(hook_calls == NUM_WORKERS && hook_saw_data == NUM_WORKERS &&
            hook_on_wrong_thread == 0,
        "exit hook: %d calls, %d with the data, %d on a wrong thread",
        hook_calls, hook_saw_data, hook_on_wrong_thread);
  CHECK(other_found_thread_whole == NUM_WORKERS,
        "another library's exit function found the thread whole: %d of %d",
        other_found_thread_whole, NUM_WORKERS);
  if (!UNDER_TSAN)
    CHECK(late_call_ok == NUM_WORKERS,
          "a call after the exit work got an object with the thread's own "
          "id: %d of %d",
          late_call_ok, NUM_WORKERS);
  for (int k = 0; k < NUM_WORKERS; k++) {
    pinsight_thread_t *t = worker_thread[k];
    CHECK(pinsight_thread_state(t) == PINSIGHT_THREAD_EXITED &&
              t->domain[TEST_DOMAIN].data == NULL && t->stack_top == -1,
          "worker %d is marked exited", k);
    CHECK(t->lexgions[299].codeptr_ra == NULL && t->lexgions[5].name == NULL &&
              t->lexgion_stack[3].record_id == 0,
          "worker %d arrays are empty", k);
  }
  CHECK(live_threads() == 1, "live threads after the workers exited: %d",
        live_threads());
}

/* One of PInsight's own threads. */
static void *utility(void *arg) {
  pinsight_thread_t *t = pinsight_thread_register(PINSIGHT_THREAD_UTILITY);
  *(pinsight_thread_t **)arg = t;
  return (void *)(long)(t->role == PINSIGHT_THREAD_UTILITY &&
                        t->tid == my_tid() && !t->is_main &&
                        pinsight_thread_self() == t);
}
static void test_utility_thread(void) {
  pinsight_thread_t *t;
  CHECK(run_thread(utility, &t) == 1, "a thread of PInsight's own");
}

/* An exited thread's object is taken over by a thread that registers later,
 * and is clean. The workers have left NUM_WORKERS such objects. */
static void test_objects_are_taken_over(void) {
  pinsight_thread_t *seen[20];
  int distinct = 0, clean = 0, ok = 0;
  for (int i = 0; i < 20; i++) {
    pinsight_thread_t *t;
    ok += (int)run_thread(register_and_exit, &t);
    int k = 0;
    while (k < distinct && seen[k] != t)
      k++;
    if (k == distinct)
      seen[distinct++] = t;
    /* the thread has exited; its object must be as a new thread needs it */
    if (pinsight_thread_state(t) == PINSIGHT_THREAD_EXITED &&
        t->stack_top == -1 && t->domain[TEST_DOMAIN].data == NULL &&
        !t->is_main)
      clean++;
  }
  CHECK(ok == 20, "threads that found their own id in their object: %d of 20",
        ok);
  /* each takes the object the one before it has just left */
  CHECK(distinct <= 2, "20 threads in a row used %d different objects",
        distinct);
  CHECK(clean == 20, "objects left clean at exit: %d of 20", clean);

#if !UNDER_SANITIZER
  /* 2000 threads, one after the other, need no new object: the address
   * space must not grow (2000 objects would be 100 MB) */
  long pages = 0, pages_after = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  if (f == NULL || fscanf(f, "%ld", &pages) != 1)
    pages = -1;
  if (f != NULL)
    fclose(f);
  pinsight_thread_t *t;
  for (int i = 0; i < 2000; i++)
    run_thread(register_and_exit, &t);
  f = fopen("/proc/self/statm", "r");
  if (f == NULL || fscanf(f, "%ld", &pages_after) != 1)
    pages_after = -1;
  if (f != NULL)
    fclose(f);
  long grown_kb = (pages_after - pages) * (sysconf(_SC_PAGESIZE) / 1024);
  CHECK(pages > 0 && pages_after > 0 && grown_kb < 20 * 1024,
        "2000 threads in a row grew the address space by %ld KB", grown_kb);
#endif
}

/* Many threads register at the same moment, several times over. While they
 * are alive, no two may hold the same object (one exited object taken by
 * two threads), each must find its own id, and the list must show all of
 * them (no object lost when two are added at once). */
#define STRESS_THREADS 32
#define STRESS_WAVES 8
static pinsight_thread_t *stress_thread[STRESS_THREADS];
static int stress_live[STRESS_THREADS];
static pthread_barrier_t stress_start, stress_registered;
static void *stress_register(void *arg) {
  int k = (int)(long)arg;
  pthread_barrier_wait(&stress_start); /* all at once */
  pinsight_thread_t *t = pinsight_thread_self();
  stress_thread[k] = t;
  if (t->tid != my_tid() || pinsight_thread_state(t) != PINSIGHT_THREAD_LIVE ||
      t->stack_top != -1 || t->bound != 0)
    COUNT(worker_errors);
  t->stack_top = k; /* a second owner would overwrite this */
  pthread_barrier_wait(&stress_registered);
  stress_live[k] = live_threads(); /* all are alive here */
  if (t->stack_top != k)
    COUNT(worker_errors);
  return NULL;
}
static void test_many_at_once(void) {
  int shared = 0, wrong_live = 0;
  for (int w = 0; w < STRESS_WAVES; w++) {
    pthread_t th[STRESS_THREADS];
    pthread_barrier_init(&stress_start, NULL, STRESS_THREADS);
    pthread_barrier_init(&stress_registered, NULL, STRESS_THREADS);
    for (long k = 0; k < STRESS_THREADS; k++)
      pthread_create(&th[k], NULL, stress_register, (void *)k);
    for (int k = 0; k < STRESS_THREADS; k++)
      pthread_join(th[k], NULL);
    pthread_barrier_destroy(&stress_start);
    pthread_barrier_destroy(&stress_registered);
    for (int k = 0; k < STRESS_THREADS; k++) {
      for (int j = 0; j < k; j++)
        if (stress_thread[j] == stress_thread[k])
          shared++;
      /* the main thread and the 32 of this wave; threads of the wave that
       * have already returned are no longer counted */
      if (stress_live[k] < 2 || stress_live[k] > STRESS_THREADS + 1)
        wrong_live++;
    }
  }
  CHECK(shared == 0, "%d waves of %d threads at once: %d objects shared",
        STRESS_WAVES, STRESS_THREADS, shared);
  CHECK(wrong_live == 0, "threads that saw a wrong number of live threads: %d",
        wrong_live);
  CHECK(worker_errors == 0, "errors seen by the threads: %d", worker_errors);
  CHECK(live_threads() == 1, "live threads after the waves: %d",
        live_threads());
}

/* All threads alive at once must all be on the list. */
static void test_list_is_complete(void) {
  enum { N = 48 };
  pthread_t th[N];
  pinsight_thread_t *obj[N];
  pthread_barrier_init(&barrier, NULL, 2);
  for (int k = 0; k < N; k++) {
    pthread_create(&th[k], NULL, register_and_hold, &obj[k]);
    pthread_barrier_wait(&barrier);
  }
  CHECK(live_threads() == N + 1, "%d threads alive: %d on the list", N + 1,
        live_threads());
  for (int k = 0; k < N; k++)
    sem_post(&hold);
  for (int k = 0; k < N; k++)
    pthread_join(th[k], NULL);
  pthread_barrier_destroy(&barrier);
}

/* ---- reading another thread's bindings while it binds ----
 *
 * What the thread_info replay at session start does: the control thread walks
 * the list and, for each domain a live thread is bound to, reads that
 * domain's local_id, while the owner may be binding at the same moment. A
 * reader that sees the bit must see the local_id written before it (release
 * store in pinsight_thread_bind, acquire load in pinsight_thread_is_bound).
 * The thread sanitizer reports a race on local_id if that pairing is
 * missing; on x86 the wrong value itself is unlikely to show. */
#define BINDERS 8
static pinsight_thread_t *binder_thread[BINDERS];
static pthread_barrier_t bind_start;
static sem_t bind_hold;

static long expected_local_id(int tid, int d) { return (long)tid * 64 + d; }

static void *binder(void *arg) {
  long k = (long)arg;
  pinsight_thread_t *t = pinsight_thread_self();
  binder_thread[k] = t;
  pthread_barrier_wait(&bind_start); /* the reader knows all objects */
  for (int d = 0; d < MAX_NUM_DOMAINS; d++) {
    pinsight_thread_bind(t, d, expected_local_id(t->tid, d));
    usleep(200); /* let the reader see a thread bound to only some domains */
  }
  sem_wait(&bind_hold); /* stay alive until the reader is done */
  return NULL;
}

struct bind_scan {
  int bound, unbound; /* (binder, domain) pairs seen bound / not yet bound */
  int wrong;          /* bound, but local_id not the one written before it */
};

static void scan_bindings(pinsight_thread_t *t, void *arg) {
  struct bind_scan *s = arg;
  int is_binder = 0;
  for (int k = 0; k < BINDERS; k++)
    is_binder |= (t == binder_thread[k]);
  if (!is_binder)
    return;
  for (int d = 0; d < MAX_NUM_DOMAINS; d++) {
    if (!pinsight_thread_is_bound(t, d)) {
      s->unbound++;
    } else {
      s->bound++;
      if (t->domain[d].local_id != expected_local_id(t->tid, d))
        s->wrong++;
    }
  }
}

static void test_bind_seen_from_another_thread(void) {
  pthread_t th[BINDERS];
  pthread_barrier_init(&bind_start, NULL, BINDERS + 1);
  sem_init(&bind_hold, 0, 0);
  for (long k = 0; k < BINDERS; k++)
    pthread_create(&th[k], NULL, binder, (void *)k);
  pthread_barrier_wait(&bind_start);

  /* Scan until every binder is bound to every domain. */
  int scans = 0, partial_scans = 0, wrong = 0;
  for (;;) {
    struct bind_scan s = {0, 0, 0};
    pinsight_thread_foreach(scan_bindings, &s);
    scans++;
    wrong += s.wrong;
    if (s.bound > 0 && s.unbound > 0)
      partial_scans++;
    if (s.unbound == 0 && s.bound == BINDERS * MAX_NUM_DOMAINS)
      break;
  }
  CHECK(wrong == 0, "bound but local_id not yet visible: %d times", wrong);
  /* Without overlap the test would prove nothing. */
  CHECK(partial_scans > 0,
        "the reader never saw a binding under way (%d scans)", scans);

  for (int k = 0; k < BINDERS; k++)
    sem_post(&bind_hold);
  for (int k = 0; k < BINDERS; k++)
    pthread_join(th[k], NULL);
  sem_destroy(&bind_hold);
  pthread_barrier_destroy(&bind_start);
}

/* The child of a fork has only the thread that called fork, with a new
 * thread id. */
static void test_fork(pinsight_thread_t *main_thread) {
  pthread_t other;
  pinsight_thread_t *other_thread;
  pthread_barrier_init(&barrier, NULL, 2);
  pthread_create(&other, NULL, register_and_hold, &other_thread);
  pthread_barrier_wait(&barrier);
  int parent_tid = main_thread->tid;
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    int bad = 0;
    pinsight_thread_t *me = pinsight_thread_self();
    if (me != main_thread || me->tid != getpid() || me->tid == parent_tid ||
        !me->is_main || pinsight_thread_state(me) != PINSIGHT_THREAD_LIVE)
      bad |= 1; /* the caller kept its object and has its new id */
    if (pinsight_thread_state(other_thread) != PINSIGHT_THREAD_EXITED)
      bad |= 2; /* the other thread is gone */
    if (live_threads() != 1)
      bad |= 4;
    pinsight_thread_t *t;
    if (run_thread(register_and_exit, &t) != 1)
      bad |= 8; /* a new thread can register in the child */
    _exit(bad);
  }
  int status;
  waitpid(pid, &status, 0);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork child reported %d",
        WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  CHECK(main_thread->tid == parent_tid && live_threads() == 2,
        "the parent is unchanged by the fork");
  sem_post(&hold);
  pthread_join(other, NULL);
  pthread_barrier_destroy(&barrier);
}

int main(void) {
  pinsight_thread_t *main_thread;
  sem_init(&hold, 0, 0);
  pthread_key_create(&other_key, other_library_exit);
  pinsight_thread_set_exit_hook(TEST_DOMAIN, exit_hook);

  test_main_thread(&main_thread);
  test_many_new_at_once();
  test_workers();
  test_utility_thread();
  test_objects_are_taken_over();
  test_many_at_once();
  test_list_is_complete();
  test_bind_seen_from_another_thread();
  test_fork(main_thread);

  printf("%d checks, %d failed\n", checks, fails);
  return fails != 0;
}
