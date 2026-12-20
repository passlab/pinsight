#!/usr/bin/env python3
# What calling_context_test.sh asks about a run of cc_paths.
#   cc_check.py <program output> <babeltrace text of the trace> <metric>
# The program output has one line per place the program asked for its
# calling context: "R <thread> <id> <depth> <ip> ...", the id the library
# gave and the stack as a walk of all of it saw it, outermost frame first.
# The trace has the cct_node records (id, parent, ip). The path of an id is
# the chain of nodes up to parent 0.
#   records     R lines
#   none        of them with id 0 (no calling context)
#   full        with id 1 (the thread's tree was full)
#   right       with a node id whose path is the line's stack
#   wrong       with a node id whose path is another stack
#   unknown     with a node id that has no cct_node record, or an ancestor
#               without one
#   cut         of the right ones: the stack was deeper than the library
#               keeps, the path is its outermost 512 frames and a marker
#   nodes       ids with a cct_node record
#   conflicts   ids with two cct_node records that differ
#   repeats     the largest number of cct_node records of one id
#   threads     threads with at least one line
#   depth       the largest depth of a line
import re, sys

KEEP = 512   # PINSIGHT_CCT_MAX_FRAMES

def main():
    out, text, metric = sys.argv[1:4]
    nodes, count, conflicts = {}, {}, set()
    pat = re.compile(r"pinsight_cct_lttng_ust:cct_node: .*\bid = (\d+), parent = (\d+), ip = (0x[0-9A-Fa-f]+)")
    for line in open(text, errors="replace"):
        m = pat.search(line)
        if not m: continue
        i, p, ip = int(m.group(1)), int(m.group(2)), int(m.group(3), 16)
        if i in nodes and nodes[i] != (p, ip): conflicts.add(i)
        nodes[i] = (p, ip); count[i] = count.get(i, 0) + 1
    c = dict(records=0, none=0, full=0, right=0, wrong=0, unknown=0, cut=0, depth=0)
    threads = set()
    for line in open(out):
        if not line.startswith("R "): continue
        f = line.split()
        tid, i, depth = int(f[1]), int(f[2]), int(f[3])
        truth = [int(x, 16) for x in f[4:]]
        c["records"] += 1; threads.add(tid); c["depth"] = max(c["depth"], depth)
        if i == 0: c["none"] += 1; continue
        if i == 1: c["full"] += 1; continue
        path, n, ok = [], i, True
        while n != 0:
            if n not in nodes or len(path) > 4 * KEEP: ok = False; break
            path.append(nodes[n][1]); n = nodes[n][0]
        if not ok: c["unknown"] += 1; continue
        path.reverse()
        cut = bool(path) and path[-1] == 0
        if cut: path.pop()
        good = (path == truth[:KEEP] and depth > KEEP and len(path) == KEEP) if cut else (path == truth and depth == len(truth))
        c["right" if good else "wrong"] += 1
        if good and cut: c["cut"] += 1
    c.update(nodes=len(nodes), conflicts=len(conflicts), repeats=max(count.values(), default=0), threads=len(threads))
    print(c[metric])

main()
