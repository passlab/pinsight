#!/usr/bin/env python3
# The OpenMP records of a trace with the path of their calling context.
#
#   usage: python3 occ_paths.py <trace_dir>
#
# One line per OpenMP record:
#   <event> <tid> <pid> <omp_thread_num> <parallel_codeptr>
#           <parallel_record_id> <calling_context> <path>
# <path> is the functions of the node's path, outermost first, joined by '>';
# '-' for a record without calling context (0), 'FULL' for id 1, 'nofield'
# for a record without the field, '?' if a node of the path has no cct_node
# record. A node record must come before the first record that uses the
# node: a record that is read before its node is marked '?early'.
# The last line is: NODES <cct_node records> <nodes>
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "analysis"))
from pinsight_reader import events, LibraryTable, CallTree

def main(argv):
    libs = LibraryTable(); tree = CallTree(); recs = []
    for ev in events(argv, parallel=1):
        libs.add(ev)
        tree.add(ev)
        if ev.provider == "ompt":
            cc = ev.i("calling_context", -1)
            early = cc >= CallTree.FIRST_ID and tree.path(cc) is None
            recs.append((ev.name, ev.i("tid"), ev.i("pid"),
                         ev.i("omp_thread_num"), ev.s("parallel_codeptr"),
                         ev.i("parallel_record_id"), cc, early))
    tree.resolve(libs)
    for name, tid, pid, num, codeptr, rid, cc, early in recs:
        if cc < 0: path = "nofield"
        elif cc == 0: path = "-"
        elif cc == 1: path = "FULL"
        elif early: path = "?early"
        else:
            f = tree.functions(cc)
            path = "?" if f is None else ">".join(f)
        print(name, tid, pid, num, codeptr, rid, cc, path)
    print("NODES", tree.records, len(tree.node))
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
