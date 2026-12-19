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
"""
import re
import sys

TIME = re.compile(r'^\[(\d+):(\d+):(\d+)\.(\d+)\]')
EVENT = re.compile(r' (\w+):(\w+): ')
MAN = re.compile(r'code_id = (\w+), qualname = "([^"]*)"')
IDS = re.compile(r'code_ids = \[(.*)\] \}')
ID = re.compile(r'\] = (\w+)')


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
    else:
        sys.exit('unknown metric ' + metric)


if __name__ == '__main__':
    main()
