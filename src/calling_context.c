/*
 * calling_context.c — see calling_context.h.
 *
 * The walk. _Unwind_Backtrace (libgcc, what glibc's backtrace() is built
 * on) calls back once per frame, innermost first, with the frame's return
 * address (ip) and its canonical frame address (cfa); the callback ends the
 * walk by its return value, which is what makes "walk only until the stack
 * meets the remembered one" possible. A frame is known by (cfa, ip): the
 * cfa says which activation, the ip where it will go on.
 *
 * The stack grows down, so a walk from the innermost frame sees rising
 * cfa's, and the remembered frames, kept outermost first, have falling
 * ones. For each live frame, against the innermost remembered frame not yet
 * dealt with:
 *   remembered cfa <  live cfa          the remembered frame has returned
 *   remembered cfa == live cfa, ip ==   the frame is live as remembered (the
 *                                       meeting point, if the check below
 * holds) remembered cfa == live cfa, ip !=   the same activation goes on at
 *                                       another place, or another call took
 *                                       the slot: the remembered one is gone
 *   otherwise                           the live frame is new
 * Everything that is removed lies above the meeting point, so the cut is
 * one assignment to the depth.
 *
 * The check of the frames below. A live frame that matches a remembered one
 * in (cfa, ip) need not be the same activation: after `f(); f();` in a
 * caller, the frames of the second call lie where those of the first lay,
 * with the same return addresses, and the caller has moved on to another
 * call site. So a match counts as the meeting point only if every
 * remembered frame below it is still what the stack holds. That needs no
 * unwinding: a frame's return address is kept on the stack at a place
 * given by the cfa that is remembered with it (on x86-64 at cfa - 8), so
 * the remembered frames are checked with one load and one comparison each.
 * Where a return address differs, the remembered frames from there outwards
 * are stale and the walk goes on to that place.
 *   The check is exact for frames of a fixed size. A frame that changes its
 * size (alloca, a stack realigned for wide vectors) can, when it is entered
 * again at another size from another caller, be looked for 16 or more bytes
 * from where it is; a stale return address there that still equals the
 * remembered one would be taken as proof. The thread's walk of its whole
 * stack at its first record after each manifest burst puts that right.
 *   (The experiment's rule, "the two frames below match as well", was not
 * enough: the walk stopped inside a chain of calls that was entered a second
 * time from another place. Found by this library's test, cases C2 and C3.)
 *   On other architectures than x86-64 there is no such check yet and every
 * record walks its whole stack: correct, and as slow as a backtrace
 * (-DPINSIGHT_CCT_WALK_ALL builds that way on x86-64, for the test).
 *
 * No walk at all. A function of PInsight that the program calls directly
 * (an MPI wrapper) knows the innermost frame of the path without unwinding:
 * its own canonical frame address and return address are what the unwinder
 * reports as cfa and ip of its caller's frame. If the innermost remembered
 * frame that is still on the stack is that frame, and the check of the
 * frames below holds, the path is the remembered one and its node is
 * returned: one comparison and one load per frame
 * (pinsight_calling_context_at). Anything else is a walk as above. A call
 * made again from the same place, with the same callers at the same call
 * sites, costs no walk, also when the callers have returned and were
 * called again in between.
 *
 * PInsight's own frames. The innermost frames of every walk are the
 * library's: this function and the domain's callback. Remembered, they
 * would be cut and entered again at every record. Frames at the innermost
 * end whose ip is in the library's address range are left out, and so are
 * those in a range the caller gives (a domain's runtime library).
 *
 * The tree. One per thread, so a record takes no lock and no atomic
 * operation. A node is (parent, ip) and has its children on a list, the
 * one found last at the front. The ids come in blocks from one counter of
 * the process and are never used again, also not after the thread has
 * exited and its tree is freed.
 *
 * A thread whose stack does not start in the program. A thread that a
 * runtime started to work for a region of another thread (a worker of an
 * OpenMP team) has a stack that begins at the start of the thread, where the
 * region's own path is on the stack of the thread that began it. Such a
 * thread's paths are rooted at the region's node
 * (pinsight_calling_context_root): its outermost frame hangs under its own
 * copy of the region's path, node by node with the same ids, so that a path
 * leads to the start of the program and the thread writes the cct_node
 * records of all of it itself. It is a copy and not a pointer into the other
 * thread's tree because that tree is freed when its thread exits, and it is
 * made while the region is open, when the other thread is alive and inside
 * the region. Of the other thread's nodes only id, ip and parent are read,
 * which are set when a node is made and never change.
 *
 * The node records. A node's mark is the epoch in which its cct_node record
 * was last written. A node with the mark of now has all its ancestors
 * marked, so the test of the usual case is one comparison. The epoch moves
 * with every manifest burst (pinsight_manifest_burst_count), so that the
 * part of a trace that begins at a burst describes the nodes its records
 * use, and when a session begins to record the event: LTTng reports an
 * event as recorded about 100 us before the session records, and what is
 * written in that time is lost, so the epoch also moves at every record of
 * the first 100 ms (the rule the Python sampler follows for code_manifest).
 */
#define _GNU_SOURCE
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unwind.h>

#include "calling_context.h"
#include "manifest.h"

/* The provider is defined in exactly this translation unit. */
#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "calling_context_lttng_ust_tracepoint.h"

#define CCT_NODE_CHUNK 1024
#define CCT_ID_BLOCK 256
#define CCT_SETTLE_NS 100000000ull
#define CCT_FRAME_MASK (PINSIGHT_CCT_MAX_FRAMES - 1)
#if PINSIGHT_CCT_MAX_FRAMES & CCT_FRAME_MASK
#error "PINSIGHT_CCT_MAX_FRAMES must be a power of two"
#endif

/* the type that calling_context.h names pinsight_cct_node_t */
typedef struct pinsight_cct_node {
  uint64_t ip;
  struct pinsight_cct_node *parent;  /* NULL: a thread's root */
  struct pinsight_cct_node *child;   /* first child */
  struct pinsight_cct_node *sibling; /* next child of the parent */
  uint32_t id;
  uint32_t mark; /* epoch of the last cct_node record written; 0 = never */
} cct_node_t;

typedef struct cct_chunk {
  struct cct_chunk *next;
  cct_node_t nodes[CCT_NODE_CHUNK];
} cct_chunk_t;

typedef struct {
  uint64_t cfa, ip;
} cct_frame_t;

/* What a thread keeps; t->calling_context, allocated at its first record
 * with calling context and freed when it exits. */
typedef struct pinsight_cct {
  int depth;               /* remembered frames */
  unsigned int walk_burst; /* the burst count at the last walk of all */
  uint32_t id_next, id_end;
  unsigned long num_nodes;
  cct_chunk_t *chunks;
  int chunk_used;
  cct_node_t root; /* id 0: the start of a thread */
  /* The node the thread's outermost frame hangs under: &root, or the
   * thread's copy of a node of another thread, base_src, whose id is
   * base_src_id (the id is compared too: the address of a node that was
   * freed can be given to another one, an id is never used again). */
  cct_node_t *base;
  const cct_node_t *base_src;
  uint32_t base_src_id;
  /* counters */
  unsigned long records, full_walks, steps, full_records, no_walks;
  cct_frame_t frame[PINSIGHT_CCT_MAX_FRAMES]; /* outermost first */
  cct_node_t *node[PINSIGHT_CCT_MAX_FRAMES];  /* the node of each frame */
} pinsight_cct_t;

static uintptr_t own_start, own_len; /* the library's address range */
static unsigned long max_nodes = PINSIGHT_CCT_MAX_NODES;
static uint32_t id_next_global = PINSIGHT_CCT_FIRST_ID;
static unsigned int session_gen; /* moves when a session begins to record */
static int was_enabled;          /* the event was recorded at the last call */
static uint64_t settle_until_ns; /* end of a new session's first 100 ms */
/* sums over the threads that have exited */
static unsigned long sum_records, sum_full_walks, sum_steps, sum_nodes,
    sum_full_records, sum_threads, sum_threads_full, sum_no_walks;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- the address range of a loaded object ---- */

typedef struct {
  uintptr_t here, start, end;
  int index, found_at; /* 0 is the executable */
} cct_range_t;

static int range_cb(struct dl_phdr_info *info, size_t size, void *arg) {
  (void)size;
  cct_range_t *r = arg;
  uintptr_t lo = ~(uintptr_t)0, hi = 0;
  for (int k = 0; k < info->dlpi_phnum; k++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[k];
    if (ph->p_type != PT_LOAD)
      continue;
    uintptr_t a = info->dlpi_addr + ph->p_vaddr;
    if (a < lo)
      lo = a;
    if (a + ph->p_memsz > hi)
      hi = a + ph->p_memsz;
  }
  int index = r->index++;
  if (r->here < lo || r->here >= hi)
    return 0;
  r->start = lo;
  r->end = hi;
  r->found_at = index;
  return 1;
}

void pinsight_calling_context_library_range(const void *addr, uintptr_t *start,
                                            uintptr_t *end) {
  cct_range_t r = {(uintptr_t)addr, 0, 0, 0, -1};
  dl_iterate_phdr(range_cb, &r);
  if (r.found_at <= 0) /* in no object, or in the executable */
    r.start = r.end = 0;
  *start = r.start;
  *end = r.end;
}

typedef struct {
  const char *prefix;
  size_t len;
  uintptr_t start, end;
} cct_named_t;

static int named_cb(struct dl_phdr_info *info, size_t size, void *arg) {
  (void)size;
  cct_named_t *r = arg;
  const char *base = info->dlpi_name ? strrchr(info->dlpi_name, '/') : NULL;
  base = base ? base + 1 : (info->dlpi_name ? info->dlpi_name : "");
  if (strncmp(base, r->prefix, r->len) != 0)
    return 0;
  uintptr_t lo = ~(uintptr_t)0, hi = 0;
  for (int k = 0; k < info->dlpi_phnum; k++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[k];
    if (ph->p_type != PT_LOAD)
      continue;
    uintptr_t a = info->dlpi_addr + ph->p_vaddr;
    if (a < lo)
      lo = a;
    if (a + ph->p_memsz > hi)
      hi = a + ph->p_memsz;
  }
  r->start = lo;
  r->end = hi;
  return 1;
}

int pinsight_calling_context_library_named(const char *prefix,
                                           pinsight_cct_range_t *range) {
  cct_named_t r = {prefix, strlen(prefix), 0, 0};
  dl_iterate_phdr(named_cb, &r);
  range->start = r.start;
  range->end = r.end;
  return r.end != 0;
}

void pinsight_calling_context_init(void) {
  cct_range_t r = {(uintptr_t)&pinsight_calling_context, 0, 0, 0, -1};
  dl_iterate_phdr(range_cb, &r);
  own_start = r.start;
  own_len = r.end - r.start;
  /* A session that records the event when the program starts was there
   * before it: LTTng's start function has waited for the session's buffers
   * (LTTNG_UST_REGISTER_TIMEOUT), nothing written from here on is lost, and
   * the 100 ms of a session that begins while the program runs do not
   * apply. */
  if (lttng_ust_tracepoint_enabled(pinsight_cct_lttng_ust, cct_node))
    was_enabled = 1;
  const char *v = getenv("PINSIGHT_CALLING_CONTEXT_MAX_NODES");
  if (v && atol(v) > 0)
    max_nodes = (unsigned long)atol(v);
}

/* ---- the walk ---- */

typedef struct {
  pinsight_cct_t *s;
  const pinsight_cct_range_t *skip; /* the caller's ranges to leave out */
  int nskip;
  int i;         /* the innermost remembered frame not yet dealt with */
  int connected; /* the walk met the remembered stack */
  int in_skip;   /* still among the innermost frames that are left out */
  int bad;       /* the innermost remembered frame known to be stale; frames
                  * above it that match are live but not a meeting point */
  unsigned steps;
  unsigned n_new; /* frames found new, innermost first. The array below is
                   * a ring: of more than it holds the outermost are kept. */
  cct_frame_t new_rev[PINSIGHT_CCT_MAX_FRAMES];
} cct_walk_t;

static inline void walk_push(cct_walk_t *a, uint64_t cfa, uint64_t ip) {
  cct_frame_t *f = &a->new_rev[a->n_new & CCT_FRAME_MASK];
  f->cfa = cfa;
  f->ip = ip;
  a->n_new++;
}

static inline int walk_skips(const cct_walk_t *a, uintptr_t ip) {
  if (ip - own_start < own_len)
    return 1;
  for (int k = 0; k < a->nskip; k++)
    if (ip - a->skip[k].start < a->skip[k].end - a->skip[k].start)
      return 1;
  return 0;
}

/* Frame i is live as remembered. Are the frames below it? Returns the index
 * of the innermost remembered frame below i whose return address is not the
 * one the stack holds, or -1 if all are as remembered.
 *   What the unwinder reports for a frame is its return address (ip) and,
 * as cfa, the address of the frame it called: the address just above the
 * place where that call stored the return address. So on x86-64 a frame's
 * own ip is at its own cfa - 8. */
static inline int walk_check_below(const cct_frame_t *frame, int i) {
#if defined(__x86_64__) && !defined(PINSIGHT_CCT_WALK_ALL)
  for (int k = i - 1; k >= 0; k--)
    if (*(const uint64_t *)(uintptr_t)(frame[k].cfa - 8) != frame[k].ip)
      return k;
  return -1;
#else
  return i - 1; /* not known: the walk goes on (see the head of the file) */
#endif
}

static _Unwind_Reason_Code walk_cb(struct _Unwind_Context *uc, void *p) {
  cct_walk_t *a = p;
  uint64_t ip = (uint64_t)_Unwind_GetIP(uc);
  if (ip == 0)
    return _URC_NO_REASON;
  if (a->in_skip) {
    if (walk_skips(a, (uintptr_t)ip))
      return _URC_NO_REASON;
    a->in_skip = 0;
  }
  uint64_t cfa = (uint64_t)_Unwind_GetCFA(uc);
  const cct_frame_t *frame = a->s->frame;
  a->steps++;

  while (a->i >= 0 && frame[a->i].cfa < cfa)
    a->i--; /* returned */
  if (a->i >= 0 && frame[a->i].cfa == cfa) {
    if (frame[a->i].ip == ip) {
      if (a->i < a->bad) { /* not yet checked below this frame */
        a->bad = walk_check_below(frame, a->i);
        if (a->bad < 0) {
          a->connected = 1; /* frames 0..i are kept */
          return _URC_NORMAL_STOP;
        }
      }
      /* live as remembered, but the stack differs further out: taken as a
       * new frame, and the walk goes on */
    }
    a->i--; /* the same slot: taken again below, or gone */
  }
  walk_push(a, cfa, ip);
  return _URC_NO_REASON;
}

/* ---- the tree ---- */

/* The child of p with return address ip; made if there is none, with a new
 * id, or with `id` if that is not 0 (the copy of another thread's node).
 * NULL: the thread's tree is full. */
static cct_node_t *node_child_id(pinsight_cct_t *s, cct_node_t *p, uint64_t ip,
                                 uint32_t id) {
  cct_node_t *prev = NULL, *c;
  for (c = p->child; c; prev = c, c = c->sibling) {
    if (c->ip == ip) {
      if (prev) { /* to the front: the next lookup is likely the same */
        prev->sibling = c->sibling;
        c->sibling = p->child;
        p->child = c;
      }
      return c;
    }
  }
  if (s->num_nodes >= max_nodes)
    return NULL;
  if (s->chunks == NULL || s->chunk_used == CCT_NODE_CHUNK) {
    cct_chunk_t *ch = malloc(sizeof(*ch));
    if (!ch)
      return NULL;
    ch->next = s->chunks;
    s->chunks = ch;
    s->chunk_used = 0;
  }
  if (id == 0) {
    if (s->id_next == s->id_end) {
      s->id_next =
          __atomic_fetch_add(&id_next_global, CCT_ID_BLOCK, __ATOMIC_RELAXED);
      s->id_end = s->id_next + CCT_ID_BLOCK;
    }
    id = s->id_next++;
  }
  c = &s->chunks->nodes[s->chunk_used++];
  c->ip = ip;
  c->parent = p;
  c->child = NULL;
  c->sibling = p->child;
  p->child = c;
  c->id = id;
  c->mark = 0;
  s->num_nodes++;
  return c;
}

static inline cct_node_t *node_child(pinsight_cct_t *s, cct_node_t *p,
                                     uint64_t ip) {
  return node_child_id(s, p, ip, 0);
}

/* ---- the epoch of the node records ---- */

/* Called only while the event is recorded. */
static inline unsigned int session_gen_now(void) {
  if (__builtin_expect(!__atomic_load_n(&was_enabled, __ATOMIC_RELAXED), 0)) {
    int no = 0;
    if (__atomic_compare_exchange_n(&was_enabled, &no, 1, 0, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      __atomic_store_n(&settle_until_ns, now_ns() + CCT_SETTLE_NS,
                       __ATOMIC_RELAXED);
      __atomic_fetch_add(&session_gen, 1, __ATOMIC_RELAXED);
    }
  }
  if (__builtin_expect(__atomic_load_n(&settle_until_ns, __ATOMIC_RELAXED) != 0,
                       0)) {
    /* a session's first 100 ms: every record writes its nodes again */
    __atomic_fetch_add(&session_gen, 1, __ATOMIC_RELAXED);
    if (now_ns() >= __atomic_load_n(&settle_until_ns, __ATOMIC_RELAXED))
      __atomic_store_n(&settle_until_ns, 0, __ATOMIC_RELAXED);
  }
  return __atomic_load_n(&session_gen, __ATOMIC_RELAXED);
}

/* ---- a record's calling context ---- */

static pinsight_cct_t *cct_state_new(pinsight_thread_t *t) {
  pinsight_cct_t *s = calloc(1, sizeof(*s));
  if (s) {
    s->base = &s->root;
    t->calling_context = s;
  }
  return s;
}

/* The cct_node records of n and of its ancestors that this epoch has not
 * seen written. */
static inline void node_records(const pinsight_cct_t *s, cct_node_t *n,
                                uint32_t epoch) {
  for (; n != &s->root && n->mark != epoch; n = n->parent) {
    lttng_ust_tracepoint(pinsight_cct_lttng_ust, cct_node, n->id, n->parent->id,
                         (unsigned long)n->ip);
    n->mark = epoch;
  }
}

/* at_cfa, at_ip: the innermost frame of the path as the caller knows it, or
 * 0, 0 (see "No walk at all" at the head of the file).
 *   Inlined into each of the entries below: as a function of its own it
 * would be one more frame of PInsight's at the innermost end of every walk,
 * and a frame costs the unwinder about 1,200 instructions (measured: 2,500
 * more per worksharing loop, which walks twice). */
static inline __attribute__((always_inline)) uint32_t
cct_take(pinsight_thread_t *t, const pinsight_cct_range_t *skip, int nskip,
         const cct_node_t **node, uintptr_t at_cfa, uintptr_t at_ip) {
  if (node)
    *node = NULL;
  if (!lttng_ust_tracepoint_enabled(pinsight_cct_lttng_ust, cct_node)) {
    if (__atomic_load_n(&was_enabled, __ATOMIC_RELAXED))
      __atomic_store_n(&was_enabled, 0, __ATOMIC_RELAXED);
    return PINSIGHT_CCT_NONE;
  }
  pinsight_cct_t *s = t->calling_context;
  if (__builtin_expect(s == NULL, 0)) {
    s = cct_state_new(t);
    if (!s)
      return PINSIGHT_CCT_NONE;
  }
  unsigned int burst = pinsight_manifest_burst_count();
  uint32_t epoch = burst + session_gen_now() + 1;

#if defined(__x86_64__) && !defined(PINSIGHT_CCT_WALK_ALL)
  /* The innermost frame is known: is it the remembered one, with all the
   * frames below it as remembered? (Not at the first record after a
   * manifest burst, which walks the whole stack.) */
  if (at_cfa != 0 && s->depth > 0 && s->walk_burst == burst) {
    int i = s->depth - 1;
    while (i >= 0 && s->frame[i].cfa < at_cfa)
      i--; /* returned */
    /* the frame given is checked as the remembered ones are: its return
     * address is at its cfa - 8, or the caller's cfa is not one */
    if (i >= 0 && s->frame[i].cfa == at_cfa && s->frame[i].ip == at_ip &&
        *(const uint64_t *)(at_cfa - 8) == at_ip &&
        walk_check_below(s->frame, i) < 0) {
      cct_node_t *n = s->node[i];
      s->depth = i + 1;
      s->records++;
      s->no_walks++;
      node_records(s, n, epoch);
      if (node)
        *node = n;
      return n->id;
    }
  }
#else
  (void)at_cfa;
  (void)at_ip;
#endif

  /* The walk. The fields are set one by one: an initializer would clear
   * the 8 KB of new_rev at every record. */
  cct_walk_t a;
  a.s = s;
  a.skip = skip;
  a.nskip = nskip;
  a.connected = 0;
  a.in_skip = 1;
  a.bad = PINSIGHT_CCT_MAX_FRAMES;
  a.steps = 0;
  a.n_new = 0;
  if (s->depth == 0 || s->walk_burst != burst) {
    a.i = -1; /* match nothing: the whole stack is new */
    s->walk_burst = burst;
    s->full_walks++;
  } else {
    a.i = s->depth - 1;
  }
  _Unwind_Backtrace(walk_cb, &a);
  if (!a.connected)
    a.i = -1; /* the stack ended without a meeting point: nothing remembered
               * is live (another stack: a signal handler's, a coroutine's) */
  s->records++;
  s->steps += a.steps;

  /* The cut and the append. Of more new frames than there is room for, the
   * outermost are kept, so that what is remembered is always a path from
   * the thread's outermost frame. */
  int kept = a.i + 1;
  int room = PINSIGHT_CCT_MAX_FRAMES - kept;
  int take = a.n_new < (unsigned)room ? (int)a.n_new : room;
  cct_node_t *n = kept ? s->node[kept - 1] : s->base;
  int k;
  for (k = 0; k < take; k++) {
    const cct_frame_t *f =
        &a.new_rev[(a.n_new - 1 - (unsigned)k) & CCT_FRAME_MASK];
    cct_node_t *c = node_child(s, n, f->ip);
    if (!c)
      break;
    s->frame[kept + k] = *f;
    s->node[kept + k] = c;
    n = c;
  }
  s->depth = kept + k;
  if (k == take && a.n_new > (unsigned)take)
    n = node_child(s, n, 0); /* the marker of a path that was cut */
  if (k < take || n == NULL) {
    s->full_records++; /* the tree is full */
    return PINSIGHT_CCT_FULL;
  }
  if (n == &s->root)
    return PINSIGHT_CCT_NONE;

  node_records(s, n, epoch);
  if (node)
    *node = n;
  return n->id;
}

uint32_t pinsight_calling_context(pinsight_thread_t *t, uintptr_t skip_start,
                                  uintptr_t skip_end) {
  pinsight_cct_range_t r = {skip_start, skip_end};
  return cct_take(t, &r, skip_end != skip_start, NULL, 0, 0);
}

uint32_t pinsight_calling_context_node(pinsight_thread_t *t,
                                       uintptr_t skip_start, uintptr_t skip_end,
                                       const pinsight_cct_node_t **node) {
  pinsight_cct_range_t r = {skip_start, skip_end};
  return cct_take(t, &r, skip_end != skip_start, node, 0, 0);
}

uint32_t pinsight_calling_context_ranges(pinsight_thread_t *t,
                                         const pinsight_cct_range_t *skip,
                                         int nskip) {
  return cct_take(t, skip, nskip, NULL, 0, 0);
}

uint32_t pinsight_calling_context_at(pinsight_thread_t *t, uintptr_t cfa,
                                     uintptr_t ip,
                                     const pinsight_cct_range_t *skip,
                                     int nskip,
                                     const pinsight_cct_node_t **node) {
  return cct_take(t, skip, nskip, node, cfa, ip);
}

void pinsight_calling_context_define(pinsight_thread_t *t,
                                     const pinsight_cct_node_t *node) {
  const pinsight_cct_t *s = t->calling_context;
  if (node == NULL || s == NULL ||
      !lttng_ust_tracepoint_enabled(pinsight_cct_lttng_ust, cct_node))
    return;
  /* the node is one of the thread's own: nobody else writes its mark */
  node_records(s, (cct_node_t *)(uintptr_t)node,
               pinsight_manifest_burst_count() + session_gen_now() + 1);
}

/* ---- a thread whose paths start at a node of another thread ---- */

/* The thread's outermost frame hangs under `base` from now on. What the
 * thread remembers of its stack stays, with the nodes these frames have
 * under the new base: no walk. */
static void cct_rebase(pinsight_cct_t *s, cct_node_t *base,
                       const cct_node_t *src, uint32_t src_id) {
  s->base = base;
  s->base_src = src;
  s->base_src_id = src_id;
  cct_node_t *n = base;
  int k;
  for (k = 0; k < s->depth; k++) {
    n = node_child(s, n, s->frame[k].ip);
    if (!n)
      break; /* the tree is full: the next walk takes the rest as new, and
              * says so */
    s->node[k] = n;
  }
  s->depth = k;
}

#define CCT_ROOT_CHAIN_MAX 1024

const pinsight_cct_node_t *
pinsight_calling_context_root(pinsight_thread_t *t,
                              const pinsight_cct_node_t *parent) {
  pinsight_cct_t *s = t->calling_context;
  if (parent == NULL) {
    if (s != NULL && s->base != &s->root)
      cct_rebase(s, &s->root, NULL, 0);
    return NULL;
  }
  if (s == NULL && (s = cct_state_new(t)) == NULL)
    return NULL;
  if (s->base_src == parent && s->base_src_id == parent->id)
    return s->base; /* the same region path as last time */
  /* The path of `parent`, innermost first: the nodes of the other thread up
   * to its root. Only id, ip and parent are read. */
  const cct_node_t *chain[CCT_ROOT_CHAIN_MAX];
  int d = 0;
  for (const cct_node_t *p = parent; p->parent != NULL; p = p->parent) {
    if (d == CCT_ROOT_CHAIN_MAX) {
      d = -1;
      break;
    }
    chain[d++] = p;
  }
  /* The thread's own copy of it, outermost first, with the same ids. */
  cct_node_t *b = (d < 0) ? NULL : &s->root;
  for (int k = d - 1; b != NULL && k >= 0; k--)
    b = node_child_id(s, b, chain[k]->ip, chain[k]->id);
  if (b == NULL || b == &s->root) {
    /* a path longer than is copied, or the tree is full: the thread's paths
     * start at the start of the thread */
    if (s->base != &s->root)
      cct_rebase(s, &s->root, NULL, 0);
    return NULL;
  }
  cct_rebase(s, b, parent, parent->id);
  return b;
}

/* ---- a thread's end, the library's end ---- */

static void sums_add(const pinsight_cct_t *s) {
  __atomic_fetch_add(&sum_records, s->records, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_full_walks, s->full_walks, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_steps, s->steps, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_nodes, s->num_nodes, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_full_records, s->full_records, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_no_walks, s->no_walks, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_threads, 1, __ATOMIC_RELAXED);
  if (s->full_records)
    __atomic_fetch_add(&sum_threads_full, 1, __ATOMIC_RELAXED);
}

void pinsight_calling_context_thread_exit(pinsight_thread_t *t) {
  pinsight_cct_t *s = t->calling_context;
  if (!s)
    return;
  t->calling_context = NULL;
  sums_add(s);
  for (cct_chunk_t *ch = s->chunks; ch;) {
    cct_chunk_t *next = ch->next;
    free(ch);
    ch = next;
  }
  free(s);
}

static void fini_add_live(pinsight_thread_t *t, void *arg) {
  (void)arg;
  const pinsight_cct_t *s = t->calling_context;
  if (s)
    sums_add(s);
}

void pinsight_calling_context_fini(void) {
  /* the threads that are still alive; their counters are read as they are */
  pinsight_thread_foreach(fini_add_live, NULL);
  if (sum_full_records)
    fprintf(stderr,
            "PInsight: calling context: the tree of %lu thread(s) reached "
            "its limit of %lu nodes; %lu record(s) have no calling context "
            "(PINSIGHT_CALLING_CONTEXT_MAX_NODES raises the limit).\n",
            sum_threads_full, max_nodes, sum_full_records);
  if (getenv("PINSIGHT_CALLING_CONTEXT_STATS") && sum_threads)
    fprintf(stderr,
            "PInsight: calling context: %lu thread(s), %lu record(s), %lu "
            "node(s), %lu walk(s) of a whole stack, %.2f frames walked per "
            "record, %lu record(s) without a walk\n",
            sum_threads, sum_records, sum_nodes, sum_full_walks,
            sum_records ? (double)sum_steps / (double)sum_records : 0.0,
            sum_no_walks);
}

/* ---- for tests ---- */

typedef struct {
  int in_skip;
  unsigned n;
  uint64_t rev[PINSIGHT_CCT_MAX_FRAMES]; /* a ring, as in the walk */
} cct_truth_t;

static _Unwind_Reason_Code truth_cb(struct _Unwind_Context *uc, void *p) {
  cct_truth_t *a = p;
  uint64_t ip = (uint64_t)_Unwind_GetIP(uc);
  if (ip == 0)
    return _URC_NO_REASON;
  if (a->in_skip) {
    if ((uintptr_t)ip - own_start < own_len)
      return _URC_NO_REASON;
    a->in_skip = 0;
  }
  a->rev[a->n & CCT_FRAME_MASK] = ip;
  a->n++;
  return _URC_NO_REASON;
}

uint32_t pinsight_calling_context_test(uint64_t *ips, int max, int *depth) {
  /* With PINSIGHT_CALLING_CONTEXT_TEST_AT set, as a wrapper that the program
   * calls directly: this function's own frame address and return address
   * are the caller's cfa and ip. */
  static int at = -1;
  if (at < 0)
    at = getenv("PINSIGHT_CALLING_CONTEXT_TEST_AT") != NULL;
  uint32_t id =
      at ? pinsight_calling_context_at(
               pinsight_thread_self(), (uintptr_t)__builtin_dwarf_cfa(),
               (uintptr_t)__builtin_return_address(0), NULL, 0, NULL)
         : pinsight_calling_context(pinsight_thread_self(), 0, 0);
  if (ips == NULL)
    return id;
  cct_truth_t a;
  a.in_skip = 1;
  a.n = 0;
  _Unwind_Backtrace(truth_cb, &a);
  int have = a.n < PINSIGHT_CCT_MAX_FRAMES ? (int)a.n : PINSIGHT_CCT_MAX_FRAMES;
  if (have > max)
    have = max;
  for (int k = 0; k < have; k++) /* the outermost `have`, outermost first */
    ips[k] = a.rev[(a.n - 1 - (unsigned)k) & CCT_FRAME_MASK];
  *depth = (int)a.n;
  return id;
}
