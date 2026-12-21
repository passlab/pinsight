/**
 * pinsight_thread.h
 *
 * The thread registry: one object, pinsight_thread_t, for everything PInsight
 * keeps about one OS thread. It holds the thread's identity, the fields of
 * each domain that has used the thread, and the core's region stack and
 * region table. It replaces pinsight_thread_data_t.
 *
 * Identity is the OS thread id (what gettid() returns, and what LTTng
 * records as vtid). PInsight hands out no thread numbers of its own. The id
 * is the same whichever domains use the thread and in whichever order, and
 * it is the id that kernel traces, perf and debuggers show.
 *
 * Where the objects live:
 *   - An object is mapped (mmap) when a thread first calls into PInsight and
 *     is never unmapped, also not when PInsight is switched to OFF. A
 *     pointer to an object is therefore always valid memory.
 *   - All objects are on one linked list (the `next` field), so that every
 *     live thread can be visited. An object is added to the list once, with
 *     a compare-and-swap on the list head, and is never taken off it.
 *   - A thread reaches its own object through a thread-local pointer,
 *     pinsight_thread_self().
 *   - When a thread exits, its object is marked EXITED and the pages of its
 *     two arrays are given back to the OS. A thread that registers later
 *     takes over such an object instead of mapping a new one. The number of
 *     objects is therefore the largest number of threads that were alive at
 *     the same time, not the number of threads ever created.
 *
 * The thread record:
 *   - What the trace says about a thread is one record, thread_info (provider
 *     pinsight_thread_lttng_ust): the OS thread id, the role, and the domains
 *     that have used the thread with their own numbers for it. Every record
 *     is complete. It is written when the thread registers, when a domain
 *     binds it, when it exits, and for every live thread
 *     in each manifest burst (pinsight_thread_table_emit), so that a session
 *     that starts late still gets the thread table.
 *   - A burst is written by one thread about the others, without a lock, so
 *     a burst's record about a thread can land just after that thread's exit
 *     record or carry an older domain list than a record before it. A reader
 *     therefore follows this rule: a thread's life in the trace starts with
 *     a `register` record, or with the first record about its tid; it ends
 *     with an `exit` record, and after that only a `register` record starts
 *     a thread with this tid again (a `manifest` record after an `exit`
 *     record is ignored); domains are only added, so a thread's domain list
 *     is the union of the lists of its records.
 *
 * Design: pinsight-eval/docs/design/thread_management_design.md,
 * thread_management_step1_impl.md and thread_management_step2_design.md.
 */
#ifndef PINSIGHT_THREAD_H
#define PINSIGHT_THREAD_H

/* This file needs lexgion_t, lexgion_record_t and the MAX_* limits. */
#ifndef PINSIGHT_PINSIGHT_H
#error "include pinsight.h, not pinsight_thread.h"
#endif

#include <stdint.h>

typedef enum pinsight_thread_role {
  PINSIGHT_THREAD_APPLICATION = 0, /* a thread of the application or of one
                                    * of its runtimes (OpenMP worker, ...) */
  PINSIGHT_THREAD_UTILITY = 1,     /* one of PInsight's own threads: the
                                    * control thread, a sampler */
} pinsight_thread_role_t;

typedef enum pinsight_thread_state {
  PINSIGHT_THREAD_SETUP = 0,   /* being filled in by the thread that takes it;
                                * other threads must not read it */
  PINSIGHT_THREAD_LIVE = 1,    /* belongs to a running thread */
  PINSIGHT_THREAD_EXITED = 2,  /* its thread has exited; free to be taken */
  PINSIGHT_THREAD_EXITING = 3, /* its thread is in the registry's exit work:
                                * still the owner's, no longer visited by
                                * pinsight_thread_foreach, so that no burst
                                * writes a record about it after its exit
                                * record */
} pinsight_thread_state_t;

/* Why a thread_info record is written (its field `reason`). */
typedef enum pinsight_thread_record_reason {
  PINSIGHT_THREAD_RECORD_REGISTER = 0, /* the thread's first call */
  PINSIGHT_THREAD_RECORD_BIND = 1,     /* a domain bound it */
  PINSIGHT_THREAD_RECORD_EXIT = 2,     /* the thread exits */
  PINSIGHT_THREAD_RECORD_MANIFEST = 3, /* a manifest burst lists it */
} pinsight_thread_record_reason_t;

typedef enum pinsight_thread_discovery {
  PINSIGHT_THREAD_BY_FIRST_TOUCH = 0,   /* its first callback into PInsight */
  PINSIGHT_THREAD_BY_INTERPOSITION = 1, /* the pthread_create wrapper */
} pinsight_thread_discovery_t;

/**
 * Everything PInsight keeps for one OS thread.
 *
 * Who may touch what:
 *   - `next` is written once, when the object is put on the list.
 *   - `state` is changed with atomic operations: by the owner (to LIVE, to
 *     EXITING, to EXITED) and by a thread that takes over an exited object
 *     (EXITED to SETUP, with compare-and-swap).
 *   - `generation` is raised by one each time the object gets an owner,
 *     while the state is SETUP. A thread that reads the fields of another
 *     thread's object reads it before and after: if it changed, the object
 *     changed owner in between and what was read is not one thread's.
 *   - The identity fields are written by the owner while the state is SETUP.
 *     Any thread may read them without a lock while the state is LIVE. They
 *     change when the object is taken over after its thread has exited, so a
 *     reader that must not act on a stale id checks the state again after
 *     reading. Read the state with pinsight_thread_state().
 *   - `bound` is written by the owner only (release store); any thread may
 *     read it with pinsight_thread_is_bound() (acquire load).
 *   - domain[d] is written by domain d only. Another thread reads a slot
 *     only through that domain's own functions.
 *   - The region stack and the region table are for the owner thread only.
 */
typedef struct pinsight_thread {
  struct pinsight_thread *next; /* the list of all objects; see above */
  unsigned int generation;      /* the number of owners the object has had */

  /* ---- identity ---- */
  int tid;                     /* the OS thread id, gettid() */
  unsigned char state;         /* pinsight_thread_state_t */
  unsigned char role;          /* pinsight_thread_role_t */
  unsigned char is_main;       /* the main thread of the process */
  unsigned char discovered_by; /* pinsight_thread_discovery_t */
  /* What the pthread_create wrapper knows about the thread. Unknown (0 or
   * NULL) until that wrapper exists. */
  int creator_tid;            /* tid of the thread that created this one */
  void *create_site;          /* where pthread_create was called */
  void *start_routine;        /* the thread's start function */
  const char *creator_module; /* the library that called pthread_create */

  /* ---- domains ---- */
  unsigned int bound; /* bit d is set once domain d has used this thread. A
                       * thread can be bound to several domains; a binding
                       * is never removed. */
  struct {
    long local_id; /* the domain's own number for this thread (OpenMP:
                    * omp_get_thread_num() at the bind; Python: CPython's id
                    * of the thread's state at the bind);
                    * -1 = none. Set at the bind and not changed after it.
                    * Another thread reads it with an atomic load. */
    void *data;    /* the domain's own per-thread state; NULL = none. The
                    * domain owns it: it allocates it however it likes and
                    * frees it in its exit hook (see
                    * pinsight_thread_set_exit_hook). The registry never
                    * frees it; it only sets the pointer to NULL after the
                    * hook. A domain sets it only after binding the
                    * thread. */
  } domain[MAX_NUM_DOMAINS]; /* indexed by the domain's index */

  /* ---- core: the stack of region instances that are open on this
   * thread ---- */
  int stack_top; /* index of the top record in lexgion_stack[]; -1 = empty.
                  * The array is the stack: the record below record r is
                  * r - 1. */
  int stack_overflow_warned;

  /* ---- core: the regions this thread has met ---- */
  int num_lexgions;
  int recent_lexgion; /* index of the region used last; -1 = none */
  int lexgion_overflow_warned;

  /* ---- core: calling context (calling_context.h). The stack the thread
   * had at its last record with calling context, and its tree of call
   * paths. NULL until the thread writes such a record; freed when the
   * thread exits. For the owner thread only. ---- */
  struct pinsight_cct *calling_context;
  /* The calling context of the record the thread is writing: the id that
   * the events of a domain without a free argument read from here (MPI,
   * CUDA; common_tp_fields_global_lttng_ust_tracepoint.h). The domain sets
   * it right before each of its records, also to 0. */
  unsigned int calling_context_id;

  /* ---- the two arrays come last, so that the fields above share the
   * first page and the pages of the arrays can be given back on their own
   * when the thread exits ---- */
  struct lexgion_record_t lexgion_stack[MAX_LEXGION_STACK_DEPTH];
  lexgion_t lexgions[MAX_NUM_LEXGIONS];
} pinsight_thread_t;

/* The calling thread's own object; NULL until the thread has registered.
 * Use pinsight_thread_self(), not this variable.
 *
 * Built with -DPINSIGHT_THREAD_TLS_INITIAL_EXEC the pointer is read with two
 * loads and no call. That model needs room in the static TLS
 * area when libpinsight.so is loaded with dlopen (OMP_TOOL_LIBRARIES, the
 * Python extension), so it is off by default. */
#ifdef PINSIGHT_THREAD_TLS_INITIAL_EXEC
#define PINSIGHT_THREAD_TLS __thread __attribute__((tls_model("initial-exec")))
#else
#define PINSIGHT_THREAD_TLS __thread
#endif
extern PINSIGHT_THREAD_TLS pinsight_thread_t *pinsight_thread;

/**
 * Register the calling thread: give it an object and set its thread-local
 * pointer. Returns the thread's object if it is registered already.
 *
 * @param role PINSIGHT_THREAD_APPLICATION or PINSIGHT_THREAD_UTILITY
 * @return the thread's object; never NULL
 */
pinsight_thread_t *pinsight_thread_register(int role);

/**
 * The calling thread's object. Registers the thread as an application
 * thread on its first call, so a domain needs no "is this thread
 * initialised" check of its own. Never returns NULL.
 */
static inline pinsight_thread_t *pinsight_thread_self(void) {
  pinsight_thread_t *t = pinsight_thread;
  if (__builtin_expect(t == NULL, 0))
    t = pinsight_thread_register(PINSIGHT_THREAD_APPLICATION);
  return t;
}

/**
 * Free what the calling context keeps for the thread with object `t`
 * (calling_context.c). The registry calls it when the thread exits.
 * pinsight_thread.c has an empty weak definition, for a build without
 * calling context and for a program that links the registry alone.
 */
void pinsight_calling_context_thread_exit(pinsight_thread_t *t);

/**
 * Write a thread_info record about the thread with object `t`
 * (pinsight_thread_record.c; nothing is done when no session records the
 * event). The registry calls it at register, bind and exit;
 * pinsight_thread_table_emit calls it for a burst. `reason` is a
 * pinsight_thread_record_reason_t; `seq` is the burst's number for
 * PINSIGHT_THREAD_RECORD_MANIFEST and 0 otherwise. pinsight_thread.c has an
 * empty weak definition, for a program that links the registry without the
 * record's file.
 */
void pinsight_thread_record(pinsight_thread_t *t, int reason, uint64_t seq);

/**
 * 1 if a session records thread_info: a manifest burst is worth writing for
 * the thread table alone.
 */
int pinsight_thread_record_enabled(void);

/**
 * Write one thread_info record (reason `manifest`) for every live thread, as
 * part of manifest burst number `seq`. Called by pinsight_manifest_emit; the
 * one place to turn the replay of the thread table off.
 */
void pinsight_thread_table_emit(uint64_t seq);

/**
 * A domain marks the thread as one it uses, and records its own number for
 * it. Called by the thread itself. Only the first call for a domain has an
 * effect; it writes a thread_info record.
 *
 * @param t        the calling thread's object
 * @param domain   the domain's index (OpenMP_domain_index, ...)
 * @param local_id the domain's own number for the thread; -1 = none
 * @return 1 if this call made the binding, 0 if the thread was bound already
 */
static inline int pinsight_thread_bind(pinsight_thread_t *t, int domain,
                                       long local_id) {
  unsigned int bit = 1u << domain;
  /* Only the owner writes `bound`, so its own plain read cannot race. */
  if (__builtin_expect(t->bound & bit, 1))
    return 0;
  t->domain[domain].local_id = local_id;
  /* One writer, so no read-modify-write is needed. The release store makes
   * local_id visible to another thread no later than the bit (see
   * pinsight_thread_is_bound). */
  __atomic_store_n(&t->bound, t->bound | bit, __ATOMIC_RELEASE);
  pinsight_thread_record(t, PINSIGHT_THREAD_RECORD_BIND, 0);
  return 1;
}

/**
 * The state of an object (pinsight_thread_state_t). `state` is changed by
 * other threads with atomic operations, so it is read with one too: use
 * this function, not the field.
 */
static inline int pinsight_thread_state(const pinsight_thread_t *t) {
  return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
}

/**
 * 1 if `domain` has bound the thread. May be called from any thread; a
 * thread that sees the bit also sees domain[domain].local_id (acquire, paired
 * with the release store in pinsight_thread_bind).
 */
static inline int pinsight_thread_is_bound(const pinsight_thread_t *t,
                                           int domain) {
  return (__atomic_load_n(&t->bound, __ATOMIC_ACQUIRE) >> domain) & 1u;
}

/**
 * Call fn for every object whose state is LIVE. May be called from any
 * thread; no lock is held while fn runs. fn may read the identity fields.
 * A thread that registers or exits while the walk is under way may or may
 * not be visited.
 */
void pinsight_thread_foreach(void (*fn)(pinsight_thread_t *t, void *arg),
                             void *arg);

/**
 * Register the function the registry calls when a thread bound to `domain`
 * exits, on the exiting thread, while the thread's object is still whole.
 * A domain that keeps state in domain[d].data must register one and free
 * that state in it: the registry only sets `data` to NULL after the hook,
 * and a later thread that takes the object over starts with an empty slot,
 * so state not freed here is leaked. The hook is not called for a thread
 * that is still running when the process ends (usually the main thread).
 */
void pinsight_thread_set_exit_hook(int domain,
                                   void (*hook)(pinsight_thread_t *t));

#endif /* PINSIGHT_THREAD_H */
