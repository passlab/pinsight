#!/usr/bin/env python3
# The call tree of a trace of cct_demo, built from the trace alone.
#
#   usage: python3 show_tree.py <trace_dir> [--folded FILE] [--svg FILE]
#
# What it reads:
#   cct_node          (id, parent, ip): a node of a thread's tree of call
#                     paths. ip is a return address: where its function goes
#                     on when the next frame returns. parent 0: no caller.
#   manifest_library  the loaded objects with their addresses, in every
#                     manifest burst: which file an ip is in, and where
#   cct_demo work     (what, ns, calling_context): the program's record; the
#                     calling context is the id of a node
# Names and lines come from the files the library list names, with addr2line
# (and nm for a library without debugging information).
import bisect
import os
import subprocess
import sys
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "..", "analysis"))
from pinsight_reader import events, LibraryTable, file_build_id

# The functions between the system's start of a thread and the program's own
# first function: shown in the tree, left out of the one-line paths.
STARTUP = ("_start", "__libc_start_main", "__libc_start_main_impl",
           "__libc_start_call_main", "start_thread", "clone3", "__clone3", "clone")

# ---------------- names --------------------------------------------------
class Names:
    """(function, file:line) of addresses in files, asked in one addr2line
    run per file. An address is a return address, so the line asked for is
    that of the byte before it: the call."""
    def __init__(self):
        self.want = defaultdict(set)    # path -> offsets
        self.got = {}                   # (path, offset) -> (function, where, inlined)
        self.dyn = {}                   # path -> (sorted addresses, names)

    def ask(self, path, offset):
        self.want[path].add(offset)

    def _nm(self, path, offset):
        if path not in self.dyn:
            syms = []
            try:
                out = subprocess.run(["nm", "-D", "--defined-only", path],
                                     capture_output=True, text=True).stdout
            except OSError:
                out = ""
            for line in out.splitlines():
                p = line.split()
                if len(p) == 3 and p[1] in "TtWw":
                    syms.append((int(p[0], 16), p[2].split("@")[0]))
            syms.sort()
            self.dyn[path] = ([a for a, _ in syms], [n for _, n in syms])
        addrs, names = self.dyn[path]
        k = bisect.bisect_right(addrs, offset) - 1
        return names[k] if k >= 0 else None

    def run(self):
        for path, offs in self.want.items():
            offs = sorted(offs)
            out = []
            if os.path.isfile(path):
                try:
                    out = subprocess.run(
                        ["addr2line", "-a", "-f", "-C", "-i", "-e", path] +
                        [hex(o - 1) for o in offs],
                        capture_output=True, text=True).stdout.splitlines()
                except OSError:
                    out = []
            blocks = []     # per address: list of (function, where)
            for line in out:
                if line.startswith("0x"):
                    blocks.append([])
                elif blocks:
                    if blocks[-1] and len(blocks[-1][-1]) == 1:
                        blocks[-1][-1].append(line)
                    else:
                        blocks[-1].append([line])
            for k, o in enumerate(offs):
                pairs = blocks[k] if k < len(blocks) else []
                fn, where, inl = "??", "", []
                if pairs:
                    fn, where = pairs[-1][0], pairs[-1][1] if len(pairs[-1]) > 1 else ""
                    inl = [p[0] for p in pairs[:-1]]
                if fn == "??":
                    fn = self._nm(path, o - 1) or f"{os.path.basename(path)}+{o:#x}"
                where = where.split(" (discriminator")[0]
                if where.startswith("??"):
                    where = os.path.basename(path)
                else:
                    f, _, l = where.rpartition(":")
                    where = f"{os.path.basename(f)}:{l}"
                self.got[(path, o)] = (fn, where, inl)

    def of(self, path, offset):
        return self.got.get((path, offset), ("??", "", []))

# ---------------- the trace ----------------------------------------------
def main(argv):
    folded = svg = None; dirs = []
    i = 0
    while i < len(argv):
        if argv[i] == "--folded": folded = argv[i + 1]; i += 2
        elif argv[i] == "--svg": svg = argv[i + 1]; i += 2
        else: dirs.append(argv[i]); i += 1
    if not dirs:
        print("usage: show_tree.py <trace_dir> [--folded FILE] [--svg FILE]", file=sys.stderr)
        return 2

    libs = LibraryTable()
    node = {}            # id -> (parent, ip, tid, t_ns, host, pid)
    node_records = 0
    work = []            # (t_ns, tid, what, ns, node id)
    for ev in events(dirs, parallel=1):
        libs.add(ev)
        if ev.provider == "pinsight_cct" and ev.name == "cct_node":
            node_records += 1
            node.setdefault(ev.i("id"), (ev.i("parent"), ev.i("ip"), ev.i("vtid"),
                                         ev.t_ns, ev.host, ev.i("pid")))
        elif ev.provider == "cct_demo" and ev.name == "work":
            work.append((ev.t_ns, ev.i("vtid"), ev.s("what"), ev.i("ns"),
                         ev.i("calling_context")))
    if not work:
        print("no record of cct_demo in this trace"); return 1

    # where each node's ip is
    names = Names()
    place = {}           # id -> (path, offset) or None
    for nid, (parent, ip, tid, t_ns, host, pid) in node.items():
        hit = libs.find(host, pid, ip, t_ns)
        if hit:
            place[nid] = (hit[0]["path"], hit[1])
            names.ask(*place[nid])
        else:
            place[nid] = None
    names.run()

    def label(nid):
        if place[nid] is None:
            return (f"{node[nid][1]:#x}", "", [])
        return names.of(*place[nid])

    def path_of(nid):    # node ids, outermost first; None if a node is missing
        p = []
        while nid >= 16:
            if nid not in node: return None
            p.append(nid); nid = node[nid][0]
        return p[::-1]

    # ---- 1. what the trace has ----
    tids = sorted({w[1] for w in work})
    per_thread = defaultdict(int)
    for nid in node: per_thread[node[nid][2]] += 1
    depth = [len(path_of(w[4]) or []) for w in work]
    print("1. What the trace has")
    print(f"   work records      {len(work):6d}   each carries one node number (4 bytes)")
    print(f"   cct_node records  {node_records:6d}   for {len(node)} nodes, "
          f"{', '.join(str(per_thread[t]) for t in tids)} in the trees of the {len(tids)} threads")
    print(f"   depth of a record's path: {min(depth)} to {max(depth)} frames, "
          f"{sum(depth) / len(depth):.1f} on average")
    full = sum(depth) * 8
    tree = len(work) * 4 + node_records * 20
    print(f"   bytes for calling context: {tree:,} (4 per record + 20 per cct_node record); "
          f"the full stack in every record would be {full:,}")

    # ---- 2. one record, followed ----
    pick = max(work, key=lambda w: len(path_of(w[4]) or []))
    print()
    print("2. One record followed to its path (the deepest one)")
    print(f"   work: what = \"{pick[2]}\", ns = {pick[3]}, calling_context = {pick[4]}")
    for nid in reversed(path_of(pick[4])):
        parent, ip = node[nid][0], node[nid][1]
        fn, where, inl = label(nid)
        pl = place[nid]
        at = f"{os.path.basename(pl[0])} + {pl[1]:#x}" if pl else "?"
        extra = f"  (with {', '.join(inl)} inlined)" if inl else ""
        print(f"   cct_node id = {nid:<4d} parent = {parent:<4d} ip = {ip:#x}  ->  {at:<22s} {fn}  {where}{extra}")

    # ---- 3. the tree, by function ----
    # Trees of threads are merged: a path is the chain of its functions.
    class T:
        def __init__(self): self.kids = {}; self.n = 0; self.ns = 0; self.tn = 0; self.tns = 0; self.lines = set()
    root = T()
    by_ctx = defaultdict(lambda: [0, 0])
    unknown = 0
    for t_ns, tid, what, ns, nid in work:
        p = path_of(nid)
        if p is None or not p:
            unknown += 1; continue
        cur = root; chain = []
        for k, x in enumerate(p):
            fn, where, _ = label(x)
            cur = cur.kids.setdefault(fn, T())
            cur.tn += 1; cur.tns += ns
            cur.lines.add(where.rpartition(":")[2] if ":" in where else where)
            chain.append(fn)
        cur.n += 1; cur.ns += ns
        by_ctx[(what, tuple(chain))][0] += 1
        by_ctx[(what, tuple(chain))][1] += ns
    total = sum(w[3] for w in work)
    print()
    print("3. The call tree of the records (the trees of the threads merged by function)")
    print(f"   {'records':>7} {'time ms':>8} {'share':>6}   function, and the lines it was at")
    def show(t, name, indent):
        own = f"{t.n:7d}" if t.n else "       "
        print(f"   {own} {t.tns / 1e6:8.1f} {100 * t.tns / total:5.1f}%   {indent}{name}"
              f"  :{','.join(sorted(t.lines, key=lambda s: (len(s), s)))}")
        for k, c in sorted(t.kids.items(), key=lambda kv: -kv[1].tns):
            show(c, k, indent + "  ")
    for k, c in sorted(root.kids.items(), key=lambda kv: -kv[1].tns):
        show(c, k, "")
    if unknown:
        print(f"   ({unknown} records without a path)")

    # ---- 4. one kind of record, by calling context ----
    def short(chain):    # from the program's own first function on
        return " > ".join(f for f in chain if f not in STARTUP)
    print()
    print("4. The same record, told apart by its calling context")
    for what in sorted({w[2] for w in work}):
        rows = [(v[1], v[0], c) for (w, c), v in by_ctx.items() if w == what]
        n = sum(r[1] for r in rows); ns = sum(r[0] for r in rows)
        print(f"   {what}: {n} records, {ns / 1e6:.1f} ms")
        for tns, cnt, chain in sorted(rows, reverse=True):
            print(f"      {cnt:6d} {tns / 1e6:8.1f} ms {100 * tns / ns:5.1f}%   {short(chain)}")

    if folded:
        with open(folded, "w") as f:
            for (what, chain), v in sorted(by_ctx.items()):
                f.write(";".join(chain) + f" {v[1] // 1000}\n")
        print(f"\n   folded stacks (microseconds): {folded}")
    if svg:
        write_svg(svg, root, total)
        print(f"   picture: {svg}")
    return 0

# ---------------- a picture: one row per depth, width = time --------------
def write_svg(path, root, total):
    W, RH, PAD, TOP = 1200, 24, 12, 52
    rows = []            # (depth, x, w, name, ms, records in it and below)
    def walk(t, name, d, x):
        rows.append((d, x, W * t.tns / total, name, t.tns / 1e6, t.tn))
        for k, c in sorted(t.kids.items(), key=lambda kv: -kv[1].tns):
            walk(c, k, d + 1, x); x += W * c.tns / total
    x = 0
    for k, c in sorted(root.kids.items(), key=lambda kv: -kv[1].tns):
        walk(c, k, 0, x); x += W * c.tns / total
    H = (max(r[0] for r in rows) + 1) * RH + TOP + PAD
    INK, INK2, OWN, SYS = "#191919", "#666666", "#d6e6fa", "#ececec"
    def esc(s): return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W + 2 * PAD}" height="{H}" '
           f'viewBox="0 0 {W + 2 * PAD} {H}" font-family="system-ui, sans-serif" font-size="12">',
           '<rect width="100%" height="100%" fill="#ffffff"/>',
           f'<text x="{PAD}" y="{PAD + 12}" fill="{INK}" font-size="14" font-weight="600">Time of the recorded '
           f'work by calling context</text>',
           f'<text x="{PAD}" y="{PAD + 30}" fill="{INK2}">caller above, callee below; width = time '
           f'({total / 1e6:.0f} ms in all); point at a box for its numbers</text>',
           f'<rect x="{W - 330}" y="{PAD + 20}" width="12" height="12" rx="2" fill="{OWN}"/>'
           f'<text x="{W - 313}" y="{PAD + 30}" fill="{INK2}">a function of the program</text>',
           f'<rect x="{W - 150}" y="{PAD + 20}" width="12" height="12" rx="2" fill="{SYS}"/>'
           f'<text x="{W - 133}" y="{PAD + 30}" fill="{INK2}">the start of a thread</text>']
    for d, x, w, name, ms, n in rows:
        if w < 1: continue
        y = TOP + d * RH
        out.append(f'<g><title>{esc(name)}: {ms:.1f} ms, {100 * ms * 1e6 / total:.1f} %, {n} records</title>'
                   f'<rect x="{PAD + x:.1f}" y="{y}" width="{max(w - 2, 1):.1f}" height="{RH - 2}" '
                   f'fill="{SYS if name in STARTUP else OWN}" rx="3"/>')
        for txt in (f"{name}  {ms:.0f} ms", name):
            if w > 6.6 * len(txt) + 10:
                out.append(f'<text x="{PAD + x + 5:.1f}" y="{y + 15}" fill="{INK}">{esc(txt)}</text>')
                break
        out.append('</g>')
    out.append('</svg>')
    with open(path, "w") as f:
        f.write("\n".join(out) + "\n")

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
