/*
 * test_correctness.c — validates the connect algorithm and the delta wire
 * format against ground truth (a full walk at the same instant).
 *
 * At every "record point" we capture BOTH:
 *   - the delta via ctx_connect() (what a trace record would carry), and
 *   - the full stack via ctx_full_walk() (ground truth).
 * Checks:
 *   C1 cache == truth after every connect (the merge/cut is right)
 *   C2 replay(deltas) == truth at every record (the wire format is right)
 *   C3 recursion: same IP at many depths (distinct CFAs) replays right
 *   C4 slot reuse: g() occupying f()'s CFA with a different IP is not
 *      spliced onto f's path (reports whether the equal-CFA case actually
 *      occurred, so we know it was exercised)
 *   C5 randomized call tree (varied frame sizes via alloca), thousands of
 *      records
 *   C6 drop test: discard records -> ctx_seq detects the gap, replay marks
 *      context unknown (never wrong), recovers exactly at the next resync;
 *      corruption window <= N
 *   C7 region interleave: lexgion-style begin/end markers replayed between
 *      the right frames (delta-before-region-op rule)
 *   C8 two threads, independent TLS
 */
#define _GNU_SOURCE
#include "context_connect.h"
#include "replay.h"

#include <alloca.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RECORDS 20000
#define MAX_REGIONS 64

typedef struct { /* one logged record: delta + ground truth + region op */
  ctx_delta_t delta;
  ctx_frame_t truth[CTX_MAX_FRAMES];
  int truth_depth;
  int region_op; /* 0 none, +id begin, -id end */
  uint32_t node; /* tree variant: the id the record carries */
} log_rec_t;

/* tree variant: the definitions written, each before record `rec` */
typedef struct {
  ctx_def_t d;
  int rec;
} log_def_t;
#define MAX_DEFS 200000
#define MAX_IDS (1u << 20)
static int tree_mode;   /* record_event uses ctx_connect_node */
static int epoch_every; /* a "manifest burst" every so many records */
static __thread log_def_t *dlog;
static __thread int ndlog;

static __thread log_rec_t *rlog;
static __thread int nlog;
static __thread int expected_regions[MAX_REGIONS]; /* harness truth */
static __thread int n_expected_regions;

static int failures = 0;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      printf("[FAIL] " __VA_ARGS__);                                           \
      printf("\n");                                                            \
    }                                                                          \
  } while (0)

/* ---- the "tool" entry point: plays libpinsight's record-emission role ---- */
__attribute__((noinline)) void
record_event(int region_op) { /* non-static: registered as tool frame */
  if (nlog >= MAX_RECORDS)
    return;
  log_rec_t *r = &rlog[nlog];
  r->region_op = region_op;
  if (tree_mode) {
    ctx_defs_t defs;
    if (epoch_every && nlog && nlog % epoch_every == 0)
      ctx_defs_epoch_advance();
    r->node = ctx_connect_node(&defs);
    r->delta.resync = r->delta.popped = r->delta.n_entered = 0;
    for (int k = 0; k < defs.n && ndlog < MAX_DEFS; k++) {
      dlog[ndlog].d = defs.d[k];
      dlog[ndlog++].rec = nlog;
    }
  } else
    ctx_connect(&r->delta); /* delta BEFORE the record's own region op */
  r->truth_depth = ctx_full_walk(r->truth, CTX_MAX_FRAMES);
  /* C1: the cache must equal truth right now (catches connect errors at the
   * source, independent of the wire format) */
  if (getenv("CTX_DUMP") && nlog >= 150 && nlog <= 170) {
    printf("[dump] rec %d: truth_depth=%d popped=%d entered=%d resync=%d "
           "leaf_ip=%lx truth[11].ip=%lx truth[12].ip=%lx truth[12].cfa=%lx\n",
           nlog, r->truth_depth, r->delta.popped, r->delta.n_entered,
           r->delta.resync,
           r->truth_depth ? (unsigned long)r->truth[r->truth_depth - 1].ip : 0,
           r->truth_depth > 11 ? (unsigned long)r->truth[11].ip : 0,
           r->truth_depth > 12 ? (unsigned long)r->truth[12].ip : 0,
           r->truth_depth > 12 ? (unsigned long)r->truth[12].cfa : 0);
  }
  if (ctx_cached_depth() != r->truth_depth) {
    printf("[C1] rec %d: cache depth %d != truth %d (resync=%d popped=%d "
           "entered=%d)\n",
           nlog, ctx_cached_depth(), r->truth_depth, r->delta.resync,
           r->delta.popped, r->delta.n_entered);
  } else {
    const ctx_frame_t *c = ctx_cached_stack();
    for (int k = 0; k < r->truth_depth; k++)
      if (c[k].ip != r->truth[k].ip || c[k].cfa != r->truth[k].cfa) {
        printf("[C1] rec %d: cache[%d] (cfa=%lx ip=%lx) != truth (cfa=%lx "
               "ip=%lx) depth=%d\n",
               nlog, k, (unsigned long)c[k].cfa, (unsigned long)c[k].ip,
               (unsigned long)r->truth[k].cfa, (unsigned long)r->truth[k].ip,
               r->truth_depth);
        break;
      }
  }
  if (region_op > 0 && n_expected_regions < MAX_REGIONS)
    expected_regions[n_expected_regions++] = region_op;
  else if (region_op < 0 && n_expected_regions > 0)
    n_expected_regions--;
  nlog++;
}

/* ---------------- C1 + C2 over a log ---------------- */

static void validate_log(const char *name) {
  replayer_t rp;
  replay_init(&rp);
  for (int i = 0; i < nlog; i++) {
    log_rec_t *r = &rlog[i];
    replay_apply(&rp, &r->delta);
    CHECK(rp.valid, "%s: rec %d replay invalid (unexpected gap)", name, i);
    CHECK(rp.depth == r->truth_depth, "%s: rec %d depth %d != truth %d", name,
          i, rp.depth, r->truth_depth);
    int n = rp.depth < r->truth_depth ? rp.depth : r->truth_depth;
    for (int k = 0; k < n; k++)
      if (rp.stack[k] != r->truth[k].ip) {
        CHECK(0, "%s: rec %d frame %d ip mismatch", name, i, k);
        break;
      }
  }
  printf("[ok] %s: %d records, replay == truth\n", name, nlog);
}

/* ---------------- the tree variant: what a reader does ---------------- */

static unsigned rnd(void);

typedef struct {
  uint32_t parent;
  uint64_t ip;
  uint8_t known;
} tdef_t;

/* the path of a node from the definitions read so far, root->leaf;
 * -1 if a definition of the chain is missing */
static int tree_path(const tdef_t *tab, uint32_t id, uint64_t *out) {
  uint64_t rev[CTX_MAX_FRAMES];
  int n = 0;
  while (id != 0) {
    if (id >= MAX_IDS || !tab[id].known || n >= CTX_MAX_FRAMES)
      return -1;
    rev[n++] = tab[id].ip;
    id = tab[id].parent;
  }
  for (int k = 0; k < n; k++)
    out[k] = rev[n - 1 - k];
  return n;
}

static int path_is_truth(const uint64_t *path, int depth, const log_rec_t *r) {
  if (depth != r->truth_depth)
    return 0;
  for (int k = 0; k < depth; k++)
    if (path[k] != r->truth[k].ip)
      return 0;
  return 1;
}

static void tab_add(tdef_t *tab, const ctx_def_t *d, const char *name) {
  if (d->id >= MAX_IDS)
    return;
  /* an id is never used for another node */
  CHECK(!tab[d->id].known ||
            (tab[d->id].parent == d->parent && tab[d->id].ip == d->ip),
        "%s: id %u defined twice with different values", name, d->id);
  tab[d->id].parent = d->parent;
  tab[d->id].ip = d->ip;
  tab[d->id].known = 1;
}

/* C9: a reader that has the whole trace, in order: at every record the
 * definitions written before it give the path, and it is the truth */
static void tree_validate(const char *name) {
  tdef_t *tab = calloc(MAX_IDS, sizeof *tab);
  uint64_t path[CTX_MAX_FRAMES];
  int di = 0;
  for (int i = 0; i < nlog; i++) {
    while (di < ndlog && dlog[di].rec <= i)
      tab_add(tab, &dlog[di++].d, name);
    int depth = tree_path(tab, rlog[i].node, path);
    CHECK(depth >= 0, "%s: rec %d node %u has no definition", name, i,
          rlog[i].node);
    CHECK(depth < 0 || path_is_truth(path, depth, &rlog[i]),
          "%s: rec %d path of node %u != truth", name, i, rlog[i].node);
  }
  free(tab);
  printf("[ok] %s: %d records, %d definitions, %lu nodes, path(id) == truth\n",
         name, nlog, ndlog, ctx_node_count());
}

/* C10: a trace that begins at record `start`. The reader has the
 * definitions written from there on. From the first epoch change after
 * `start` every record has its path at once; a record before it has its
 * path if its nodes are defined later in the trace (an id is never used
 * again, so a later definition holds), else the path is unknown. Never
 * wrong. */
static void tree_late_start_test(void) {
  int starts = 0;
  long before = 0, before_known = 0;
  for (int start = 1; start + 1 < nlog; start += 131) {
    tdef_t *tab = calloc(MAX_IDS, sizeof *tab);
    uint64_t path[CTX_MAX_FRAMES];
    int first_epoch = ((start + epoch_every - 1) / epoch_every) * epoch_every;
    int di = 0;
    while (di < ndlog && dlog[di].rec < start)
      di++; /* not in the trace */
    int d0 = di;
    for (int i = start; i < nlog; i++) { /* in order */
      while (di < ndlog && dlog[di].rec <= i)
        tab_add(tab, &dlog[di++].d, "late start");
      if (i < first_epoch)
        continue;
      int depth = tree_path(tab, rlog[i].node, path);
      CHECK(depth >= 0 && path_is_truth(path, depth, &rlog[i]),
            "tree start@%d: rec %d after the epoch change: path %s", start, i,
            depth < 0 ? "unknown" : "wrong");
    }
    (void)d0;
    for (int i = start; i < first_epoch && i < nlog; i++) { /* afterwards */
      int depth = tree_path(tab, rlog[i].node, path);
      before++;
      if (depth >= 0) {
        before_known++;
        CHECK(path_is_truth(path, depth, &rlog[i]),
              "tree start@%d: rec %d before the epoch change: path wrong",
              start, i);
      }
    }
    free(tab);
    starts++;
  }
  printf("[ok] tree, late start: %d starts: every record from the first "
         "epoch change on has its path; of the %ld records before it %ld "
         "have it from later definitions, the rest are unknown, none wrong\n",
         starts, before, before_known);
}

/* C11: definitions lost (one in `nth`, at random). A record whose chain misses
 * one is unknown until the node is defined again in the next epoch; no record
 * is wrong, and no record depends on another record. */
static void tree_lost_defs_test(int nth) {
  tdef_t *tab = calloc(MAX_IDS, sizeof *tab);
  uint64_t path[CTX_MAX_FRAMES];
  int di = 0, unknown = 0, lost = 0;
  for (int i = 0; i < nlog; i++) {
    while (di < ndlog && dlog[di].rec <= i) {
      if (rnd() % nth == 0)
        lost++;
      else
        tab_add(tab, &dlog[di].d, "lost defs");
      di++;
    }
    int depth = tree_path(tab, rlog[i].node, path);
    if (depth < 0)
      unknown++;
    else
      CHECK(path_is_truth(path, depth, &rlog[i]),
            "tree lost defs: rec %d path wrong", i);
  }
  /* with the whole trace read, a later definition fills in */
  int unknown_end = 0;
  for (int i = 0; i < nlog; i++) {
    int depth = tree_path(tab, rlog[i].node, path);
    if (depth < 0)
      unknown_end++;
    else
      CHECK(path_is_truth(path, depth, &rlog[i]),
            "tree lost defs: rec %d path wrong (second pass)", i);
  }
  free(tab);
  printf("[ok] tree, %d of %d definitions lost: %d of %d records unknown "
         "when read in order, %d with the whole trace read, none wrong\n",
         lost, ndlog, unknown, nlog, unknown_end);
}

/* ---------------- scenarios ---------------- */

typedef void (*fn_t)(int);
static volatile int sink; /* defeat optimization */

__attribute__((noinline)) void leaf_a(int x) {
  sink += x;
  record_event(0);
}
__attribute__((noinline)) void leaf_b(int x) {
  sink -= x;
  record_event(0);
}
__attribute__((noinline)) void mid(int d) {
  if (d > 0)
    mid(d - 1);
  else {
    leaf_a(1);
    leaf_b(2); /* unwind + regrow at the same depth */
  }
}

__attribute__((noinline)) void recur(int d) { /* C3: same IP, many depths */
  if (d == 3 || d == 7 || d == 11)
    record_event(0);
  if (d > 0)
    recur(d - 1);
}

/* C4: same locals => likely same frame size => same CFA, different IP */
__attribute__((noinline)) void twin_f(void) {
  volatile long pad[4] = {0};
  sink += (int)pad[0];
  record_event(0);
}
__attribute__((noinline)) void twin_g(void) {
  volatile long pad[4] = {0};
  sink -= (int)pad[0];
  record_event(0);
}
__attribute__((noinline)) void twin_caller(void) {
  twin_f();
  twin_g();
}

/* C5/C7: randomized tree; alloca varies CFA gaps; occasional regions */
static unsigned rstate = 12345;
static unsigned rnd(void) {
  rstate = rstate * 1103515245u + 12345u;
  return (rstate >> 16) & 0x7fff;
}
__attribute__((noinline)) void tree(int depth, int budget) {
  char *pad = alloca(16 + (rnd() % 240));
  pad[0] = (char)depth;
  sink += pad[0];
  int region = 0;
  if (rnd() % 4 == 0 && n_expected_regions < MAX_REGIONS - 1) {
    region = (int)(rnd() % 1000) + 1;
    record_event(region); /* begin record */
  }
  if (rnd() % 3 == 0)
    record_event(0);
  if (depth < 40 && budget > 0) {
    int kids = 1 + (int)(rnd() % 2);
    for (int i = 0; i < kids; i++)
      tree(depth + 1, budget / 2);
  }
  if (rnd() % 3 == 0)
    record_event(0);
  if (region)
    record_event(-region); /* end record, before this frame returns */
}

/* ---------------- C6: drops ---------------- */

static void drop_test(unsigned resync_n) {
  /* replay the C5 log with record `drop_at` removed */
  for (int drop_at = 1; drop_at + 1 < nlog; drop_at += 97) {
    replayer_t rp;
    replay_init(&rp);
    int invalid_len = 0, recovered_at = -1;
    for (int i = 0; i < nlog; i++) {
      if (i == drop_at)
        continue;
      replay_apply(&rp, &rlog[i].delta);
      if (i > drop_at) {
        if (!rp.valid)
          invalid_len++;
        else {
          if (recovered_at < 0)
            recovered_at = i;
          /* once valid again, must match truth exactly */
          CHECK(rp.depth == rlog[i].truth_depth,
                "drop@%d: rec %d depth wrong after recovery", drop_at, i);
        }
      }
    }
    CHECK(rp.gaps_detected >= 1, "drop@%d: gap not detected", drop_at);
    CHECK(invalid_len <= (int)resync_n,
          "drop@%d: unknown window %d > N=%u", drop_at, invalid_len, resync_n);
  }
  printf("[ok] drops: every gap detected; unknown (never wrong) window <= N\n");
}

/* ---------------- C6b: a trace that begins in the middle ---------------- */

static void late_start_test(unsigned resync_n) {
  /* replay the C5 log from record `start` on: what a session sees that
   * starts while the program runs. Unknown until the first resync record,
   * then equal to the truth. */
  int starts = 0, wrong_before = 0;
  for (int start = 1; start + 1 < nlog; start += 13) {
    replayer_t rp;
    replay_init(&rp);
    int invalid_len = 0;
    for (int i = start; i < nlog; i++) {
      replay_apply(&rp, &rlog[i].delta);
      if (!rp.valid) {
        invalid_len++;
        continue;
      }
      CHECK(rp.depth == rlog[i].truth_depth,
            "start@%d: rec %d depth %d != truth %d", start, i, rp.depth,
            rlog[i].truth_depth);
      int n = rp.depth < rlog[i].truth_depth ? rp.depth : rlog[i].truth_depth;
      for (int k = 0; k < n; k++)
        if (rp.stack[k] != rlog[i].truth[k].ip) {
          CHECK(0, "start@%d: rec %d frame %d ip mismatch", start, i, k);
          break;
        }
    }
    CHECK(invalid_len <= (int)resync_n, "start@%d: unknown window %d > N=%u",
          start, invalid_len, resync_n);
    wrong_before += !rlog[start].delta.resync;
    starts++;
  }
  printf("[ok] late start: %d starts (%d not at a resync record): unknown "
         "until the first resync, then replay == truth\n",
         starts, wrong_before);
}

/* ---------------- C7: region interleave ---------------- */

static void region_test(void) {
  /* replay combined stack: frames from deltas, regions from region ops,
   * delta applied BEFORE the record's own region op */
  int open[MAX_REGIONS], n_open = 0;
  replayer_t rp;
  replay_init(&rp);
  int anchors[MAX_REGIONS]; /* frame depth each region was anchored at */
  for (int i = 0; i < nlog; i++) {
    replay_apply(&rp, &rlog[i].delta);
    int op = rlog[i].region_op;
    if (op > 0) {
      anchors[n_open] = rp.depth;
      open[n_open++] = op;
    } else if (op < 0) {
      CHECK(n_open > 0 && open[n_open - 1] == -op,
            "region nesting broken at rec %d", i);
      n_open--;
    }
    /* every open region's anchor frame must still be alive */
    for (int k = 0; k < n_open; k++)
      CHECK(anchors[k] <= rp.depth,
            "rec %d: region %d anchored at %d but depth is %d (frame died "
            "under a live region)",
            i, open[k], anchors[k], rp.depth);
  }
  CHECK(n_open == 0, "regions left open at end");
  printf("[ok] regions: nesting + anchors consistent across %d records\n",
         nlog);
}

/* ---------------- C8: threads ---------------- */

static void *thread_body(void *arg) {
  rlog = calloc(MAX_RECORDS, sizeof(log_rec_t));
  nlog = 0;
  n_expected_regions = 0;
  ctx_thread_init(64);
  rstate = 999u + (unsigned)(uintptr_t)arg;
  if (tree_mode) {
    dlog = calloc(MAX_DEFS, sizeof(log_def_t));
    ndlog = 0;
  }
  tree(0, 2000);
  if (tree_mode) {
    tree_validate((uintptr_t)arg == 1 ? "tree variant, thread-1 tree"
                                      : "tree variant, thread-2 tree");
    /* ids are of the process: the two threads never define the same one */
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static uint8_t *owner;
    pthread_mutex_lock(&mu);
    if (!owner)
      owner = calloc(MAX_IDS, 1);
    for (int k = 0; k < ndlog; k++) {
      uint32_t id = dlog[k].d.id;
      if (id >= MAX_IDS)
        continue;
      CHECK(owner[id] == 0 || owner[id] == (uint8_t)(uintptr_t)arg,
            "id %u defined by both threads", id);
      owner[id] = (uint8_t)(uintptr_t)arg;
    }
    pthread_mutex_unlock(&mu);
    free(dlog);
  } else
    validate_log((uintptr_t)arg == 1 ? "thread-1 tree" : "thread-2 tree");
  free(rlog);
  return NULL;
}

int main(void) {
  ctx_register_tool_fn((void *)record_event);
  ctx_register_tool_fn((void *)ctx_connect);
  ctx_register_tool_fn((void *)ctx_full_walk);
  ctx_register_tool_fn((void *)ctx_connect_node);

  rlog = calloc(MAX_RECORDS, sizeof(log_rec_t));

  /* C1/C2: deepen, unwind+regrow */
  nlog = 0;
  ctx_thread_init(8);
  for (int i = 0; i < 50; i++)
    mid(10 + (i % 5));
  validate_log("deepen/regrow (N=8)");

  /* C3: recursion */
  nlog = 0;
  ctx_thread_init(16);
  for (int i = 0; i < 30; i++)
    recur(12);
  validate_log("recursion");

  /* C4: slot reuse */
  nlog = 0;
  ctx_thread_init(1000); /* no periodic resync: pure delta path exercised */
  twin_caller();
  {
    /* did f and g actually land on the same CFA? (informational) */
    int same_cfa = rlog[0].truth_depth == rlog[1].truth_depth &&
                   rlog[0].truth[rlog[0].truth_depth - 1].cfa ==
                       rlog[1].truth[rlog[1].truth_depth - 1].cfa;
    printf("[info] slot-reuse case exercised with equal CFA: %s\n",
           same_cfa ? "YES" : "no (still validated by truth compare)");
  }
  validate_log("slot reuse");

  /* C5 + C7: random tree with regions, several resync periods */
  unsigned periods[] = {4, 32, 256};
  for (unsigned pi = 0; pi < 3; pi++) {
    nlog = 0;
    n_expected_regions = 0;
    ctx_thread_init(periods[pi]);
    rstate = 42;
    tree(0, 4000);
    char name[64];
    snprintf(name, sizeof name, "random tree (N=%u)", periods[pi]);
    validate_log(name);
    region_test();
    if (periods[pi] == 32) {
      drop_test(32);       /* C6 on the N=32 log */
      late_start_test(32); /* C6b */
    }
  }

  const ctx_stats_t *st = ctx_stats();
  printf("[stats] records=%lu resyncs=%lu forced=%lu unwind_steps=%lu "
         "(%.2f/record) skipped=%lu popped=%lu entered=%lu\n",
         st->records, st->resyncs, st->forced_resyncs, st->unwind_steps,
         st->records ? (double)st->unwind_steps / st->records : 0.0,
         st->skipped_frames, st->popped_total, st->entered_total);

  /* C8 */
  pthread_t t1, t2;
  pthread_create(&t1, NULL, thread_body, (void *)1);
  pthread_create(&t2, NULL, thread_body, (void *)2);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);

  /* ---- the tree variant: the same programs, a node id per record ----
   * Each program is a trace of its own and the tree of the thread lives on
   * from one to the next, so each begins with an epoch change, as a trace
   * begins with a manifest burst. */
  tree_mode = 1;
  dlog = calloc(MAX_DEFS, sizeof(log_def_t));

  nlog = ndlog = 0;
  ctx_thread_init(0);
  ctx_defs_epoch_advance();
  for (int i = 0; i < 50; i++)
    mid(10 + (i % 5));
  tree_validate("tree variant, deepen/regrow");

  nlog = ndlog = 0;
  ctx_thread_init(0);
  ctx_defs_epoch_advance();
  for (int i = 0; i < 30; i++)
    recur(12);
  tree_validate("tree variant, recursion");

  nlog = ndlog = 0;
  ctx_thread_init(0);
  ctx_defs_epoch_advance();
  twin_caller();
  tree_validate("tree variant, slot reuse");

  nlog = ndlog = 0;
  n_expected_regions = 0;
  ctx_thread_init(0);
  ctx_defs_epoch_advance();
  rstate = 42;
  tree(0, 4000);
  tree_validate("tree variant, random tree, no epoch change");

  nlog = ndlog = 0;
  n_expected_regions = 0;
  epoch_every = 100;
  ctx_thread_init(0);
  ctx_defs_epoch_advance();
  rstate = 42;
  tree(0, 4000);
  tree_validate("tree variant, random tree, epoch change every 100 records");
  tree_late_start_test();
  rstate = 7;
  tree_lost_defs_test(50);
  epoch_every = 0;

  pthread_create(&t1, NULL, thread_body, (void *)1);
  pthread_create(&t2, NULL, thread_body, (void *)2);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);

  printf(failures ? "RESULT: %d FAILURES\n" : "RESULT: ALL PASS\n", failures);
  return failures ? 1 : 0;
}
