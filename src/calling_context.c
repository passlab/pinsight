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
 * The unwinder. On x86-64 a walk does not ask libgcc for each frame:
 * libgcc finds the frame's FDE and runs its CFI program from the start
 * every time, about 1,200 instructions a frame. The thread keeps the rule
 * of each code address it has unwound from: where the cfa is (rsp or rbp
 * plus an offset; for a function that realigns its stack, the word at rbp
 * plus an offset) and where the caller's rbp is (rbp itself, or saved at
 * the cfa or at rbp plus an offset); the return address is at cfa - 8. A
 * frame is then a lookup in a table and two or three loads. A rule is made
 * at the first use of its address from the FDE that libgcc finds for it
 * (_Unwind_Find_FDE), by running the CFI program up to the address: the
 * unwinding is libgcc's, so are the frames and their cfa's and ip's. The
 * walk starts with the registers of the entry function, read at one place
 * in it (the rule of that place says where its caller is). A frame the
 * rules do not cover makes the record walk again with libgcc: a signal
 * frame, a cfa from another register or from another expression, code
 * without CFI (libgcc goes on through a signal-return stub it knows by its
 * bytes, and ends the walk anywhere else), a return address of 0, a walk
 * that starts on another stack than the thread's (a signal handler's, a
 * coroutine's). Each read is between the start of the walk and the top of
 * the thread's stack, and each cfa above the one before, so a wrong rule
 * gives a wrong path and never a read outside the stack.
 *   A rule is kept by its code address alone. A library that was unloaded
 * and another one loaded at its addresses would have the rules of the
 * first: the cfa's then mostly fall off the stack, or lead to a return
 * address of 0 or to code without CFI, and libgcc takes the walk over, but
 * a stale value on the stack that is a return address gives a wrong path.
 * So PInsight defines dlclose, counts the unloads, and a thread makes its
 * rules again at its first walk after one (one load and a compare per walk;
 * see "unloads" below). Unloads that do not go through it, and code that a
 * JIT frees and fills again, are covered by making the rules again after
 * each manifest burst (every 10 s by default; with [Manifest] interval = 0
 * only at the bursts of the program's start, MPI_Init and a window).
 * (libunwind's fast trace and HPCToolkit's unwind recipes are the same
 * idea; HPCToolkit learns of an unload by LD_AUDIT, or by its own dlclose,
 * and clears the cache of the thread that unloads only.)
 * -DPINSIGHT_CCT_UNWIND_LIBGCC builds the walk with libgcc alone.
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
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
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

/* The unwinder of its own (see "The unwinder" at the head of the file):
 * x86-64 only; -DPINSIGHT_CCT_UNWIND_LIBGCC takes libgcc for every frame,
 * for a comparison. */
#if defined(__x86_64__) && !defined(PINSIGHT_CCT_UNWIND_LIBGCC)
#define CCT_OWN_UNWIND 1
#endif

/* How a frame is unwound: the rule of the code address it is at. */
enum {
  CCT_CFA_EMPTY = 0, /* an empty slot of the table */
  CCT_CFA_RSP,       /* cfa = rsp + cfa_off */
  CCT_CFA_RBP,       /* cfa = rbp + cfa_off */
  CCT_CFA_RBP_DEREF, /* cfa = *(rbp + cfa_off): a stack realigned (DRAP) */
  CCT_CFA_END,       /* the outermost frame: its return address is undefined */
  CCT_CFA_UNKNOWN    /* a rule the unwinder cannot follow: libgcc does it */
};
enum {
  CCT_BP_SAME = 0, /* the caller's rbp is rbp */
  CCT_BP_AT_CFA,   /* saved at cfa + bp_off */
  CCT_BP_AT_RBP    /* saved at rbp + bp_off */
};
typedef struct {
  uint64_t key; /* the code address the rule is for; 0: an empty slot */
  int32_t cfa_off;
  int16_t bp_off;
  uint8_t cfa_how, bp_how;
} cct_rule_t;
#define CCT_RULES_MIN 1024
#define CCT_RULES_MAX 65536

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
  /* the frame rules, by code address (open addressing, linear probing) */
  cct_rule_t *rules;
  unsigned int rules_mask, rules_used;
  uint64_t unload_seen;        /* unload_word at the last clearing */
  uint64_t stack_lo, stack_hi; /* the thread's stack; stack_hi 0: not yet
                                * asked, 1: not known (libgcc walks) */
  /* counters */
  unsigned long records, full_walks, steps, full_records, no_walks;
  unsigned long rule_misses, libgcc_walks;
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
    sum_full_records, sum_threads, sum_threads_full, sum_no_walks,
    sum_rule_misses, sum_libgcc_walks;
/* the table of a thread that has no rules yet: one empty slot, never
 * written (a miss makes the thread's own table first) */
static cct_rule_t rules_none[1];
/* the main thread, if the library's start ran on it (stack_bounds) */
static pthread_t main_thread;
static int main_thread_known;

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
  if (syscall(SYS_gettid) == getpid()) {
    main_thread = pthread_self();
    main_thread_known = 1;
  }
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

static inline void walk_init(cct_walk_t *a, int i) {
  a->i = i;
  a->connected = 0;
  a->in_skip = 1;
  a->bad = PINSIGHT_CCT_MAX_FRAMES;
  a->steps = 0;
  a->n_new = 0;
}

/* One frame of the walk, innermost first. 1: the walk has met the
 * remembered stack and ends. */
static inline int walk_frame(cct_walk_t *a, uint64_t cfa, uint64_t ip) {
  if (ip == 0)
    return 0;
  if (a->in_skip) {
    if (walk_skips(a, (uintptr_t)ip))
      return 0;
    a->in_skip = 0;
  }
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
          return 1;
        }
      }
      /* live as remembered, but the stack differs further out: taken as a
       * new frame, and the walk goes on */
    }
    a->i--; /* the same slot: taken again below, or gone */
  }
  walk_push(a, cfa, ip);
  return 0;
}

static _Unwind_Reason_Code walk_cb(struct _Unwind_Context *uc, void *p) {
  return walk_frame(p, (uint64_t)_Unwind_GetCFA(uc),
                    (uint64_t)_Unwind_GetIP(uc))
             ? _URC_NORMAL_STOP
             : _URC_NO_REASON;
}

/* ---- the unwinder (x86-64) ---- */

#ifdef CCT_OWN_UNWIND
/* In libgcc_s (and in LLVM's libunwind), in no installed header: the FDE
 * of a code address, and in bases->func the start of its function. */
struct dwarf_eh_bases {
  void *tbase;
  void *dbase;
  void *func;
};
extern const void *_Unwind_Find_FDE(void *pc, struct dwarf_eh_bases *bases);

/* the registers of the x86-64 DWARF numbering that a rule is made of */
#define DW_RBP 6
#define DW_RSP 7
#define DW_RA 16

/* how a register is found in the caller's frame, as the CFI says */
enum { REG_NONE = 0, REG_SAME, REG_UNDEF, REG_OFFSET, REG_AT_RBP, REG_OTHER };

typedef struct {
  int64_t cfa_off;
  int cfa_reg; /* a DWARF register; -1: *(rbp + cfa_off); -2: none yet */
  int cfa_bad; /* an expression of another form */
  int how[3];  /* rbp, rsp, return address */
  int64_t off[3];
} cfi_row_t;

#define CFI_STACK 8
typedef struct {
  uint64_t code_align;
  int64_t data_align;
  const cfi_row_t *init; /* the row the CIE gives; NULL while it is run */
  int depth;             /* of the stack of DW_CFA_remember_state */
  cfi_row_t stack[CFI_STACK];
} cfi_ctx_t;

typedef struct {
  const uint8_t *p, *end;
  int bad;
} cfi_cur_t;

static uint64_t cfi_uleb(cfi_cur_t *c) {
  uint64_t v = 0;
  unsigned shift = 0;
  while (c->p < c->end) {
    uint8_t b = *c->p++;
    if (shift < 64)
      v |= (uint64_t)(b & 0x7f) << shift;
    shift += 7;
    if (!(b & 0x80))
      return v;
  }
  c->bad = 1;
  return 0;
}

static int64_t cfi_sleb(cfi_cur_t *c) {
  uint64_t v = 0;
  unsigned shift = 0;
  while (c->p < c->end) {
    uint8_t b = *c->p++;
    if (shift < 64)
      v |= (uint64_t)(b & 0x7f) << shift;
    shift += 7;
    if (!(b & 0x80)) {
      if (shift < 64 && (b & 0x40))
        v |= ~(uint64_t)0 << shift;
      return (int64_t)v;
    }
  }
  c->bad = 1;
  return 0;
}

static uint64_t cfi_bytes(cfi_cur_t *c, int n) {
  uint64_t v = 0;
  if (c->end - c->p < n) {
    c->bad = 1;
    c->p = c->end;
    return 0;
  }
  memcpy(&v, c->p, (size_t)n); /* little-endian */
  c->p += n;
  return v;
}

/* past a pointer of the encoding `enc` (DW_EH_PE_*) */
static void cfi_skip_encoded(cfi_cur_t *c, uint8_t enc) {
  if (enc == 0xff) /* omitted */
    return;
  if ((enc & 0x70) == 0x50) { /* aligned */
    c->bad = 1;
    return;
  }
  switch (enc & 0x0f) {
  case 0x00: /* absptr */
  case 0x04: /* udata8 */
  case 0x0c: /* sdata8 */
    cfi_bytes(c, 8);
    break;
  case 0x01:
    cfi_uleb(c);
    break;
  case 0x09:
    cfi_sleb(c);
    break;
  case 0x02:
  case 0x0a:
    cfi_bytes(c, 2);
    break;
  case 0x03:
  case 0x0b:
    cfi_bytes(c, 4);
    break;
  default:
    c->bad = 1;
  }
}

static void cfi_set(cfi_row_t *r, uint64_t reg, int how, int64_t off) {
  int k = reg == DW_RBP ? 0 : reg == DW_RSP ? 1 : reg == DW_RA ? 2 : -1;
  if (k >= 0) {
    r->how[k] = how;
    r->off[k] = off;
  }
}

static int cfi_restore(const cfi_ctx_t *x, cfi_row_t *r, uint64_t reg) {
  if (!x->init)
    return 0;
  int k = reg == DW_RBP ? 0 : reg == DW_RSP ? 1 : reg == DW_RA ? 2 : -1;
  if (k >= 0) {
    r->how[k] = x->init->how[k];
    r->off[k] = x->init->off[k];
  }
  return 1;
}

/* An expression block of the one form a rule takes: DW_OP_breg6 k, and
 * with `deref` a DW_OP_deref after it. */
static int cfi_expr_rbp(const uint8_t *p, uint64_t n, int deref, int64_t *k) {
  cfi_cur_t e = {p, p + n, 0};
  if (n < 2 || *e.p++ != 0x76) /* DW_OP_breg6 */
    return 0;
  *k = cfi_sleb(&e);
  if (deref && (e.p >= e.end || *e.p++ != 0x06)) /* DW_OP_deref */
    return 0;
  return !e.bad && e.p == e.end;
}

/* Runs CFI instructions as long as the location is at most t. 0: an
 * instruction that is not known, or a block that is cut short. */
static int cfi_run(cfi_ctx_t *x, cfi_cur_t *c, uint64_t *loc, uint64_t t,
                   cfi_row_t *r) {
  while (c->p < c->end && !c->bad) {
    uint8_t op = *c->p++;
    uint64_t reg, n;
    int64_t off;
    switch (op >> 6) {
    case 1: /* DW_CFA_advance_loc */
      *loc += (uint64_t)(op & 0x3f) * x->code_align;
      if (*loc > t)
        return 1;
      continue;
    case 2: /* DW_CFA_offset */
      off = (int64_t)cfi_uleb(c) * x->data_align;
      cfi_set(r, op & 0x3f, REG_OFFSET, off);
      continue;
    case 3: /* DW_CFA_restore */
      if (!cfi_restore(x, r, op & 0x3f))
        return 0;
      continue;
    }
    switch (op) {
    case 0x00: /* DW_CFA_nop */
      break;
    case 0x02: /* DW_CFA_advance_loc1, 2, 4 */
    case 0x03:
    case 0x04:
      *loc += cfi_bytes(c, op == 0x02 ? 1 : op == 0x03 ? 2 : 4) * x->code_align;
      if (*loc > t)
        return !c->bad;
      break;
    case 0x05: /* DW_CFA_offset_extended */
      reg = cfi_uleb(c);
      off = (int64_t)cfi_uleb(c) * x->data_align;
      cfi_set(r, reg, REG_OFFSET, off);
      break;
    case 0x06: /* DW_CFA_restore_extended */
      if (!cfi_restore(x, r, cfi_uleb(c)))
        return 0;
      break;
    case 0x07: /* DW_CFA_undefined */
      cfi_set(r, cfi_uleb(c), REG_UNDEF, 0);
      break;
    case 0x08: /* DW_CFA_same_value */
      cfi_set(r, cfi_uleb(c), REG_SAME, 0);
      break;
    case 0x09: /* DW_CFA_register */
      reg = cfi_uleb(c);
      cfi_uleb(c);
      cfi_set(r, reg, REG_OTHER, 0);
      break;
    case 0x0a: /* DW_CFA_remember_state: all rules, the cfa's too */
      if (x->depth == CFI_STACK)
        return 0;
      x->stack[x->depth++] = *r;
      break;
    case 0x0b: /* DW_CFA_restore_state */
      if (x->depth == 0)
        return 0;
      *r = x->stack[--x->depth];
      break;
    case 0x0c: /* DW_CFA_def_cfa */
      r->cfa_reg = (int)cfi_uleb(c);
      r->cfa_off = (int64_t)cfi_uleb(c);
      r->cfa_bad = 0;
      break;
    case 0x0d: /* DW_CFA_def_cfa_register: keeps the offset */
      if (r->cfa_reg == -1)
        r->cfa_bad = 1;
      r->cfa_reg = (int)cfi_uleb(c);
      break;
    case 0x0e: /* DW_CFA_def_cfa_offset: keeps the register */
      if (r->cfa_reg == -1)
        r->cfa_bad = 1;
      r->cfa_off = (int64_t)cfi_uleb(c);
      break;
    case 0x0f: /* DW_CFA_def_cfa_expression */
      n = cfi_uleb(c);
      if (c->bad || n > (uint64_t)(c->end - c->p))
        return 0;
      if (cfi_expr_rbp(c->p, n, 1, &off)) {
        r->cfa_reg = -1;
        r->cfa_off = off;
        r->cfa_bad = 0;
      } else {
        r->cfa_bad = 1;
      }
      c->p += n;
      break;
    case 0x10: /* DW_CFA_expression */
      reg = cfi_uleb(c);
      n = cfi_uleb(c);
      if (c->bad || n > (uint64_t)(c->end - c->p))
        return 0;
      if (reg == DW_RBP && cfi_expr_rbp(c->p, n, 0, &off))
        cfi_set(r, reg, REG_AT_RBP, off);
      else
        cfi_set(r, reg, REG_OTHER, 0);
      c->p += n;
      break;
    case 0x11: /* DW_CFA_offset_extended_sf */
      reg = cfi_uleb(c);
      off = cfi_sleb(c) * x->data_align;
      cfi_set(r, reg, REG_OFFSET, off);
      break;
    case 0x12: /* DW_CFA_def_cfa_sf */
      r->cfa_reg = (int)cfi_uleb(c);
      r->cfa_off = cfi_sleb(c) * x->data_align;
      r->cfa_bad = 0;
      break;
    case 0x13: /* DW_CFA_def_cfa_offset_sf */
      if (r->cfa_reg == -1)
        r->cfa_bad = 1;
      r->cfa_off = cfi_sleb(c) * x->data_align;
      break;
    case 0x14: /* DW_CFA_val_offset */
      reg = cfi_uleb(c);
      cfi_uleb(c);
      cfi_set(r, reg, REG_OTHER, 0);
      break;
    case 0x15: /* DW_CFA_val_offset_sf */
      reg = cfi_uleb(c);
      cfi_sleb(c);
      cfi_set(r, reg, REG_OTHER, 0);
      break;
    case 0x16: /* DW_CFA_val_expression */
      reg = cfi_uleb(c);
      n = cfi_uleb(c);
      if (c->bad || n > (uint64_t)(c->end - c->p))
        return 0;
      cfi_set(r, reg, REG_OTHER, 0);
      c->p += n;
      break;
    case 0x2e: /* DW_CFA_GNU_args_size: no matter for the cfa */
      cfi_uleb(c);
      break;
    case 0x2f: /* DW_CFA_GNU_negative_offset_extended */
      reg = cfi_uleb(c);
      off = -(int64_t)cfi_uleb(c) * x->data_align;
      cfi_set(r, reg, REG_OFFSET, off);
      break;
    default: /* DW_CFA_set_loc and what is not x86-64's */
      return 0;
    }
  }
  return !c->bad;
}

/* The start of a CIE's or an FDE's content (after its length) and, in
 * *end, its end. NULL: a 64-bit length, which .eh_frame does not have. */
static const uint8_t *cfi_entry(const uint8_t *p, const uint8_t **end) {
  uint32_t len;
  memcpy(&len, p, 4);
  if (len == 0xffffffffu)
    return NULL;
  *end = p + 4 + len;
  return p + 4;
}

/* The rule of code address t, from the CFI of its FDE, as libgcc unwinds:
 * every row whose location is at most t. */
static void rule_make(uint64_t t, cct_rule_t *out) {
  out->cfa_how = CCT_CFA_UNKNOWN;
  out->cfa_off = 0;
  out->bp_how = CCT_BP_SAME;
  out->bp_off = 0;
  struct dwarf_eh_bases bases;
  const uint8_t *fde = _Unwind_Find_FDE((void *)(uintptr_t)t, &bases);
  if (fde == NULL) {
    /* Code without CFI. libgcc decides: it goes on through a signal-return
     * stub that it knows by its bytes (musl's, a runtime's own), and ends
     * the walk anywhere else. Also what a stale rule usually leads to (see
     * "The unwinder" at the head of the file). */
    return;
  }
  const uint8_t *fde_end, *cie_end;
  const uint8_t *q = cfi_entry(fde, &fde_end);
  if (q == NULL)
    return;
  uint32_t cie_off;
  memcpy(&cie_off, q, 4);
  const uint8_t *cie = cfi_entry(q - cie_off, &cie_end);
  if (cie == NULL)
    return;

  /* the CIE */
  cfi_cur_t c = {cie, cie_end, 0};
  if (cfi_bytes(&c, 4) != 0) /* the id of a CIE */
    return;
  uint8_t version = (uint8_t)cfi_bytes(&c, 1);
  if (version != 1 && version != 3)
    return;
  const char *aug = (const char *)c.p;
  size_t aug_len = strnlen(aug, (size_t)(c.end - c.p));
  c.p += aug_len + 1;
  cfi_ctx_t x;
  x.code_align = cfi_uleb(&c);
  x.data_align = cfi_sleb(&c);
  uint64_t ra = version == 1 ? cfi_bytes(&c, 1) : cfi_uleb(&c);
  if (ra != DW_RA || c.bad)
    return;
  uint8_t fde_enc = 0; /* absptr */
  int has_z = aug[0] == 'z';
  if (has_z) {
    uint64_t n = cfi_uleb(&c);
    if (c.bad || n > (uint64_t)(c.end - c.p))
      return;
    const uint8_t *aug_end = c.p + n;
    for (size_t k = 1; k < aug_len; k++) {
      switch (aug[k]) {
      case 'R':
        fde_enc = (uint8_t)cfi_bytes(&c, 1);
        break;
      case 'L':
        cfi_bytes(&c, 1);
        break;
      case 'P':
        cfi_skip_encoded(&c, (uint8_t)cfi_bytes(&c, 1));
        break;
      case 'B': /* nothing for x86-64 */
      case 'G':
        break;
      default: /* 'S', a signal frame, and what is not known */
        return;
      }
    }
    if (c.bad)
      return;
    c.p = aug_end;
  } else if (aug_len != 0) {
    return;
  }
  cfi_row_t r;
  memset(&r, 0, sizeof(r));
  r.cfa_reg = -2;
  x.init = NULL;
  x.depth = 0;
  uint64_t loc = (uint64_t)(uintptr_t)bases.func;
  if (!cfi_run(&x, &c, &loc, ~(uint64_t)0, &r))
    return;
  cfi_row_t init = r;
  x.init = &init;
  x.depth = 0;

  /* the FDE: past its CIE pointer, the start and the length of its code,
   * and the augmentation data */
  cfi_cur_t f = {q + 4, fde_end, 0};
  cfi_skip_encoded(&f, fde_enc);
  cfi_skip_encoded(&f, fde_enc & 0x0f);
  if (has_z) {
    uint64_t n = cfi_uleb(&f);
    if (f.bad || n > (uint64_t)(f.end - f.p))
      return;
    f.p += n;
  }
  if (f.bad)
    return;
  loc = (uint64_t)(uintptr_t)bases.func;
  if (!cfi_run(&x, &f, &loc, t, &r))
    return;

  /* the row as a rule, or not */
  if (r.how[2] == REG_UNDEF) { /* no return address: the outermost frame */
    out->cfa_how = CCT_CFA_END;
    return;
  }
  if (r.how[2] != REG_OFFSET || r.off[2] != -8 || r.how[1] != REG_NONE ||
      r.cfa_bad || r.cfa_off < INT32_MIN || r.cfa_off > INT32_MAX)
    return;
  uint8_t how = r.cfa_reg == -1       ? CCT_CFA_RBP_DEREF
                : r.cfa_reg == DW_RSP ? CCT_CFA_RSP
                : r.cfa_reg == DW_RBP ? CCT_CFA_RBP
                                      : CCT_CFA_UNKNOWN;
  if (how == CCT_CFA_UNKNOWN)
    return;
  switch (r.how[0]) {
  case REG_NONE:
  case REG_SAME:
  case REG_UNDEF: /* libgcc keeps the value too */
    break;
  case REG_OFFSET:
  case REG_AT_RBP:
    if (r.off[0] < INT16_MIN || r.off[0] > INT16_MAX)
      return;
    out->bp_how = r.how[0] == REG_OFFSET ? CCT_BP_AT_CFA : CCT_BP_AT_RBP;
    out->bp_off = (int16_t)r.off[0];
    break;
  default:
    return;
  }
  out->cfa_off = (int32_t)r.cfa_off;
  out->cfa_how = how;
}

static inline unsigned int rule_hash(uint64_t t, unsigned int mask) {
  return (unsigned int)((t * 0x9e3779b97f4a7c15ull) >> 40) & mask;
}

static void rules_clear(pinsight_cct_t *s) {
  if (s->rules != rules_none && s->rules_used) {
    memset(s->rules, 0, ((size_t)s->rules_mask + 1) * sizeof(cct_rule_t));
    s->rules_used = 0;
  }
}

/* A code address without a rule: the rule is made and kept. NULL: no
 * memory for the table. */
static __attribute__((noinline)) const cct_rule_t *rule_miss(pinsight_cct_t *s,
                                                             uint64_t t) {
  unsigned int size = s->rules == rules_none ? 0 : s->rules_mask + 1;
  if (2 * (s->rules_used + 1) > size) { /* at most half full */
    if (size == CCT_RULES_MAX) {
      rules_clear(s);
    } else {
      unsigned int nsize = size ? 2 * size : CCT_RULES_MIN;
      cct_rule_t *n = calloc(nsize, sizeof(cct_rule_t));
      if (n == NULL)
        return NULL;
      for (unsigned int k = 0; k < size; k++) {
        if (s->rules[k].key == 0)
          continue;
        unsigned int h = rule_hash(s->rules[k].key, nsize - 1);
        while (n[h].key != 0)
          h = (h + 1) & (nsize - 1);
        n[h] = s->rules[k];
      }
      if (s->rules != rules_none)
        free(s->rules);
      s->rules = n;
      s->rules_mask = nsize - 1;
    }
  }
  unsigned int h = rule_hash(t, s->rules_mask);
  while (s->rules[h].key != 0)
    h = (h + 1) & s->rules_mask;
  cct_rule_t *r = &s->rules[h];
  rule_make(t, r);
  r->key = t;
  s->rules_used++;
  s->rule_misses++;
  return r;
}

static inline const cct_rule_t *rule_for(pinsight_cct_t *s, uint64_t t) {
  unsigned int h = rule_hash(t, s->rules_mask);
  for (;;) {
    const cct_rule_t *r = &s->rules[h];
    if (r->key == t)
      return r;
    if (r->key == 0)
      return rule_miss(s, t);
    h = (h + 1) & s->rules_mask;
  }
}

/* The bounds of the thread's stack. The main thread's top is the page above
 * __libc_stack_end, the value glibc's pthread_getattr_np gives, which for
 * this thread reads /proc/self/maps to find the bottom (milliseconds in a
 * process with thousands of mappings); its bottom is taken from the stack's
 * limit instead. If the bounds cannot be had, stack_hi is 1 (every walk is
 * libgcc's) until the next manifest burst, when they are asked again. */
extern void *__libc_stack_end;

static __attribute__((noinline)) void stack_bounds(pinsight_cct_t *s) {
  s->stack_lo = 0;
  s->stack_hi = 1; /* not known */
  if (main_thread_known && pthread_equal(pthread_self(), main_thread) &&
      syscall(SYS_gettid) == getpid()) {
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t hi = ((uint64_t)(uintptr_t)__libc_stack_end & ~(page - 1)) + page;
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
        (uint64_t)rl.rlim_cur < hi)
      s->stack_lo = hi - (uint64_t)rl.rlim_cur;
    s->stack_hi = hi;
    return;
  }
  pthread_attr_t attr;
  void *addr;
  size_t size;
  if (pthread_getattr_np(pthread_self(), &attr) != 0)
    return;
  if (pthread_attr_getstack(&attr, &addr, &size) == 0 && size > 0) {
    s->stack_lo = (uint64_t)(uintptr_t)addr;
    s->stack_hi = (uint64_t)(uintptr_t)addr + size;
  }
  pthread_attr_destroy(&attr);
}

/* The walk with the rules, from the frame whose registers pc, sp and bp
 * are (its pc an instruction, not a return address). 1: done, the stack
 * ended or met the remembered one. 0: a frame the rules cannot follow,
 * from which nothing of `a` is to be kept (the record walks with libgcc).
 *   Each read of the stack is between sp, where the walk starts, and the
 * top of the thread's stack, and each frame's cfa is above the one before:
 * a wrong rule gives a wrong path, but no read outside the stack and no
 * walk without end. A walk that starts on another stack (a signal
 * handler's, a coroutine's) is libgcc's. */
static int own_walk(cct_walk_t *a, pinsight_cct_t *s, uint64_t pc, uint64_t sp,
                    uint64_t bp) {
  if (__builtin_expect(s->stack_hi == 0, 0))
    stack_bounds(s);
  const uint64_t lo = sp, hi = s->stack_hi;
  if (sp >= hi || sp < s->stack_lo)
    return 0; /* another stack than the thread's (or its bounds not known) */
  const uint64_t span = hi - lo - 8; /* a word at x is read if x - lo <= span */
  uint64_t t = pc;
  for (;;) {
    if (walk_frame(a, sp, pc))
      return 1;
    const cct_rule_t *r = rule_for(s, t);
    if (__builtin_expect(r == NULL, 0))
      return 0;
    uint64_t cfa, at;
    switch (r->cfa_how) {
    case CCT_CFA_RSP:
      cfa = sp + (uint64_t)(int64_t)r->cfa_off;
      break;
    case CCT_CFA_RBP:
      cfa = bp + (uint64_t)(int64_t)r->cfa_off;
      break;
    case CCT_CFA_RBP_DEREF:
      at = bp + (uint64_t)(int64_t)r->cfa_off;
      if (at - lo > span)
        return 0;
      cfa = *(const uint64_t *)(uintptr_t)at;
      break;
    case CCT_CFA_END:
      return 1;
    default:
      return 0;
    }
    if (cfa < sp + 8 || cfa > hi)
      return 0;
    uint64_t ra = *(const uint64_t *)(uintptr_t)(cfa - 8);
    if (r->bp_how != CCT_BP_SAME) {
      at = (r->bp_how == CCT_BP_AT_CFA ? cfa : bp) +
           (uint64_t)(int64_t)r->bp_off;
      if (at - lo > span)
        return 0;
      bp = *(const uint64_t *)(uintptr_t)at;
    }
    sp = cfa;
    pc = ra;
    if (pc == 0)
      return 0; /* libgcc ends there, after a right rule; after a stale one
                 * it has the path */
    t = pc - 1; /* the call, not the instruction after it (which can be the
                 * next function's after a call that does not return) */
  }
}

/* ---- unloads: PInsight's dlclose ----
 * A rule is kept by its code address, so a library that is unloaded, and
 * another one that is then loaded at its addresses, would be unwound by
 * the rules of the first. PInsight defines dlclose: it calls the next one
 * (the C library's) and counts the unloads, and every thread compares the
 * count before a walk and makes its rules again when it moved.
 *   unload_word: the high 32 bits are the dlclose calls under way, the low
 * 32 bits the unloads done. A walk that sees a call under way is libgcc's
 * and makes no rule (from the start of the call to its end the loader can
 * map another library into the freed addresses); one that sees the low
 * half moved drops its rules. A dlclose that unloads nothing (the library
 * is still referenced) leaves the word as it was, so the rules stay. The
 * loader's count of unloads (dlpi_subs) tells which it was.
 *   This dlclose is the program's when PInsight is preloaded or linked
 * (before the C library in the order of symbol lookup), the cases in which
 * PInsight itself cannot be unloaded by it. Unloads it does not see (a
 * PInsight loaded only by libomp or by the CUDA driver, the C library's own
 * unloads of its conversion modules, code a JIT frees and fills again) are
 * left to the clearing after each manifest burst. */
static uint64_t unload_word;
static int (*next_dlclose)(void *);

static int subs_cb(struct dl_phdr_info *info, size_t size, void *arg) {
  if (size >=
      offsetof(struct dl_phdr_info, dlpi_subs) + sizeof(info->dlpi_subs))
    *(unsigned long long *)arg = info->dlpi_subs;
  return 1; /* the first object is enough: the count is the loader's */
}

static unsigned long long loader_unloads(void) {
  unsigned long long n = 0;
  dl_iterate_phdr(subs_cb, &n);
  return n;
}

static int pinsight_dlclose(void *handle) {
  int (*next)(void *) = __atomic_load_n(&next_dlclose, __ATOMIC_ACQUIRE);
  if (next == NULL) {
    next = (int (*)(void *))dlsym(RTLD_NEXT, "dlclose");
    if (next == NULL)
      return -1;
    __atomic_store_n(&next_dlclose, next, __ATOMIC_RELEASE);
  }
  unsigned long long before = loader_unloads();
  __atomic_fetch_add(&unload_word, (uint64_t)1 << 32, __ATOMIC_ACQ_REL);
  int ret = next(handle);
  uint64_t done = loader_unloads() != before ? 1 : 0;
  __atomic_fetch_add(&unload_word, done - ((uint64_t)1 << 32),
                     __ATOMIC_ACQ_REL);
  return ret;
}
int dlclose(void *handle) __attribute__((alias("pinsight_dlclose")));
#endif /* CCT_OWN_UNWIND */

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
  /* The object that threads share when there was no memory for their own
   * (tid 0, pinsight_thread.c): no calling context, its state would be
   * written by several threads at once. */
  if (t->tid == 0)
    return NULL;
  pinsight_cct_t *s = calloc(1, sizeof(*s));
  if (s) {
    s->base = &s->root;
    s->rules = rules_none;
    s->rules_mask = 0;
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
  int i0;
  if (s->depth == 0 || s->walk_burst != burst) {
    i0 = -1; /* match nothing: the whole stack is new */
    if (s->walk_burst != burst) {
#ifdef CCT_OWN_UNWIND
      /* A library unloaded since and another at its addresses would use
       * the rules of the first; the rules are made again. Stack bounds
       * that could not be had are asked again. */
      rules_clear(s);
      if (s->stack_hi == 1)
        s->stack_hi = 0;
#endif
      s->walk_burst = burst;
    }
    s->full_walks++;
  } else {
    i0 = s->depth - 1;
  }
  walk_init(&a, i0);
#ifdef CCT_OWN_UNWIND
  /* This frame's registers, at one place in it: the walk starts here, and
   * the rule of this place says where this frame's caller is. */
  uint64_t pc, sp, bp;
  __asm__ volatile("lea 0(%%rip), %0\n\t"
                   "mov %%rsp, %1\n\t"
                   "mov %%rbp, %2"
                   : "=r"(pc), "=r"(sp), "=r"(bp));
  /* A library unloaded since the last walk: the rules are made again; an
   * unload under way: libgcc's walk (see "unloads" above). */
  int own = 1;
  uint64_t uw = __atomic_load_n(&unload_word, __ATOMIC_ACQUIRE);
  if (__builtin_expect(uw != s->unload_seen, 0)) {
    if (uw >> 32) {
      own = 0;
    } else {
      rules_clear(s);
      s->unload_seen = uw;
    }
  }
  if (!own || !own_walk(&a, s, pc, sp, bp)) {
    walk_init(&a, i0);
    s->libgcc_walks++;
    _Unwind_Backtrace(walk_cb, &a);
  }
#else
  _Unwind_Backtrace(walk_cb, &a);
#endif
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
  __atomic_fetch_add(&sum_rule_misses, s->rule_misses, __ATOMIC_RELAXED);
  __atomic_fetch_add(&sum_libgcc_walks, s->libgcc_walks, __ATOMIC_RELAXED);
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
  if (s->rules != rules_none)
    free(s->rules);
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
  unsigned int unloads = 0;
#ifdef CCT_OWN_UNWIND
  unloads = (unsigned int)__atomic_load_n(&unload_word, __ATOMIC_RELAXED);
#endif
  if (getenv("PINSIGHT_CALLING_CONTEXT_STATS") && sum_threads)
    fprintf(stderr,
            "PInsight: calling context: %lu thread(s), %lu record(s), %lu "
            "node(s), %lu walk(s) of a whole stack, %.2f frames walked per "
            "record, %lu record(s) without a walk, %lu frame rule(s) made, "
            "%lu walk(s) by libgcc, %u unload(s) seen\n",
            sum_threads, sum_records, sum_nodes, sum_full_walks,
            sum_records ? (double)sum_steps / (double)sum_records : 0.0,
            sum_no_walks, sum_rule_misses, sum_libgcc_walks, unloads);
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
