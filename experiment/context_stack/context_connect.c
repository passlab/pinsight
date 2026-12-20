/*
 * context_connect.c — see context_connect.h. Standalone experiment; written
 * so the core can be lifted into src/backtrace.c mostly unchanged.
 *
 * Unwinder: _Unwind_Backtrace (libgcc — what glibc backtrace() is built on,
 * already linked everywhere). One callback per frame; returning a code other
 * than _URC_NO_REASON terminates the walk — that is what makes "unwind only
 * until it connects" possible with zero new dependencies. _Unwind_GetIP /
 * _Unwind_GetCFA give the (ip, cfa) pair per step.
 *
 * Connect = merge of two CFA-sorted sequences (CFAs are monotonic in depth;
 * stack grows down, so unwinding leaf->root sees INCREASING CFAs, and the
 * cached array root->leaf has DECREASING CFAs). Per live frame, against the
 * cached leaf end:
 *   cached cfa <  live cfa            -> cached frame is gone: pop it
 *   cached cfa == live cfa, ip ==     -> CONNECTED: stop the walk
 *   cached cfa == live cfa, ip !=     -> stack slot reused: pop, keep going
 *   otherwise (live deeper than any)  -> live frame is NEW: collect, step
 * The cut is pure truncation: all removals are above the connect point.
 *
 * Tool-frame skip: the walk's top frames are the tool's own (here:
 * ctx_connect / the test's record_event; in pinsight: libpinsight frames).
 * Cached, they would churn on every record and destroy the steady state.
 * We skip while dladdr(ip).dli_saddr matches a registered tool function
 * (production would use libpinsight's address range instead).
 */
#define _GNU_SOURCE
#include "context_connect.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unwind.h>

static __thread ctx_frame_t cached[CTX_MAX_FRAMES];
static __thread int cached_depth = 0;
static __thread unsigned resync_n = 256;
static __thread unsigned rec_counter = 0;
static __thread uint16_t seq = 0;
static __thread ctx_stats_t stats;

#define MAX_TOOL_FNS 8
static void *tool_fns[MAX_TOOL_FNS];
static int n_tool_fns = 0;

void ctx_register_tool_fn(void *fn_addr) {
  if (n_tool_fns < MAX_TOOL_FNS)
    tool_fns[n_tool_fns++] = fn_addr;
}

/* A frame is a tool frame if its IP resolves into a registered function.
 * Only the walk's top 2-3 frames ever get here with in_skip set, so the
 * dladdr cost is ~2 calls per record. */
static int is_tool_frame(uint64_t ip) {
  Dl_info info;
  if (!dladdr((void *)(uintptr_t)ip, &info) || !info.dli_saddr)
    return 0;
  for (int i = 0; i < n_tool_fns; i++)
    if (info.dli_saddr == tool_fns[i])
      return 1;
  return 0;
}

/* ---------------- full walk (ground truth; no cache) ---------------- */

struct full_arg {
  ctx_frame_t rev[CTX_MAX_FRAMES]; /* leaf->root as walked */
  int n;
  int in_skip;
};

static _Unwind_Reason_Code full_cb(struct _Unwind_Context *uc, void *p) {
  struct full_arg *a = p;
  uint64_t ip = (uint64_t)_Unwind_GetIP(uc);
  uint64_t cfa = (uint64_t)_Unwind_GetCFA(uc);
  if (ip == 0)
    return _URC_NO_REASON;
  if (a->in_skip) {
    if (is_tool_frame(ip))
      return _URC_NO_REASON;
    a->in_skip = 0;
  }
  if (a->n < CTX_MAX_FRAMES) {
    a->rev[a->n].cfa = cfa;
    a->rev[a->n].ip = ip;
    a->n++;
  }
  return _URC_NO_REASON;
}

int ctx_full_walk(ctx_frame_t *buf, int max) {
  struct full_arg a = {.n = 0, .in_skip = 1};
  _Unwind_Backtrace(full_cb, &a);
  int n = a.n < max ? a.n : max;
  for (int i = 0; i < n; i++) /* reverse to root->leaf */
    buf[i] = a.rev[a.n - 1 - i];
  return n;
}

/* ---------------- the connect ---------------- */

/*
 * ABA hazard found by this experiment (see README): a (cfa, ip) match can be
 * a DIFFERENT activation that reoccupied the same stack slot and sits at the
 * same call site — systematic under regular recursion with unrolled call
 * sites — while a frame BELOW it has advanced to a new call site (its
 * resume-IP moved). A single-frame match would stop there and keep the stale
 * IP below. Remedy: CONFIRMATION — a candidate connect must be followed by
 * K-1 further consecutive cached matches before the walk stops. The frame
 * that advanced is by definition a mismatch, and it sits directly below the
 * rebuilt subtree, so small K kills the systematic case. Cost: +(K-1) unwind
 * steps per record. Residual ABA (K-deep aligned rebuilds) is healed by
 * resync within N records, and is a wrong call SITE inside the correct
 * function, never a wrong function at the matched frame.
 */
#ifndef CTX_CONFIRM_K
#define CTX_CONFIRM_K 3
#endif

struct conn_arg {
  int i;        /* cursor into cached[], from the leaf end */
  int connected;
  int popped;
  int in_skip;
  int n_new;
  int cand;     /* candidate connect index into cached[], -1 = none */
  int pending;  /* consecutive matches confirming the candidate */
  ctx_frame_t new_rev[CTX_MAX_FRAMES]; /* entered frames, leaf->root */
};

static void flush_pending(struct conn_arg *a) {
  /* confirmation failed: the pending matched frames are ambiguous — pop
   * their cached entries and re-enter the (identical) live values, so the
   * walk continues below them */
  for (int k = 0; k < a->pending; k++) {
    int idx = a->cand - k;
    if (a->n_new < CTX_MAX_FRAMES)
      a->new_rev[a->n_new++] = cached[idx];
    a->popped++;
  }
  a->i = a->cand - a->pending;
  a->cand = -1;
  a->pending = 0;
}

static _Unwind_Reason_Code conn_cb(struct _Unwind_Context *uc, void *p) {
  struct conn_arg *a = p;
  uint64_t ip = (uint64_t)_Unwind_GetIP(uc);
  uint64_t cfa = (uint64_t)_Unwind_GetCFA(uc);
  if (ip == 0)
    return _URC_NO_REASON;
  if (a->in_skip) {
    if (is_tool_frame(ip)) {
      stats.skipped_frames++;
      return _URC_NO_REASON;
    }
    a->in_skip = 0;
  }
  stats.unwind_steps++;

  if (a->cand >= 0) { /* confirming a candidate connect */
    int j = a->cand - a->pending;
    if (j < 0) { /* ran past the root while confirming: fully matched */
      a->connected = 1;
      return _URC_NORMAL_STOP;
    }
    if (cached[j].cfa == cfa && cached[j].ip == ip) {
      if (++a->pending >= CTX_CONFIRM_K) {
        a->connected = 1; /* keep cached[0..cand] */
        return _URC_NORMAL_STOP;
      }
      return _URC_NO_REASON;
    }
    flush_pending(a); /* fall through: process this frame normally */
  }

  /* cached frames deeper than the live one are gone */
  while (a->i >= 0 && cached[a->i].cfa < cfa) {
    a->i--;
    a->popped++;
  }
  if (a->i >= 0 && cached[a->i].cfa == cfa) {
    if (cached[a->i].ip == ip) {
      a->cand = a->i; /* candidate; confirm with K-1 more frames */
      a->pending = 1;
      if (CTX_CONFIRM_K <= 1 || a->cand == 0) {
        a->connected = 1;
        return _URC_NORMAL_STOP;
      }
      return _URC_NO_REASON;
    }
    a->i--; /* slot reused by a new call */
    a->popped++;
  }
  if (a->n_new < CTX_MAX_FRAMES) {
    a->new_rev[a->n_new].cfa = cfa;
    a->new_rev[a->n_new].ip = ip;
    a->n_new++;
  }
  return _URC_NO_REASON;
}

void ctx_thread_init(unsigned resync_period) {
  cached_depth = 0;
  resync_n = resync_period ? resync_period : 256;
  rec_counter = 0;
  seq = 0;
  memset(&stats, 0, sizeof stats);
}

/* The walk, the cut and the append: what both variants share. On return the
 * cache is the live stack; a->new_rev[0..a->n_new-1] holds the frames found
 * new (leaf->root), *n_new_out of them were appended after `kept` cached
 * frames. The fields of `a` are set one by one: an initializer would clear
 * the 8 KB of new_rev at every record. Always inlined: the
 * tool-frame skip knows the two entry functions by name, a frame of its own
 * for this function would not be skipped. */
static inline __attribute__((always_inline)) int
connect_core(struct conn_arg *a, int *want_resync, int *n_new_out,
             int *truncated_out) {
  a->i = *want_resync ? -1 : cached_depth - 1; /* -1: match nothing */
  a->connected = 0;
  a->popped = 0;
  a->in_skip = 1;
  a->n_new = 0;
  a->cand = -1;
  a->pending = 0;
  _Unwind_Backtrace(conn_cb, a);

  if (!a->connected && a->cand >= 0)
    flush_pending(a); /* walk ended mid-confirmation: keep those frames */
  if (!a->connected && a->i >= 0) {
    /* walk ended (end of stack) without connecting: remaining cached
     * frames are stale — forced resync */
    a->popped += a->i + 1;
    a->i = -1;
    stats.forced_resyncs++;
    *want_resync = 1;
  }

  int kept = a->i + 1;
  int n_new = a->n_new;
  *truncated_out = 0;
  if (kept + n_new > CTX_MAX_FRAMES) { /* cap: drop root-most new frames */
    n_new = CTX_MAX_FRAMES - kept;
    *truncated_out = 1;
  }
  for (int k = 0; k < n_new; k++) /* append entered, reversed to root->leaf */
    cached[kept + k] = a->new_rev[a->n_new - 1 - k];
  cached_depth = kept + n_new;
  *n_new_out = n_new;

  stats.records++;
  if (*want_resync)
    stats.resyncs++;
  stats.popped_total += a->popped;
  stats.entered_total += n_new;
  return kept;
}

void ctx_connect(ctx_delta_t *out) {
  rec_counter++;
  int prev_depth = cached_depth;
  int want_resync =
      (resync_n == 1) || (rec_counter % resync_n == 0) || cached_depth == 0;
  int n_new, truncated;
  struct conn_arg a;
  connect_core(&a, &want_resync, &n_new, &truncated);

  out->seq = seq++;
  out->resync = want_resync ? 1 : 0;
  out->truncated = (uint8_t)truncated;
  /* on a resync the delta fields are informational (replay REPLACES the
   * stack); report popped = whole previous path for self-description */
  out->popped = (uint16_t)(want_resync ? prev_depth : a.popped);
  out->n_entered = (uint16_t)n_new;
  for (int k = 0; k < n_new; k++)
    out->entered[k] = a.new_rev[a.n_new - 1 - k].ip;
}

/* ---------------- the tree variant (2026-12-19) ----------------
 *
 * The same walk and the same cache; what the record carries is different.
 * Each thread keeps a tree of the paths it has had. A node is one frame (its
 * return address) below its parent's frame; the cache holds, next to each
 * (cfa, ip), the node of that frame. A record carries the id of the node of
 * its innermost frame, 4 bytes, and no record depends on another record.
 * What a reader needs besides is the definition of each node (id, parent id,
 * ip). A definition is written before the first record that uses the node,
 * and again after ctx_defs_epoch_advance(), which stands for a manifest
 * burst: the mark of a node is the epoch in which its definition was last
 * written, as the mark of a code object in pysysmon_sampler.c. A node whose
 * mark is the current epoch has all its ancestors marked, so the test of
 * the steady state is one comparison.
 *
 * Ids are never used again: a thread takes them in blocks from one counter
 * of the process, so a definition found anywhere in a trace holds for every
 * record of that id, before or after it.
 *
 * There is no periodic full walk. The cache is rebuilt from a full walk at
 * a thread's first record of each epoch (and when a walk does not connect),
 * which bounds what a wrong match can leave behind.
 */
struct ctx_node {
  uint64_t ip;
  struct ctx_node *parent;
  struct ctx_node *child;   /* first child */
  struct ctx_node *sibling; /* next child of the parent */
  uint32_t id;
  uint32_t mark; /* epoch of the last definition written; 0 = never */
};

#define CTX_NODE_CHUNK 1024
#define CTX_ID_BLOCK 256
static _Atomic uint32_t id_next_global = 1; /* 0 is the root of every thread */
static _Atomic uint32_t defs_epoch = 1;
static __thread struct ctx_node *cached_node[CTX_MAX_FRAMES];
static __thread struct ctx_node root_node;
static __thread struct ctx_node *chunk;
static __thread int chunk_used = CTX_NODE_CHUNK;
static __thread uint32_t id_next, id_end;
static __thread uint32_t epoch_seen;
static __thread unsigned long n_nodes, n_lookups, n_lookup_steps;

void ctx_defs_epoch_advance(void) { defs_epoch++; }
unsigned long ctx_node_count(void) { return n_nodes; }
double ctx_lookup_steps(void) {
  return n_lookups ? (double)n_lookup_steps / n_lookups : 0.0;
}

static struct ctx_node *node_child(struct ctx_node *p, uint64_t ip) {
  struct ctx_node *prev = NULL, *c;
  n_lookups++;
  for (c = p->child; c; prev = c, c = c->sibling) {
    n_lookup_steps++;
    if (c->ip == ip) {
      if (prev) { /* move to the front: the next lookup is likely the same */
        prev->sibling = c->sibling;
        c->sibling = p->child;
        p->child = c;
      }
      return c;
    }
  }
  if (chunk_used == CTX_NODE_CHUNK) { /* never freed in the experiment */
    chunk = malloc(CTX_NODE_CHUNK * sizeof *chunk);
    chunk_used = 0;
  }
  if (id_next == id_end) {
    id_next = atomic_fetch_add(&id_next_global, CTX_ID_BLOCK);
    id_end = id_next + CTX_ID_BLOCK;
  }
  c = &chunk[chunk_used++];
  c->ip = ip;
  c->parent = p;
  c->child = NULL;
  c->sibling = p->child;
  p->child = c;
  c->id = id_next++;
  c->mark = 0;
  n_nodes++;
  return c;
}

uint32_t ctx_connect_node(ctx_defs_t *defs) {
  uint32_t epoch = atomic_load_explicit(&defs_epoch, memory_order_relaxed);
  int want_resync = cached_depth == 0 || epoch_seen != epoch;
  epoch_seen = epoch;
  int n_new, truncated;
  struct conn_arg a;
  int kept = connect_core(&a, &want_resync, &n_new, &truncated);

  struct ctx_node *n = kept ? cached_node[kept - 1] : &root_node;
  for (int k = 0; k < n_new; k++) {
    n = node_child(n, cached[kept + k].ip);
    cached_node[kept + k] = n;
  }
  defs->n = 0;
  defs->truncated = truncated;
  uint32_t id = n->id;
  for (; n != &root_node && n->mark != epoch; n = n->parent) {
    defs->d[defs->n].id = n->id;
    defs->d[defs->n].parent = n->parent->id;
    defs->d[defs->n].ip = n->ip;
    defs->n++;
    n->mark = epoch;
  }
  return id;
}

int ctx_cached_depth(void) { return cached_depth; }
const ctx_frame_t *ctx_cached_stack(void) { return cached; }
const ctx_stats_t *ctx_stats(void) { return &stats; }
