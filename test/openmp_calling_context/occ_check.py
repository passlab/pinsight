#!/usr/bin/env python3
# Numbers about the calling context of the OpenMP records of a trace, from
# the output of occ_paths.py.
#
#   usage: python3 occ_check.py <occ_paths output> <what> [argument]
#
# A path is given from the program's own first function on ("main>...", or
# from the first function after the start of a worker thread).
import sys
from collections import defaultdict

REGION = ("parallel_end", "implicit_task_begin", "implicit_task_end",
          "parallel_join_sync_begin", "parallel_join_sync_end",
          "parallel_join_sync_wait_begin", "parallel_join_sync_wait_end")
BARRIER = ("barrier_implicit_sync_begin", "barrier_implicit_sync_wait_begin",
           "barrier_implicit_sync_wait_end", "barrier_implicit_sync_end")
STARTUP = ("_start", "__libc_start_main", "__libc_start_main_impl",
           "__libc_start_call_main", "start_thread", "clone3", "__clone3", "clone")

def own(path):
    """The path's functions that are the program's: not the start of the
    thread and not the OpenMP runtime's."""
    return [f for f in path.split(">")
            if f not in STARTUP and not f.startswith("__kmp") and "libomp" not in f]

def main(argv):
    recs = []; nodes = (0, 0)
    for line in open(argv[0]):
        p = line.split()
        if p[0] == "NODES":
            nodes = (int(p[1]), int(p[2])); continue
        recs.append(dict(ev=p[0], tid=int(p[1]), pid=int(p[2]), num=int(p[3]),
                         codeptr=p[4], rid=int(p[5]), cc=int(p[6]), path=p[7]))
    what = argv[1]; arg = argv[2] if len(argv) > 2 else None
    has = [r for r in recs if r["cc"] >= 16]
    if what == "records": print(len(recs))
    elif what == "with": print(len(has))           # records with a node
    elif what == "zero": print(sum(r["cc"] == 0 for r in recs))
    elif what == "bad":    # a node without its path, the field missing, a full tree
        print(sum(r["path"] in ("?", "?early", "FULL", "nofield") for r in recs))
    elif what == "node_records": print(nodes[0])
    elif what == "nodes": print(nodes[1])
    elif what == "begin":  # parallel_begin records whose path is `arg`
        print(sum(r["ev"] == "parallel_begin" and r["cc"] >= 16 and
                  ">".join(own(r["path"])) == arg for r in recs))
    elif what == "begin_with":  # parallel_begin records with a node
        print(sum(r["ev"] == "parallel_begin" for r in has))
    elif what == "begin_with_at":  # ... of the region at address `arg`
        print(sum(r["ev"] == "parallel_begin" and r["codeptr"].lower() == arg.lower()
                  for r in has))
    elif what == "with_not_at":  # records with a node that are not in region `arg`
        print(sum(r["codeptr"].lower() != arg.lower() for r in has))
    elif what == "top_region":  # the address with the most parallel_begin records
        n = defaultdict(int)
        for r in recs:
            if r["ev"] == "parallel_begin": n[r["codeptr"]] += 1
        print(max(n, key=n.get))
    elif what == "region_other":
        # records of a region's end, its implicit tasks and its join barrier
        # whose node is not that of the region's parallel_begin
        begin = {(r["codeptr"], r["rid"]): r["cc"] for r in recs
                 if r["ev"] == "parallel_begin"}
        print(sum(r["ev"] in REGION and r["codeptr"] != "0x0" and
                  r["cc"] != begin.get((r["codeptr"], r["rid"])) for r in recs))
    elif what == "region_records":  # how many such records there are
        print(sum(r["ev"] in REGION and r["codeptr"] != "0x0" for r in recs))
    elif what == "thread_nonzero":
        # records of a thread and of its initial region with a node
        print(sum(r["cc"] != 0 and (r["ev"] in ("thread_begin", "thread_end") or
                                    r["codeptr"] == "0x0") for r in recs))
    elif what in ("work", "work_master", "work_worker"):
        # work_begin records whose path ends with `arg` (functions joined by
        # '>'), of every thread, of the thread that began the program, of
        # the others
        n = 0
        for r in recs:
            if r["ev"] != "work_begin" or r["cc"] < 16: continue
            master = r["tid"] == r["pid"]
            if what == "work_master" and not master: continue
            if what == "work_worker" and master: continue
            if (">" + ">".join(own(r["path"]))).endswith(">" + arg): n += 1
        print(n)
    elif what == "worker_from_main":
        # work_begin records of worker threads whose path has main: a worker's
        # path starts at the start of its thread
        print(sum(r["ev"] == "work_begin" and r["tid"] != r["pid"] and
                  "main" in r["path"].split(">") for r in has))
    elif what == "master_not_from_main":
        print(sum(r["ev"] in ("work_begin", "parallel_begin") and r["tid"] == r["pid"]
                  and own(r["path"])[:1] != ["main"] for r in has))
    elif what == "end_other":
        # work_end and masked_end records whose node is not that of the
        # construct's begin record on the same thread
        open_ = defaultdict(list); bad = 0
        for r in recs:
            if r["ev"] in ("work_begin", "masked_begin"): open_[r["tid"]].append(r["cc"])
            elif r["ev"] in ("work_end", "masked_end"):
                if not open_[r["tid"]] or open_[r["tid"]].pop() != r["cc"]: bad += 1
        print(bad)
    elif what == "barrier_other":
        # records of a barrier whose node is not that of the barrier's first
        # record on the thread, or that have none
        first = {}; bad = 0
        for r in recs:
            if r["ev"] not in BARRIER: continue
            if r["ev"] == BARRIER[0]: first[r["tid"]] = r["cc"]
            if r["cc"] < 16 or first.get(r["tid"]) != r["cc"]: bad += 1
        print(bad)
    elif what == "barrier_records":
        print(sum(r["ev"] in BARRIER for r in recs))
    elif what == "recur":
        # parallel_begin records by the number of frames of `arg` in their
        # path: "1:n 2:n ..."
        n = defaultdict(int)
        for r in has:
            if r["ev"] == "parallel_begin":
                n[r["path"].split(">").count(arg)] += 1
        print(" ".join(f"{k}:{n[k]}" for k in sorted(n)))
    else:
        print("?"); return 2
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
