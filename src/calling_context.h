/**
 * calling_context.h
 *
 * The calling context of a record: the chain of calls that led to it, as
 * the number of a node in a tree of call paths. The same for every domain.
 *
 * How it is kept (calling_context.c has the details):
 *   - Each thread remembers the stack it had at its last record: for each
 *     frame the frame's address (CFA), its return address, and the node of
 *     the tree that stands for the frame.
 *   - At a record the stack is walked from the innermost frame outwards
 *     (_Unwind_Backtrace) until it meets remembered frames. What was left
 *     since the last record is cut off the remembered stack, what was
 *     entered is added. The cost does not depend on the depth of the stack.
 *   - Each thread has a tree of its own. A node is (parent, return
 *     address). The record carries the id of the node of its innermost
 *     frame; ids come from one counter of the process and are never used
 *     again.
 *   - A node is described to the trace by a cct_node record (provider
 *     pinsight_cct_lttng_ust), written before the first record that carries
 *     it and again after each manifest burst.
 *
 * Design: pinsight-eval/docs/design/s2_cct_impl_plan.md, sections 3.2, 3.9
 * (decision D92) and 3.10; the experiment: experiment/context_stack.
 */
#ifndef PINSIGHT_CALLING_CONTEXT_H
#define PINSIGHT_CALLING_CONTEXT_H

#include <stdint.h>

#include "pinsight.h"

/* What a record carries when it has no node. */
#define PINSIGHT_CCT_NONE                                                      \
  0u /* no calling context: switched off, no session                           \
      * records the cct_node event, or no frame */
#define PINSIGHT_CCT_FULL                                                      \
  1u /* the thread's tree has reached its limit of                             \
      * nodes: the context of this record is unknown */
#define PINSIGHT_CCT_FIRST_ID 16u /* ids below are reserved */

/* The frames PInsight remembers of one stack. Of a deeper stack the
 * outermost PINSIGHT_CCT_MAX_FRAMES are kept and the record's node is a
 * marker below them (a node with ip 0). */
#define PINSIGHT_CCT_MAX_FRAMES 512

/* The nodes one thread's tree can have, unless the environment variable
 * PINSIGHT_CALLING_CONTEXT_MAX_NODES says otherwise (40 bytes per node,
 * allocated 1,024 nodes at a time as the tree grows). */
#define PINSIGHT_CCT_MAX_NODES 65536

/* Once, from the library's constructor: finds the library's own address
 * range (its frames are not part of a call path). */
void pinsight_calling_context_init(void);

/**
 * The calling context of the calling thread, now: the id of the node of its
 * innermost frame that is not PInsight's own. Call it where a record is
 * about to be written, on the thread that writes it.
 *
 * Frames at the innermost end whose return address is in [skip_start,
 * skip_end) are left out as PInsight's own are: a domain passes the range
 * of its runtime library to end the path at the application's call into the
 * runtime. Pass 0, 0 for none.
 *
 * Returns PINSIGHT_CCT_NONE, without walking the stack, while no session
 * records the cct_node event.
 *
 * @param t the calling thread's own object, pinsight_thread_self()
 */
uint32_t pinsight_calling_context(pinsight_thread_t *t, uintptr_t skip_start,
                                  uintptr_t skip_end);

/** An address range [start, end) of code. */
typedef struct {
  uintptr_t start, end;
} pinsight_cct_range_t;

/**
 * pinsight_calling_context() for a domain whose runtime is several
 * libraries: the frames at the innermost end whose return address is in one
 * of the `nskip` ranges are left out (CUDA: the runtime, the driver and
 * CUPTI lie between the program's call and PInsight's callback).
 */
uint32_t pinsight_calling_context_ranges(pinsight_thread_t *t,
                                         const pinsight_cct_range_t *skip,
                                         int nskip);

/**
 * The address range of the loaded shared library whose file name begins
 * with `prefix` ("libcudart.so"), the first one if there are several.
 * Returns 0, and an empty range, if no such library is loaded.
 */
int pinsight_calling_context_library_named(const char *prefix,
                                           pinsight_cct_range_t *range);

/** A node of a thread's tree; only its address is used outside. */
typedef struct pinsight_cct_node pinsight_cct_node_t;

/**
 * The calling context when the caller knows the innermost frame of the path
 * without unwinding: `cfa` and `ip` as the unwinder reports them for that
 * frame. In a function of PInsight that the program calls directly (an MPI
 * wrapper), they are that function's own __builtin_dwarf_cfa() and
 * __builtin_return_address(0); take them in the function itself, not in one
 * it calls. If the thread's remembered stack has this frame, with the
 * frames below it unchanged, the node is returned without a walk; otherwise
 * the stack is walked as by pinsight_calling_context_ranges(). On other
 * architectures than x86-64 it always walks. A `cfa` that is not the frame's
 * (the stack does not hold `ip` just below it) is not believed: the stack
 * is walked.
 * `node` may be NULL.
 */
uint32_t pinsight_calling_context_at(pinsight_thread_t *t, uintptr_t cfa,
                                     uintptr_t ip,
                                     const pinsight_cct_range_t *skip,
                                     int nskip,
                                     const pinsight_cct_node_t **node);

/**
 * pinsight_calling_context(), and the node itself in *node: NULL where the
 * id is not a node's (PINSIGHT_CCT_NONE, PINSIGHT_CCT_FULL). For a caller
 * that hands the node to pinsight_calling_context_root() of another thread
 * or to pinsight_calling_context_define().
 */
uint32_t pinsight_calling_context_node(pinsight_thread_t *t,
                                       uintptr_t skip_start, uintptr_t skip_end,
                                       const pinsight_cct_node_t **node);

/**
 * The paths of the calling thread start at `parent` from now on: its
 * outermost frame is a child of `parent`, not of the start of the thread.
 * For a thread that a runtime started to work for a region of another
 * thread (a worker of an OpenMP team), whose own stack begins at the start
 * of the thread: `parent` is the node of the region, taken by the thread
 * that began it.
 *
 * The calling thread gets its own copy of the path of `parent`, with the
 * same ids, and writes the cct_node records of these nodes as it writes its
 * own. Nothing of the other thread is kept, so that thread can exit.
 *
 * `parent` is read here and only here. Call it while the other thread
 * cannot exit and cannot give the node's place to another use: while the
 * region is open, when the worker begins its part of it.
 *
 * With `parent` NULL the thread's paths start at the start of the thread
 * again.
 *
 * @return the calling thread's own node that stands for `parent`; NULL if
 *         `parent` is NULL, its path is longer than is copied (1,024
 *         nodes), or the thread's tree is full
 */
const pinsight_cct_node_t *
pinsight_calling_context_root(pinsight_thread_t *t,
                              const pinsight_cct_node_t *parent);

/**
 * Write the cct_node records of `node` and its ancestors that have not been
 * written since the last manifest burst. `node` is one of the calling
 * thread's own (from pinsight_calling_context_node() or
 * pinsight_calling_context_root() on this thread); NULL does nothing. For a
 * record that carries a node's id without a walk long after the walk that
 * gave it (the end of a region that was begun before the burst).
 */
void pinsight_calling_context_define(pinsight_thread_t *t,
                                     const pinsight_cct_node_t *node);

/**
 * The address range [*start, *end) of the shared library that holds `addr`,
 * for the skip range above: a domain gives an address it knows to be in its
 * runtime library (the return address of a callback the runtime made).
 * 0, 0 if `addr` is in no loaded object, or in the executable: a runtime
 * that is linked into the program shares its range with the program's own
 * code, which must not be left out.
 */
void pinsight_calling_context_library_range(const void *addr, uintptr_t *start,
                                            uintptr_t *end);

/* The registry calls it when the thread of `t` exits: frees the remembered
 * stack and the tree. */
void pinsight_calling_context_thread_exit(pinsight_thread_t *t);

/* From the library's exit path: one message if a tree reached its limit,
 * and the counters if PINSIGHT_CALLING_CONTEXT_STATS is set. */
void pinsight_calling_context_fini(void);

/**
 * For tests: pinsight_calling_context(self, 0, 0), and the stack the same
 * call sees by a walk of all of it that uses nothing remembered: ips[0] is
 * the outermost frame's return address, ips[*depth - 1] the innermost's;
 * *depth is the number of frames (at most `max` are stored). The path a
 * reader builds from the cct_node records of the returned id must be these
 * addresses. With ips NULL it is pinsight_calling_context(self, 0, 0) alone.
 */
uint32_t pinsight_calling_context_test(uint64_t *ips, int max, int *depth);

#endif /* PINSIGHT_CALLING_CONTEXT_H */
