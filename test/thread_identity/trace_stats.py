#!/usr/bin/env python3
"""Numbers that thread_identity_test.sh checks, computed from babeltrace text.

usage: trace_stats.py TRACE.txt METRIC [ARG...]

Every record line carries the process id and the OS thread id as the LTTng
contexts `vpid` and `vtid`; a thread is the pair of the two. PInsight's own
record of the thread is the field `tid`, which must equal `vtid` (design
D34/D35); Python records carry `python_thread_id` (and `tid` from plan
step 3).
"""
import collections
import re
import sys

EV = re.compile(r' (\w+_lttng_ust):(\w+): ')
VTID = re.compile(r'\bvtid = (\d+)')
VPID = re.compile(r'\bvpid = (\d+)')
TID = re.compile(r'\btid = (-?\d+)')   # not vtid: no word boundary inside it
PYTID = re.compile(r'\bpython_thread_id = (-?\d+)')
QUAL = re.compile(r'\bqualname = "([^"]*)"')
# Records that are not written by an application thread about itself: a
# process-level record, or one written by PInsight's own thread about
# another thread. They are left out of the per-thread checks.
NOT_THREAD_RECORDS = {'cuda_clock_calibration', 'code_manifest', 'stack_sample'}


def thread_record(event):
    return event not in NOT_THREAD_RECORDS and not event.endswith('Activity')

PROVIDER = {'openmp': 'ompt_pinsight_lttng_ust', 'cuda': 'cupti_pinsight_lttng_ust',
            'python': 'pysysmon_pinsight_lttng_ust', 'mpi': 'pmpi_pinsight_lttng_ust'}


def records(path):
    for line in open(path, errors='replace'):
        m = EV.search(line)
        if not m:
            continue
        v = VTID.search(line)
        if v:
            pid = VPID.search(line)
            v = (int(pid.group(1)) if pid else 0, int(v.group(1)))
        g = TID.search(line)
        yield (m.group(1), m.group(2), v,
               int(g.group(1)) if g else None, line)


def count(path, provider, event):
    return sum(1 for p, e, _, _, _ in records(path) if p == PROVIDER[provider] and e == event)


def numbers_by_thread(path, providers):
    """OS thread (pid, vtid) -> set of the records' tid, over the given providers.
    A record without the field contributes None."""
    want = {PROVIDER[p] for p in providers}
    by = collections.defaultdict(set)
    seen = collections.defaultdict(set)
    for p, e, v, g, _ in records(path):
        if p in want and v is not None and thread_record(e):
            by[v].add(g)
            seen[v].add(p)
    return by, seen, want


def main():
    path, metric, args = sys.argv[1], sys.argv[2], sys.argv[3:]
    if metric == 'count' and len(args) > 2:   # count PROVIDER EVENT FIELD=VALUE
        print(sum(1 for p, e, _, _, l in records(path)
                  if p == PROVIDER[args[0]] and e == args[1] and (args[2] + ',') in l))
    elif metric == 'count':                   # count PROVIDER EVENT
        print(count(path, args[0], args[1]))
    elif metric == 'count_per_thread':        # count_per_thread PROVIDER EVENT FIELD=VALUE: the counts, one per OS thread, sorted
        c = collections.Counter(v for p, e, v, _, l in records(path)
                                if p == PROVIDER[args[0]] and e == args[1] and (args[2] + ',') in l)
        print(','.join(str(n) for n in sorted(c.values())))
    elif metric == 'begin_end_diff':          # sum over event kinds of |begins - ends|, one provider
        c = collections.Counter(e for p, e, _, _, _ in records(path) if p == PROVIDER[args[0]])
        print(sum(abs(n - c.get(k[:-6] + '_end', 0)) for k, n in c.items() if k.endswith('_begin')))
    elif metric == 'threads':                 # OS threads that wrote a record of every given provider
        by, seen, want = numbers_by_thread(path, args)
        print(sum(1 for v in by if seen[v] == want))
    elif metric == 'threads_not_one_number':  # OS threads whose records do not all carry one number
        by, _, _ = numbers_by_thread(path, args)
        print(sum(1 for v, s in by.items() if len(s) != 1 or None in s))
    elif metric == 'processes':               # processes that wrote a record of every given provider
        by, seen, want = numbers_by_thread(path, args)
        per = collections.defaultdict(set)
        for v in by:
            per[v[0]] |= seen[v]
        print(sum(1 for s in per.values() if s == want))
    elif metric == 'numbers_shared':          # numbers used by more than one OS thread of one process
        by, _, _ = numbers_by_thread(path, args)
        owner = collections.defaultdict(set)
        for v, s in by.items():
            for g in s:
                if g is not None:
                    owner[(v[0], g)].add(v)
        print(sum(1 for vs in owner.values() if len(vs) > 1))
    elif metric == 'numbers':                 # the numbers themselves, for the log
        by, _, _ = numbers_by_thread(path, args)
        print(','.join(str(g) for g in sorted({g for s in by.values() for g in s if g is not None})))
    elif metric == 'tid_not_vtid':            # records of the given providers whose tid is not their vtid
        want = {PROVIDER[p] for p in args}
        print(sum(1 for p, e, v, g, _ in records(path)
                  if p in want and thread_record(e) and v is not None and g != v[1]))
    elif metric in ('sample_ids_per_tstate_bad', 'sample_function_id_mismatch', 'sample_count'):
        samples = [l for p, e, _, _, l in records(path) if e == 'stack_sample']
        if metric == 'sample_count':
            print(len(samples))
            return
        names = {int(m.group(1), 16): m.group(2) for m in re.finditer(
            r'code_manifest:.*?code_id = (\w+), qualname = "([^"]+)"', open(path, errors='replace').read())}
        per_tstate = collections.defaultdict(set)
        sampled = collections.defaultdict(set)   # a thread's own loop function -> python_thread_id in samples
        for l in samples:
            tid = int(PYTID.search(l).group(1))
            ts = re.search(r'\btstate = (\w+)', l).group(1)
            per_tstate[ts].add(tid)
            for c in re.findall(r'\] = (\d+)', l[l.find('code_ids'):]):
                n = names.get(int(c), '')
                if n.endswith('_loop'):
                    sampled[n].add(tid)
        if metric == 'sample_ids_per_tstate_bad':   # thread states with more than one id, or a negative id
            print(sum(1 for s in per_tstate.values() if len(s) != 1 or min(s) < 0))
            return
        traced = collections.defaultdict(set)    # the same function -> python_thread_id in function records
        for p, e, _, _, l in records(path):
            if e == 'function_begin':
                q = QUAL.search(l)
                if q and q.group(1).endswith('_loop'):
                    traced[q.group(1)].add(int(PYTID.search(l).group(1)))
        # each of the three functions runs on one thread for its whole life: it
        # must be in samples, under one id, and that id must be the one in its
        # function record
        loops = ('fm_loop', 'fa_loop', 'fb_loop')
        print(sum(1 for n in loops if len(sampled[n]) != 1 or sampled[n] != traced[n]))
    else:
        sys.exit('unknown metric ' + metric)


if __name__ == '__main__':
    main()
