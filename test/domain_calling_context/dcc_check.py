#!/usr/bin/env python3
# Numbers about the calling context of the records of a trace, from the
# output of dcc_paths.py.
#
#   usage: python3 dcc_check.py <dcc_paths output> <what> [arguments]
#
# A path is given as the program's own functions, joined by '>': without the
# start of its thread, the frames of the OpenMP runtime, and a CUDA runtime
# function at its end (a program linked with the static CUDA runtime has it
# as its innermost frame).
import re
import sys
from collections import defaultdict

STARTUP = ("_start", "__libc_start_main", "__libc_start_main_impl",
           "__libc_start_call_main", "start_thread", "clone3", "__clone3", "clone")

def own(path):
    f = [x for x in path.split(">")
         if x not in STARTUP and not x.startswith("__kmp") and "libomp" not in x]
    while f and re.match(r"cuda[A-Z]", f[-1]):
        f.pop()
    return ">".join(f)

def main(argv):
    recs = []; nodes = (0, 0, 0, 0)
    for line in open(argv[0]):
        p = line.split()
        if p[0] == "NODES":
            nodes = tuple(int(x) for x in p[1:5]); continue
        recs.append(dict(prov=p[0], ev=p[1], tid=int(p[2]), pid=int(p[3]),
                         cc=int(p[4]), path=p[5]))
    what = argv[1]; args = argv[2:]
    def of(prov):
        return [r for r in recs if prov in ("all", r["prov"])]
    if what == "records": print(len(of(args[0])))          # records <provider|all>
    elif what == "with": print(sum(r["cc"] >= 16 for r in of(args[0])))
    elif what == "zero": print(sum(r["cc"] == 0 for r in of(args[0])))
    elif what == "bad":   # a node without its path, a full tree
        print(sum(r["path"] in ("?", "?early", "FULL") for r in recs))
    elif what == "count":  # count <event> <path>: records of the event with the path
        print(sum(r["ev"] == args[0] and r["cc"] >= 16 and own(r["path"]) == args[1]
                  for r in recs))
    elif what == "count_prefix":  # ... whose path begins with <path>
        print(sum(r["ev"] == args[0] and r["cc"] >= 16 and
                  own(r["path"]).startswith(args[1]) for r in recs))
    elif what == "with_event":  # with_event <event>: its records with a node
        print(sum(r["ev"] == args[0] and r["cc"] >= 16 for r in recs))
    elif what == "with_not_event":  # records with a node whose event does not start with <prefix>
        print(sum(r["cc"] >= 16 and not r["ev"].startswith(args[1])
                  for r in of(args[0])))
    elif what == "not_from":  # records with a node whose path does not begin with <function>
        print(sum(r["cc"] >= 16 and own(r["path"]).split(">")[0] != args[1]
                  for r in of(args[0])))
    elif what == "end_other":
        # <X>_end records whose node is not that of the <X>_begin record
        # before them on the same thread
        open_ = defaultdict(dict); bad = 0
        for r in of(args[0]):
            if r["ev"].endswith("_begin"):
                open_[r["tid"]][r["ev"][:-6]] = r["cc"]
            elif r["ev"].endswith("_end"):
                if open_[r["tid"]].pop(r["ev"][:-4], None) != r["cc"]: bad += 1
        print(bad)
    elif what == "node_conflicts": print(nodes[2])
    elif what == "node_writes": print(nodes[3])
    else:
        print("?"); return 2
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
