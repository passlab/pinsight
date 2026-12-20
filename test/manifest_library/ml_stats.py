#!/usr/bin/env python3
# What manifest_library_test.sh asks about the library lists of a trace.
#   ml_stats.py <babeltrace text> <metric> [args]
#     bursts            bursts that have a library list
#     has NAME          one digit per burst of the first process: 1 if an
#                       object whose path contains NAME is listed
#     first             path of the first object of the first burst
#     first_build_id    its build-id
#     overlap           pairs of objects of one burst whose ranges overlap
#     empty             objects with end <= start or with an empty path
#     offset ADDR       "<file name> <address in the file, hex>" of ADDR by
#                       the last burst that has it
#     before ADDR NAME  1 if ADDR, asked for at the time of the last burst
#                       that does not list NAME before the first one that
#                       does, is found in NAME (the rule "the first burst
#                       after" for a library loaded between two bursts)
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "analysis"))
from pinsight_reader import events_from_text, LibraryTable

def main():
    text, metric, args = sys.argv[1], sys.argv[2], sys.argv[3:]
    table = LibraryTable()
    for ev in events_from_text(text):
        table.add(ev)
    if not table.bursts:
        print(0 if metric in ("bursts", "overlap", "empty") else "none"); return
    key = sorted(table.bursts)[0]
    bursts = table.bursts[key]
    has = lambda b, name: any(name in l["path"] for l in b["libs"])
    if metric == "bursts":
        print(sum(len(b) for b in table.bursts.values()))
    elif metric == "has":
        print("".join("1" if has(b, args[0]) else "0" for b in bursts))
    elif metric == "first":
        print(bursts[0]["libs"][0]["path"])
    elif metric == "first_build_id":
        print(bursts[0]["libs"][0]["build_id"])
    elif metric == "overlap":
        n = 0
        for b in bursts:
            libs = sorted(b["libs"], key=lambda l: l["start"])
            n += sum(1 for x, y in zip(libs, libs[1:]) if y["start"] < x["end"])
        print(n)
    elif metric == "empty":
        print(sum(1 for b in bursts for l in b["libs"] if l["end"] <= l["start"] or not l["path"]))
    elif metric == "offset":
        hit = table.find(key[0], key[1], int(args[0], 0))
        print("none" if hit is None else f"{os.path.basename(hit[0]['path'])} {hit[1]:x}")
    elif metric == "before":
        address, name = int(args[0], 0), args[1]
        first = next((n for n, b in enumerate(bursts) if has(b, name)), None)
        if not first:
            print("no burst before the library's first"); return
        hit = table.find(key[0], key[1], address, bursts[first - 1]["t_ns"])
        print(1 if hit is not None and name in hit[0]["path"] else 0)

main()
