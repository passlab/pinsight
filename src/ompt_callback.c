/* This file implements OMPT callbacks — ompt_callback.h resolves callback
 * names to real extern declarations via PINSIGHT_OPENMP (set by
 * CMake target_compile_definitions for the pinsight library target). */
#include <execinfo.h>
#include <inttypes.h>
#include <omp.h> /* omp_get_thread_num: a thread's number in the thread record */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef OMPT_USE_LIBUNWIND
#define UNW_LOCAL_ONLY
#include <libunwind.h>
#endif
#include "pinsight.h"
#ifdef PINSIGHT_CALLING_CONTEXT
#include "calling_context.h"
#endif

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
  unsigned int sync_cc;        /* calling context of the barrier the thread is
                                * in (not the join barrier), taken at the
                                * barrier's first record; 0: not taken */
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
    unsigned int cc;          /* calling context of its begin record */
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
  /* What was written when the thread began, so that thread_end writes the
   * end records if and only if the begin records were written. */
  unsigned char thread_begin_traced; /* the thread_begin record */
  unsigned char initial_traced;      /* parallel_begin of the initial region */
  /* thread_begin of an initial thread was the thread's last callback, and the
   * implicit task callback was registered then: the initial task that begins
   * next is the thread's own, not one of a teams construct that is not
   * followed (pinsight_openmp_implicit_task_begin()) */
  unsigned char initial_task_expected;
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
const pinsight_openmp_public_t pinsight_openmp_public_none = {-1};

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

/* THE MODE OF A REGION TREE, AND WHERE A SWITCH TAKES EFFECT
 * (pinsight-eval/docs/design/mode_switch_design.md, sections 4 and 5.5)
 *
 * The mode of the OpenMP domain (domain_trace_config[].mode) is written by
 * the control thread at any time. Two callbacks read it, and no other:
 *   - parallel_begin, on a thread that is not inside a region tree that is
 *     being traced. This is the thread's consistent point: PInsight holds no
 *     open traced region for it. The region that begins takes the mode, for
 *     itself and for everything inside it, to its end:
 *       STANDBY, OFF  the region is not followed. The runtime's parallel data
 *                     stays NULL, and every later callback about the region,
 *                     its tasks and its constructs returns on that NULL.
 *       MONITORING    the region is counted: a record on the stack of the
 *                     thread that begins it, trace_bit 0. Its tasks and
 *                     constructs are not followed (their task data is NULL).
 *       TRACING       the region is followed on every thread of its team:
 *                     trace_bit has OPENMP_BIT_TRACING, and OPENMP_BIT_TRACED
 *                     if the rate control says that this instance is
 *                     recorded. Each thread's implicit task gets a record
 *                     with the same bits on its own stack.
 *     A region that begins on a thread whose implicit task has such a record
 *     is inside the tree: it is TRACING too, whatever the mode is by then.
 *     (A region inside a tree that is not followed, or only counted, is not
 *     inside a tree that is TRACING: its begin is a consistent point.)
 *   - thread_begin, for the records of the thread and of its initial region.
 * Every other callback finds the record of its region or task through the
 * data pointers the runtime passes, and does what the record's bits say. So a
 * tree that began traced is recorded to its last end record after the mode
 * was lowered, and a region that began while the mode was STANDBY stays out
 * of the trace after the mode was raised: every begin record has its end
 * record. A program that is one parallel region for the whole run does not
 * react to a switch.
 *
 * A work or masked construct outside any parallel region is a unit of its
 * own: its begin reads the mode, its end follows its begin (see
 * construct_begin_push()).
 *
 * The callbacks are registered when a thread first takes a mode that needs
 * them (pinsight_openmp_register()), and stay registered.
 *
 * WHERE THE TRACE DECISION LIVES (one bit per region instance)
 *   - parallel_begin decides for the parallel region instance and stores the
 *     bits in the master's parallel record;
 *   - implicit_task_begin copies them into the implicit task record that each
 *     thread of the team pushes on ITS OWN stack;
 *   - every later event of the instance on a thread (work, masked, barriers,
 *     implicit_task_end) reads the thread's own implicit task record.
 * A thread must not read the master's parallel record after its implicit task
 * has begun: a worker's join-barrier end and implicit_task_end are delivered
 * when the NEXT region starts (or at shutdown), by which time the master has
 * popped that record and reused the slot for another instance. */
#define OPENMP_BIT_TRACED 1u  /* the records of the instance are written */
#define OPENMP_BIT_TRACING 2u /* the instance is in a tree that is TRACING */

/* The record of the task a callback is about: the runtime's task data has it
 * for an implicit task; inside an explicit task, which has none, it is the
 * thread's implicit task. NULL: the task is not followed. */
static inline lexgion_record_t *
pinsight_openmp_task_record(pinsight_openmp_thread_t *s,
                            ompt_data_t *task_data) {
  lexgion_record_t *r =
      (task_data != NULL) ? (lexgion_record_t *)task_data->ptr : NULL;
  return (r != NULL) ? r : s->cur.task;
}
static inline unsigned int task_trace_bit(pinsight_openmp_thread_t *s,
                                          ompt_data_t *task_data) {
  lexgion_record_t *r = pinsight_openmp_task_record(s, task_data);
  return (r != NULL) ? (r->trace_bit & OPENMP_BIT_TRACED) : 0;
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
 * parallel region it binds to. A construct's begin and end are both followed
 * or both not (the mode of a region tree does not change), so the entry on
 * top is the one of the construct that ends. The entry is also what tells an
 * end that its begin was followed: an end that finds no entry of its type and
 * region writes nothing and leaves the stack alone. That is the end of a
 * construct outside any parallel region whose begin found the mode below
 * TRACING.
 * Deeper nesting than the stack holds is counted but not stored, and its ends
 * report NULL as the begin address. */
static inline struct pinsight_openmp_construct_begin *
construct_begin_push(pinsight_openmp_thread_t *s, int type,
                     lexgion_record_t *region, const void *codeptr) {
  struct pinsight_openmp_construct_begin *e = NULL;
  if (s->construct_begin_depth < CONSTRUCT_BEGIN_STACK_DEPTH) {
    e = &s->construct_begin_stack[s->construct_begin_depth];
    e->codeptr = codeptr;
    e->region = region;
    e->type = type;
    e->cc = 0;
  }
  s->construct_begin_depth++;
  return e; /* NULL: counted, not stored */
}
/* Returns 0 if the begin of the construct was not followed. Otherwise 1,
 * *codeptr is where the construct began (NULL if that was not stored) and
 * *cc the calling context of its begin record (0 if not stored). */
static inline int construct_begin_pop(pinsight_openmp_thread_t *s, int type,
                                      lexgion_record_t *region,
                                      const void **codeptr, unsigned int *cc) {
  *codeptr = NULL;
  *cc = 0;
  if (s->construct_begin_depth > CONSTRUCT_BEGIN_STACK_DEPTH) {
    s->construct_begin_depth--; /* a begin that was counted, not stored */
    return 1;
  }
  for (int i = s->construct_begin_depth - 1; i >= 0; i--) {
    struct pinsight_openmp_construct_begin *e = &s->construct_begin_stack[i];
    if (e->type == type && e->region == region) {
      s->construct_begin_depth = i;
      *codeptr = e->codeptr;
      *cc = e->cc;
      return 1;
    }
  }
  return 0;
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

/* Which callbacks are registered with the OpenMP runtime. It only grows: a
 * callback that is registered stays (the runtime's ompt_set_callback is not
 * safe for clearing a callback while threads run). */
enum {
  OPENMP_CALLBACKS_NONE = -1,
  OPENMP_CALLBACKS_START = 0,  /* thread_begin, thread_end, parallel_begin */
  OPENMP_CALLBACKS_MONITORING, /* and parallel_end */
  OPENMP_CALLBACKS_TRACING     /* and all the others */
};
static int openmp_callbacks = OPENMP_CALLBACKS_NONE;
static void pinsight_openmp_register(int level);

/* THE CALLING CONTEXT OF AN OPENMP RECORD (the field calling_context)
 * (pinsight-eval/docs/design/s2_cct_impl_plan.md, section 3.11)
 *
 * The stack is walked where a construct begins, on the thread that begins
 * it, and only if the configuration has calling_context on for the region
 * (lexgion_trace_config_t.calling_context_on) and the record is written. The
 * later records of the construct carry the same node, without a walk:
 *   parallel_begin     the walk: where the program is when it begins the
 *                      region. Kept in the region's record.
 *   parallel_end       the region's node.
 *   implicit_task_begin, implicit_task_end, and the four records of the join
 *   barrier, on every thread of the team: the region's node. A worker's own
 *                      stack at these records is the runtime's, from the
 *                      start of the thread, and says nothing about the
 *                      program; the node of the region does, and it is one
 *                      load (a node's id holds in every thread's records).
 *   work_begin, masked_begin   the walk, on each thread: the path to the
 *                      construct, through the region's outlined function and
 *                      what it called.
 *   work_end, masked_end       the node of the construct's begin record.
 *   a barrier that is not the join barrier (four records): the walk at the
 *                      first of them that is written, the same node for the
 *                      others.
 *   thread_begin, thread_end, and the records of a thread's initial region:
 *                      0, there is no construct of the program.
 * A later record carries 0 if the first one was not written (a session that
 * began in between).
 *
 * A worker's stack starts at the start of its thread: the path to the region
 * is on the stack of the thread that began it. So when a worker begins its
 * implicit task, its paths are rooted at the region's node
 * (pinsight_calling_context_root): the path of a construct on a worker is the
 * region's path, then the worker's frames from the start of its thread
 * (which a reader leaves out) through the outlined function to the
 * construct. The region's node is read from the region's record there and
 * nowhere else: the record is the beginning thread's, valid while the region
 * is open, and a worker's last callbacks of a region come after it.
 *
 * The innermost frames of a walk are the runtime's (the call of the callback
 * comes out of libomp); they are left out, so a path ends at the program's
 * call into the runtime. The runtime's range is that of the library that
 * called ompt_initialize(). */
#ifdef PINSIGHT_CALLING_CONTEXT
static uintptr_t openmp_runtime_start, openmp_runtime_end;
static pinsight_cct_range_t openmp_runtime_range; /* the same, as a range */
static inline unsigned int openmp_calling_context(pinsight_thread_t *t,
                                                  const lexgion_t *lgp) {
  const lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc == NULL || !((tc->calling_context_on >> OpenMP_domain_index) & 1))
    return 0;
  return pinsight_calling_context(t, openmp_runtime_start, openmp_runtime_end);
}
/* The same for the begin of a parallel region, and the node itself in *node
 * (NULL if there is none).
 *   OMPT gives the frame of the program that calls the runtime: `frame` is
 * the encountering task's, whose enter_frame is the runtime's entry
 * function's, and `ra` is the address that function returns to. That is the
 * innermost frame of the path, so a region begun again from the same place
 * needs no walk (pinsight_calling_context_at). What the unwinder calls the
 * cfa of that frame is the address just above the place `ra` is stored at.
 * enter_frame.ptr is that address in a runtime that reports a canonical
 * frame address; libomp reports its entry function's frame pointer, 16
 * bytes below it on x86-64, under the same flag. So neither is believed:
 * the one of the two that has `ra` just below it is taken, and if none has,
 * the stack is walked. */
static inline unsigned int
openmp_calling_context_node(pinsight_thread_t *t, const lexgion_t *lgp,
                            const ompt_frame_t *frame, const void *ra,
                            const void **node) {
  const lexgion_trace_config_t *tc = lgp->trace_config;
  if (tc == NULL || !((tc->calling_context_on >> OpenMP_domain_index) & 1))
    return 0;
  uintptr_t cfa = 0;
#if defined(__x86_64__)
  if (frame != NULL && frame->enter_frame.ptr != NULL && ra != NULL) {
    uintptr_t p = (uintptr_t)frame->enter_frame.ptr;
    if (*(const uintptr_t *)(p - 8) == (uintptr_t)ra)
      cfa = p;
    else if (*(const uintptr_t *)(p + 8) == (uintptr_t)ra)
      cfa = p + 16;
  }
#else
  (void)frame;
#endif
  return pinsight_calling_context_at(t, cfa, (uintptr_t)ra,
                                     &openmp_runtime_range, 1,
                                     (const pinsight_cct_node_t **)node);
}
/* A worker begins its implicit task in a region whose node is `region`
 * (NULL: the region has none): the worker's paths start there. Returns the
 * worker's own node that stands for the region's. A thread that has never
 * taken a calling context and gets none here does nothing. */
static inline const void *openmp_calling_context_root(pinsight_thread_t *t,
                                                      const void *region) {
  if (region == NULL && t->calling_context == NULL)
    return NULL;
  return pinsight_calling_context_root(t, (const pinsight_cct_node_t *)region);
}
/* before a record that carries the id of `node` long after the walk that
 * gave it: its cct_node record again, if a manifest burst came in between */
#define OPENMP_CC_DEFINE(t, node)                                              \
  do {                                                                         \
    if ((node) != NULL)                                                        \
      pinsight_calling_context_define(t, (const pinsight_cct_node_t *)(node)); \
  } while (0)
/* of a record that begins a construct: nothing is done unless a session
 * records the event */
#define OPENMP_CC(event, t, lgp)                                               \
  (lttng_ust_tracepoint_enabled(ompt_pinsight_lttng_ust, event)                \
       ? openmp_calling_context(t, lgp)                                        \
       : 0u)
/* of a record of a barrier that is not the join barrier */
#define OPENMP_SYNC_CC(event, t, s, lgp)                                       \
  (lttng_ust_tracepoint_enabled(ompt_pinsight_lttng_ust, event)                \
       ? ((s)->cur.sync_cc != 0                                                \
              ? (s)->cur.sync_cc                                               \
              : ((s)->cur.sync_cc = openmp_calling_context(t, lgp)))           \
       : 0u)
#define OPENMP_CC_NODE(event, t, lgp, frame, ra, node)                         \
  (lttng_ust_tracepoint_enabled(ompt_pinsight_lttng_ust, event)                \
       ? openmp_calling_context_node(t, lgp, frame, ra, node)                  \
       : 0u)
#else
#define OPENMP_CC(event, t, lgp) 0u
#define OPENMP_CC_NODE(event, t, lgp, frame, ra, node) 0u
#define OPENMP_SYNC_CC(event, t, s, lgp) 0u
#define OPENMP_CC_DEFINE(t, node) ((void)0)
#endif

#define INITIAL_PARALLEL_CODEPTR 0x000000000000
#define UNKNOWN_END_CODEPTR 0x100000000000
#define NULL_DEFAULT_CODEPTR 0x200000000000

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
 * Only regions that are followed have a level (see "THE MODE OF A REGION
 * TREE"). Three functions, used by parallel_begin, parallel_end and the
 * implicit task callback, and nowhere else:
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
 *
 * A region that is followed is followed at its begin and at its end, so the
 * thread IS in the level a callback is about: openmp_level_is() of s->cur
 * holds. It is still tested, with two or three compares, so that a level
 * that is not the expected one is left alone and not taken for it. A level is
 * known by its record AND the record's id, because a record slot is used
 * again by the next instance. */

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
  s->cur.sync_cc = 0;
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
  /* The record's trace_bit stays 0: the constructs of a thread outside any
   * parallel region are not recorded (unless they have a config of their
   * own, see the work callback). */
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    s->initial_traced = 1; /* thread_end writes the parallel_end record */
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_begin, t, s, 0, 1,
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
  /* The thread is a unit of its own: the mode is read here, and thread_end
   * follows what was written here. */
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    s->thread_begin_traced = 1;
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, thread_begin, t, s, 0,
                         (short)thread_type);
  }

  // For initial thread, we need to setup the initial parallel region, which is
  // done here. The initial task is setup in the implicit_task callback
  if (thread_type == ompt_thread_initial) {
    pinsight_openmp_open_initial(t, s);
    /* the runtime begins the thread's initial task next, and says so if the
     * implicit task callback is registered by now */
    s->initial_task_expected = (openmp_callbacks >= OPENMP_CALLBACKS_TRACING);
  }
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
    /* Close the initial parallel region and the initial task (the end of
     * that task is not handled in the implicit task callback: the runtime's
     * data of the task has no record). Both records are in
     * the state: nothing to pop, and no record of another domain on the
     * thread's stack is touched. */
    s->initial_task_open = 0;
    s->has_initial = 0;
    s->initial_parallel.lgp->end_codeptr_ra = (void *)UNKNOWN_END_CODEPTR;

    /* the end records follow the begin records, not the mode of now */
    if (s->initial_traced) {
      s->initial_traced = 0;
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end, t, s, 0,
                           ompt_parallel_team || ompt_parallel_invoker_runtime);
    }
  }
  if (s->thread_begin_traced) {
    s->thread_begin_traced = 0;
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, thread_end, t, s, 0, 0);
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
static __attribute__((noinline)) void pinsight_openmp_parallel_begin(
    ompt_data_t *parent_task, /* data of encountering task           */
    const ompt_frame_t *parent_task_frame, /* frame data of encountering task */
    ompt_data_t *parallel_data, unsigned int requested_team_size, int flag,
    const void *codeptr_ra) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* The implicit task that encounters the construct, before the context
   * below changes. The runtime's task data has its record if the task is an
   * implicit task of a region tree that is TRACING (the data of every other
   * task is NULL, also that of the thread's initial task). Inside an explicit
   * task it is the thread's implicit task. With such a record the thread is
   * inside a tree that is TRACING, and so is the new region (see "THE MODE OF
   * A REGION TREE"). */
  lexgion_record_t *enc =
      (parent_task != NULL) ? (lexgion_record_t *)parent_task->ptr : NULL;
  if (enc == NULL && s->cur.task != &s->initial_task)
    enc = s->cur.task;
  int nested = (enc != NULL);
  unsigned int bits = OPENMP_BIT_TRACING;
  if (!nested) {
    /* The consistent point: the new region takes the mode the control
     * thread asks for, read here once. */
    domain_trace_mode_t mode = domain_trace_config[OpenMP_domain_index].mode;
    if (!DOMAIN_TRACE_ACTIVE(mode))
      return; /* not followed: parallel_data->ptr stays NULL */
    int need = OPENMP_CALLBACKS_TRACING;
    if (mode != PINSIGHT_TRACE_MODE_TRACING) {
      bits = 0;
      need = OPENMP_CALLBACKS_MONITORING;
    }
    if (__builtin_expect(openmp_callbacks < need, 0))
      pinsight_openmp_register(need);
  }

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
    /* lexgion table or stack full: the region is not followed. Its implicit
     * tasks, its constructs and its end find no record in parallel_data and
     * skip; the thread's context stays that of the enclosing region. */
    parallel_data->ptr = NULL;
    return;
  }
  s->cur.nested = nested;
  lexgion_t *lgp = record->lgp;
  record->calling_context = 0; /* a push does not clear these two */
  record->calling_context_node = NULL;
  parallel_data->ptr = record;

  if (bits) { /* TRACING; MONITORING only counts the region */
    lexgion_set_trace_config(
        lgp, OpenMP_domain_index); // set the trace config for the lexgion if it
                                   // has not been set before
    /* An outermost region, or a region with a config of its own, decides
     * for itself and is counted. A nested region without its own config takes
     * the decision of the instance it is nested in: one load, no rate test.
     * That instance took its decision the same way, so the decision comes
     * from the nearest enclosing region that decides for itself. The
     * decision is read from the thread's own implicit task record, which has
     * the bits of the region it is nested in. */
    int rate_limited = parallel_is_rate_limited(lgp, nested);
    if (rate_limited ? lexgion_trace_decision_rate(lgp)
                     : (int)(enc->trace_bit & OPENMP_BIT_TRACED)
        /* && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_parallel_begin) */
        /* this is redundant check since parallel_begin event should be
         * always enabled in the trace config */
    ) {
      record->trace_bit = OPENMP_BIT_TRACING | OPENMP_BIT_TRACED;
      if (rate_limited)
        lexgion_trace_commit(lgp);
      void *enter_frame_ptr = (parent_task_frame == NULL)
                                  ? NULL
                                  : parent_task_frame->enter_frame.ptr;
      /* the region's node: for this record, and through the record of the
       * region for the region's end, its implicit tasks and its join
       * barrier */
      record->calling_context =
          OPENMP_CC_NODE(parallel_begin, t, lgp, parent_task_frame, codeptr_ra,
                         &record->calling_context_node);
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_begin, t, s,
                           record->calling_context, requested_team_size, flag,
                           enter_frame_ptr);
    } else {
      record->trace_bit = OPENMP_BIT_TRACING;
    }
  }
}

/* The callback itself is the test that most calls end with, and no more, so
 * that it needs no stack frame: the mode is STANDBY (or OFF, set while the
 * program runs) and the thread is not inside a tree that is TRACING. Then the
 * region is not followed, and nothing was read but the mode and the
 * encountering task's data. (A region that begins inside an explicit task of
 * a tree that is TRACING, after the mode was lowered, also ends here: the
 * explicit task has no data. It is not followed.) */
static inline __attribute__((always_inline)) void
pinsight_openmp_parallel_begin_test(ompt_data_t *parent_task,
                                    const ompt_frame_t *parent_task_frame,
                                    ompt_data_t *parallel_data,
                                    unsigned int requested_team_size, int flag,
                                    const void *codeptr_ra) {
  if (!DOMAIN_TRACE_ACTIVE(OpenMP_trace_config->mode) &&
      (parent_task == NULL || parent_task->ptr == NULL))
    return;
  pinsight_openmp_parallel_begin(parent_task, parent_task_frame, parallel_data,
                                 requested_team_size, flag, codeptr_ra);
}
/* the cooperative pause for introspection, out of the callback's own code
 * (it calls, and a function that calls saves its arguments first) */
static __attribute__((noinline)) void pinsight_openmp_parallel_begin_paused(
    ompt_data_t *parent_task, const ompt_frame_t *parent_task_frame,
    ompt_data_t *parallel_data, unsigned int requested_team_size, int flag,
    const void *codeptr_ra) {
  pinsight_check_pause();
  pinsight_openmp_parallel_begin_test(parent_task, parent_task_frame,
                                      parallel_data, requested_team_size, flag,
                                      codeptr_ra);
}
void on_ompt_callback_parallel_begin(ompt_data_t *parent_task,
                                     const ompt_frame_t *parent_task_frame,
                                     ompt_data_t *parallel_data,
                                     unsigned int requested_team_size, int flag,
                                     const void *codeptr_ra) {
  if (__builtin_expect(pinsight_app_paused, 0)) {
    pinsight_openmp_parallel_begin_paused(parent_task, parent_task_frame,
                                          parallel_data, requested_team_size,
                                          flag, codeptr_ra);
    return;
  }
  pinsight_openmp_parallel_begin_test(parent_task, parent_task_frame,
                                      parallel_data, requested_team_size, flag,
                                      codeptr_ra);
}

/**
 * Also for both teams and parallel constructs, use flag to know which one,
 * check parallel_begin
 */
static __attribute__((noinline)) void
pinsight_openmp_parallel_end(lexgion_record_t *prec, int flag,
                             const void *codeptr_ra) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* The thread is in the level of this region since parallel_begin. */
  int has_level = openmp_level_is(&s->cur, prec, NULL);
  /* Pop the record (and whatever is above it). NULL if the record is not on
   * the stack. */
  lexgion_t *lgp = lexgion_end_record(t, prec);
  unsigned int traced =
      (lgp != NULL) ? (prec->trace_bit & OPENMP_BIT_TRACED) : 0;
  /* the same answer as at the instance's begin: both read the level's
   * `nested`. Without a level the instance is not taken for counted. */
  int rate_limited =
      (lgp != NULL) && (has_level ? parallel_is_rate_limited(lgp, s->cur.nested)
                                  : lexgion_has_address_specific_config(lgp));
  if (lgp != NULL)
    lgp->end_codeptr_ra = codeptr_ra;
  if (traced) {
    OPENMP_CC_DEFINE(t, prec->calling_context_node);
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end, t, s,
                         prec->calling_context, flag);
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

void on_ompt_callback_parallel_end(ompt_data_t *parallel_data,
                                   ompt_data_t *parent_task, int flag,
                                   const void *codeptr_ra) {
  /* This instance's record, as parallel_begin left it in the runtime's data.
   * NULL: the region is not followed (it began in STANDBY, or before the
   * callback was registered, or the lexgion table or stack was full); there
   * is nothing to end, and the thread's context was not changed. The mode is
   * not read: a region that was followed at its begin is ended here. */
  lexgion_record_t *prec = (lexgion_record_t *)parallel_data->ptr;
  if (prec == NULL)
    return;
  pinsight_openmp_parallel_end(prec, flag, codeptr_ra);
}

/* The begin of an implicit task that is followed, or of an initial task
 * without a region record (parallel_record NULL). */
static __attribute__((noinline)) void pinsight_openmp_implicit_task_begin(
    lexgion_record_t *parallel_record, ompt_data_t *parallel_data,
    ompt_data_t *task_data, unsigned int team_size, unsigned int thread_num,
    int flags) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  int initial = 0; /* the initial task of this thread's initial region */
  if (parallel_record == NULL) {
    /* The initial task of the thread's initial parallel region, which has
     * no parallel_begin: its record is kept in the thread's state, not on
     * the stack. An initial task of a teams construct that is not followed
     * looks the same here and is not followed; the thread's own is the one
     * the runtime begins right after thread_begin. */
    if (!s->initial_task_expected || s->initial_task_open)
      return;
    s->initial_task_expected = 0;
    if (!s->has_initial)
      return; /* the initial region could not be opened */
    parallel_record = &s->initial_parallel;
    initial = 1;
    parallel_data->ptr = (void *)parallel_record;
  }

  /* The thread that began the region is in the region's level since
   * parallel_begin (and a thread is in the level of its initial region
   * since that was opened). Any other thread is a worker of the region: it
   * was taken from the runtime's pool and has nothing open, so the level
   * of this region is its only one. */
  int worker = !openmp_level_is(&s->cur, parallel_record, NULL);
  if (worker)
    openmp_level_enter(s, parallel_record, 0);
  /* The thread's number in the team. Not the callback's argument for the
   * initial task of the thread's initial region: libomp passes 1 there, and
   * the thread is thread 0 of that region. */
  s->cur.thread_num = initial ? 0 : (int)thread_num;
  s->pub.thread_num = s->cur.thread_num;
  s->enclosing_work_lgp = NULL; /* no work construct of this task yet */
  /// Here a new lexgion with the same codeptr as the parallel region is
  /// created, but this lexgion has the type of an implicit or initial task
  /// (the initial tasks of a teams construct are initial tasks too)
  int task_type = (flags & ompt_task_initial) ? OPENMP_REGION_INITIAL_TASK
                                              : OPENMP_REGION_IMPLICIT_TASK;
  lexgion_record_t *task_record =
      initial ? lexgion_begin_detached(t, &s->initial_task, OpenMP_domain_index,
                                       task_type, s->cur.parallel_codeptr)
              : lexgion_begin(t, OpenMP_domain_index, task_type,
                              s->cur.parallel_codeptr);
  s->cur.task = task_record;
  /* The runtime's task data has the record of an implicit task that is
   * followed, and of no other task: parallel_begin takes a region for
   * nested in a tree that is TRACING if the encountering task has one. The
   * initial task of the thread's initial region is reached through
   * s->cur.task. */
  task_data->ptr = initial ? NULL : (void *)task_record;
  if (task_record == NULL) /* lexgion table or stack full: task not tracked */
    return;
  if (initial)
    s->initial_task_open = 1;
  s->cur.task_codeptr = s->cur.parallel_codeptr;
  s->cur.task_record_id = task_record->record_id;
  lexgion_t *lgp = parallel_record->lgp;
  /* Take the region instance's bits over to this thread's own record;
   * the master's parallel record is valid here (the region is open). */
  task_record->trace_bit = parallel_record->trace_bit;
  /* and the region's node: the task's records and the join barrier's carry
   * it (the initial region's is 0) */
  task_record->calling_context = parallel_record->calling_context;
  task_record->calling_context_node = parallel_record->calling_context_node;
#ifdef PINSIGHT_CALLING_CONTEXT
  /* A worker's paths start at the region's node from here on (see "THE
   * CALLING CONTEXT OF AN OPENMP RECORD"). The thread that began the region
   * has the region's path on its own stack. */
  if (worker && !initial)
    task_record->calling_context_node =
        openmp_calling_context_root(t, parallel_record->calling_context_node);
#endif
  if (lgp != NULL && (task_record->trace_bit & OPENMP_BIT_TRACED) &&
      lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                  ompt_callback_implicit_task)) {
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_begin, t, s,
                         task_record->calling_context, team_size);
  }
}

/* The end of an implicit task that is followed (the initial task of a
 * thread's initial region ends with the thread: thread_end). */
static __attribute__((noinline)) void
pinsight_openmp_implicit_task_end(lexgion_record_t *task_record,
                                  unsigned int team_size) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* Pop the task's own record (and whatever is above it). If the record is
   * not on this thread's stack (the pointer is from a state that is gone),
   * leave the stack alone. */
  lexgion_t *lgp = lexgion_end_record(t, task_record);
  if (lgp == NULL)
    return;
  unsigned int traced = task_record->trace_bit & OPENMP_BIT_TRACED;
  /* The thread is in the task's level. */
  int has_level = openmp_level_is(&s->cur, NULL, task_record);
  lgp->end_codeptr_ra = (void *)
      UNKNOWN_END_CODEPTR; // Sadly, it is unknow at this point since
                           // parallel_end happens after this event callback
  /* The region's lexgion, from the level: on a worker the region's record
   * is the master's and can be in use for another instance by now. */
  lexgion_t *parallel_lgp = s->cur.parallel_lgp;
  if (parallel_lgp != NULL && traced &&
      lexgion_check_event_enabled(parallel_lgp, OpenMP_domain_index,
                                  ompt_callback_implicit_task)) {
    OPENMP_CC_DEFINE(t, task_record->calling_context_node);
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_end, t, s,
                         task_record->calling_context, team_size);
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
}

/**
 * only parallel, teams and initial implicit tasks can trigger this callback
 * (flags & ompt_task_initial) evaluates to true for the initial implicit task
 * created from the initial implicit parallel region (flags &
 * ompt_task_implicit) evaluates to true for the regular implicit tasks of both
 * teams and parallel region
 */
static inline __attribute__((always_inline)) void
pinsight_openmp_implicit_task_test(ompt_scope_endpoint_t endpoint,
                                   ompt_data_t *parallel_data,
                                   ompt_data_t *task_data,
                                   unsigned int team_size,
                                   unsigned int thread_num, int flags) {
  if (endpoint == ompt_scope_begin) {
    /* The region is not followed (NULL), or is counted and not traced
     * (MONITORING; the region is open, so its record can be read): the task
     * is not followed, and every later callback about it returns on the
     * NULL of its data. The mode is not read. An initial task without a
     * region record can be the one of the thread's initial region. */
    lexgion_record_t *parallel_record = (lexgion_record_t *)parallel_data->ptr;
    if (parallel_record == NULL
            ? !(flags & ompt_task_initial)
            : !(parallel_record->trace_bit & OPENMP_BIT_TRACING)) {
      task_data->ptr = NULL;
      return;
    }
    pinsight_openmp_implicit_task_begin(parallel_record, parallel_data,
                                        task_data, team_size, thread_num,
                                        flags);
  } else {
    // parallel_data is NULL here
    /* NULL: the task is not followed. The mode is not read: a task that has
     * a record is ended here. */
    lexgion_record_t *task_record = (lexgion_record_t *)task_data->ptr;
    if (task_record != NULL)
      pinsight_openmp_implicit_task_end(task_record, team_size);
  }
}
/* the cooperative pause for introspection, as for parallel_begin */
static __attribute__((noinline)) void pinsight_openmp_implicit_task_paused(
    ompt_scope_endpoint_t endpoint, ompt_data_t *parallel_data,
    ompt_data_t *task_data, unsigned int team_size, unsigned int thread_num,
    int flags) {
  pinsight_check_pause();
  pinsight_openmp_implicit_task_test(endpoint, parallel_data, task_data,
                                     team_size, thread_num, flags);
}
void on_ompt_callback_implicit_task(ompt_scope_endpoint_t endpoint,
                                    ompt_data_t *parallel_data,
                                    ompt_data_t *task_data,
                                    unsigned int team_size,
                                    unsigned int thread_num, int flags) {
  if (__builtin_expect(pinsight_app_paused, 0)) {
    pinsight_openmp_implicit_task_paused(endpoint, parallel_data, task_data,
                                         team_size, thread_num, flags);
    return;
  }
  pinsight_openmp_implicit_task_test(endpoint, parallel_data, task_data,
                                     team_size, thread_num, flags);
}

static __attribute__((noinline)) void
pinsight_openmp_work(ompt_work_t wstype, ompt_scope_endpoint_t endpoint,
                     lexgion_record_t *parallel_record, ompt_data_t *task_data,
                     uint64_t count, const void *codeptr_ra) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  /* The record of the task the construct is in. NULL: the region is counted
   * and not traced (MONITORING), its tasks and constructs are not followed. */
  lexgion_record_t *task_record = pinsight_openmp_task_record(s, task_data);
  if (task_record == NULL)
    return;
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  const void *begin_codeptr;
  switch (endpoint) {
  case ompt_scope_begin:
    /* The task's region tree is TRACING, with one exception: a task record
     * without the bit is the thread's initial task. The construct is then
     * outside any parallel region and is a unit of its own: it is followed if
     * the mode is TRACING now. (Its end finds no begin address otherwise, and
     * returns.) */
    if (!(task_record->trace_bit & OPENMP_BIT_TRACING) &&
        !PINSIGHT_SHOULD_TRACE(OpenMP_domain_index))
      return;
    struct pinsight_openmp_construct_begin *open = construct_begin_push(
        s, pinsight_openmp_work_region(wstype), parallel_record, codeptr_ra);
    /* unless it has its own lexgion */
    traced = task_record->trace_bit & OPENMP_BIT_TRACED;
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
        traced = lexgion_trace_decision_rate(lgp);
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

    if (traced && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                              ompt_callback_work)) {
      unsigned int cc = OPENMP_CC(work_begin, t, lgp);
      if (open != NULL)
        open->cc = cc; /* for the construct's end record */
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_begin, t, s, cc,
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
    unsigned int begin_cc;
    /* the mode is not read: the end follows the construct's begin */
    if (!construct_begin_pop(s, pinsight_openmp_work_region(wstype),
                             parallel_record, &begin_codeptr, &begin_cc))
      return;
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
       * whose lexgion never gets a trace decision, so reading the top's
       * lexgion dropped every work_end record. */
      lgp = parallel_record->lgp;
      record_id = parallel_record->record_id;
      traced = task_record->trace_bit & OPENMP_BIT_TRACED;
    }
    if (traced && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                              ompt_callback_work)) {
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_end, t, s, begin_cc,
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

void on_ompt_callback_work(ompt_work_t wstype, ompt_scope_endpoint_t endpoint,
                           ompt_data_t *parallel_data, ompt_data_t *task_data,
                           uint64_t count, const void *codeptr_ra) {
  /* The record of the parallel region the construct binds to. NULL: the
   * region is not followed, and so its constructs are not either, at their
   * begin and at their end alike. The mode is not read. */
  lexgion_record_t *parallel_record =
      (parallel_data != NULL) ? (lexgion_record_t *)parallel_data->ptr : NULL;
  if (parallel_record == NULL)
    return;
  pinsight_openmp_work(wstype, endpoint, parallel_record, task_data, count,
                       codeptr_ra);
}

static __attribute__((noinline)) void
pinsight_openmp_masked(ompt_scope_endpoint_t endpoint,
                       lexgion_record_t *parallel_record,
                       ompt_data_t *task_data, const void *codeptr_ra) {
  pinsight_thread_t *t = pinsight_thread_self();
  pinsight_openmp_thread_t *s = pinsight_openmp_thread(t);
  lexgion_record_t *task_record = pinsight_openmp_task_record(s, task_data);
  if (task_record == NULL)
    return; /* a region that is counted and not traced */
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  const void *begin_codeptr;
  switch (endpoint) {
  case ompt_scope_begin:;
    /* as in the work callback: a construct outside any parallel region
     * reads the mode at its begin */
    if (!(task_record->trace_bit & OPENMP_BIT_TRACING) &&
        !PINSIGHT_SHOULD_TRACE(OpenMP_domain_index))
      return;
    struct pinsight_openmp_construct_begin *open = construct_begin_push(
        s, OPENMP_REGION_MASKED, parallel_record, codeptr_ra);
    /* unless it has its own lexgion */
    traced = task_record->trace_bit & OPENMP_BIT_TRACED;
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
      traced = lexgion_trace_decision_rate(lgp);
      if (traced) {
        record->trace_bit = 1;
        lexgion_trace_commit(lgp);
      }
    } else {
      /* Piggyback on enclosing parallel region */
      record = parallel_record;
      lgp = record->lgp;
    }
    if (traced && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                              ompt_callback_masked)) {
      unsigned int cc = OPENMP_CC(masked_begin, t, lgp);
      if (open != NULL)
        open->cc = cc; /* for the construct's end record */
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, masked_begin, t, s, cc,
                           codeptr_ra, (void *)0x000000, record->record_id);
    }
    break;
  case ompt_scope_end:;
    unsigned int record_id;
    unsigned int begin_cc;
    /* the mode is not read: the end follows the construct's begin */
    if (!construct_begin_pop(s, OPENMP_REGION_MASKED, parallel_record,
                             &begin_codeptr, &begin_cc))
      return;
    /* Check if a masked lexgion was created at begin (address-specific config)
     * before popping.  Only rate-limit if masked has its own lexgion. */
    lexgion_record_t *top = top_lexgion(t);
    int masked_has_own_lexgion =
        (top != NULL && top->lgp->domain == OpenMP_domain_index &&
         top->lgp->type == OPENMP_REGION_MASKED);
    traced = task_record->trace_bit & OPENMP_BIT_TRACED;
    if (masked_has_own_lexgion) {
      traced = top->trace_bit;
      lgp = lexgion_end(t, &record_id);
      lgp->end_codeptr_ra = codeptr_ra;
    } else {
      /* Piggybacked on enclosing region */
      lgp = parallel_record->lgp;
      record_id = parallel_record->record_id;
    }
    if (traced && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                              ompt_callback_masked)) {
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, masked_end, t, s, begin_cc,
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

void on_ompt_callback_masked(ompt_scope_endpoint_t endpoint,
                             ompt_data_t *parallel_data, ompt_data_t *task_data,
                             const void *codeptr_ra) {
  /* as in the work callback: no record, the region is not followed */
  lexgion_record_t *parallel_record =
      (parallel_data != NULL) ? (lexgion_record_t *)parallel_data->ptr : NULL;
  if (parallel_record == NULL)
    return;
  pinsight_openmp_masked(endpoint, parallel_record, task_data, codeptr_ra);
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
/* The records of a barrier of a task that is followed. Not inlined into the
 * callback: the callback is then the one test that the barriers of a task
 * that is not followed end with, and needs no stack frame (as the
 * parallel_begin callback). */
static __attribute__((noinline)) void
pinsight_openmp_sync_region(ompt_sync_region_t kind,
                            ompt_scope_endpoint_t endpoint,
                            ompt_data_t *parallel_data, ompt_data_t *task_data,
                            const void *codeptr_ra) {
  /* the task's own record: its calling_context is the region's node, which
   * the records of the join barrier carry */
  const lexgion_record_t *task_record = (lexgion_record_t *)task_data->ptr;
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
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin, t, s,
                               task_record->calling_context, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_explicit_sync_begin, t, s,
            OPENMP_SYNC_CC(barrier_explicit_sync_begin, t, s, lgp),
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
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_implicit_sync_begin, t, s,
            OPENMP_SYNC_CC(barrier_implicit_sync_begin, t, s, lgp),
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
        if (task_trace_bit(s, task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin, t, s,
                               task_record->calling_context, 0);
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
        s->cur.sync_cc = 0; /* a new barrier: its node is not taken yet */
        if (work_or_task_trace_bit(s, task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_begin, t, s,
              OPENMP_SYNC_CC(barrier_implicit_sync_begin, t, s, lgp),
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
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_join_sync_end,
                               t, s, task_record->calling_context, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_explicit_sync_end, t, s,
            OPENMP_SYNC_CC(barrier_explicit_sync_end, t, s, lgp),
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
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_implicit_sync_end, t, s,
            OPENMP_SYNC_CC(barrier_implicit_sync_end, t, s, lgp),
            (unsigned short)kind, codeptr_ra);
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
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_join_sync_end,
                               t, s, task_record->calling_context, 0);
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
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_end, t, s,
              OPENMP_SYNC_CC(barrier_implicit_sync_end, t, s, lgp),
              (unsigned short)kind, codeptr_ra);
        }
        s->enclosing_work_lgp = NULL; /* barrier done, clear work lgp */
        s->cur.sync_cc = 0;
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

void on_ompt_callback_sync_region(ompt_sync_region_t kind,
                                  ompt_scope_endpoint_t endpoint,
                                  ompt_data_t *parallel_data,
                                  ompt_data_t *task_data,
                                  const void *codeptr_ra) {
  /* Sync callbacks have no bookkeeping role (no lexgion_begin/end). The
   * task is not followed (its region is not, or is counted and not traced):
   * nothing to write. The mode is not read: the records of a barrier follow
   * the task's bits, at its begin and at its end. */
  if (task_data->ptr == NULL)
    return;
  pinsight_openmp_sync_region(kind, endpoint, parallel_data, task_data,
                              codeptr_ra);
}

/* as pinsight_openmp_sync_region(), for the wait inside a barrier */
static __attribute__((noinline)) void pinsight_openmp_sync_region_wait(
    ompt_sync_region_t kind, ompt_scope_endpoint_t endpoint,
    ompt_data_t *parallel_data, ompt_data_t *task_data,
    const void *codeptr_ra) {
  /* the task's own record: its calling_context is the region's node, which
   * the records of the join barrier carry */
  const lexgion_record_t *task_record = (lexgion_record_t *)task_data->ptr;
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
                               parallel_join_sync_wait_begin, t, s,
                               task_record->calling_context, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_explicit_sync_wait_begin, t, s,
            OPENMP_SYNC_CC(barrier_explicit_sync_wait_begin, t, s, lgp),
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
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_begin, t, s,
            OPENMP_SYNC_CC(barrier_implicit_sync_wait_begin, t, s, lgp),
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
        if (task_trace_bit(s, task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_begin, t, s,
                               task_record->calling_context, 0);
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
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_begin, t, s,
              OPENMP_SYNC_CC(barrier_implicit_sync_wait_begin, t, s, lgp),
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
                               parallel_join_sync_wait_end, t, s,
                               task_record->calling_context, 0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_explicit_sync_wait_end, t, s,
            OPENMP_SYNC_CC(barrier_explicit_sync_wait_end, t, s, lgp),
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
        lttng_ust_tracepoint(
            ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_end, t, s,
            OPENMP_SYNC_CC(barrier_implicit_sync_wait_end, t, s, lgp),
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
                               parallel_join_sync_wait_end, t, s,
                               task_record->calling_context, 0);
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
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_end, t, s,
              OPENMP_SYNC_CC(barrier_implicit_sync_wait_end, t, s, lgp),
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

void on_ompt_callback_sync_region_wait(ompt_sync_region_t kind,
                                       ompt_scope_endpoint_t endpoint,
                                       ompt_data_t *parallel_data,
                                       ompt_data_t *task_data,
                                       const void *codeptr_ra) {
  /* as sync_region: the task is not followed, nothing to write */
  if (task_data->ptr == NULL)
    return;
  pinsight_openmp_sync_region_wait(kind, endpoint, parallel_data, task_data,
                                   codeptr_ra);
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

/* Register the callbacks that `level` needs and that are not registered yet
 * (OPENMP_CALLBACKS_*). Called by the initializer for the mode the program
 * starts in, and by a thread at its consistent point when it takes a mode
 * that needs more (parallel_begin). Nothing is ever deregistered.
 *
 * LLVM's ompt_set_callback stores the function pointer and then sets the
 * callback's enabled bit, so a thread that sees the bit finds the pointer:
 * registering while other threads run is safe. Clearing is not (a thread can
 * test the bit, then call a pointer that is NULL by then). The
 * specification allows a runtime to refuse a registration after the
 * initializer (ompt_set_error); such a runtime gets one warning, and the mode
 * of the OpenMP domain cannot be raised above the one it started in. */
static pthread_mutex_t openmp_callbacks_lock = PTHREAD_MUTEX_INITIALIZER;
static __attribute__((noinline)) void pinsight_openmp_register(int level) {
  pthread_mutex_lock(&openmp_callbacks_lock);
  int have = openmp_callbacks;
  if (level > have) {
    domain_info_t *di = OpenMP_domain_info;
    for (int i = 0; i < di->event_id_upper; i++) {
      struct event *ev = &di->event_table[i];
      if (!ev->valid || ev->callback == NULL)
        continue; /* unimplemented or invalid slot */
      int need;
      if (ev->native_id == ompt_callback_thread_begin ||
          ev->native_id == ompt_callback_thread_end ||
          ev->native_id == ompt_callback_parallel_begin)
        need = OPENMP_CALLBACKS_START;
      else if (ev->native_id == ompt_callback_parallel_end)
        need = OPENMP_CALLBACKS_MONITORING;
      else
        need = OPENMP_CALLBACKS_TRACING;
      if (need <= have || need > level)
        continue;
      ompt_set_result_t r =
          ompt_set_callback(ev->native_id, (ompt_callback_t)ev->callback);
      if (r == ompt_set_error && have != OPENMP_CALLBACKS_NONE) {
        static int warned = 0;
        if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
          fprintf(stderr,
                  "PInsight WARNING: the OpenMP runtime refused to register "
                  "a callback while the program runs; the OpenMP domain "
                  "cannot be switched to a higher mode than the one it "
                  "started in.\n");
      }
    }
    /* after the callbacks: a thread that reads the new level finds them */
    __atomic_store_n(&openmp_callbacks, level, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&openmp_callbacks_lock);
}

/* Called by the control thread after the mode of the OpenMP domain may have
 * changed. It makes no call into the OpenMP runtime: a thread of the program
 * takes the new mode at its next consistent point (parallel_begin). The one
 * thing to do here is to say what OFF means when it is set while the program
 * runs: the runtime cannot detach a tool then, so PInsight stays attached
 * and OFF costs what STANDBY costs. (OFF when the program starts is the
 * initializer returning 0: nothing attached.) */
void pinsight_control_openmp_apply_mode(void) {
  static int said = 0;
  if (openmp_callbacks == OPENMP_CALLBACKS_NONE || said ||
      domain_trace_config[OpenMP_domain_index].mode != PINSIGHT_TRACE_MODE_OFF)
    return;
  said = 1;
  fprintf(stderr, "PInsight: the OpenMP domain is OFF. The OpenMP runtime "
                  "cannot detach a tool while the program runs: PInsight "
                  "stays attached and records nothing, at the cost of "
                  "STANDBY.\n");
}

int ompt_initialize(ompt_function_lookup_t lookup, int initial_device_num,
                    ompt_data_t *tool_data) {
  /* OFF when the program starts: the tool does not attach. Returning 0 makes
   * the runtime run as without a tool (no callback, and none of what it
   * costs to have a tool attached), and OFF is final (the config). The
   * threads of such a run have no OpenMP number in their thread records. */
  if (domain_trace_config[OpenMP_domain_index].mode == PINSIGHT_TRACE_MODE_OFF)
    return 0;
#ifdef PINSIGHT_CALLING_CONTEXT
  /* the runtime's address range: its frames at the innermost end of a walk
   * are left out (see "THE CALLING CONTEXT OF AN OPENMP RECORD") */
  pinsight_calling_context_library_range(
      __builtin_return_address(0), &openmp_runtime_start, &openmp_runtime_end);
  openmp_runtime_range.start = openmp_runtime_start;
  openmp_runtime_range.end = openmp_runtime_end;
#endif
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

  /* The callbacks of the mode the program starts in. STANDBY: parallel_begin
   * (and the thread callbacks), so that a thread reaches PInsight where a
   * switch can take effect; the others are registered there when a mode
   * needs them. */
  domain_trace_mode_t mode = domain_trace_config[OpenMP_domain_index].mode;
  pinsight_openmp_register(
      mode == PINSIGHT_TRACE_MODE_TRACING      ? OPENMP_CALLBACKS_TRACING
      : mode == PINSIGHT_TRACE_MODE_MONITORING ? OPENMP_CALLBACKS_MONITORING
                                               : OPENMP_CALLBACKS_START);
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
