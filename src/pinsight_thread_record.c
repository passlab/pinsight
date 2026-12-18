/**
 * pinsight_thread_record.c
 *
 * The thread record, thread_info: what the trace says about a thread of the
 * registry (pinsight_thread.h). This is the only file of the provider
 * pinsight_thread_lttng_ust.
 *
 * A record is written by the thread itself when it registers, when a domain
 * binds it, and when it exits; and by the thread that
 * writes a manifest burst, for every live thread. Nothing here runs on the
 * path of an ordinary callback, and without a session that records the
 * event each call is one test.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>

#include "pinsight.h"
#include "trace_config.h"

#define LTTNG_UST_TRACEPOINT_CREATE_PROBES
#define LTTNG_UST_TRACEPOINT_DEFINE
#include "pinsight_thread_lttng_ust_tracepoint.h"

/* A domain's name is at most 15 characters and its number a long: 37
 * characters per domain with the separators. */
#define DOMAINS_TEXT_BYTES (MAX_NUM_DOMAINS * 40)

static const char *const reason_text[] = {
    [PINSIGHT_THREAD_RECORD_REGISTER] = "register",
    [PINSIGHT_THREAD_RECORD_BIND] = "bind",
    [PINSIGHT_THREAD_RECORD_EXIT] = "exit",
    [PINSIGHT_THREAD_RECORD_MANIFEST] = "manifest",
};

/* No record in the child of a fork (pinsight_fork_child): it would go into
 * the parent's buffers. */
int pinsight_thread_record_enabled(void) {
  return !pinsight_forked_child &&
         lttng_ust_tracepoint_enabled(pinsight_thread_lttng_ust, thread_info);
}

void pinsight_thread_record(pinsight_thread_t *t, int reason, uint64_t seq) {
  if (!pinsight_thread_record_enabled())
    return;

  /* A burst reads another thread's object, which can change owner while it
   * is read: the owner counter is read before and after. */
  unsigned int generation = __atomic_load_n(&t->generation, __ATOMIC_ACQUIRE);
  int tid = t->tid;
  int is_main = t->is_main;
  const char *role =
      t->role == PINSIGHT_THREAD_UTILITY ? "utility" : "application";

  /* The domains that have used the thread, each with its number if it has
   * one. `bound` is read with an acquire load: a domain whose bit is seen
   * has its number set, or -1. */
  unsigned int bound = __atomic_load_n(&t->bound, __ATOMIC_ACQUIRE);
  char domains[DOMAINS_TEXT_BYTES];
  size_t n = 0;
  domains[0] = '\0';
  for (int d = 0; d < num_domain && d < MAX_NUM_DOMAINS; d++) {
    if (!((bound >> d) & 1u))
      continue;
    long id = __atomic_load_n(&t->domain[d].local_id, __ATOMIC_ACQUIRE);
    int w;
    if (id >= 0)
      w = snprintf(domains + n, sizeof(domains) - n, "%s%s:%ld", n ? "," : "",
                   domain_info_table[d].name, id);
    else
      w = snprintf(domains + n, sizeof(domains) - n, "%s%s", n ? "," : "",
                   domain_info_table[d].name);
    if (w < 0 || (size_t)w >= sizeof(domains) - n) {
      domains[n] = '\0'; /* cannot happen with the sizes above */
      break;
    }
    n += (size_t)w;
  }

  if (reason == PINSIGHT_THREAD_RECORD_MANIFEST &&
      (pinsight_thread_state(t) != PINSIGHT_THREAD_LIVE ||
       __atomic_load_n(&t->generation, __ATOMIC_ACQUIRE) != generation))
    return; /* exited or taken over meanwhile: its own records tell */

  lttng_ust_do_tracepoint(pinsight_thread_lttng_ust, thread_info, tid,
                          reason_text[reason], seq, role, is_main, domains);
}

static void table_emit_one(pinsight_thread_t *t, void *arg) {
  pinsight_thread_record(t, PINSIGHT_THREAD_RECORD_MANIFEST,
                         *(const uint64_t *)arg);
}

void pinsight_thread_table_emit(uint64_t seq) {
  if (!pinsight_thread_record_enabled())
    return;
  pinsight_thread_foreach(table_emit_one, &seq);
}
