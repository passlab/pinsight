#!/usr/bin/env python3
# The loaded libraries of a PInsight trace, and what an address of a record
# belongs to.
#
#   usage: python3 library_table.py [--pid P] <trace_dir> [<trace_dir> ...]
#          python3 library_table.py [--pid P] [--at SECONDS] --resolve ADDR[,ADDR...] <trace_dir> ...
#
# Without --resolve: one line per loaded object of each process, with the
# bursts it was listed in (first and last, seconds from the trace's first
# record) and whether the file is here with the same build-id.
#
# With --resolve: for each address, the object it is in, its address in that
# object's file, and, if the file is here with the same build-id and
# addr2line is installed, the function and the source line. --at gives the
# time of the record the address is from (seconds from the trace's first
# record); without it the last burst that has the address is taken. The rule
# is in pinsight_reader.py ("loaded libraries").
#
# Every manifest burst lists the loaded objects (record manifest_library,
# doc/user/manifest.md), unless the run had `[Manifest] libraries = off`.
import os
import subprocess
import sys
from pinsight_reader import events, LibraryTable, file_build_id

def file_state(lib, cache):
    """here | other build | not here: is the object's file readable on this
    machine, and is it the file that ran?"""
    path = lib["path"]
    if path not in cache:
        cache[path] = file_build_id(path) if os.path.isfile(path) else None
    have = cache[path]
    if have is None:
        return "not here"
    if lib["build_id"] and have and lib["build_id"] != have:
        return "other build"
    return "here"

def addr2line(path, offset):
    try:
        out = subprocess.run(["addr2line", "-f", "-C", "-e", path, hex(offset)],
                             capture_output=True, text=True).stdout.split("\n")
    except OSError:
        return None
    return (out[0], out[1]) if len(out) >= 2 and out[0] else None

def main(argv):
    pid = None; at = None; resolve = []; dirs = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--pid": pid = int(argv[i + 1]); i += 2
        elif a == "--at": at = float(argv[i + 1]); i += 2
        elif a == "--resolve":
            resolve = [int(x, 0) for x in argv[i + 1].split(",")]; i += 2
        else: dirs.append(a); i += 1
    if not dirs:
        print(__doc__ or "usage: library_table.py <trace_dir> ...", file=sys.stderr)
        return 2
    table = LibraryTable()
    t0 = None
    for ev in events(dirs):
        if t0 is None: t0 = ev.t_ns
        table.add(ev)
    if not table.bursts:
        print("no manifest_library record in this trace")
        return 1
    cache = {}
    procs = [k for k in sorted(table.bursts) if pid is None or k[1] == pid]
    if resolve:
        for key in procs:
            t_ns = None if at is None else t0 + int(at * 1e9)
            for address in resolve:
                hit = table.find(key[0], key[1], address, t_ns)
                if hit is None:
                    print(f"pid {key[1]} {address:#x}: in no listed object")
                    continue
                lib, off = hit
                line = f"pid {key[1]} {address:#x}: {lib['path']} + {off:#x}"
                if file_state(lib, cache) == "here":
                    fn = addr2line(lib["path"], off)
                    if fn: line += f"  {fn[0]}  {fn[1]}"
                else:
                    line += f"  (file {file_state(lib, cache)})"
                print(line)
        return 0
    for key in procs:
        bursts = table.bursts[key]
        print(f"process {key[1]} on {key[0] or '?'}: {len(bursts)} bursts with a library list")
        seen = {}     # (path, base) -> [lib, first burst, last burst]
        for n, b in enumerate(bursts):
            for lib in b["libs"]:
                k = (lib["path"], lib["base"])
                if k not in seen: seen[k] = [lib, n, n]
                seen[k][2] = n
        print(f"  {'start':>14} {'end':>14} {'bursts':>9} {'from_s':>7} {'to_s':>7}  {'file':<11} path")
        for (path, base), (lib, first, last) in sorted(seen.items(), key=lambda x: x[1][0]["start"]):
            fs = (bursts[first]["t_ns"] - t0) / 1e9; ls = (bursts[last]["t_ns"] - t0) / 1e9
            print(f"  {lib['start']:#14x} {lib['end']:#14x} {first:>4}-{last:<4} {fs:7.2f} {ls:7.2f}  "
                  f"{file_state(lib, cache):<11} {path}")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
