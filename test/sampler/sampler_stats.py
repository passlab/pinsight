#!/usr/bin/env python3
"""sampler_stats.py TRACE.txt METRIC [ARG...]: numbers from the text of a
trace (babeltrace) for sampler_test.sh.

A sample holds the addresses of the code objects of a stack (code_ids); the
name of an address is in the last code_manifest record written before the
sample.

  samples                  stack_sample records
  unnamed [SECONDS]        samples that hold an address with no code_manifest
                           before them, of the samples after the trace's
                           first code_manifest (the samples of the one tick
                           in which a session begins can come before their
                           names); with SECONDS, of the samples later than
                           SECONDS after the first periodic burst
  before_names             samples before the trace's first code_manifest
  unnamed_ids              different addresses in samples that have no
                           code_manifest anywhere in the trace
  manifests QUALNAME       code_manifest records of a function
  names ADDRESS            the names written for an address, in order, each
                           once per run of equal names, joined by ','
  mismatch ADDRESS CALLER1 NAME1 CALLER2 NAME2
                           samples that hold ADDRESS and whose name for it is
                           not NAME1 if CALLER1 is on the stack, NAME2 if
                           CALLER2 is; prints 'bad n1 n2' (n1, n2: the
                           samples of each kind)
  bursts REASON            manifest_process records with that reason
  timing INTERVAL_US       of the thread with the most samples: prints
                           'n expected median_us', n its samples, expected
                           the number of intervals between its first and its
                           last sample plus one, median_us the median time
                           between two of its samples
  window                   prints 'before span after' in ms: from the trace's
                           first record to the first sample, from the first
                           sample to the last, from the last sample to the
                           trace's last record ('no samples' if none)
  utility                  threads of PInsight itself (thread_info records
                           with role "utility", different tids)
  threads WORK_A LEAF_A WORK_B LEAF_B
                           two threads, one runs WORK_A and LEAF_A, the other
                           WORK_B and LEAF_B, and both have function records:
                           prints 'bad n_a n_b'. A sample with a thread's tid
                           is bad if its python_thread_id is not that of the
                           thread's function records, if it holds a function
                           of the other thread, or if it holds WORK_x and its
                           innermost function is not WORK_x or LEAF_x. n_a and
                           n_b: the samples that hold WORK_A, WORK_B
  trunc INNER OUTER        prints 'n truncated min max good': the samples, how
                           many have truncated = 1, the shortest and longest
                           stack, and the samples whose innermost function is
                           INNER with all others OUTER
  nesting                  a run with function records: the functions that
                           are open on a thread at a sample (by its begin and
                           end records before the sample) against the
                           recorded functions in the sample's stack. Prints
                           'n bad entering': the samples of threads with
                           function records, those that differ, and of those
                           the ones that hold one function more, the one
                           whose function_begin is the thread's next record
                           (the interpreter lets another thread run at a
                           function's entry, when the frame is on the stack
                           and the begin is not yet reported)
"""
import re
import sys

TIME = re.compile(r'^\[(\d+):(\d+):(\d+)\.(\d+)\]')
EVENT = re.compile(r' (\w+):(\w+): ')
MAN = re.compile(r'code_id = (\w+), qualname = "([^"]*)"')
IDS = re.compile(r'code_ids = \[(.*)\] \}')
ID = re.compile(r'\] = (\w+)')
SAMPLE = re.compile(r'tid = (\d+), python_thread_id = (\d+), tstate = \w+, '
                    r'truncated = (\d+), _code_ids_length = (\d+)')
FUNC = re.compile(r'tid = (\d+), qualname = "([^"]*)".* code_id = (\w+), '
                  r'python_thread_id = (\d+)')
ROLE = re.compile(r'tid = (\d+), .*role = "utility"')


def seconds(line):
    m = TIME.match(line)
    return int(m[1]) * 3600 + int(m[2]) * 60 + int(m[3]) + int(m[4]) / 1e9


def records(path):
    """(time, event, line) in the order of the trace"""
    for line in open(path, errors='replace'):
        m = EVENT.search(line)
        if m:
            yield seconds(line), m[2], line


def sample_ids(line):
    # babeltrace prints the addresses of a sample in decimal
    return [int(x, 0) for x in ID.findall(IDS.search(line)[1])]


def main():
    path, metric, args = sys.argv[1], sys.argv[2], sys.argv[3:]
    if metric == 'samples':
        print(sum(1 for _, e, _ in records(path) if e == 'stack_sample'))
    elif metric == 'unnamed':
        after = float(args[0]) if args else None
        start = None
        names, bad = {}, 0
        for t, e, line in records(path):
            if e == 'code_manifest':
                m = MAN.search(line)
                names[int(m[1], 16)] = m[2]
                if after is None and start is None:
                    start = t
            elif e == 'manifest_process' and after is not None and start is None \
                    and 'reason = "periodic"' in line:
                start = t + after
            elif e == 'stack_sample' and start is not None and t >= start:
                bad += any(i not in names for i in sample_ids(line))
        print(bad if start is not None else
              'no periodic burst' if after is not None else 'no code_manifest')
    elif metric == 'before_names':
        n = 0
        for _, e, _ in records(path):
            if e == 'code_manifest':
                break
            n += e == 'stack_sample'
        print(n)
    elif metric == 'unnamed_ids':
        names, seen = set(), set()
        for _, e, line in records(path):
            if e == 'code_manifest':
                names.add(int(MAN.search(line)[1], 16))
            elif e == 'stack_sample':
                seen.update(sample_ids(line))
        print(len(seen - names))
    elif metric == 'manifests':
        print(sum(1 for _, e, line in records(path)
                  if e == 'code_manifest' and MAN.search(line)[2] == args[0]))
    elif metric == 'names':
        address, out = int(args[0], 16), []
        for _, e, line in records(path):
            if e == 'code_manifest':
                m = MAN.search(line)
                if int(m[1], 16) == address and (not out or out[-1] != m[2]):
                    out.append(m[2])
        print(','.join(out))
    elif metric == 'mismatch':
        address = int(args[0], 16)
        want = {args[1]: args[2], args[3]: args[4]}
        names, bad, n = {}, 0, {args[1]: 0, args[3]: 0}
        for _, e, line in records(path):
            if e == 'code_manifest':
                m = MAN.search(line)
                names[int(m[1], 16)] = m[2]
            elif e == 'stack_sample':
                ids = sample_ids(line)
                if address not in ids:
                    continue
                on_stack = {names.get(i) for i in ids}
                for caller, name in want.items():
                    if caller in on_stack:
                        n[caller] += 1
                        bad += names.get(address) != name
        print(bad, n[args[1]], n[args[3]])
    elif metric == 'bursts':
        print(sum(1 for _, e, line in records(path)
                  if e == 'manifest_process' and 'reason = "%s"' % args[0] in line))
    elif metric == 'timing':
        times = {}
        for t, e, line in records(path):
            if e == 'stack_sample':
                times.setdefault(SAMPLE.search(line)[1], []).append(t)
        if not times:
            print('0 0 0')
            return
        ts = max(times.values(), key=len)
        gaps = sorted(b - a for a, b in zip(ts, ts[1:]))
        interval = int(args[0]) / 1e6
        print(len(ts), round((ts[-1] - ts[0]) / interval) + 1,
              round(gaps[len(gaps) // 2] * 1e6) if gaps else 0)
    elif metric == 'window':
        first = last = s0 = s1 = None
        for t, e, _ in records(path):
            first = t if first is None else first
            last = t
            if e == 'stack_sample':
                s0 = t if s0 is None else s0
                s1 = t
        if s0 is None:
            print('no samples')
        else:
            print(round((s0 - first) * 1e3), round((s1 - s0) * 1e3),
                  round((last - s1) * 1e3))
    elif metric == 'utility':
        tids = set()
        for _, e, line in records(path):
            if e == 'thread_info':
                m = ROLE.search(line)
                if m:
                    tids.add(m[1])
        print(len(tids))
    elif metric == 'threads':
        work = {args[0]: 0, args[2]: 1}
        own = [{args[0], args[1]}, {args[2], args[3]}]
        ident = {}   # tid -> (which thread, python_thread_id)
        for _, e, line in records(path):
            if e == 'function_begin':
                m = FUNC.search(line)
                if m[2] in work:
                    ident[m[1]] = (work[m[2]], m[4])
        if len(ident) != 2:
            print('function records of %d threads' % len(ident))
            return
        names, bad, n = {}, 0, [0, 0]
        for _, e, line in records(path):
            if e == 'code_manifest':
                m = MAN.search(line)
                names[int(m[1], 16)] = m[2]
            elif e == 'stack_sample':
                m = SAMPLE.search(line)
                if m[1] not in ident:
                    continue
                k, ptid = ident[m[1]]
                stack = [names.get(i) for i in sample_ids(line)]
                if m[2] != ptid or own[1 - k] & set(stack):
                    bad += 1
                elif args[2 * k] in stack:
                    n[k] += 1
                    bad += stack[0] not in own[k]
        print(bad, n[0], n[1])
    elif metric == 'trunc':
        names, n, trunc, lens, good = {}, 0, 0, [], 0
        for _, e, line in records(path):
            if e == 'code_manifest':
                m = MAN.search(line)
                names[int(m[1], 16)] = m[2]
            elif e == 'stack_sample':
                m = SAMPLE.search(line)
                stack = [names.get(i) for i in sample_ids(line)]
                n += 1
                trunc += m[3] == '1'
                lens.append(len(stack))
                good += stack[0] == args[0] and \
                    all(x == args[1] for x in stack[1:])
        print(n, trunc, min(lens, default=0), max(lens, default=0), good)
    elif metric == 'nesting':
        recs = list(records(path))
        recorded, of_thread = set(), {}   # tid -> [(index, event, code)]
        for k, (_, e, line) in enumerate(recs):
            if e in ('function_begin', 'function_end'):
                m = FUNC.search(line)
                code = int(m[3], 16)
                recorded.add(code)
                of_thread.setdefault(m[1], []).append((k, e, code))
        open_, at = {}, {}   # tid -> stack; tid -> its records so far
        n = bad = entering = 0
        for k, (_, e, line) in enumerate(recs):
            if e in ('function_begin', 'function_end'):
                m = FUNC.search(line)
                stack = open_.setdefault(m[1], [])
                at[m[1]] = at.get(m[1], 0) + 1
                code = int(m[3], 16)
                if e == 'function_begin':
                    stack.append(code)
                elif code in stack:
                    while stack.pop() != code:
                        pass
            elif e == 'stack_sample':
                tid = SAMPLE.search(line)[1]
                if tid not in open_:
                    continue
                n += 1
                seen = [i for i in reversed(sample_ids(line)) if i in recorded]
                if seen != open_[tid]:
                    bad += 1
                    later = of_thread[tid][at[tid]:at[tid] + 1]
                    entering += bool(later) and later[0][1] == 'function_begin' \
                        and seen == open_[tid] + [later[0][2]]
        print(n, bad, entering)
    else:
        sys.exit('unknown metric ' + metric)


if __name__ == '__main__':
    main()
