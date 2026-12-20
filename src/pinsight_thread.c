/**
 * pinsight_thread.c
 *
 * The thread registry. See pinsight_thread.h for what it keeps and how the
 * objects live.
 *
 * There is no lock. Threads compete in two places, and both are done with
 * compare-and-swap:
 *   - putting a new object at the head of the list of all objects;
 *   - taking over the object of a thread that has exited (its state goes
 *     from EXITED to SETUP; only one thread can make that change).
 * After that a thread has its object to itself.
 *
 * Objects are only ever added to the list, never taken off it and never
 * unmapped, so a walk over the list needs no protection.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "pinsight.h"
#include "pinsight_thread.h"

/* Number of times the exit function puts itself off before it does its
 * work, so that the exit functions of other libraries on the same thread
 * run first (see pinsight_thread_exit). */
#define EXIT_DEFERRED_ROUNDS 2

/* The head of the list of all objects, linked through `next`. */
static pinsight_thread_t *thread_list;

static atomic_int out_of_memory_warned;

static pthread_key_t exit_key;
static pthread_once_t registry_once = PTHREAD_ONCE_INIT;
static size_t page_bytes;  /* the system's page size */
static size_t entry_bytes; /* sizeof(pinsight_thread_t), in whole pages */

static void (*thread_exit_hook[MAX_NUM_DOMAINS])(pinsight_thread_t *t);

PINSIGHT_THREAD_TLS pinsight_thread_t *pinsight_thread = NULL;

/* The thread record is written by pinsight_thread_record.c. These two are
 * what a program gets that links the registry without that file (the
 * registry's own test, the config parser test): no record. */
__attribute__((weak)) void pinsight_thread_record(pinsight_thread_t *t,
                                                  int reason, uint64_t seq) {
  (void)t;
  (void)reason;
  (void)seq;
}
__attribute__((weak)) int pinsight_thread_record_enabled(void) { return 0; }
__attribute__((weak)) void
pinsight_calling_context_thread_exit(pinsight_thread_t *t) {
  (void)t;
}

/* How often this thread's exit function has put itself off. */
static __thread unsigned char exit_rounds;

/* The one case in which a thread cannot have an object of its own: mmap
 * failed. Such threads share this object, which is not on the list. Sharing
 * is not safe for the region stack; the object exists so that running out
 * of memory in PInsight does not by itself crash the application. */
static pinsight_thread_t out_of_memory_thread;

/* ---- objects ---- */

/* The fields a thread starts with. Leaves `next`, `generation` and the two
 * arrays alone; `state` becomes SETUP. */
static void entry_init_fields(pinsight_thread_t *t, int tid, int role,
                              int is_main) {
  size_t from = offsetof(pinsight_thread_t, tid);
  memset((char *)t + from, 0,
         offsetof(pinsight_thread_t, lexgion_stack) - from);
  t->tid = tid;
  t->role = (unsigned char)role;
  t->is_main = (unsigned char)is_main;
  t->discovered_by = PINSIGHT_THREAD_BY_FIRST_TOUCH;
  for (int d = 0; d < MAX_NUM_DOMAINS; d++)
    t->domain[d].local_id = -1;
  t->stack_top = -1;
  t->recent_lexgion = -1;
}

/* Empty the two arrays of a mapped object and give their pages back to the
 * OS. The part of the arrays that shares a page with the fields before
 * them is cleared by hand; the whole pages after it are dropped, and read
 * as zero when they are touched again. */
static void entry_clear_arrays(pinsight_thread_t *t) {
  char *begin = (char *)t->lexgion_stack;
  char *end = (char *)t + entry_bytes;
  char *first_page = (char *)(((uintptr_t)begin + page_bytes - 1) &
                              ~(uintptr_t)(page_bytes - 1));
  if (first_page > end)
    first_page = end;
  memset(begin, 0, (size_t)(first_page - begin));
  if (end > first_page)
    madvise(first_page, (size_t)(end - first_page), MADV_DONTNEED);
}

/* Take over the object of a thread that has exited, or return NULL if there
 * is none. The object comes back in state SETUP, with empty arrays. */
static pinsight_thread_t *entry_take_exited(void) {
  for (pinsight_thread_t *t = __atomic_load_n(&thread_list, __ATOMIC_ACQUIRE);
       t != NULL; t = t->next) {
    unsigned char exited = PINSIGHT_THREAD_EXITED;
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) ==
            PINSIGHT_THREAD_EXITED &&
        __atomic_compare_exchange_n(&t->state, &exited, PINSIGHT_THREAD_SETUP,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return t;
  }
  return NULL;
}

/* Put a new object at the head of the list. */
static void entry_add_to_list(pinsight_thread_t *t) {
  t->next = __atomic_load_n(&thread_list, __ATOMIC_RELAXED);
  /* on failure t->next is the head another thread has just stored */
  while (!__atomic_compare_exchange_n(&thread_list, &t->next, t, 1,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    ;
}

/* ---- thread exit ---- */

/* Called by the pthread library when a registered thread exits (the
 * function of exit_key).
 *
 * Another library's exit function on the same thread may still call into
 * PInsight: an OpenMP runtime reports the end of a thread that way. Such a
 * call must find the thread's stack and domain state as they were. The
 * order in which the pthread library calls the exit functions of different
 * libraries is not ours to choose, so this function puts itself off
 * EXIT_DEFERRED_ROUNDS times (the pthread library calls again every function
 * whose key was set again, for at least 4 rounds) and does its work after
 * that.
 *
 * The thread-local pointer is cleared, because the object can be taken over
 * by another thread from the moment it is marked EXITED. A call into
 * PInsight that arrives even later registers the thread again. If the
 * pthread library then no longer calls this function for it, that object
 * stays LIVE after its thread is gone.
 */
static void pinsight_thread_exit(void *arg) {
  pinsight_thread_t *t = arg;
  if (exit_rounds < EXIT_DEFERRED_ROUNDS) {
    exit_rounds++;
    pthread_setspecific(exit_key, t);
    return;
  }

  /* The exit record, while the domains' slots are whole. The state goes to
   * EXITING first: a manifest burst visits live threads only, so it writes
   * no record about this thread from here on (one that read the state just
   * before may still write one; see the reader's rule in the header). */
  __atomic_store_n(&t->state, PINSIGHT_THREAD_EXITING, __ATOMIC_RELEASE);
  pinsight_thread_record(t, PINSIGHT_THREAD_RECORD_EXIT, 0);

  /* A domain owns its data and frees it in its own hook; the registry only
   * clears the pointer, so that no stale pointer stays in the object. */
  for (int d = 0; d < MAX_NUM_DOMAINS; d++) {
    if (thread_exit_hook[d] != NULL && pinsight_thread_is_bound(t, d))
      thread_exit_hook[d](t);
    t->domain[d].data = NULL;
  }
  pinsight_calling_context_thread_exit(t);
  t->stack_top = -1;
  t->num_lexgions = 0;
  t->recent_lexgion = -1;
  entry_clear_arrays(t);
  pinsight_thread = NULL;
  /* Last: from here another thread can take the object over. */
  __atomic_store_n(&t->state, PINSIGHT_THREAD_EXITED, __ATOMIC_RELEASE);
}

void pinsight_thread_set_exit_hook(int domain,
                                   void (*hook)(pinsight_thread_t *t)) {
  if (domain >= 0 && domain < MAX_NUM_DOMAINS)
    thread_exit_hook[domain] = hook;
}

/* ---- fork ---- */

/* In the child only the thread that called fork exists, and it has a new
 * OS thread id: it is the main thread of the child. The objects of the
 * other threads (the child's private copies) are marked exited. */
static void fork_child(void) {
  pinsight_thread_t *me = pinsight_thread;
  for (pinsight_thread_t *t = thread_list; t != NULL; t = t->next)
    if (t != me)
      t->state = PINSIGHT_THREAD_EXITED;
  if (me != NULL && me != &out_of_memory_thread) {
    me->tid = (int)syscall(SYS_gettid);
    me->is_main = 1;
  }
}

static void registry_init(void) {
  page_bytes = (size_t)sysconf(_SC_PAGESIZE);
  entry_bytes =
      (sizeof(pinsight_thread_t) + page_bytes - 1) & ~(page_bytes - 1);
  entry_init_fields(&out_of_memory_thread, 0, PINSIGHT_THREAD_APPLICATION, 0);
  out_of_memory_thread.state = PINSIGHT_THREAD_LIVE;
  pthread_key_create(&exit_key, pinsight_thread_exit);
  pthread_atfork(NULL, NULL, fork_child);
}

/* ---- registration ---- */

pinsight_thread_t *pinsight_thread_register(int role) {
  if (pinsight_thread != NULL)
    return pinsight_thread;
  pthread_once(&registry_once, registry_init);

  int tid = (int)syscall(SYS_gettid);
  int is_main = (tid == (int)getpid());

  /* The object of an exited thread if there is one, a new one otherwise. */
  pinsight_thread_t *t = entry_take_exited();
  int is_new = (t == NULL);
  if (is_new) {
    t = mmap(NULL, entry_bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t == MAP_FAILED) {
      if (atomic_exchange(&out_of_memory_warned, 1) == 0)
        fprintf(stderr,
                "PInsight WARNING: out of memory for the data of a thread. "
                "The records of such threads may be wrong.\n");
      pinsight_thread = &out_of_memory_thread;
      return &out_of_memory_thread;
    }
  }

  entry_init_fields(t, tid, role, is_main);
  __atomic_store_n(&t->generation, t->generation + 1, __ATOMIC_RELEASE);
  pinsight_thread = t;
  /* The exit function is not called for a thread that is still running when
   * the process ends; that is the usual case for the main thread. */
  pthread_setspecific(exit_key, t);

  /* The register record is written before other threads can see the object
   * (LIVE and on the list), so that no manifest burst writes a record about
   * this thread before it. */
  pinsight_thread_record(t, PINSIGHT_THREAD_RECORD_REGISTER, 0);
  __atomic_store_n(&t->state, PINSIGHT_THREAD_LIVE, __ATOMIC_RELEASE);
  if (is_new)
    entry_add_to_list(t); /* other threads see it now */
  return t;
}

/* ---- looking at other threads ---- */

void pinsight_thread_foreach(void (*fn)(pinsight_thread_t *t, void *arg),
                             void *arg) {
  for (pinsight_thread_t *t = __atomic_load_n(&thread_list, __ATOMIC_ACQUIRE);
       t != NULL; t = t->next)
    if (pinsight_thread_state(t) == PINSIGHT_THREAD_LIVE)
      fn(t, arg);
}
