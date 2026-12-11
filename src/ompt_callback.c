/* This file implements OMPT callbacks — ompt_callback.h resolves callback
 * names to real extern declarations via PINSIGHT_OPENMP (set by
 * CMake target_compile_definitions for the pinsight library target). */
#include <execinfo.h>
#include <inttypes.h>
#include <omp.h> /* omp_get_thread_num: a thread's number in the thread record */
#include <stdio.h>
#include <stdlib.h>
#ifdef OMPT_USE_LIBUNWIND
#define UNW_LOCAL_ONLY
#include <libunwind.h>
#endif
#include "pinsight.h"

// --------------------------------------------------------
// Environment config variable names and default values.

#define PINSIGHT_DEBUG_ENABLE "PINSIGHT_DEBUG_ENABLE"
#define PINSIGHT_DEBUG_ENABLE_DEFAULT 0

// Configuration settings.
static int debug_on;


#include "ompt_callback.h"
#include "pinsight_control_thread.h"

int OpenMP_domain_index;
domain_info_t *OpenMP_domain_info;
domain_trace_config_t *OpenMP_trace_config;

/* What the OpenMP domain keeps for one thread: one object per thread, in the
 * OpenMP slot of the thread's object (t->domain[OpenMP_domain_index].data);
 * created on the first OpenMP callback the thread receives, whichever it is,
 * and freed by pinsight_openmp_thread_exit() when the thread exits. A callback
 * gets the thread's object `t` once (pinsight_thread_self(), the one
 * thread-local read of the callback), this object `s` from it with a plain
 * load, and passes both to the records it writes. The OpenMP domain has no
 * thread-local variable of its own.
 *
 * Defined before the tracepoint header is included: the fields of the OpenMP
 * records are read from it. */
#define CONSTRUCT_BEGIN_STACK_DEPTH 16
/* levels allocated first; doubled on demand */
#define OPENMP_LEVEL_STACK_START 16

/* One nesting level of parallel regions, as one thread sees it: the region,
 * the thread's implicit task in it, and the thread's number in the region's
 * team. A thread's OpenMP context is a stack of levels (see "THE THREAD'S
 * OPENMP CONTEXT" below); the current level is `cur` of the thread's state. */
typedef struct pinsight_openmp_level {
  lexgion_record_t *parallel; /* the record of the parallel region: on the
                               * lexgion stack of the thread that began the
                               * region, or the initial_parallel of the
                               * thread's state. NULL: no region. */
  lexgion_record_t *task;     /* the record of the thread's implicit task in
                               * the region; NULL before the task begins and
                               * after it ends */
  /* Copies, for the records and for the event switches. Not read through the
   * record pointers: a worker thread writes the last records of a region
   * (join barrier end, implicit task end) when the next region starts, after
   * the master has popped the region's record and reused its slot. The
   * lexgion itself stays where it is. */
  lexgion_t *parallel_lgp;
  const void *parallel_codeptr;
  const void *task_codeptr;
  unsigned int parallel_record_id;
  unsigned int task_record_id; /* in no record yet (tasking extension) */
  int thread_num;              /* the thread's number in the region's team */
  int nested;                  /* the region was begun inside another parallel
                                * region (not the thread's initial region) */
} pinsight_openmp_level_t;

typedef struct pinsight_openmp_thread {
  /* ---- what the records of other domains read; must stay first (see
   * pinsight_openmp_public() in pinsight.h). pub.thread_num is kept equal to
   * cur.thread_num. ---- */
  pinsight_openmp_public_t pub;

  /* ---- the thread's OpenMP context: the level it is in, and below it the
   * levels that enclose it, outermost first. Every OpenMP record of the
   * thread carries parallel_codeptr and parallel_record_id of `cur`. ---- */
  pinsight_openmp_level_t cur;
  int num_outer;
  int outer_capacity;
  pinsight_openmp_level_t *outer;

  /* When a work construct has a lexgion of its own (address-specific
   * config), its lexgion and the trace decision of that instance, for the
   * implicit barrier that closes the construct: the barrier's callbacks come
   * after the construct's record has been popped. NULL: the barrier follows
   * the implicit task. Set at every work begin, cleared when the barrier
   * ends. */
  lexgion_t *enclosing_work_lgp;
  unsigned int enclosing_work_trace_bit;

  /* ---- the open work and masked constructs of the thread, for the begin
   * address in their end records (see construct_begin_push()) ---- */
  int construct_begin_depth;
  struct pinsight_openmp_construct_begin {
    const void *codeptr;      /* where the construct began */
    lexgion_record_t *region; /* record of the parallel region it binds to */
    int type;                 /* pinsight_openmp_region_t */
  } construct_begin_stack[CONSTRUCT_BEGIN_STACK_DEPTH];

  /* ---- the thread itself ---- */
  int thread_type; /* ompt_thread_initial, _worker, _other, _unknown as
                    * thread_begin reported it; 0: no thread_begin seen */
  /* The initial parallel region and the initial task of a thread are open
   * from the thread's first OpenMP use to its last. They do not nest with
   * the regions of other domains on the thread (a Python function that calls
   * into OpenMP returns long before they end), so their records are kept
   * here and not on the lexgion stack. */
  int has_initial;       /* initial_parallel is open */
  int initial_task_open; /* initial_task is open */
  lexgion_record_t initial_parallel;
  lexgion_record_t initial_task;
} pinsight_openmp_thread_t;

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "ompt_lttng_ust_tracepoint.h"

/* The type of an OpenMP lexgion (lexgion_t.type): the construct, not the OMPT
 * callback that reports it. One callback reports several constructs: `work`
 * every worksharing construct and taskloop, `parallel_begin` parallel and
 * teams, `implicit_task` implicit and initial tasks. With the callback as the
 * type, the end of a work construct that has no record of its own took the
 * record of an enclosing work construct for its own (a taskloop inside a
 * single that has an address config). The event id that the event switches
 * use is still the callback's and is passed by the caller. */
typedef enum pinsight_openmp_region {
  OPENMP_REGION_PARALLEL = 1,
  OPENMP_REGION_TEAMS,
  OPENMP_REGION_IMPLICIT_PARALLEL, /* the region PInsight opens for a thread
                                    * that is outside any parallel construct */
  OPENMP_REGION_IMPLICIT_TASK,
  OPENMP_REGION_INITIAL_TASK, /* of the implicit parallel region, or of a
                               * teams construct */
  OPENMP_REGION_LOOP,
  OPENMP_REGION_SECTIONS,
  OPENMP_REGION_SINGLE, /* on the executing thread and on the other threads */
  OPENMP_REGION_WORKSHARE,
  OPENMP_REGION_DISTRIBUTE,
  OPENMP_REGION_TASKLOOP,
  OPENMP_REGION_SCOPE,
  OPENMP_REGION_WORK_OTHER, /* a work type this code does not know */
  OPENMP_REGION_MASKED,
} pinsight_openmp_region_t;

/* The region type of the construct a `work` callback reports. The same at the
 * construct's begin and end, so the end can compare it with the type of the
 * record on top of the stack. A single reports ompt_work_single_executor on
 * one thread and ompt_work_single_other on the rest: one type for both, the
 * type names the construct and not the thread's part in it. Numbers and not
 * names for the values that older omp-tools.h headers do not have. */
static inline int pinsight_openmp_work_region(ompt_work_t wstype) {
  switch ((int)wstype) {
  case ompt_work_loop:
  case 10: /* ompt_work_loop_static (OpenMP 5.2) */
  case 11: /* ompt_work_loop_dynamic */
  case 12: /* ompt_work_loop_guided */
  case 13: /* ompt_work_loop_other */
    return OPENMP_REGION_LOOP;
  case ompt_work_sections:
    return OPENMP_REGION_SECTIONS;
  case ompt_work_single_executor:
  case ompt_work_single_other:
    return OPENMP_REGION_SINGLE;
  case ompt_work_workshare:
    return OPENMP_REGION_WORKSHARE;
  case ompt_work_distribute:
    return OPENMP_REGION_DISTRIBUTE;
  case ompt_work_taskloop:
    return OPENMP_REGION_TASKLOOP;
  case 8: /* ompt_work_scope (OpenMP 5.1) */
    return OPENMP_REGION_SCOPE;
  default:
    return OPENMP_REGION_WORK_OTHER;
  }
}

/* What a thread that OpenMP has not used reports as its OpenMP numbers in the
 * records of other domains (pinsight_openmp_public() in pinsight.h). */
const pinsight_openmp_public_t pinsight_openmp_public_none = {-1, -1};

/* Used by a thread whose state could not be allocated, so that running out of
 * memory in PInsight does not by itself crash the application. */
static pinsight_openmp_thread_t pinsight_openmp_out_of_memory_thread = {
    .cur = {.parallel_record_id = (unsigned int)-1,
            .task_record_id = (unsigned int)-1}};

static __attribute__((noinline)) pinsight_openmp_thread_t *
pinsight_openmp_thread_create(pinsight_thread_t *t) {
  pinsight_openmp_thread_t *s =
      (pinsight_openmp_thread_t *)calloc(1, sizeof(*s));
  if (s == NULL) {
    static int warned = 0;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
      fprintf(stderr, "PInsight WARNING: out of memory for the OpenMP state "
                      "of thread %d; its OpenMP records may be wrong.\n",
              t->tid);
    s = &pinsight_openmp_out_of_memory_thread;
  } else {
    /* no region yet: what the records written before the first one carry */
    s->cur.parallel_record_id = (unsigned int)-1;
    s->cur.task_record_id = (unsigned int)-1;
  }
  t->domain[OpenMP_domain_index].data = s;
  /* The OpenMP number of the thread in the thread record: its thread number
   * (omp_get_thread_num, the standard call; the same number the
   * `OpenMP.thread` punit tests) at the time OpenMP first uses the thread.
   * It is a label, not an identity: the number is per team, so the threads
   * of nested teams share numbers, and a thread's number in a later region
   * can differ. The records of events carry the current omp_thread_num. */
  pinsight_thread_bind(t, OpenMP_domain_index, omp_get_thread_num());
  return s;
}

/* The calling thread's OpenMP state. `t` is the callback's one
 * pinsight_thread_self(); reaching the state from it is a plain load. An
 * OpenMP runtime that starts late (e.g. in a Python process) sends no
 * thread_begin for a thread that existed before, so no callback may rely on
 * thread_begin having created the state. */
static inline pinsight_openmp_thread_t *
pinsight_openmp_thread(pinsight_thread_t *t) {
  pinsight_openmp_thread_t *s =
      (pinsight_openmp_thread_t *)t->domain[OpenMP_domain_index].data;
  if (__builtin_expect(s == NULL, 0))
    s = pinsight_openmp_thread_create(t);
  return s;
}

/* The getters of the OpenMP punits (the rule is at TRACE_PUNIT in
 * trace_domain_dsl.h). A punit filter is tested on whatever thread runs the
 * region, also on a thread OpenMP has never used, e.g. a Python thread. On
 * such a thread the standard calls do not say "no number":
 * omp_get_thread_num() and omp_get_team_num() return 0, and a call can make
 * the thread a thread of the OpenMP runtime. So each getter asks first
 * whether an OpenMP callback has run on the thread, and returns -1 if not. */
static inline int openmp_punit_thread_known(void) {
  return pinsight_thread_is_bound(pinsight_thread_self(), OpenMP_domain_index);
}
int openmp_punit_team_num(void) {
  return openmp_punit_thread_known() ? omp_get_team_num() : -1;
}
int openmp_punit_thread_num(void) {
  return openmp_punit_thread_known() ? omp_get_thread_num() : -1;
}
int openmp_punit_device_num(void) {
  return openmp_punit_thread_known() ? omp_get_device_num() : -1;
}

/* WHERE THE TRACE DECISION LIVES (one bit per region instance)
 *   - parallel_begin decides for the parallel region instance and stores the
 *     bit in the master's parallel record;
 *   - implicit_task_begin copies it into the implicit task record that each
 *     thread of the team pushes on ITS OWN stack;
 *   - every later event of the instance on a thread (work, masked, barriers,
 *     implicit_task_end) reads the thread's own implicit task record.
 * A thread must not read the master's parallel record after its implicit task
 * has begun: a worker's join-barrier end and implicit_task_end are delivered
 * when the NEXT region starts (or at shutdown), by which time the master has
 * popped that record and reused the slot for another instance. */
static inline unsigned int task_trace_bit(pinsight_openmp_thread_t *s,
                                          ompt_data_t *task_data) {
  lexgion_record_t *r =
      (task_data != NULL) ? (lexgion_record_t *)task_data->ptr : NULL;
  if (r == NULL) /* e.g. inside an explicit task */
    r = s->cur.task;
  return (r != NULL) ? r->trace_bit : 0;
}
/* for the implicit barrier that closes a work construct */
static inline unsigned int work_or_task_trace_bit(pinsight_openmp_thread_t *s,
                                                  ompt_data_t *task_data) {
  return (s->enclosing_work_lgp != NULL) ? s->enclosing_work_trace_bit
                                         : task_trace_bit(s, task_data);
}

/* THE BEGIN ADDRESS OF A WORK OR MASKED CONSTRUCT, FOR ITS END RECORD
 * OMPT gives the end callback of a construct another codeptr than the begin
 * callback, and no handle of the construct. A construct without a lexgion of
 * its own (no address-specific config) has no record on the lexgion stack
 * either. So each thread keeps the begin addresses of its open constructs
 * here (s->construct_begin_stack). Constructs nest properly on a thread (a
 * taskloop inside a single), hence a stack.
 *
 * An entry also holds the construct's region type and the record of the
 * parallel region it binds to, and an end takes the nearest entry with its
 * own type and region. A plain pop is wrong when one half of a construct
 * was not seen (OpenMP's mode was switched while the construct was open): an
 * end whose begin was not seen took the address of an enclosing construct,
 * and an entry whose end was not seen stayed and shifted every later one.
 *   - end, no entry of its type and region: the begin was not seen; the
 *     record reports NULL and the stack is left alone;
 *   - end, entries above its own: their ends were not seen; they go too;
 *   - begin and end of an implicit task: no construct of the task's region,
 *     or of a region nested in it, can be open on the thread; such entries
 *     are removed (construct_begin_task_boundary()).
 * Deeper nesting than the stack holds is counted but not stored, and its ends
 * report NULL. */
static inline void construct_begin_push(pinsight_openmp_thread_t *s, int type,
                                        lexgion_record_t *region,
                                        const void *codeptr) {
  if (s->construct_begin_depth < CONSTRUCT_BEGIN_STACK_DEPTH) {
    struct pinsight_openmp_construct_begin *e =
        &s->construct_begin_stack[s->construct_begin_depth];
    e->codeptr = codeptr;
    e->region = region;
    e->type = type;
  }
  s->construct_begin_depth++;
}
static inline const void *construct_begin_pop(pinsight_openmp_thread_t *s,
                                              int type,
                                              lexgion_record_t *region) {
  if (s->construct_begin_depth > CONSTRUCT_BEGIN_STACK_DEPTH) {
    s->construct_begin_depth--; /* a begin that was counted, not stored */
    return NULL;
  }
  for (int i = s->construct_begin_depth - 1; i >= 0; i--) {
    struct pinsight_openmp_construct_begin *e = &s->construct_begin_stack[i];
    if (e->type == type && e->region == region) {
      s->construct_begin_depth = i;
      return e->codeptr;
    }
  }
  return NULL; /* begin not seen */
}
/* An implicit task of the parallel region with record `region` begins or ends
 * on the thread. If the region's record is in the thread's own lexgion stack
 * (the thread began the region), the entries of that region and of regions
 * nested in it (records above it in the same array) are removed; the
 * constructs of the enclosing regions stay. Otherwise the thread is a worker
 * of the region, or this is the thread's initial task: it has nothing open.
 * Only the address of `region` is used: at the end of a worker's task the
 * record may be gone. */
static inline void construct_begin_task_boundary(pinsight_thread_t *t,
                                                 pinsight_openmp_thread_t *s,
                                                 lexgion_record_t *region) {
  const lexgion_record_t *lo = &t->lexgion_stack[0];
  const lexgion_record_t *hi = &t->lexgion_stack[MAX_LEXGION_STACK_DEPTH];
  if (s->construct_begin_depth == 0)
    return;
  if ((uintptr_t)region < (uintptr_t)lo || (uintptr_t)region >= (uintptr_t)hi) {
    s->construct_begin_depth = 0;
    return;
  }
  int n = s->construct_begin_depth < CONSTRUCT_BEGIN_STACK_DEPTH
              ? s->construct_begin_depth
              : CONSTRUCT_BEGIN_STACK_DEPTH;
  int kept = 0;
  for (int i = 0; i < n; i++) {
    struct pinsight_openmp_construct_begin *e = &s->construct_begin_stack[i];
    if ((uintptr_t)e->region >= (uintptr_t)region &&
        (uintptr_t)e->region < (uintptr_t)hi)
      continue;
    s->construct_begin_stack[kept++] = *e;
  }
  s->construct_begin_depth = kept;
}

static const char *ompt_thread_type_t_values[] = {
    NULL, "ompt_thread_initial", "ompt_thread_worker", "ompt_thread_other"};

static const char *ompt_task_type_t_values[] = {
    NULL, "ompt_task_initial", "ompt_task_implicit", "ompt_task_explicit",
    "ompt_task_target"};

static const char *ompt_task_status_t_values[] = {
    NULL, "ompt_task_complete", "ompt_task_yield", "ompt_task_cancel",
    "ompt_task_others"};
static const char *ompt_cancel_flag_t_values[] = {
    "ompt_cancel_parallel",      "ompt_cancel_sections",
    "ompt_cancel_loop",          "ompt_cancel_taskgroup",
    "ompt_cancel_activated",     "ompt_cancel_detected",
    "ompt_cancel_discarded_task"};

static ompt_set_callback_t ompt_set_callback;
static ompt_get_task_info_t ompt_get_task_info;
static ompt_get_thread_data_t ompt_get_thread_data;
static ompt_get_parallel_info_t ompt_get_parallel_info;
static ompt_get_unique_id_t ompt_get_unique_id;
static ompt_get_num_places_t ompt_get_num_places;
static ompt_get_place_proc_ids_t ompt_get_place_proc_ids;
static ompt_get_place_num_t ompt_get_place_num;
static ompt_get_partition_place_nums_t ompt_get_partition_place_nums;
static ompt_get_proc_id_t ompt_get_proc_id;
static ompt_finalize_tool_t ompt_finalize_tool_fn;
static int ompt_finalized = 0;

static void print_ids(int level) {
  ompt_frame_t *frame;
  ompt_data_t *parallel_data;
  ompt_data_t *task_data;
  //  int exists_parallel = ompt_get_parallel_info(level, &parallel_data, NULL);
  int exists_task =
      ompt_get_task_info(level, NULL, &task_data, &frame, &parallel_data, NULL);
  if (frame) {
    if (debug_on) {
      printf("%" PRIu64 ": task level %d: parallel_id=%" PRIu64
             ", task_id=%" PRIu64 ", exit_frame=%p, enter_frame=%p\n",
             ompt_get_thread_data()->value, level,
             exists_task ? parallel_data->value : 0,
             exists_task ? task_data->value : 0, frame->exit_frame.ptr,
             frame->enter_frame.ptr);
    }
    //    printf("%" PRIu64 ": parallel level %d: parallel_id=%" PRIu64 ",
    //    task_id=%" PRIu64 ", exit_frame=%p, reenter_frame=%p\n",
    //    ompt_get_thread_data()->value, level, exists_parallel ?
    //    parallel_data->value : 0, exists_task ? task_data->value : 0,
    //    frame->exit_frame.ptr, frame->enter_frame.ptr);
  } else {
    if (debug_on) {
      printf("%" PRIu64 ": task level %d: parallel_id=%" PRIu64
             ", task_id=%" PRIu64 ", frame=%p\n",
             ompt_get_thread_data()->value, level,
             exists_task ? parallel_data->value : 0,
             exists_task ? task_data->value : 0, frame);
    }
  }
}

static void get_parallel_task_info() {
  ompt_data_t *parallel_data;
  int team_size;
  int retv = ompt_get_parallel_info(0, &parallel_data, &team_size);
  if (retv == 2)
    printf("initial implicit parallel region is ready, team size: %d, parallel "
           "data: %p\n",
           team_size, parallel_data);
  else if (retv == 1)
    printf("ancestor exist, but the initial implicit parallel region is not "
           "ready\n");
  else
    printf(
        "system has not ready for the initial implicit parallel region: %p\n",
        parallel_data);

  ompt_data_t *task_parallel_data;
  ompt_data_t *task_data;
  int task_flag;
  int thread_num;
  retv = ompt_get_task_info(0, &task_flag, &task_data, NULL,
                            &task_parallel_data, &thread_num);
  if (retv == 2)
    printf("initial implicit task is ready, thread num: %d, parallel data: %p, "
           "task_data: %p\n",
           thread_num, task_parallel_data, task_data);
  else if (retv == 1)
    printf("ancestor exist, but the initial implicit task is not ready\n");
  else
    printf("system has not ready for the initial implicit task: %p of the "
           "implicit parallel region :%p\n",
           task_data, task_parallel_data);
}

#define print_frame(level)                                                     \
  do {                                                                         \
    if (debug_on) {                                                            \
      printf("%" PRIu64 ": __builtin_frame_address(%d)=%p\n",                  \
             ompt_get_thread_data()->value, level,                             \
             __builtin_frame_address(level));                                  \
    }                                                                          \
  } while (0)

static void print_current_address() {
  int real_level = 2;
  void *array[real_level];
  size_t size;
  void *address;

  size = backtrace(array, real_level);
  if (size == real_level)
    address = array[real_level - 1] - 5;
  else
    address = NULL;

  if (debug_on) {
    printf("%" PRIu64 ": current_address=%p\n", ompt_get_thread_data()->value,
           address);
  }
}

#define INITIAL_PARALLEL_CODEPTR 0x000000000000
#define UNKNOWN_END_CODEPTR 0x100000000000
#define NULL_DEFAULT_CODEPTR 0x200000000000

/* The implicit task that encounters a parallel construct. The runtime's task
 * data has its record, except when the encountering task is an explicit task
 * or its begin was not seen (callbacks registered in the middle of a region);
 * then it is the calling thread's implicit task, if that record is still
 * open. NULL if not known. */
static inline lexgion_record_t *
pinsight_openmp_encountering_task(pinsight_thread_t *t,
                                  pinsight_openmp_thread_t *s,
                                  ompt_data_t *parent_task) {
  if (parent_task != NULL && parent_task->ptr != NULL)
    return (lexgion_record_t *)parent_task->ptr;
  lexgion_record_t *r = s->cur.task;
  if (r == NULL)
    return NULL;
  if (r == &s->initial_task)
    return s->initial_task_open ? r : NULL;
  if (lexgion_on_stack(t, r) && r->lgp != NULL &&
      r->lgp->domain == OpenMP_domain_index &&
      (r->lgp->type == OPENMP_REGION_IMPLICIT_TASK ||
       r->lgp->type == OPENMP_REGION_INITIAL_TASK))
    return r;
  return NULL; /* a record that was popped: not the encountering task */
}

/* Pop the records of parallel regions and implicit tasks from the top of the
 * stack, down to `keep` (not popped). Called where the thread's innermost
 * open OpenMP region or task is known to be `keep`, so that any such record
 * above it is of an instance whose end was not seen: OpenMP's mode was
 * switched off while the instance was open, and its end callback returned at
 * once. Without this such records stay for good and fill the stack. A record
 * of a work construct or of another domain stops the loop: it can be open. */
static inline void pinsight_openmp_drop_stale(pinsight_thread_t *t,
                                              lexgion_record_t *keep) {
  lexgion_record_t *top;
  while ((top = top_lexgion(t)) != NULL && top != keep && top->lgp != NULL &&
         top->lgp->domain == OpenMP_domain_index &&
         top->lgp->type <= OPENMP_REGION_INITIAL_TASK)
    pop_lexgion(t, NULL);
}

/* A parallel region instance is rate-limited on its own (counted against
 * max_num_traces and tracing_rate) only if its lexgion has an address-specific
 * config or it is an outermost parallel region. `nested` is from the region's
 * level, set when the region began, so the answer is the same at the
 * instance's begin and at its end. */
static inline int parallel_is_rate_limited(lexgion_t *lgp, int nested) {
  return lexgion_has_address_specific_config(lgp) || !nested;
}

/* THE THREAD'S OPENMP CONTEXT: A STACK OF NESTING LEVELS
 *
 * A level is one parallel region as one thread sees it: the region, the
 * thread's implicit task in it, the thread's number in the team. s->cur is
 * the level the thread is in. s->outer[] holds the levels that enclose it,
 * outermost first; the array grows on demand (a recursive function with a
 * parallel construct nests as deep as it recurses).
 *
 * Four functions, used by parallel_begin, parallel_end and the implicit task
 * callback, and nowhere else:
 *
 *   openmp_level_enter(s, region, 1)   The thread begins `region`: the level
 *                                      it is in goes to outer[], and it is
 *                                      thread 0 of the new one.
 *   openmp_level_enter(s, region, 0)   The thread is a worker of `region`, or
 *                                      `region` is its initial region: it has
 *                                      no other level.
 *   openmp_level_leave(s)              The region the thread began has ended:
 *                                      the level below is current again, with
 *                                      all it holds (region, task, thread
 *                                      number). Nothing is saved in a lexgion
 *                                      record and nothing is put back by hand.
 *   openmp_level_find(t, s, region, task)
 *                                      The callback is about this region, or
 *                                      this task: make its level current.
 *
 * Why "find" and not simply "the current level". Nearly always the thread IS
 * in the level the callback is about, and find tests that first and is done.
 * It is not when an end was not seen: OpenMP's mode was switched off while a
 * region was open, so its parallel_end never came and its level stayed. The
 * next callback that names a level below it puts things right: that level
 * becomes current and the ones above it are left. A level is known by its
 * record AND the record's id, because a record slot is used again by the next
 * instance. */

/* Is `l` the level of the parallel region with record `region`, or (region
 * NULL) the level whose implicit task has the record `task`? */
static inline __attribute__((always_inline)) int
openmp_level_is(const pinsight_openmp_level_t *l,
                const lexgion_record_t *region, const lexgion_record_t *task) {
  if (region != NULL)
    return l->parallel == region &&
           l->parallel_record_id == region->record_id &&
           l->parallel_lgp == region->lgp;
  return task != NULL && l->task == task &&
         l->task_record_id == task->record_id;
}

/* The level below is current again. */
static inline void openmp_level_leave(pinsight_openmp_thread_t *s) {
  s->cur = s->outer[--s->num_outer];
  s->pub.thread_num = s->cur.thread_num;
}

/* Make the level of `region`, or of `task`, current. Returns 0 if the thread
 * has no such level (also when both are NULL). Always inlined: each caller
 * passes NULL for one of the two, and the test of the current level then
 * compiles to two or three compares. */
static inline __attribute__((always_inline)) int
openmp_level_find(pinsight_thread_t *t, pinsight_openmp_thread_t *s,
                  const lexgion_record_t *region,
                  const lexgion_record_t *task) {
  if (__builtin_expect(openmp_level_is(&s->cur, region, task), 1))
    return 1; /* the thread is in it */
  /* It is below levels that were left behind: leave those. */
  for (int i = s->num_outer - 1; i >= 0; i--) {
    if (openmp_level_is(&s->outer[i], region, task)) {
      s->num_outer = i + 1;
      openmp_level_leave(s);
      return 1;
    }
  }
  /* No such level. Still leave, from the top, the levels whose region's
   * record is no longer on the thread's lexgion stack: another domain popped
   * it (the end of a Python function pops what is above its own record). The
   * bottom level is not examined: its region's record is on another thread's
   * stack, or in the thread's state. */
  while (s->num_outer > 0 && !(lexgion_on_stack(t, s->cur.parallel) &&
                               openmp_level_is(&s->cur, s->cur.parallel, NULL)))
    openmp_level_leave(s);
  return 0;
}

/* Room for more enclosing levels. 0: out of memory. */
static __attribute__((noinline)) int
openmp_level_grow(pinsight_openmp_thread_t *s) {
  if (s == &pinsight_openmp_out_of_memory_thread)
    return 0; /* shared by threads: it keeps no levels */
  int n =
      s->outer_capacity > 0 ? 2 * s->outer_capacity : OPENMP_LEVEL_STACK_START;
  pinsight_openmp_level_t *p =
      (pinsight_openmp_level_t *)realloc(s->outer, n * sizeof(*p));
  if (p == NULL)
    return 0;
  s->outer = p;
  s->outer_capacity = n;
  return 1;
}

/* The thread enters the level of the parallel region with record `region`.
 * keep_outer 1: the thread begins the region; the level it is in encloses the
 * new one. 0: the thread has no other level. The thread number is 0; a worker
 * sets its own. The implicit task fills in its part when it begins. Returns
 * 0, and nothing is changed, if there is no memory for the enclosing level. */
static inline int openmp_level_enter(pinsight_openmp_thread_t *s,
                                     lexgion_record_t *region, int keep_outer) {
  if (!keep_outer) {
    s->num_outer = 0;
  } else {
    if (s->num_outer == s->outer_capacity && !openmp_level_grow(s))
      return 0;
    s->outer[s->num_outer++] = s->cur;
  }
  s->cur.parallel = region;
  s->cur.task = NULL;
  s->cur.parallel_lgp = region->lgp;
  s->cur.parallel_codeptr = region->lgp->codeptr_ra;
  s->cur.task_codeptr = NULL;
  s->cur.parallel_record_id = region->record_id;
  s->cur.task_record_id = (unsigned int)-1;
  s->cur.thread_num = 0;
  s->cur.nested = 0;
  s->pub.thread_num = 0;
  return 1;
}

/* Open the initial parallel region of the calling thread, if it is not open:
 * fill its record in the thread's state (not on the stack), make it the
 * thread's parallel context and write its parallel_begin record. Called from
 * thread_begin for an initial thread, and from the begin of the initial task
 * when no thread_begin was seen. */
static void pinsight_openmp_open_initial(pinsight_thread_t *t,
                                         pinsight_openmp_thread_t *s) {
  if (s->has_initial)
    return;
  if (lexgion_begin_detached(t, &s->initial_parallel, OpenMP_domain_index,
                             OPENMP_REGION_IMPLICIT_PARALLEL,
                             (void *)INITIAL_PARALLEL_CODEPTR) == NULL)
    return; /* lexgion table full: the thread has no initial region */
  s->has_initial = 1;
  /* As if the initial parallel region starts/started: the thread's only
   * level, in which it is thread 0. */
  openmp_level_enter(s, &s->initial_parallel, 0);
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_begin, t, s, 1,
                         ompt_parallel_team || ompt_parallel_invoker_runtime,
                         NULL);
  }
}

/* Thread exit (registered with the thread registry): free the OpenMP state.
 * Runs on the exiting thread. The thread's OpenMP context is in the state and
 * goes with it; the registry sets the slot to NULL after this, so a callback
 * the runtime still makes afterwards starts from a new, empty state. */
static void pinsight_openmp_thread_exit(pinsight_thread_t *t) {
  pinsight_openmp_thread_t *s =
      (pinsight_openmp_thread_t *)t->domain[OpenMP_domain_index].data;
  if (s == NULL)
    return;
  if (s != &pinsight_openmp_out_of_memory_thread) {
    free(s->outer);
    free(s);
  }
}

/**
 * This function setup the thread_data.
 *
 * We manually set the codeptr_ra as 0x00000000000 for initial parallel region
 * (parallel_codeptr) and initial task The initial parallel lexgion is created
 * for this codeptr_ra address in this thread_begin event. Its record is kept
 * in the thread's OpenMP state (pinsight_openmp_thread_t), not on the lexgion
 * stack, and so is the record of the initial task. From the spec, this
 * initial parallel region is the one enclosing the whole OpenMP program. Thus
 * technically, it should be created before the main program is entered. The
 * same for the initial task, which should be created when the main program
 * starts. We can implement this by calling the init_thread_data and
 * initializing the initial parallel region and initial task in the
 * enter_pinsight_func, which is before the OpenMP runtime and OMPT is setup.
 * This however looks wired. Thus in this implementation, we initialize the
 * initial parallel region in the thread_begin event, and the initial task in
 * the implicit_task callback. In this way, for the execution between when the
 * main program starts to the first OpenMP calls, they are not traced. This has
 * to be understood in order to show this execution as sequential portion of the
 * program execution in the analysis.
 *
 * For the initial task lexgion of the whole program, which is created in the
 * implicit_task callback, we set the codeptr_ra as 0x000000000, so far, we do
 * not know what it will be used for. But since it is part of the standard and
 * the OMPT implements this, we can add that lexgion in case it become useful
 * for the future.
 *
 * @param thread_type
 * @param thread_data
 */
void on_ompt_callback_thread_begin(ompt_thread_t thread_type,
                                   ompt_data_t *thread_data) {
  /* No reset and no renumbering: the thread keeps the object (and the
   * lexgion stack) it may already have from another domain. thread_begin is
   * one possible first OpenMP callback of a thread, not a precondition of the
   * others. */
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  s->thread_type = (int)thread_type;
  thread_data->ptr = (void *)s;
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, thread_begin, t, s,
                         (short)thread_type);
  }

  // For initial thread, we need to setup the initial parallel region, which is
  // done here. The initial task is setup in the implicit_task callback
  if (thread_type == ompt_thread_initial)
    pinsight_openmp_open_initial(t, s);
}

#define PRINTF_LEXGION_HEADER                                                  \
  printf("#\t\tcodeptr\t\t\ttype\tcount\t\ttrace count(first-last)\n")
#define PRINTF_LEXGION_INFO(i, lgp)                                            \
  printf("%d\t%p-%p\t%d\t%d\t\t%d(%d-%d)\n", i, lgp->codeptr_ra,               \
         lgp->end_codeptr_ra == NULL ? (void *)NULL_DEFAULT_CODEPTR            \
                                     : lgp->end_codeptr_ra,                    \
         lgp->type, lgp->counter, lgp->trace_counter, lgp->first_trace_num,    \
         lgp->last_trace_num)

//#define PRINT_LEXGION_SUMMARY 1

void on_ompt_callback_thread_end(ompt_data_t *thread_data) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  if (s->has_initial) {
    /* Close the initial parallel region, and the initial task if its end was
     * not delivered (callbacks deregistered meanwhile). Both records are in
     * the state: nothing to pop, and no record of another domain on the
     * thread's stack is touched. */
    s->initial_task_open = 0;
    s->has_initial = 0;
    s->initial_parallel.lgp->end_codeptr_ra = (void *)UNKNOWN_END_CODEPTR;

#ifdef PINSIGHT_BACKTRACE
    retrieve_backtrace();
#endif
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end, t, s,
                           ompt_parallel_team || ompt_parallel_invoker_runtime);
    }
  }
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, thread_end, t, s, 0);
  }

#ifdef PRINT_LEXGION_SUMMARY
  // print out lexgion summary */
  if (t->is_main) {
    printf("==================================================================="
           "===================\n");
    printf("==================================================================="
           "===================\n");
    printf("=========================== PINSIGHT TRACING REPORT "
           "==================================\n");
    printf("==================================================================="
           "===================\n");
    printf("Lexgion report from thread %d: total %d lexgions\n", t->tid,
           t->num_lexgions);
    PRINTF_LEXGION_HEADER;
    int i;
    int count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("parallel, teams and implicit parallel lexgions from thread 0\n");
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->domain == OpenMP_domain_index &&
          lgp->type <= OPENMP_REGION_IMPLICIT_PARALLEL)
        PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("work lexgions (types %d to %d) from thread 0\n", OPENMP_REGION_LOOP,
           OPENMP_REGION_WORK_OTHER);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->domain == OpenMP_domain_index &&
          lgp->type >= OPENMP_REGION_LOOP &&
          lgp->type <= OPENMP_REGION_WORK_OTHER)
        PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("masked lexgions (type %d) from thread 0\n", OPENMP_REGION_MASKED);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->domain == OpenMP_domain_index &&
          lgp->type == OPENMP_REGION_MASKED)
        PRINTF_LEXGION_INFO(count++, lgp);
    }
    printf("==================================================================="
           "=======================\n");
  }
#endif
}

/**
 * This callback is used for both parallel and teams constructs, and
 * (flags & ompt_parallel_league) evaluates to true for teams
 * (flags & ompt_parallel_team) evaluates to true for parallel, from spec:
 *
 * typedef enum ompt_parallel_flag_t {
        ompt_parallel_invoker_program = 0x00000001,
        ompt_parallel_invoker_runtime = 0x00000002,
        ompt_parallel_league = 0x40000000,
        ompt_parallel_team = 0x80000000
   } ompt_parallel_flag_t;
 */
void on_ompt_callback_parallel_begin(
    ompt_data_t *parent_task, /* data of encountering task           */
    const ompt_frame_t *parent_task_frame, /* frame data of encountering task */
    ompt_data_t *parallel_data, unsigned int requested_team_size, int flag,
    const void *codeptr_ra) {
  pinsight_check_pause(); /* cooperative pause for introspection */
  /* Configuration reloading and mode switching are now handled by the
   * dedicated control thread (pinsight_control_thread.c). No deferred
   * reconfig checks needed here — mode flags are volatile and read
   * directly by the callbacks. */

  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode))
    return;

  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* before the push and before the context below changes */
  lexgion_record_t *enc = pinsight_openmp_encountering_task(t, s, parent_task);
  /* The encountering task is the thread's innermost open task. Its level is
   * the one the new region is nested in, and the levels above it were left by
   * ends that were not seen. The region the new one is nested in is that
   * level's region, unless that is the thread's initial region; NULL for an
   * outermost region, and if the encountering task is not known. On a worker
   * thread that region's record is on the master's stack, and it is open. */
  lexgion_record_t *nested_in = NULL;
  if (openmp_level_find(t, s, NULL, enc) && s->cur.parallel_lgp != NULL &&
      s->cur.parallel_lgp->type != OPENMP_REGION_IMPLICIT_PARALLEL)
    nested_in = s->cur.parallel;
  /* The same for the lexgion records above the encountering task's. Only
   * if the task's record is known to be open: on this thread's stack, or the
   * thread's initial task (then no region is open on this thread at all). */
  if (enc != NULL && (lexgion_on_stack(t, enc) || enc == &s->initial_task))
    pinsight_openmp_drop_stale(t, enc);
  lexgion_record_t *record =
      lexgion_begin(t, OpenMP_domain_index,
                    (flag & ompt_parallel_league) ? OPENMP_REGION_TEAMS
                                                  : OPENMP_REGION_PARALLEL,
                    codeptr_ra);
  /* The thread enters the level of the new region, as thread 0 of the new
   * team. The level it was in stays below and is current again at
   * parallel_end. */
  if (record != NULL && !openmp_level_enter(s, record, 1)) {
    pop_lexgion(t, NULL); /* no memory for the level */
    record = NULL;
  }
  if (record == NULL) {
    /* lexgion table or stack full: the region is not tracked. Its implicit
     * tasks, its constructs and its end find no record in parallel_data and
     * skip; the thread's context stays that of the enclosing region. */
    parallel_data->ptr = NULL;
    return;
  }
  s->cur.nested = (nested_in != NULL);
  lexgion_t *lgp = record->lgp;
  parallel_data->ptr = record;

  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lexgion_set_trace_config(
        lgp, OpenMP_domain_index); // set the trace config for the lexgion if it
                                   // has not been set before
    /* An outermost region, or a region with a config of its own, decides
     * for itself and is counted. A nested region without its own config takes
     * the decision of the instance it is nested in: one load, no rate test.
     * That instance took its decision the same way, so the decision comes
     * from the nearest enclosing region that decides for itself. */
    int rate_limited = parallel_is_rate_limited(lgp, s->cur.nested);
    if (rate_limited ? lexgion_trace_decision_rate(lgp)
                     : (int)nested_in->trace_bit
        /* && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_parallel_begin) */
        /* this is redundant check since parallel_begin event should be
         * always enabled in the trace config */
    ) {
      record->trace_bit = 1;
      if (rate_limited)
        lexgion_trace_commit(lgp);
      void *enter_frame_ptr = (parent_task_frame == NULL)
                                  ? NULL
                                  : parent_task_frame->enter_frame.ptr;
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_begin, t, s,
                           requested_team_size, flag, enter_frame_ptr);
    }
  } else { // The MONITORING mode does not need to do anything
  }
}

/**
 * Also for both teams and parallel constructs, use flag to know which one,
 * check parallel_begin
 */
void on_ompt_callback_parallel_end(ompt_data_t *parallel_data,
                                   ompt_data_t *parent_task, int flag,
                                   const void *codeptr_ra) {
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode))
    return;

  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* This instance's record, as parallel_begin left it in the runtime's data.
   * NULL: the begin was not seen (the mode was switched on while the region
   * was open) or the region is not tracked; there is nothing to end, and the
   * thread's context was not changed. Not "the record on top": that is
   * another region's, or none, in those cases. */
  lexgion_record_t *prec = (lexgion_record_t *)parallel_data->ptr;
  if (prec == NULL)
    return;
  /* The level of this region becomes current: the levels above it are of
   * regions nested in it whose end was not seen. The records of this region
   * then carry its own codeptr and record id. No level: it was left when the
   * region's record went from the stack; the thread's context is already
   * that of an enclosing level. */
  int has_level = openmp_level_find(t, s, prec, NULL);
  /* Pop the record and whatever is above it: records left by ends that were
   * not seen. NULL if the record is no longer on the stack. */
  lexgion_t *lgp = lexgion_end_record(t, prec);
  unsigned int traced = (lgp != NULL) ? prec->trace_bit : 0;
  /* the same answer as at the instance's begin: both read the level's
   * `nested`. Without a level the instance is not taken for counted. */
  int rate_limited =
      (lgp != NULL) && (has_level ? parallel_is_rate_limited(lgp, s->cur.nested)
                                  : lexgion_has_address_specific_config(lgp));
  if (lgp != NULL)
    lgp->end_codeptr_ra = codeptr_ra;
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced) {

#ifdef PINSIGHT_BACKTRACE
    retrieve_backtrace();
#endif
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end, t, s, flag);
    /* Only an instance that was counted at its begin (see
     * parallel_is_rate_limited) can end a tracing window. */
    if (rate_limited) {
      lexgion_post_trace_update(lgp);
    }
  }
  /* The thread is back in the level it was in when it began the region: the
   * region and the task it is in, and the number it has in that team (0 only
   * if it is that team's thread 0: a worker of an outer region can begin a
   * nested one). This does not depend on the encountering task having a
   * record, which an explicit task has not. */
  if (has_level && s->num_outer > 0)
    openmp_level_leave(s);
}

/**
 * only parallel, teams and initial implicit tasks can trigger this callback
 * (flags & ompt_task_initial) evaluates to true for the initial implicit task
 * created from the initial implicit parallel region (flags &
 * ompt_task_implicit) evaluates to true for the regular implicit tasks of both
 * teams and parallel region
 */
void on_ompt_callback_implicit_task(ompt_scope_endpoint_t endpoint,
                                    ompt_data_t *parallel_data,
                                    ompt_data_t *task_data,
                                    unsigned int team_size,
                                    unsigned int thread_num, int flags) {
  pinsight_check_pause(); /* cooperative pause for introspection */
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode))
    return;
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  switch (endpoint) {
  case ompt_scope_begin: {
    lexgion_record_t *parallel_record = (lexgion_record_t *)parallel_data->ptr;
    int initial = 0; /* the initial task of this thread's initial region */
    if ((flags & ompt_task_initial) && parallel_record == NULL) {
      /* An initial task whose parallel region had no parallel_begin: the
       * initial implicit task of the thread's initial parallel region (the
       * initial tasks of a teams construct come with the record that
       * parallel_begin put in parallel_data). Its record is kept in the
       * thread's state, not on the stack. */
      if (!s->initial_task_open) {
        /* no thread_begin was seen: open it here */
        pinsight_openmp_open_initial(t, s);
        if (s->has_initial) {
          parallel_record = &s->initial_parallel;
          initial = 1;
        }
      } else {
        /* a second initial task while the first is open, of a region whose
         * begin was not seen: as for any implicit task, in the context the
         * thread has */
        parallel_record = s->cur.parallel;
      }
      parallel_data->ptr = (void *)parallel_record;
    }

    /* Guard: no parallel region to attach the task to: its parallel_begin
     * was not seen (callbacks registered in the middle of the region), or
     * the initial region could not be opened. */
    if (parallel_record == NULL)
      return;
    /* The thread that began the region is in the region's level since
     * parallel_begin (and a thread is in the level of its initial region
     * since that was opened). Any other thread is a worker of the region: it
     * was taken from the runtime's pool and has nothing open, so the level
     * of this region is its only one. */
    if (!openmp_level_find(t, s, parallel_record, NULL))
      openmp_level_enter(s, parallel_record, 0);
    /* The thread's number in the team. Not the callback's argument for the
     * initial task of the thread's initial region: libomp passes 1 there, and
     * the thread is thread 0 of that region. */
    s->cur.thread_num = initial ? 0 : (int)thread_num;
    s->pub.thread_num = s->cur.thread_num;
    if (!(flags & ompt_task_initial) &&
        !lexgion_on_stack(t, parallel_record)) {
      /* The region's record is not on this thread's stack: the thread did not
       * begin the region, it was taken from the runtime's pool and had
       * nothing open. Whatever OpenMP left on its stack is of instances whose
       * end was not seen. */
      lexgion_record_t *top;
      while ((top = top_lexgion(t)) != NULL && top->lgp != NULL &&
             top->lgp->domain == OpenMP_domain_index)
        pop_lexgion(t, NULL);
    }
    /* no construct of this region is open on the thread yet */
    construct_begin_task_boundary(t, s, parallel_record);
    /// Here a new lexgion with the same codeptr as the parallel region is
    /// created, but this lexgion has the type of an implicit or initial task
    /// (the initial tasks of a teams construct are initial tasks too)
    int task_type = (flags & ompt_task_initial) ? OPENMP_REGION_INITIAL_TASK
                                                : OPENMP_REGION_IMPLICIT_TASK;
    lexgion_record_t *task_record =
        initial
            ? lexgion_begin_detached(t, &s->initial_task, OpenMP_domain_index,
                                     task_type, s->cur.parallel_codeptr)
            : lexgion_begin(t, OpenMP_domain_index, task_type,
                            s->cur.parallel_codeptr);
    s->cur.task = task_record;
    task_data->ptr = (void *)task_record;
    if (task_record == NULL) /* lexgion table or stack full: task not tracked */
      return;
    if (initial)
      s->initial_task_open = 1;
    s->cur.task_codeptr = s->cur.parallel_codeptr;
    s->cur.task_record_id = task_record->record_id;
    lexgion_t *lgp = parallel_record->lgp;
    /* Take the region instance's decision over to this thread's own record;
     * the master's parallel record is valid here (the region is open). */
    task_record->trace_bit = parallel_record->trace_bit;
    if (lgp != NULL && PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) &&
        task_trace_bit(s, task_data) &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_implicit_task)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_begin, t, s,
                           team_size);
    }
    break;
  }
  case ompt_scope_end: {
    // parallel_data is NULL here
    /* Stale _end event from a monitoring-mode region: implicit_task_begin
     * never fired for this thread, so task_data->ptr is NULL and the
     * lexgion stack is empty.  Skip safely. */
    if (task_data->ptr == NULL)
      break;
    lexgion_record_t *task_record = (lexgion_record_t *)task_data->ptr;
    unsigned int traced;
    lexgion_t *lgp;
    if (task_record == &s->initial_task) {
      /* the initial task: its record is in the state, nothing to pop */
      if (!s->initial_task_open)
        break;
      s->initial_task_open = 0;
      traced = task_record->trace_bit;
      lgp = task_record->lgp;
    } else {
      /* Pop the task's own record and whatever is above it: records of work
       * constructs or nested regions whose end was not seen. If the record
       * is not on this thread's stack (it was removed, or the pointer is from
       * a state that is gone), leave the stack alone. */
      lgp = lexgion_end_record(t, task_record);
      if (lgp == NULL)
        break;
      traced = task_record->trace_bit;
    }
    /* The task's level becomes current: the levels above it are of regions
     * begun in the task whose end was not seen. */
    int has_level = openmp_level_find(t, s, NULL, task_record);
    /* every construct of the task's region is closed on this thread */
    if (has_level)
      construct_begin_task_boundary(t, s, s->cur.parallel);
    lgp->end_codeptr_ra = (void *)
        UNKNOWN_END_CODEPTR; // Sadly, it is unknow at this point since
                             // parallel_end happens after this event callback
    /* The region's lexgion, from the level: on a worker the region's record
     * is the master's and can be in use for another instance by now. */
    lexgion_t *parallel_lgp = s->cur.parallel_lgp;
    if (parallel_lgp != NULL &&
        PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(parallel_lgp, OpenMP_domain_index,
                                    ompt_callback_implicit_task)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_end, t, s,
                           team_size);
      /* No lexgion_post_trace_update here: implicit_task is associated
       * with the enclosing parallel region.  Rate-limiting for the
       * parallel region is enforced by the master thread at parallel_end.
       * The implicit_task lexgion exists mainly so non-master threads
       * can access the enclosing task record. */
    }
    /* The task is over. The thread stays in the level: on the thread that
     * began the region until parallel_end, which comes next; on a worker until
     * its next implicit task begins. */
    if (has_level)
      s->cur.task = NULL;
    break;
  }
  }
}

void on_ompt_callback_work(ompt_work_t wstype, ompt_scope_endpoint_t endpoint,
                           ompt_data_t *parallel_data, ompt_data_t *task_data,
                           uint64_t count, const void *codeptr_ra) {
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode))
    return;
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* The record of the parallel region the construct binds to. NULL: the
   * region is not tracked (its begin was not seen: the mode was switched on
   * while it was open; or the lexgion table or stack was full), and so its
   * constructs are not either, at their begin and at their end alike. */
  lexgion_record_t *parallel_record =
      (parallel_data != NULL) ? (lexgion_record_t *)parallel_data->ptr : NULL;
  if (parallel_record == NULL)
    return;
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  switch (endpoint) {
  case ompt_scope_begin:
    construct_begin_push(s, pinsight_openmp_work_region(wstype),
                         parallel_record, codeptr_ra);
    traced = task_trace_bit(s, task_data); /* unless it has its own lexgion */
    /* A work lexgion of its own only for a construct that has an
     * address-specific config and is not combined with the parallel
     * construct (Option C). NULL also if the lexgion table or the stack is
     * full: the construct then follows the parallel region like one without
     * a config. */
    record = NULL;
    if (codeptr_ra != s->cur.parallel_codeptr &&
        codeptr_ra != s->cur.task_codeptr) {
      lexgion_trace_config_t *addr_config =
          retrieve_lexgion_trace_config(codeptr_ra);
      if (addr_config)
        record = lexgion_begin(t, OpenMP_domain_index,
                               pinsight_openmp_work_region(wstype), codeptr_ra);
      if (record != NULL) {
        lgp = record->lgp;
        lgp->trace_config = addr_config;
        traced = PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) &&
                 lexgion_trace_decision_rate(lgp);
        if (traced) {
          record->trace_bit = 1;
          lexgion_trace_commit(lgp);
        }
        s->enclosing_work_lgp = lgp; /* save for subsequent barrier */
        s->enclosing_work_trace_bit = traced;
      }
    }
    if (record == NULL) {
      /* No lexgion of its own (no address-specific config, or a construct
       * combined with the parallel/task/team): piggyback on the enclosing
       * parallel region, also for the event switches */
      record = parallel_record;
      lgp = record->lgp;
      s->enclosing_work_lgp = NULL; /* no work lexgion created */
    }

    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_work)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_begin, t, s,
                           (short)wstype, codeptr_ra, (void *)0x000000,
                           record->record_id, count);
    }

    switch (wstype) {
    case ompt_work_loop:
      break;
    case ompt_work_sections:
      break;
    case ompt_work_single_executor:
      break;
    case ompt_work_single_other:
      break;
    case ompt_work_workshare:
      break;
    case ompt_work_distribute:
      break;
    case ompt_work_taskloop:
      break;
    }
    break;
  case ompt_scope_end:;
    unsigned int record_id;
    const void *begin_codeptr = construct_begin_pop(
        s, pinsight_openmp_work_region(wstype), parallel_record);
    /* Check if a work lexgion was created at begin (address-specific config)
     * before popping.  Only rate-limit if work has its own lexgion. */
    /* The top record is this construct's own if it is an OpenMP record of
     * this construct's type. The stack may be empty (a construct outside any
     * parallel region: the initial region's records are not on the stack),
     * have another domain's record on top, or the record of an enclosing
     * work construct of another type (a single around this taskloop). */
    lexgion_record_t *top = top_lexgion(t);
    int work_has_own_lexgion =
        (top != NULL && top->lgp->domain == OpenMP_domain_index &&
         top->lgp->type == pinsight_openmp_work_region(wstype));
    if (work_has_own_lexgion) {
      /* A work lexgion was created at begin, pop it */
      traced = top->trace_bit;
      lgp = lexgion_end(t, &record_id);
      lgp->end_codeptr_ra = codeptr_ra;
    } else {
      /* Piggybacked on the enclosing parallel region, no lexgion to pop.
       * Use the SAME record as the begin branch above. The stack top is not
       * it: inside a parallel region the top is the implicit task's record,
       * whose lexgion never gets a trace decision (trace_bit 0), so reading
       * the top dropped every work_end record. */
      lgp = parallel_record->lgp;
      record_id = parallel_record->record_id;
      traced = task_trace_bit(s, task_data);
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_work)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_end, t, s,
                           (short)wstype, begin_codeptr, codeptr_ra, record_id,
                           count);
      /* Rate-limit only if work region has its own lexgion, meaning user
       * provided an address-specific config for this work region. */
      if (work_has_own_lexgion) {
        lexgion_post_trace_update(lgp);
      }
    }
    break;
  }
}

void on_ompt_callback_masked(ompt_scope_endpoint_t endpoint,
                             ompt_data_t *parallel_data, ompt_data_t *task_data,
                             const void *codeptr_ra) {
  if (!DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode))
    return;
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* as in the work callback: no record, the region is not tracked */
  lexgion_record_t *parallel_record =
      (parallel_data != NULL) ? (lexgion_record_t *)parallel_data->ptr : NULL;
  if (parallel_record == NULL)
    return;
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  switch (endpoint) {
  case ompt_scope_begin:;
    construct_begin_push(s, OPENMP_REGION_MASKED, parallel_record, codeptr_ra);
    traced = task_trace_bit(s, task_data); /* unless it has its own lexgion */
    /* Option C: Only create a masked lexgion if address-specific config
     * exists; NULL also if the lexgion table or the stack is full */
    lexgion_trace_config_t *addr_config =
        retrieve_lexgion_trace_config(codeptr_ra);
    record = addr_config ? lexgion_begin(t, OpenMP_domain_index,
                                         OPENMP_REGION_MASKED, codeptr_ra)
                         : NULL;
    if (record != NULL) {
      lgp = record->lgp;
      lgp->trace_config = addr_config;
      traced = PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) &&
               lexgion_trace_decision_rate(lgp);
      if (traced) {
        record->trace_bit = 1;
        lexgion_trace_commit(lgp);
      }
    } else {
      /* Piggyback on enclosing parallel region */
      record = parallel_record;
      lgp = record->lgp;
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_masked)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, masked_begin, t, s,
                           codeptr_ra, (void *)0x000000, record->record_id);
    }
    break;
  case ompt_scope_end:;
    unsigned int record_id;
    const void *begin_codeptr =
        construct_begin_pop(s, OPENMP_REGION_MASKED, parallel_record);
    /* Check if a masked lexgion was created at begin (address-specific config)
     * before popping.  Only rate-limit if masked has its own lexgion. */
    lexgion_record_t *top = top_lexgion(t);
    int masked_has_own_lexgion =
        (top != NULL && top->lgp->domain == OpenMP_domain_index &&
         top->lgp->type == OPENMP_REGION_MASKED);
    traced = task_trace_bit(s, task_data);
    if (masked_has_own_lexgion) {
      traced = top->trace_bit;
      lgp = lexgion_end(t, &record_id);
      lgp->end_codeptr_ra = codeptr_ra;
    } else {
      /* Piggybacked on enclosing region */
      lgp = parallel_record->lgp;
      record_id = parallel_record->record_id;
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_masked)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, masked_end, t, s,
                           begin_codeptr, codeptr_ra, record_id);
      /* Rate-limit only if masked region has its own lexgion, meaning user
       * provided an address-specific config for this masked region. */
      if (masked_has_own_lexgion) {
        lexgion_post_trace_update(lgp);
      }
    }
    break;
  }
}

/**
 * In this callback, we will separate parallel_join sync from
 * barrier/taskwait/taskgroup sync
 *
 * @param kind
 * @param endpoint
 * @param parallel_data
 * @param task_data
 * @param codeptr_ra
 */
void on_ompt_callback_sync_region(ompt_sync_region_t kind,
                                  ompt_scope_endpoint_t endpoint,
                                  ompt_data_t *parallel_data,
                                  ompt_data_t *task_data,
                                  const void *codeptr_ra) {
  /* Sync callbacks have no bookkeeping role (no lexgion_begin/end).
   * Only needed in TRACING mode for LTTng emission. */
  if (!PINSIGHT_SHOULD_TRACE(OpenMP_domain_index))
    return;
  if (task_data->ptr == NULL)
    return; /* Mode transition: task_data not yet initialized */
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  lexgion_t *lgp;
  switch (endpoint) {
  case ompt_scope_begin: {
    switch (kind) {
#if COMPLETE_OPENMPRUNTIME_IMPLEMENTATION_4_BARRIER // until we have a runtime
                                                    // that fully support this
                                                    // as defined in the
                                                    // standard
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      printf("sync_region: codeptr: %p, parallel_code_ptr: %p, thread num: %d, "
             "trace_bit: %d\n",
             codeptr_ra, s->cur.parallel_codeptr, t->tid, trace_bit);
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin, t, s, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_explicit_sync_begin, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (s->enclosing_work_lgp != NULL)
        lgp = s->enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_begin, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
#else // LLVM OpenMP runtime does not fully implement the different kinds of
      // barrier, thus we use the following workaround
    case ompt_sync_region_barrier: // barrier (implicit or explicit)
    case ompt_sync_region_barrier_explicit:
    case ompt_sync_region_barrier_implicit: // for join barrier and implicit
                                            // barrier such as at the end of a
                                            // for loop
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        lexgion_record_t *record = (lexgion_record_t *)parallel_data->ptr;
        lgp = record->lgp;
        if (task_trace_bit(s, task_data)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin, t, s, 0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (s->enclosing_work_lgp != NULL)
          lgp = s->enclosing_work_lgp;
        else
          lgp = ((lexgion_record_t *)parallel_data->ptr)->lgp;
        if (work_or_task_trace_bit(s, task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               barrier_implicit_sync_begin, t, s,
                               (unsigned short)kind, codeptr_ra);
        }
      }
      break;
#endif
    case ompt_sync_region_taskwait:
    case ompt_sync_region_reduction:
    case ompt_sync_region_taskgroup:
      break;
    }
    break;
  }
  case ompt_scope_end: {
    switch (kind) {
#if COMPLETE_OPENMPRUNTIME_IMPLEMENTATION_4_BARRIER
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sycn region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_join_sync_end,
                               t, s, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust, barrier_explicit_sync_end,
                             t, s, (unsigned short)kind, codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (s->enclosing_work_lgp != NULL)
        lgp = s->enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust, barrier_implicit_sync_end,
                             t, s, (unsigned short)kind, codeptr_ra);
      }
      s->enclosing_work_lgp = NULL; /* barrier done, clear work lgp */
      break;
#else
    case ompt_sync_region_barrier: // barrier (implicit or explicit)
    case ompt_sync_region_barrier_explicit:
    case ompt_sync_region_barrier_implicit: // for join barrier and implicit
                                            // barrier such as at the end of a
                                            // for loop
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sycn region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        lgp = s->cur.parallel_lgp;
        if (task_trace_bit(s, task_data)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_join_sync_end,
                               t, s, 0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (s->enclosing_work_lgp != NULL)
          lgp = s->enclosing_work_lgp;
        else
          lgp = s->cur.parallel_lgp;
        if (work_or_task_trace_bit(s, task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               barrier_implicit_sync_end, t, s,
                               (unsigned short)kind, codeptr_ra);
        }
        s->enclosing_work_lgp = NULL; /* barrier done, clear work lgp */
      }
      break;
#endif
    case ompt_sync_region_taskwait:
    case ompt_sync_region_taskgroup:
    case ompt_sync_region_reduction:
      break;
    }
    break;
  }
  }
}

void on_ompt_callback_sync_region_wait(ompt_sync_region_t kind,
                                       ompt_scope_endpoint_t endpoint,
                                       ompt_data_t *parallel_data,
                                       ompt_data_t *task_data,
                                       const void *codeptr_ra) {
  /* Sync_region_wait has no bookkeeping role — only needed for TRACING. */
  if (!PINSIGHT_SHOULD_TRACE(OpenMP_domain_index))
    return;
  if (task_data->ptr == NULL)
    return; /* Mode transition: task_data not yet initialized */
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  lexgion_t *lgp;
  switch (endpoint) {
  case ompt_scope_begin: {
    switch (kind) {
#if COMPLETE_OPENMPRUNTIME_IMPLEMENTATION_4_BARRIER
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL ||
          s->cur.parallel_codeptr == codeptr_ra) { // safety
                                                   // check
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_begin, t, s, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_explicit_sync_wait_begin, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion in the
       * sync_wait callback */
      /* Use work lexgion's lgp if one was explicitly created */
      if (s->enclosing_work_lgp != NULL)
        lgp = s->enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_wait_begin, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
#else
    case ompt_sync_region_barrier: // barrier (implicit or explicit)
    case ompt_sync_region_barrier_explicit:
    case ompt_sync_region_barrier_implicit: // for join barrier and implicit
                                            // barrier such as at the end of a
                                            // for loop
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        lexgion_record_t *record = (lexgion_record_t *)parallel_data->ptr;
        lgp = record->lgp;
        if (task_trace_bit(s, task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_begin, t, s, 0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion in the
         * sync_wait callback */
        /* Use work lexgion's lgp if one was explicitly created */
        if (s->enclosing_work_lgp != NULL)
          lgp = s->enclosing_work_lgp;
        else
          lgp = s->cur.parallel_lgp;
        if (work_or_task_trace_bit(s, task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               barrier_implicit_sync_wait_begin, t, s,
                               (unsigned short)kind, codeptr_ra);
        }
      }
      break;
#endif
    case ompt_sync_region_taskwait:
    case ompt_sync_region_taskgroup:
    case ompt_sync_region_reduction:
      break;
    }
    break;
  }
  case ompt_scope_end: {
    switch (kind) {
#if COMPLETE_OPENMPRUNTIME_IMPLEMENTATION_4_BARRIER
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sync region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_end, t, s, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_explicit_sync_wait_end, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (s->enclosing_work_lgp != NULL)
        lgp = s->enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_wait_end, t, s,
                             (unsigned short)kind, codeptr_ra);
      }
      break;
#else
    case ompt_sync_region_barrier: // barrier (implicit or explicit)
    case ompt_sync_region_barrier_explicit:
    case ompt_sync_region_barrier_implicit: // for join barrier and implicit
                                            // barrier such as at the end of a
                                            // for loop
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || s->cur.parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sycn region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        lgp = s->cur.parallel_lgp;
        if (lgp == NULL)
          break; /* Safety: no valid lexgion context */
        if (task_trace_bit(s, task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_end, t, s, 0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (s->enclosing_work_lgp != NULL)
          lgp = s->enclosing_work_lgp;
        else
          lgp = s->cur.parallel_lgp;
        if (work_or_task_trace_bit(s, task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               barrier_implicit_sync_wait_end, t, s,
                               (unsigned short)kind, codeptr_ra);
        }
      }
      break;
#endif
    case ompt_sync_region_taskwait:
    case ompt_sync_region_taskgroup:
    case ompt_sync_region_reduction:
      break;
    }
    break;
  }
  }
}

static void on_ompt_callback_mutex_acquire(ompt_mutex_t kind, unsigned int hint,
                                           unsigned int impl,
                                           ompt_wait_id_t wait_id,
                                           const void *codeptr_ra) {
  switch (kind) {
  case ompt_mutex_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_wait_lock: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  case ompt_mutex_nest_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_wait_nest_lock: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  case ompt_mutex_critical:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_wait_critical: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  case ompt_mutex_atomic:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_wait_atomic: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  case ompt_mutex_ordered:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_wait_ordered: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  default:
    break;
  }
}

static void on_ompt_callback_mutex_acquired(ompt_mutex_t kind,
                                            ompt_wait_id_t wait_id,
                                            const void *codeptr_ra) {
  switch (kind) {
  case ompt_mutex_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_acquired_lock: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_nest_lock:
    if (debug_on) {
      printf("%" PRIu64
             ": ompt_event_acquired_nest_lock_first: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_critical:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_acquired_critical: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_atomic:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_acquired_atomic: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_ordered:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_acquired_ordered: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  default:
    break;
  }
}

static void on_ompt_callback_mutex_released(ompt_mutex_t kind,
                                            ompt_wait_id_t wait_id,
                                            const void *codeptr_ra) {
  switch (kind) {
  case ompt_mutex_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_lock: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_nest_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_nest_lock_last: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_critical:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_critical: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_atomic:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_atomic: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_ordered:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_ordered: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  default:
    break;
  }
}

static void on_ompt_callback_nest_lock(ompt_scope_endpoint_t endpoint,
                                       ompt_wait_id_t wait_id,
                                       const void *codeptr_ra) {
  switch (endpoint) {
  case ompt_scope_begin:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_acquired_nest_lock_next: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_scope_end:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_release_nest_lock_prev: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  }
}

static void on_ompt_callback_flush(ompt_data_t *thread_data,
                                   const void *codeptr_ra) {
  if (debug_on) {
    printf("%" PRIu64 ": ompt_event_flush: codeptr_ra=%p\n", thread_data->value,
           codeptr_ra);
  }
}

static void on_ompt_callback_cancel(ompt_data_t *task_data, int flags,
                                    const void *codeptr_ra) {
  const char *first_flag_value;
  const char *second_flag_value;
  if (flags & ompt_cancel_parallel)
    first_flag_value = ompt_cancel_flag_t_values[0];
  else if (flags & ompt_cancel_sections)
    first_flag_value = ompt_cancel_flag_t_values[1];
  else if (flags & ompt_cancel_loop)
    first_flag_value = ompt_cancel_flag_t_values[2];
  else if (flags & ompt_cancel_taskgroup)
    first_flag_value = ompt_cancel_flag_t_values[3];

  if (flags & ompt_cancel_activated)
    second_flag_value = ompt_cancel_flag_t_values[4];
  else if (flags & ompt_cancel_detected)
    second_flag_value = ompt_cancel_flag_t_values[5];
  else if (flags & ompt_cancel_discarded_task)
    second_flag_value = ompt_cancel_flag_t_values[6];

  if (debug_on) {
    printf("%" PRIu64 ": ompt_event_cancel: task_data=%" PRIu64
           ", flags=%s|%s=%" PRIu32 ", codeptr_ra=%p\n",
           ompt_get_thread_data()->value, task_data->value, first_flag_value,
           second_flag_value, flags, codeptr_ra);
  }
}

// Note: Obsoleted in TR7, as it was weird/impossible to implement correctly.
// static void
// on_ompt_callback_idle(
//  ompt_scope_endpoint_t endpoint)
//{
//  switch(endpoint)
//  {
//    case ompt_scope_begin:
//      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, global_thread_numle_begin,
//      global_thread_num, ompt_get_thread_data());
//      //printf("%" PRIu64 ": ompt_event_idle_begin:\n",
//      ompt_get_thread_data()->value);
//      //printf("%" PRIu64 ": ompt_event_idle_begin: global_thread_num=%"
//      PRIu64 "\n", ompt_get_thread_data()->value, thread_data.value); break;
//    case ompt_scope_end:
//      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, global_thread_numle_end,
//      global_thread_num, ompt_get_thread_data());
//      //printf("%" PRIu64 ": ompt_event_idle_end:\n",
//      ompt_get_thread_data()->value);
//      //printf("%" PRIu64 ": ompt_event_idle_end: global_thread_num=%" PRIu64
//      "\n", ompt_get_thread_data()->value, thread_data.value); break;
//  }
//}

static void on_ompt_callback_lock_init(ompt_mutex_t kind, unsigned int hint,
                                       unsigned int impl,
                                       ompt_wait_id_t wait_id,
                                       const void *codeptr_ra) {
  switch (kind) {
  case ompt_mutex_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_init_lock: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  case ompt_mutex_nest_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_init_nest_lock: wait_id=%" PRIu64
             ", hint=%" PRIu32 ", impl=%" PRIu32 ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, hint, impl, codeptr_ra);
    }
    break;
  default:
    break;
  }
}

static void on_ompt_callback_lock_destroy(ompt_mutex_t kind,
                                          ompt_wait_id_t wait_id,
                                          const void *codeptr_ra) {
  switch (kind) {
  case ompt_mutex_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_destroy_lock: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  case ompt_mutex_nest_lock:
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_destroy_nest_lock: wait_id=%" PRIu64
             ", return_address=%p \n",
             ompt_get_thread_data()->value, wait_id, codeptr_ra);
    }
    break;
  default:
    break;
  }
}

static void
on_ompt_callback_task_create(ompt_data_t *encountering_task_data,
                             const ompt_frame_t *encountering_task_frame,
                             ompt_data_t *new_task_data, int type,
                             int has_dependences, const void *codeptr_ra) {
  if (new_task_data->ptr)
    printf("0: new_task_data initially not null\n");

  /** this is not useful anymore since the initial implicit task callback is
   * triggered as callback_implicit_task, not callback_task_create
   */
  // printf("callback_task_create fired\n");
  if (type & ompt_task_initial) {
  }
}

static void on_ompt_callback_task_schedule(ompt_data_t *first_task_data,
                                           ompt_task_status_t prior_task_status,
                                           ompt_data_t *second_task_data) {
  if (debug_on) {
    printf("%" PRIu64 ": ompt_event_task_schedule: first_task_id=%" PRIu64
           ", second_task_id=%" PRIu64 ", prior_task_status=%s=%d\n",
           ompt_get_thread_data()->value, first_task_data->value,
           second_task_data->value,
           ompt_task_status_t_values[prior_task_status], prior_task_status);
  }
  if (prior_task_status == ompt_task_complete) {
    if (debug_on) {
      printf("%" PRIu64 ": ompt_event_task_end: task_id=%" PRIu64 "\n",
             ompt_get_thread_data()->value, first_task_data->value);
    }
  }
}

static void on_ompt_callback_dependences(ompt_data_t *task_data,
                                         const ompt_dependence_t *deps,
                                         int ndeps) {

  if (debug_on) {
    printf("%" PRIu64 ": ompt_event_task_dependences: task_id=%" PRIu64
           ", deps=%p, ndeps=%d\n",
           ompt_get_thread_data()->value, task_data->value, (void *)deps,
           ndeps);
  }
}

static void on_ompt_callback_task_dependence(ompt_data_t *first_task_data,
                                             ompt_data_t *second_task_data) {
  if (debug_on) {
    printf("%" PRIu64
           ": ompt_event_task_dependence_pair: first_task_id=%" PRIu64
           ", second_task_id=%" PRIu64 "\n",
           ompt_get_thread_data()->value, first_task_data->value,
           second_task_data->value);
  }
}

static int on_ompt_callback_control_tocol(uint64_t command, uint64_t modifier,
                                          void *arg, const void *codeptr_ra) {
  if (debug_on) {
    printf("%" PRIu64 ": ompt_event_control_tool: command=%" PRIu64
           ", modifier=%" PRIu64 ", arg=%p, codeptr_ra=%p\n",
           ompt_get_thread_data()->value, command, modifier, arg, codeptr_ra);
  }
  return 0; // success
}

/**
 * Register or deregister OpenMP callbacks based on current domain mode.
 * Three modes:
 *   TRACING    — register all callbacks
 *   MONITORING — register only essential callbacks (thread lifecycle,
 *                parallel begin/end, implicit_task) for region counting;
 *                deregister high-frequency callbacks (sync, work, etc.)
 *   OFF        — deregister all except thread lifecycle (needed for
 *                stack cleanup at shutdown)
 *
 * Called from ompt_initialize (initial setup) and from the control
 * thread when a mode change is applied.
 */
void pinsight_register_openmp_callbacks(void) {
  domain_trace_mode_t mode =
      domain_trace_config[OpenMP_domain_index].mode;
  domain_info_t *di = OpenMP_domain_info;

  for (int i = 0; i < di->event_id_upper; i++) {
    struct event *ev = &di->event_table[i];
    if (!ev->valid || ev->callback == NULL)
      continue; /* unimplemented or invalid slot */

    int is_lifecycle = (ev->native_id == ompt_callback_thread_begin ||
                        ev->native_id == ompt_callback_thread_end);

    if (mode == PINSIGHT_TRACE_MODE_TRACING) {
      /* TRACING: register everything */
      ompt_set_callback(ev->native_id, (ompt_callback_t)ev->callback);
    } else if (mode == PINSIGHT_TRACE_MODE_MONITORING) {
      /* MONITORING: keep only thread lifecycle + parallel begin/end. */
      if (is_lifecycle || ev->native_id == ompt_callback_parallel_begin ||
          ev->native_id == ompt_callback_parallel_end) {
        ompt_set_callback(ev->native_id, (ompt_callback_t)ev->callback);
      } else {
        ompt_set_callback(ev->native_id, (ompt_callback_t)NULL);
      }
    } else {
      /* OFF: deregister everything except thread lifecycle (zero overhead). */
      if (is_lifecycle)
        continue;
      ompt_set_callback(ev->native_id, (ompt_callback_t)NULL);
    }
  }
}

/**
 * Called by the control thread to apply OpenMP domain mode changes.
 * Tested safe from non-OpenMP pthread on LLVM libomp.
 */
void pinsight_control_openmp_apply_mode(void) {
  pinsight_register_openmp_callbacks();
}

int ompt_initialize(ompt_function_lookup_t lookup, int initial_device_num,
                    ompt_data_t *tool_data) {
  ompt_set_callback = (ompt_set_callback_t)lookup("ompt_set_callback");
  ompt_get_task_info = (ompt_get_task_info_t)lookup("ompt_get_task_info");
  ompt_get_thread_data = (ompt_get_thread_data_t)lookup("ompt_get_thread_data");
  ompt_get_parallel_info =
      (ompt_get_parallel_info_t)lookup("ompt_get_parallel_info");
  ompt_get_unique_id = (ompt_get_unique_id_t)lookup("ompt_get_unique_id");

  ompt_get_num_places = (ompt_get_num_places_t)lookup("ompt_get_num_places");
  ompt_get_place_proc_ids =
      (ompt_get_place_proc_ids_t)lookup("ompt_get_place_proc_ids");
  ompt_get_place_num = (ompt_get_place_num_t)lookup("ompt_get_place_num");
  ompt_get_partition_place_nums =
      (ompt_get_partition_place_nums_t)lookup("ompt_get_partition_place_nums");
  ompt_get_proc_id = (ompt_get_proc_id_t)lookup("ompt_get_proc_id");
  ompt_finalize_tool_fn = (ompt_finalize_tool_t)lookup("ompt_finalize_tool");

  /* Register or deregister callbacks based on current domain mode */
  pinsight_register_openmp_callbacks();
  /* free a thread's OpenMP state when the thread exits */
  pinsight_thread_set_exit_hook(OpenMP_domain_index,
                                pinsight_openmp_thread_exit);

  // Query environment variables to enable/dsiable debug printouts.
  debug_on = env_get_long(PINSIGHT_DEBUG_ENABLE, PINSIGHT_DEBUG_ENABLE_DEFAULT);
  if (debug_on) {
    printf("0: NULL_POINTER=%p\n", NULL);
  }


  // get_parallel_task_info();
  return 1; // success
}

void ompt_finalize(ompt_data_t *tool_data) {
  // printf("%d: ompt_event_runtime_shutdown\n", omp_get_thread_num());
  ompt_finalized = 1;
}

/* Ask the OpenMP runtime to shut down now, while PInsight can still record.
 * Called first thing in PInsight's destructor.  The runtime loads this library
 * as its tool, so at exit this library's destructors run BEFORE the runtime's
 * own shutdown; the events the runtime delivers during that shutdown
 * (thread_end of every thread, the end of the initial parallel region, and for
 * each worker the implicit_task_end and join-barrier ends of its last region)
 * then arrived after the tracepoint providers were gone and were lost.
 * ompt_finalize_tool is the OMPT entry point for exactly this: it delivers
 * those events and then calls ompt_finalize.  No-op when no OpenMP runtime
 * initialized the tool. */
void pinsight_openmp_finalize(void) {
  if (ompt_finalize_tool_fn != NULL && !ompt_finalized)
    ompt_finalize_tool_fn();
}

#ifdef __cplusplus
extern "C" {
#endif
ompt_start_tool_result_t *ompt_start_tool(unsigned int omp_version,
                                          const char *runtime_version) {
  static ompt_start_tool_result_t ompt_start_tool_result = {&ompt_initialize,
                                                            &ompt_finalize, 0};
  return &ompt_start_tool_result;
}

#ifdef __cplusplus
}
#endif
