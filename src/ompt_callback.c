/* This file implements OMPT callbacks — ompt_callback.h resolves callback
 * names to real extern declarations via PINSIGHT_OPENMP (set by
 * CMake target_compile_definitions for the pinsight library target). */
#include <execinfo.h>
#include <inttypes.h>
#include <stdio.h>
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
// The following info are stored in the OpenMP_domain_info object.
// const char OPENMP_DOMAIN_NAME[] = "OpenMP";
// const char* OPENMP_DOMAIN_PUNIT[] = { "team", "thread", "device" };

extern int __kmpc_global_thread_num(void *);
extern int __kmpc_global_num_threads(void *);

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "ompt_lttng_ust_tracepoint.h"

#define get_global_thread_num() __kmpc_global_thread_num(NULL)
#define get_global_num_threads() __kmpc_global_num_threads(NULL)

/* The calling thread's object, bound to OpenMP on the first OpenMP callback
 * the thread receives, whichever it is (an OpenMP runtime that starts late,
 * e.g. in a Python process, sends no thread_begin for a thread that existed
 * before). The OpenMP number of the thread is the runtime's global thread
 * number. Every callback that writes a record or uses the lexgion stack calls
 * this first: the records read pinsight_thread->tid. */
static inline pinsight_thread_t *ompt_thread(void) {
  pinsight_thread_t *t = pinsight_thread_self();
  if (__builtin_expect(!(t->bound & (1u << OpenMP_domain_index)), 0))
    pinsight_thread_bind(t, OpenMP_domain_index, get_global_thread_num());
  return t;
}

/* 1 if thread_begin reported this thread as an initial thread (it then has
 * an initial parallel region record on its stack, which thread_end closes).
 * Temporary: moves into the per-thread OpenMP state in step 1b. */
static __thread int ompt_initial_thread = 0;

/* these are thread-local storage assuming that OpenMP runtime threads are 1:1
 * mapped to the system threads (PThread for example). If not, we should
 * implement our own OpenMP thread-local storage (not system TLS).
 */
__thread lexgion_record_t *enclosing_parallel_lexgion_record = NULL;
__thread lexgion_record_t *enclosing_task_lexgion_record = NULL;

/* Cached pointers to the initial parallel region and initial implicit task
 * lexgion records.  These are set once during initialization and reused
 * when transitioning to TRACING mode (to reconnect the task_data->ptr
 * that may not have been set if the program started in MONITORING/OFF). */
__thread lexgion_record_t *initial_parallel_lexgion_record = NULL;
__thread lexgion_record_t *initial_task_lexgion_record = NULL;
__thread const void *parallel_codeptr = NULL;
__thread unsigned int parallel_record_id = -1;
__thread const void *task_codeptr = NULL;
__thread unsigned int task_record_id = -1;
/* When a work lexgion is explicitly created (address-specific config),
 * save its lgp and the trace decision of that work instance so that the
 * subsequent implicit barrier (sync_region/sync_region_wait), which comes
 * after the work instance's record has been popped, can use them instead of
 * the implicit task's.  Cleared at the next callback_work begin. */
__thread lexgion_t *enclosing_work_lgp = NULL;
static __thread unsigned int enclosing_work_trace_bit = 0;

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
static inline unsigned int task_trace_bit(ompt_data_t *task_data) {
  lexgion_record_t *r =
      (task_data != NULL) ? (lexgion_record_t *)task_data->ptr : NULL;
  if (r == NULL) /* e.g. inside an explicit task */
    r = enclosing_task_lexgion_record;
  return (r != NULL) ? r->trace_bit : 0;
}
/* for the implicit barrier that closes a work construct */
static inline unsigned int work_or_task_trace_bit(ompt_data_t *task_data) {
  return (enclosing_work_lgp != NULL) ? enclosing_work_trace_bit
                                      : task_trace_bit(task_data);
}

/* Begin codeptrs of the open work/masked constructs of this thread, so the end
 * record can report where its construct began.  A construct without its own
 * lexgion borrows the enclosing parallel region's, whose codeptr is the
 * parallel region's, not the construct's.  Constructs nest properly (e.g. a
 * taskloop inside a single), hence a stack; deeper nesting than the stack
 * holds reports NULL. */
#define CONSTRUCT_BEGIN_STACK_DEPTH 16
static __thread const void *construct_begin_stack[CONSTRUCT_BEGIN_STACK_DEPTH];
static __thread int construct_begin_depth = 0;
static inline void construct_begin_push(const void *codeptr) {
  if (construct_begin_depth < CONSTRUCT_BEGIN_STACK_DEPTH)
    construct_begin_stack[construct_begin_depth] = codeptr;
  construct_begin_depth++;
}
static inline const void *construct_begin_pop(void) {
  if (construct_begin_depth <= 0)
    return NULL; /* begin not seen (callbacks registered mid-construct) */
  construct_begin_depth--;
  return construct_begin_depth < CONSTRUCT_BEGIN_STACK_DEPTH
             ? construct_begin_stack[construct_begin_depth]
             : NULL;
}

__thread int omp_team_num = 0;
__thread int omp_thread_num = 0;
__thread int omp_device_num = 0;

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
/**
 * This function setup the thread_data.
 *
 * We manually set the codeptr_ra as 0x00000000000 for initial parallel region
 * (parallel_codeptr) and initial task The initial parallel lexgion is created
 * for this codeptr_ra address in this thread_begin event. This lexgion will be
 * at the bottom of the lexgion stack of each thread. From the spec, this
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
/* A parallel region instance is rate-limited on its own (counted against
 * max_num_traces and tracing_rate) only if its lexgion has an address-specific
 * config or it is the outermost parallel region; `enclosing` is the record
 * that encloses the instance. */
static inline int parallel_is_rate_limited(pinsight_thread_t *t,
                                           lexgion_t *lgp,
                                           lexgion_record_t *enclosing) {
  if (lexgion_has_address_specific_config(lgp))
    return 1;
  for (lexgion_record_t *r = enclosing; r != NULL;
       r = lexgion_record_below(t, r)) {
    if (r->lgp->type == ompt_callback_parallel_begin &&
        r->lgp->codeptr_ra != (void *)INITIAL_PARALLEL_CODEPTR)
      return 0;
  }
  return 1;
}

void on_ompt_callback_thread_begin(ompt_thread_t thread_type,
                                   ompt_data_t *thread_data) {
  /* No reset and no renumbering: the thread keeps the object (and the
   * lexgion stack) it may already have from another domain. */
  pinsight_thread_t *t = ompt_thread();
  thread_data->ptr = (void *)t;
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lttng_ust_tracepoint(
        ompt_pinsight_lttng_ust, thread_begin,
        (short)thread_type);
  }

  // For initial thread, we need to setup the initial parallel region, which is
  // done here. The initial task is setup in the implicit_task callback
  if (thread_type == ompt_thread_initial) {
    // get_parallel_task_info();
    ompt_initial_thread = 1;

    // Setup the initial parallel region, and this could be a call to the
    // callback, but we will elaborate it here
    enclosing_parallel_lexgion_record =
        lexgion_begin(t, OPENMP_LEXGION, ompt_callback_parallel_begin,
                      (void *)INITIAL_PARALLEL_CODEPTR);
    initial_parallel_lexgion_record = enclosing_parallel_lexgion_record;
    parallel_codeptr = (void *)INITIAL_PARALLEL_CODEPTR;
    parallel_record_id = enclosing_parallel_lexgion_record->record_id;
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_begin, 1,
                           ompt_parallel_team || ompt_parallel_invoker_runtime,
                           NULL);
    }

    // As if the initial parallel region starts/started
    omp_thread_num = 0;

    // NO NEED for setting up the initial task since it is setup by the
    // callback_implicit_task
  } else {
    ompt_initial_thread = 0;
  }

  // This is the codeptr for the first lexgion of each thread
  // lexgion_t * lgp = lexgion_begin(OPENMP_LEXGION, ompt_callback_thread_begin,
  // codeptr_ra);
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
  pinsight_thread_t *t = ompt_thread();
  if (ompt_initial_thread) { // we should pop up initial implicit task and
                             // initial parallel region that are set up by the
                             // thread_begin
    unsigned int record_id;
    lexgion_t *lgp;

    /* Drain any stale lexgion stack entries left by callbacks that were
     * deregistered mid-execution (e.g. end_action=OFF).  Keep popping
     * until we reach the initial parallel region or the stack is empty. */
    lgp = lexgion_end(t, &record_id);
    while (lgp && lgp->codeptr_ra != (void *)INITIAL_PARALLEL_CODEPTR &&
           top_lexgion(t) != NULL) {
      lgp = lexgion_end(t, &record_id);
    }
    if (lgp == NULL || lgp->codeptr_ra != (void *)INITIAL_PARALLEL_CODEPTR) {
      goto thread_end_report;
    }
    lgp->end_codeptr_ra = (void *)UNKNOWN_END_CODEPTR;

#ifdef PINSIGHT_BACKTRACE
    retrieve_backtrace();
#endif
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end,
                           ompt_parallel_team ||
                               ompt_parallel_invoker_runtime
                                  );
    }
    // lexgion_post_trace_update(lgp);
  } else {
  }
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, thread_end,
                         0);
  }

thread_end_report:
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
    printf("parallel lexgions (type %d) from thread 0\n",
           ompt_callback_parallel_begin);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->type == ompt_callback_parallel_begin)
        PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("sync lexgions (type %d) from thread 0\n",
           ompt_callback_sync_region);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->type == ompt_callback_sync_region)
        PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("work lexgions (type %d) from thread 0\n", ompt_callback_work);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->type == ompt_callback_work)
        PRINTF_LEXGION_INFO(count++, lgp);
    }

    printf("-------------------------------------------------------------------"
           "---------------------\n");
    printf("masked lexgions (type %d) from thread 0\n", ompt_callback_masked);
    PRINTF_LEXGION_HEADER;
    count = 1;
    for (i = 0; i < t->num_lexgions; i++) {
      lexgion_t *lgp = &t->lexgions[i];
      if (lgp->type == ompt_callback_masked)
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

  pinsight_thread_t *t = ompt_thread();
  enclosing_parallel_lexgion_record =
      lexgion_begin(t, OPENMP_LEXGION, ompt_callback_parallel_begin,
                    codeptr_ra);
  lexgion_t *lgp = enclosing_parallel_lexgion_record->lgp;
  parallel_data->ptr = enclosing_parallel_lexgion_record;

  /* Set up thread local for tracing, though the implicit task will do them */
  parallel_codeptr = codeptr_ra;
  parallel_record_id = enclosing_parallel_lexgion_record->record_id;
  omp_thread_num = 0;
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index)) {
    lexgion_set_trace_config(
        lgp, OpenMP_domain_index); // set the trace config for the lexgion if it
                                   // has not been set before
    if (lexgion_trace_decision_rate(lgp)
        /* && lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_parallel_begin) */
        /* this is redundant check since parallel_begin event should be
         * always enabled in the trace config */
    ) {
      enclosing_parallel_lexgion_record->trace_bit = 1;
      if (parallel_is_rate_limited(
              t, lgp,
              lexgion_record_below(t, enclosing_parallel_lexgion_record)))
        lexgion_trace_commit(lgp);
      void *enter_frame_ptr = (parent_task_frame == NULL)
                                  ? NULL
                                  : parent_task_frame->enter_frame.ptr;
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(
          ompt_pinsight_lttng_ust, parallel_begin, requested_team_size, flag,
          enter_frame_ptr);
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

  pinsight_thread_t *t = ompt_thread();
  lexgion_record_t *prec = top_lexgion(t); /* this instance's record */
  unsigned int traced = (prec != NULL) ? prec->trace_bit : 0;
  lexgion_t *lgp =
      lexgion_end(t, NULL); // pop up the current parallel lexgion record
  assert(parallel_data->ptr == enclosing_parallel_lexgion_record);
  lgp->end_codeptr_ra = codeptr_ra;
  if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced) {

#ifdef PINSIGHT_BACKTRACE
    retrieve_backtrace();
#endif
    lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_end,
                         flag);
    /* Only an instance that was counted at its begin (see
     * parallel_is_rate_limited) can end a tracing window.  After lexgion_end()
     * popped the record, the top of the stack is the enclosing one. */
    if (parallel_is_rate_limited(t, lgp, top_lexgion(t))) {
      lexgion_post_trace_update(lgp);
    }
  }
  /* Restore enclosing context when bookkeeping is active (MONITORING/TRACING).
   * parent_task->ptr may be NULL during mode switches where implicit_task
   * did not fire for workers in the current region. */
  if (DOMAIN_TRACE_ACTIVE(
          domain_trace_config[OpenMP_domain_index].mode) &&
      parent_task->ptr != NULL) {
    enclosing_task_lexgion_record = (lexgion_record_t *)parent_task->ptr;
    task_codeptr = enclosing_task_lexgion_record->lgp->codeptr_ra;
    task_record_id = enclosing_task_lexgion_record->record_id;
    /* The encountering implicit task links to the parallel region it belongs
     * to (set at implicit_task begin). Not the record below it on this
     * thread's stack: on a worker that starts a nested region there is no
     * parallel record below, and reading that crashed. */
    if (enclosing_task_lexgion_record->link != NULL) {
      enclosing_parallel_lexgion_record = enclosing_task_lexgion_record->link;
      parallel_codeptr = enclosing_parallel_lexgion_record->lgp->codeptr_ra;
      parallel_record_id = enclosing_parallel_lexgion_record->record_id;
    }
    omp_thread_num = 0;
  }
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
  pinsight_thread_t *t = ompt_thread();
  switch (endpoint) {
  case ompt_scope_begin: {
    if (flags &
        ompt_task_initial) { // For the initial implicit task of the initial
                             // parallel region: there is no parallel_begin
                             // event, thus we set the parallel_data here
                             // initial implicit task callback is fired here,
                             // not in callback_task_create
      parallel_data->ptr = (void *)enclosing_parallel_lexgion_record;
      // printf("callback_implicit_task fired for ompt_task_initial\n");
    }

    // These three setup are redundant for the main thread since they are
    // already setup by the parallel_begin. But they are needed for worker
    // threads
    enclosing_parallel_lexgion_record = parallel_data->ptr;
    /* Guard: MPI-spawned processes may receive implicit_task before
     * the initial parallel region is set up via thread_begin. */
    if (enclosing_parallel_lexgion_record == NULL)
      return;
    parallel_codeptr = enclosing_parallel_lexgion_record->lgp->codeptr_ra;
    parallel_record_id = enclosing_parallel_lexgion_record->record_id;

    omp_thread_num = thread_num;
    /// Here a new lexgion with the same codeptr as the parallel region is
    /// created, but this lexgion has implicit_task type
    enclosing_task_lexgion_record = lexgion_begin(
        t, OPENMP_LEXGION, ompt_callback_implicit_task, parallel_codeptr);
    task_data->ptr = (void *)enclosing_task_lexgion_record;
    /* the implicit task belongs to this parallel region (read back at
     * parallel_end of a region nested in this task) */
    if (enclosing_task_lexgion_record != NULL)
      enclosing_task_lexgion_record->link = enclosing_parallel_lexgion_record;
    if (flags & ompt_task_initial)
      initial_task_lexgion_record = enclosing_task_lexgion_record;
    task_codeptr = parallel_codeptr;
    task_record_id = enclosing_task_lexgion_record->record_id;
    lexgion_t *lgp = enclosing_parallel_lexgion_record->lgp;
    /* Take the region instance's decision over to this thread's own record;
     * the master's parallel record is valid here (the region is open). */
    if (enclosing_task_lexgion_record != NULL)
      enclosing_task_lexgion_record->trace_bit =
          enclosing_parallel_lexgion_record->trace_bit;
    if (lgp != NULL && PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) &&
        task_trace_bit(task_data) &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_implicit_task)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_begin,
                           team_size);
    }
    break;
  }
  case ompt_scope_end: {
    // parallel_data is NULL here
    if (flags & ompt_task_initial) { // nothing special
    }
    /* Stale _end event from a monitoring-mode region: implicit_task_begin
     * never fired for this thread, so task_data->ptr is NULL and the
     * lexgion stack is empty.  Skip safely. */
    if (task_data->ptr == NULL)
      break;
    /* Pop only the task's own record. When a Python thread called into
     * OpenMP, the initial task's record sits on the stack above Python's
     * open functions, and the end of such a function removes it with them;
     * it is then gone here (step 1b keeps the initial records off the
     * stack). */
    lexgion_record_t *task_record = (lexgion_record_t *)task_data->ptr;
    if (top_lexgion(t) != task_record)
      break;
    unsigned int traced = task_record->trace_bit;
    lexgion_t *lgp = lexgion_end(t, NULL); // This is the implicit task lexgion
    lgp->end_codeptr_ra = (void *)
        UNKNOWN_END_CODEPTR; // Sadly, it is unknow at this point since
                             // parallel_end happens after this event callback
    lexgion_t *parallel_lgp = (enclosing_parallel_lexgion_record != NULL)
                                  ? enclosing_parallel_lexgion_record->lgp
                                  : NULL;
    if (parallel_lgp != NULL &&
        PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(parallel_lgp, OpenMP_domain_index,
                                    ompt_callback_implicit_task)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, implicit_task_end,
                           team_size);
      /* No lexgion_post_trace_update here: implicit_task is associated
       * with the enclosing parallel region.  Rate-limiting for the
       * parallel region is enforced by the master thread at parallel_end.
       * The implicit_task lexgion exists mainly so non-master threads
       * can access the enclosing task record. */
    }
    /* for the nested situation (parallel-parallel, and task-parallel), popping
     * back to the state of the enclosing is set by the parallel_end callback
     * for the main thread. For other thread, we might not need this at all
     * since they will be setup when this thread is used later on
     */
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
  pinsight_thread_t *t = ompt_thread();
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  switch (endpoint) {
  case ompt_scope_begin:
    construct_begin_push(codeptr_ra);
    traced = task_trace_bit(task_data); /* unless it has its own lexgion */
    if (codeptr_ra != parallel_codeptr && codeptr_ra != task_codeptr) {
      /* Option C: Only create a work lexgion if address-specific config exists
       */
      lexgion_trace_config_t *addr_config =
          retrieve_lexgion_trace_config(codeptr_ra);
      if (addr_config) {
        /* Address-specific config exists: create full lexgion */
        record =
            lexgion_begin(t, OPENMP_LEXGION, ompt_callback_work, codeptr_ra);
        lgp = record->lgp;
        lgp->trace_config = addr_config;
        traced = PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) &&
                 lexgion_trace_decision_rate(lgp);
        if (traced) {
          record->trace_bit = 1;
          lexgion_trace_commit(lgp);
        }
        enclosing_work_lgp = lgp; /* save for subsequent barrier */
        enclosing_work_trace_bit = traced;
      } else {
        /* No address-specific config: piggyback on enclosing parallel region */
        record = enclosing_parallel_lexgion_record; // this should be the same
                                                    // as paralle_data->ptr
        lgp = record->lgp;
        enclosing_work_lgp = NULL; /* no work lexgion created */
      }
    } else { // combined construct with the parallel/task/team
      record = enclosing_parallel_lexgion_record;
      lgp = record->lgp;
      /* Piggyback: check event enable against enclosing parallel config */
      enclosing_work_lgp =
          NULL; /* combined construct, no separate work lexgion */
    }

    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_work)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_begin, (short)wstype,
                           codeptr_ra, (void *)0x000000, record->record_id,
                           count);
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
    const void *begin_codeptr = construct_begin_pop();
    /* Check if a work lexgion was created at begin (address-specific config)
     * before popping.  Only rate-limit if work has its own lexgion. */
    lexgion_record_t *top = top_lexgion(t);
    int work_has_own_lexgion = (top->lgp->type == ompt_callback_work);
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
      lexgion_record_t *prec = enclosing_parallel_lexgion_record;
      lgp = prec->lgp;
      record_id = prec->record_id;
      traced = task_trace_bit(task_data);
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_work)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, work_end, (short)wstype,
                           begin_codeptr, codeptr_ra, record_id,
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
  pinsight_thread_t *t = ompt_thread();
  lexgion_record_t *record;
  lexgion_t *lgp;
  unsigned int traced; /* decision of the instance this event belongs to */
  switch (endpoint) {
  case ompt_scope_begin:;
    construct_begin_push(codeptr_ra);
    traced = task_trace_bit(task_data); /* unless it has its own lexgion */
    /* Option C: Only create a masked lexgion if address-specific config exists
     */
    lexgion_trace_config_t *addr_config =
        retrieve_lexgion_trace_config(codeptr_ra);
    if (addr_config) {
      record =
          lexgion_begin(t, OPENMP_LEXGION, ompt_callback_masked, codeptr_ra);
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
      // this should be the same as enclosing_parallel_lexgion_record
      record = (lexgion_record_t *)parallel_data->ptr;
      lgp = record->lgp;
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_masked)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(
          ompt_pinsight_lttng_ust, masked_begin, codeptr_ra, (void *)0x000000,
          record->record_id);
    }
    break;
  case ompt_scope_end:;
    unsigned int record_id;
    const void *begin_codeptr = construct_begin_pop();
    /* Check if a masked lexgion was created at begin (address-specific config)
     * before popping.  Only rate-limit if masked has its own lexgion. */
    lexgion_record_t *top = top_lexgion(t);
    int masked_has_own_lexgion = (top->lgp->type == ompt_callback_masked);
    traced = task_trace_bit(task_data);
    if (masked_has_own_lexgion) {
      traced = top->trace_bit;
      lgp = lexgion_end(t, &record_id);
      lgp->end_codeptr_ra = codeptr_ra;
    } else {
      /* Piggybacked on enclosing region */
      lexgion_record_t *record = (lexgion_record_t *)parallel_data->ptr;
      // this should be the same as enclosing_parallel_lexgion_record->lgp
      lgp = record->lgp;
      record_id = record->record_id;
    }
    if (PINSIGHT_SHOULD_TRACE(OpenMP_domain_index) && traced &&
        lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                    ompt_callback_masked)) {
#ifdef PINSIGHT_BACKTRACE
      retrieve_backtrace();
#endif
      lttng_ust_tracepoint(ompt_pinsight_lttng_ust, masked_end, begin_codeptr,
                           codeptr_ra,
                           record_id);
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
  /* task_data->ptr was set at implicit_task begin on this thread, which
   * registered the thread (ompt_thread), so the records' pinsight_thread->tid
   * is valid without another lookup here. */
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
             codeptr_ra, parallel_codeptr, pinsight_thread->tid, trace_bit);
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin,
                               0);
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
                             barrier_explicit_sync_begin, (unsigned short)kind,
                             codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (enclosing_work_lgp != NULL)
        lgp = enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_begin, (unsigned short)kind,
                             codeptr_ra);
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        lexgion_record_t *record = (lexgion_record_t *)parallel_data->ptr;
        lgp = record->lgp;
        if (task_trace_bit(task_data)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_begin,
                               0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (enclosing_work_lgp != NULL)
          lgp = enclosing_work_lgp;
        else
          lgp = ((lexgion_record_t *)parallel_data->ptr)->lgp;
        if (work_or_task_trace_bit(task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_begin,
              (unsigned short)kind,
              codeptr_ra);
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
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
                               0);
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
                             (unsigned short)kind,
                             codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (enclosing_work_lgp != NULL)
        lgp = enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
        retrieve_backtrace();
#endif
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust, barrier_implicit_sync_end,
                             (unsigned short)kind,
                             codeptr_ra);
      }
      enclosing_work_lgp = NULL; /* barrier done, clear work lgp */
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sycn region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        lgp = enclosing_parallel_lexgion_record->lgp;
        if (task_trace_bit(task_data)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust, parallel_join_sync_end,
                               0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (enclosing_work_lgp != NULL)
          lgp = enclosing_work_lgp;
        else
          lgp = enclosing_parallel_lexgion_record->lgp;
        if (work_or_task_trace_bit(task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region)) {
#ifdef PINSIGHT_BACKTRACE
          retrieve_backtrace();
#endif
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_end,
              (unsigned short)kind,
              codeptr_ra);
        }
        enclosing_work_lgp = NULL; /* barrier done, clear work lgp */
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
  /* task_data->ptr was set at implicit_task begin on this thread, which
   * registered the thread (ompt_thread), so the records' pinsight_thread->tid
   * is valid without another lookup here. */
  lexgion_t *lgp;
  switch (endpoint) {
  case ompt_scope_begin: {
    switch (kind) {
#if COMPLETE_OPENMPRUNTIME_IMPLEMENTATION_4_BARRIER
    case ompt_sync_region_barrier_implicit_parallel:
    case ompt_sync_region_barrier_teams:
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) { // safety
                                                                  // check
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_begin,
                               0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_explicit_sync_wait_begin,
                             (unsigned short)kind,
                             codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion in the
       * sync_wait callback */
      /* Use work lexgion's lgp if one was explicitly created */
      if (enclosing_work_lgp != NULL)
        lgp = enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_wait_begin,
                             (unsigned short)kind,
                             codeptr_ra);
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        lexgion_record_t *record = (lexgion_record_t *)parallel_data->ptr;
        lgp = record->lgp;
        if (task_trace_bit(task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_begin,
                               0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion in the
         * sync_wait callback */
        /* Use work lexgion's lgp if one was explicitly created */
        if (enclosing_work_lgp != NULL)
          lgp = enclosing_work_lgp;
        else
          lgp = enclosing_parallel_lexgion_record->lgp;
        if (work_or_task_trace_bit(task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_begin,
              (unsigned short)kind,
              codeptr_ra);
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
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
                               parallel_join_sync_wait_end,
                               0);
        }
      }
      break;
    case ompt_sync_region_barrier_explicit: // barrier (explicit)
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_explicit_sync_wait_end,
                             (unsigned short)kind,
                             codeptr_ra);
      }
      break;
    case ompt_sync_region_barrier_implementation:
    case ompt_sync_region_barrier_implicit_workshare:
      /* implicit barrier in worksharing, single, sections, and explicit barrier
       */
      /* each thread will have a lexgion object for the same lexgion */
      /* Use work lexgion's lgp if one was explicitly created */
      if (enclosing_work_lgp != NULL)
        lgp = enclosing_work_lgp;
      if (lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                      ompt_callback_sync_region_wait)) {
        lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                             barrier_implicit_sync_wait_end,
                             (unsigned short)kind,
                             codeptr_ra);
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
      if (codeptr_ra == NULL || parallel_codeptr == codeptr_ra) {
        /* this is the join barrier for the parallel region: if codeptr_ra ==
         * NULL: non-master thread; if parallel_lgp->codeptr_ra == codeptr_ra:
         * master thread */
        /* this is NOT the actual join_end since by the time sycn region
         * terminates, a thread may already finish join_end, waiting in the pool
         * and then resummoned for doing the work, so this is actually when a
         * thread is about to enter into a new parallel region and start an
         * implicit task */
        lgp = enclosing_parallel_lexgion_record->lgp;
        if (lgp == NULL)
          break; /* Safety: no valid lexgion context */
        if (task_trace_bit(task_data)) {
          lttng_ust_tracepoint(ompt_pinsight_lttng_ust,
                               parallel_join_sync_wait_end,
                               0);
        }
      } else {
        /* implicit barrier in worksharing, single, sections, and explicit
         * barrier */
        /* each thread will have a lexgion object for the same lexgion */
        /* Use work lexgion's lgp if one was explicitly created */
        if (enclosing_work_lgp != NULL)
          lgp = enclosing_work_lgp;
        else
          lgp = enclosing_parallel_lexgion_record->lgp;
        if (work_or_task_trace_bit(task_data) &&
            lexgion_check_event_enabled(lgp, OpenMP_domain_index,
                                        ompt_callback_sync_region_wait)) {
          lttng_ust_tracepoint(
              ompt_pinsight_lttng_ust, barrier_implicit_sync_wait_end,
              (unsigned short)kind,
              codeptr_ra);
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
