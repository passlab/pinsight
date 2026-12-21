#!/usr/bin/env python3
# The records of a trace that carry a calling context, with its path.
#
#   usage: python3 dcc_paths.py [--after-burst N] <trace_dir>
#
# One line per record that has the field calling_context, of any domain:
#   <provider> <event> <tid> <pid> <calling_context> <path>
# <path> is the functions of the node's path, outermost first, joined by '>';
# '-' for a record without calling context (0), 'FULL' for id 1, '?' if a
# node of the path has no cct_node record, '?early' if the record comes
# before its node's cct_node record.
# The last line is:
#   NODES <cct_node records> <nodes> <ids with two records that differ>
#         <the most records one thread wrote of one node>
# With --after-burst N the trace is read from its N-th manifest burst on.
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "analysis"))
from pinsight_reader import events, LibraryTable, CallTree

def main(argv):
    after = None
    if argv and argv[0] == "--after-burst":
        after = int(argv[1]); argv = argv[2:]
    libs = LibraryTable(); tree = CallTree(); recs = []
    bursts = -1
    for ev in events(argv, parallel=1):
        if ev.provider == "pinsight_manifest" and ev.name == "manifest_process":
            bursts += 1
        libs.add(ev)
        if after is not None and bursts < after:
            continue
        tree.add(ev)
        cc = ev.i("calling_context")
        if cc is None or ev.provider == "pinsight_cct":
            continue
        early = cc >= CallTree.FIRST_ID and tree.path(cc) is None
        recs.append((ev.provider, ev.name, ev.i("tid"), ev.i("pid"), cc, early))
    tree.resolve(libs)
    for prov, name, tid, pid, cc, early in recs:
        if cc == 0: path = "-"
        elif cc == 1: path = "FULL"
        elif early: path = "?early"
        else:
            f = tree.functions(cc)
            # a C++ name without its parameter list: no space in a path
            path = "?" if f is None else ">".join(x.split("(")[0] for x in f)
        print(prov, name, tid, pid, cc, path)
    print("NODES", tree.records, len(tree.node), len(tree.conflicts),
          max(tree.writes.values(), default=0))
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
