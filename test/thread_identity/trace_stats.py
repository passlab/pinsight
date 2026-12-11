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
import os

# The thread table is built by the reader's own function, so that the rule
# for thread_info records exists once (analysis/pinsight_reader.py).
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'analysis'))
import pinsight_reader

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

THREAD_PROVIDER = 'pinsight_thread_lttng_ust'
REASON = re.compile(r'\breason = "(\w+)"')
SEQ = re.compile(r'\bseq = (\d+)')


def thread_infos(path):
    """(writer (pid, vtid), pid, tid, reason, seq, line number) per thread_info record."""
    for n, line in enumerate(open(path, errors='replace')):
        if ' ' + THREAD_PROVIDER + ':thread_info: ' not in line:
            continue
        v = VTID.search(line)
        pid = VPID.search(line)
        w = (int(pid.group(1)), int(v.group(1))) if v and pid else None
        yield (w, w[0] if w else 0, int(TID.search(line).group(1)),
               REASON.search(line).group(1), int(SEQ.search(line).group(1)), n)


def thread_lives(path):
    return pinsight_reader.thread_table(pinsight_reader.events_from_text(path))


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
    elif metric == 'ti_count':                # thread_info records with the given reason
        print(sum(1 for _, _, _, r, _, _ in thread_infos(path) if r == args[0]))
    elif metric == 'ti_tid_not_vtid':         # records a thread writes about itself whose tid is not the writer's
        print(sum(1 for w, _, t, r, _, _ in thread_infos(path) if r != 'manifest' and w[1] != t))
    elif metric == 'ti_exit_not_last':        # threads that wrote a record after their exit record
        last, ex = {}, {}
        for n, line in enumerate(open(path, errors='replace')):
            v, pid = VTID.search(line), VPID.search(line)
            if v and pid and EV.search(line):
                last[(int(pid.group(1)), int(v.group(1)))] = n
        for w, _, _, r, _, n in thread_infos(path):
            if r == 'exit':
                ex[w] = n
        print(sum(1 for w, n in ex.items() if last[w] != n))
    elif metric == 'ti_manifest_before_register':  # a burst's record about a thread before the thread's own register record
        seen, bad = set(), 0
        for _, pid, t, r, _, _ in thread_infos(path):
            if r == 'register' and (pid, t) in seen:
                bad += 1
            if r == 'exit':
                seen.discard((pid, t))
            elif r == 'manifest':
                seen.add((pid, t))
        print(bad)
    elif metric == 'ti_lives':                # lives of threads in the thread table
        print(len(thread_lives(path)))
    elif metric == 'ti_lives_open':           # lives without an exit record
        print(sum(1 for l in thread_lives(path) if l['exit_ns'] is None))
    elif metric == 'ti_lives_open_not_main':  # ... that are not a main thread
        print(sum(1 for l in thread_lives(path) if l['exit_ns'] is None and not l['is_main']))
    elif metric == 'ti_main_exits':           # exit records of a main thread
        print(sum(1 for l in thread_lives(path) if l['is_main'] and l['exit_ns'] is not None))
    elif metric == 'ti_roles':                # lives per role, "application=N,utility=M"
        c = collections.Counter(l['role'] for l in thread_lives(path))
        print(','.join('%s=%d' % kv for kv in sorted(c.items())))
    elif metric == 'ti_main_in_last_burst':   # processes whose last burst lists the main thread
        last, mains = {}, collections.defaultdict(set)
        lives = thread_lives(path)
        main_tid = {(l['pid'], l['tid']) for l in lives if l['is_main']}
        for _, pid, t, r, seq, _ in thread_infos(path):
            if r == 'manifest':
                last[pid] = max(last.get(pid, -1), seq)
                if (pid, t) in main_tid:
                    mains[pid].add(seq)
        print(sum(1 for pid, seq in last.items() if seq in mains[pid]))
    elif metric == 'ti_threads_without':      # ti_threads_without PROVIDER DOMAIN: OS threads with records of the
        # provider whose thread table entry is missing or does not name the domain
        by, _, _ = numbers_by_thread(path, [args[0]])
        named = {(l['pid'], l['tid']) for l in thread_lives(path) if args[1] in l['domains']}
        print(sum(1 for v in by if v not in named))
    elif metric == 'ti_threads_with':         # ti_threads_with [numbered] DOMAIN...: lives that name every domain
        numbered = args[0] == 'numbered'      # numbered: ... each with a number
        doms = args[1:] if numbered else args
        print(sum(1 for l in thread_lives(path)
                  if all(d in l['domains'] and (not numbered or l['domains'][d] is not None) for d in doms)))
    elif metric == 'ti_numbers':              # ti_numbers DOMAIN: the domain's numbers of the lives that name it, sorted
        print(','.join(str(n) for n in sorted(l['domains'][args[0]] for l in thread_lives(path)
                                              if l['domains'].get(args[0]) is not None)))
    elif metric == 'python_ids':              # python_ids QUALNAME: the python_thread_id values of its function_begin records
        print(','.join(str(i) for i in sorted({int(PYTID.search(l).group(1)) for p, e, _, _, l in records(path)
                                               if e == 'function_begin' and ('qualname = "%s"' % args[0]) in l})))
    elif metric == 'python_ids_per_thread':   # python_ids_per_thread QUALNAME: per OS thread, how many different ids
        by = collections.defaultdict(set)     # its function_begin records carry; the counts, sorted
        for p, e, v, _, l in records(path):
            if e == 'function_begin' and ('qualname = "%s"' % args[0]) in l:
                by[v].add(int(PYTID.search(l).group(1)))
        print(','.join(str(len(x)) for x in sorted(by.values(), key=len)))
    elif metric in ('sample_ids_per_tstate_bad', 'sample_function_id_mismatch', 'sample_function_tid_mismatch',
                    'sample_count'):
        samples = [l for p, e, _, _, l in records(path) if e == 'stack_sample']
        if metric == 'sample_count':
            print(len(samples))
            return
        names = {int(m.group(1), 16): m.group(2) for m in re.finditer(
            r'code_manifest:.*?code_id = (\w+), qualname = "([^"]+)"', open(path, errors='replace').read())}
        per_tstate = collections.defaultdict(set)
        sampled = collections.defaultdict(set)   # a thread's own loop function -> python_thread_id in samples
        for l in samples:
            which = TID if metric == 'sample_function_tid_mismatch' else PYTID   # the OS thread id or Python's
            tid = int(which.search(l).group(1))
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
                    which = TID if metric == 'sample_function_tid_mismatch' else PYTID
                    traced[q.group(1)].add(int(which.search(l).group(1)))
        # each of the three functions runs on one thread for its whole life: it
        # must be in samples, under one id, and that id must be the one in its
        # function record
        loops = ('fm_loop', 'fa_loop', 'fb_loop')
        print(sum(1 for n in loops if len(sampled[n]) != 1 or sampled[n] != traced[n]))
    else:
        sys.exit('unknown metric ' + metric)


if __name__ == '__main__':
    main()
