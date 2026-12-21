#!/usr/bin/env python3
# Where the records of a PInsight trace come from: the calling context of the
# OpenMP, MPI and CUDA records, as paths of functions, with the number of
# calls and their time per path.
#
#   usage: python3 calling_context.py [options] <trace_dir> [<trace_dir> ...]
#
#   (no option)       the events that carry a calling context and, for each,
#                     the paths its records came from, with calls and time
#   --event E[,E...]  only these events: the name without _begin and _end
#                     (parallel, work, MPI_Sendrecv, cudaMemcpy, ...)
#   --tree            the call tree of the chosen event in place of the list
#                     of paths: every function with what is below it
#   --folded FILE     write the paths of the chosen event as folded stacks,
#                     one line per path: the functions joined by ';', then
#                     the weight (the input of the usual flame graph tools)
#   --by time|count   the weight of --tree and --folded: the time of the
#                     calls in microseconds (the default for an event with
#                     begin and end records) or the number of records
#   --node ID         the path of one node, frame by frame, with the file
#                     and the line: for a calling_context seen in a record
#   --pid P           only that process (needed with --node in a trace of
#                     several processes: node ids start again in each)
#   --thread TID      only the records of that thread
#   --top N           paths per event in the list (default 10; 0: all)
#   --raw             every frame of a path. Without it a path has the
#                     program's functions only: not the start of the program
#                     before main, not the start of a worker thread in the
#                     middle of a path that goes through an OpenMP region,
#                     not the frames of the OpenMP runtime, and in place of
#                     the frames of the Python interpreter the Python
#                     functions (see below)
#   --lines           the file and the line with every function
#   --json, --csv     the list of paths as one table
#
# --tree and --folded take one event; without --event it is the one with the
# most time.
#
# A record has a calling context if the run had `calling_context = on` for
# its region (doc/user/trace_config_format.md) and the session recorded the
# provider pinsight_cct_lttng_ust. What the field and the cct_node records
# are, and what the records of each domain carry: doc/user/trace_records.md,
# section 5. The names come from the files the trace's library list names
# (doc/user/manifest.md); run this where those files are. A file that is
# not there, or is another build than the one that ran, gives no names: its
# frames are written as file+address and a note says why.
#
# Python. A record of OpenMP, MPI or CUDA on a thread that runs Python has
# the interpreter's own functions in its native path. In their place a path
# has the Python functions that were open on the thread when the record was
# written, marked "py:", taken from the function records of the trace
# (function_begin and function_end, and the C calls if they are recorded):
#     py:<module> > py:run > py:compute > ompwork
# These are the recorded functions: a function that the configuration turns
# off, or whose quota is used up, has no record and is not in the path, and
# "(python)" stands for the interpreter if no function is known. The Python
# records themselves carry no calling context: a function's context is the
# functions around it.
#
# The time of a call is from its begin record to its end record. For the
# OpenMP records of a worker thread that end a region (implicit_task,
# parallel_join_sync) the end record is written when the thread is given its
# next work, so their time includes the wait for it.
import os
import sys
from collections import defaultdict
from pinsight_reader import (events, expand_dirs, LibraryTable, CallTree,
                             emit_json, emit_csv)

USAGE = ("usage: calling_context.py [--event E[,E]] [--tree] [--folded FILE] "
         "[--by time|count] [--node ID] [--pid P] [--thread TID] [--top N] "
         "[--raw] [--lines] [--json|--csv] <trace_or_folder>...")

PROVIDER_PREFIX = {"ompt": "OpenMP ", "pmpi": "", "cupti": ""}

class Data:
    """What a trace says about calling context. weights[(event, proc, id,
    python)] is [records, calls, ns]: the records of the event with that node
    and those open Python functions (a tuple of (name, file:line)), the
    pairs of a begin and an end record, and the time of the pairs."""
    def __init__(self):
        self.libs = LibraryTable()
        self.tree = CallTree()
        self.records = defaultdict(int)     # event -> records that have the field
        self.with_cc = defaultdict(int)     # event -> of them, with a node
        self.full = 0                       # records with id 1: the tree was full
        self.weights = defaultdict(lambda: [0, 0, 0])
        self.span = (0, 0)

def event_of(ev):
    """(display name of the event without _begin/_end, 'b', 'e' or 's')."""
    name, kind = ev.name, "s"
    if name.endswith("_begin"):
        name, kind = name[:-6], "b"
    elif name.endswith("_end"):
        name, kind = name[:-4], "e"
    return PROVIDER_PREFIX.get(ev.provider, ev.provider + ":") + name, kind

def python_record(ev, stack):
    """Keep `stack`, the open Python functions of a thread, by one record of
    the Python domain: entries (key, name, file:line)."""
    if ev.name == "function_begin":
        where = f"{os.path.basename(ev.s('filename', ''))}:{ev.i('lineno', 0)}"
        stack.append((ev.i("code_id"), "py:" + ev.s("qualname", "?"), where))
    elif ev.name == "c_call_begin":
        stack.append(("c", "py:" + ev.s("callee_name", "?"), ""))
    elif ev.name in ("function_end", "c_call_end"):
        key = ev.i("code_id") if ev.name == "function_end" else "c"
        for k in range(len(stack) - 1, -1, -1):     # the innermost that it ends
            if stack[k][0] == key:
                del stack[k:]
                break

def collect(dirs, pid=None, tid=None):
    d = Data()
    open_ = defaultdict(list)       # (proc, tid, event) -> [(t_ns, id, python)] of open calls
    python = defaultdict(list)      # (proc, tid) -> the open Python functions
    t0 = t1 = None
    for ev in events(dirs):
        if t0 is None: t0 = ev.t_ns
        t1 = ev.t_ns
        d.libs.add(ev)
        d.tree.add(ev)
        if ev.provider == "pysysmon":
            python_record(ev, python[((ev.host, ev.i("pid")), ev.i("tid"))])
            continue
        cc = ev.i("calling_context")
        if cc is None or ev.provider == "pinsight_cct":
            continue
        proc = (ev.host, ev.i("pid"))
        if pid is not None and proc[1] != pid:
            continue
        thread = ev.i("tid")
        if tid is not None and thread != tid:
            continue
        event, kind = event_of(ev)
        d.records[event] += 1
        if cc == 1:
            d.full += 1
        py = tuple((name, where) for _, name, where in python.get((proc, thread), ()))
        if cc >= CallTree.FIRST_ID:
            d.with_cc[event] += 1
            d.weights[(event, proc, cc, py)][0] += 1
        if kind == "b":
            open_[(proc, thread, event)].append((ev.t_ns, cc, py))
        elif kind == "e":
            stack = open_.get((proc, thread, event))
            if stack:
                begin_ns, begin_cc, begin_py = stack.pop()
                if begin_cc >= CallTree.FIRST_ID:
                    w = d.weights[(event, proc, begin_cc, begin_py)]
                    w[1] += 1
                    w[2] += ev.t_ns - begin_ns
    d.tree.resolve(d.libs)
    d.span = (t0 or 0, t1 or 0)
    return d

def path_of(d, proc, nid, python, raw, lines):
    """The path of a node as a tuple of strings, outermost first; `python`
    is the Python functions open on the thread."""
    if raw:
        ids = d.tree.path(nid, proc)
        frames = None if ids is None else [d.tree.label(x, proc)[:2] for x in ids]
    else:
        frames = d.tree.program_path(nid, proc, python)
    if frames is None:
        return ("(no cct_node record)",)
    out = [f"{fn} ({where})" if lines and where else fn for fn, where in frames]
    return tuple(out) or ("(no frame)",)

def by_path(d, raw=False, lines=False):
    """{event: {path: [records, calls, ns]}}: the weights of every node,
    added up over the processes and threads that have the same path."""
    out = defaultdict(lambda: defaultdict(lambda: [0, 0, 0]))
    for (event, proc, nid, python), w in d.weights.items():
        acc = out[event][path_of(d, proc, nid, python, raw, lines)]
        for k in range(3):
            acc[k] += w[k]
    return out

def event_rows(paths):
    """Per event: (event, records, calls, ns, number of paths), most time
    first, then most records."""
    rows = []
    for event, ps in paths.items():
        rows.append((event, sum(w[0] for w in ps.values()),
                     sum(w[1] for w in ps.values()),
                     sum(w[2] for w in ps.values()), len(ps)))
    rows.sort(key=lambda r: (-r[3], -r[1], r[0]))
    return rows

def choose(paths, wanted):
    """The events to show: those named, or all."""
    if not wanted:
        return list(paths)
    names = set(wanted)
    out = [e for e in paths if e in names or e.split(" ", 1)[-1] in names]
    missing = names - set(out) - {e.split(" ", 1)[-1] for e in out}
    for m in sorted(missing):
        print(f"no record of an event '{m}' has a calling context", file=sys.stderr)
    return out

def print_unnamed(d, out=sys.stdout):
    """Why some frames are addresses and not functions."""
    for why, n in sorted(d.tree.unnamed.items(), key=lambda kv: -kv[1]):
        if why == "no library list in the trace":
            print(f"note: {n} node(s) are shown as addresses: the trace has no library list. "
                  f"Record pinsight_manifest_lttng_ust:* in the session (scripts/trace.sh does) "
                  f"and leave [Manifest] libraries on.", file=out)
        elif why == "in no listed library":
            print(f"note: {n} node(s) are shown as addresses: no library of the trace's list "
                  f"has them (code that was made while the program ran, or a library loaded "
                  f"and unloaded between two manifest bursts).", file=out)
        else:
            print(f"note: {n} node(s) are shown as file+address: {why}.", file=out)

def weight_of(w, by):
    """The weight of [records, calls, ns]: microseconds or records."""
    return w[2] // 1000 if by == "time" else w[0]

def print_list(d, paths, chosen, top):
    rows = [r for r in event_rows(paths) if r[0] in chosen]
    total = sum(d.records.values()); have = sum(d.with_cc.values())
    nproc = len({k[1] for k in d.weights})
    print(f"Records with a calling context: {have:,} of the {total:,} that have the field, "
          f"in {nproc} process(es); {len(d.tree.node):,} nodes")
    if d.full:
        print(f"  {d.full:,} record(s) say that their thread's tree was full (calling_context = 1)")
    print()
    print(f"{'event':<34} {'records':>9} {'calls':>8} {'time ms':>10} {'paths':>6}")
    print("-" * 71)
    for event, n, calls, ns, np in rows:
        print(f"{event:<34} {n:>9,} {calls:>8,} {ns / 1e6:>10.3f} {np:>6}")
    for event, n, calls, ns, np in rows:
        print()
        print(f"== {event}: {n:,} records, {calls:,} calls, {ns / 1e6:.3f} ms, {np} path(s)")
        print(f"   {'calls':>8} {'time ms':>10} {'share':>6}  path")
        ps = sorted(paths[event].items(), key=lambda kv: (-kv[1][2], -kv[1][0], kv[0]))
        whole = ns if ns else n
        for path, w in (ps[:top] if top else ps):
            part = w[2] if ns else w[0]
            print(f"   {(w[1] or w[0]):>8,} {w[2] / 1e6:>10.3f} {100 * part / whole:>5.1f}%  "
                  f"{' > '.join(path)}")
        if top and len(ps) > top:
            print(f"   ... {len(ps) - top} more path(s): --top 0 shows all")

class Tree:
    def __init__(self):
        self.kids = {}; self.own = 0; self.total = 0

def build_tree(ps, by):
    root = Tree()
    for path, w in ps.items():
        v = weight_of(w, by)
        cur = root; cur.total += v
        for f in path:
            cur = cur.kids.setdefault(f, Tree())
            cur.total += v
        cur.own += v
    return root

def print_tree(event, ps, by):
    root = build_tree(ps, by)
    unit = "time ms" if by == "time" else "records"
    print(f"{event}: the call tree of its records, by {'time' if by == 'time' else 'count'}")
    print(f"{unit:>10} {'share':>6} {'here':>10}  function")
    def show(t, name, depth):
        val = (lambda v: f"{v / 1000:10.3f}") if by == "time" else (lambda v: f"{v:10,}")
        share = 100 * t.total / root.total if root.total else 0
        print(f"{val(t.total)} {share:5.1f}% {val(t.own) if t.own else ' ' * 10}  "
              f"{'  ' * depth}{name}")
        for k, c in sorted(t.kids.items(), key=lambda kv: (-kv[1].total, kv[0])):
            show(c, k, depth + 1)
    for k, c in sorted(root.kids.items(), key=lambda kv: (-kv[1].total, kv[0])):
        show(c, k, 0)

def write_folded(path, ps, by):
    with open(path, "w") as f:
        for p, w in sorted(ps.items()):
            v = weight_of(w, by)
            if v:
                f.write(";".join(x.replace(";", ",").replace(" ", "_") for x in p) + f" {v}\n")

def print_node(d, nid, pid):
    procs = [p for p in d.tree.procs if pid is None or p[1] == pid]
    procs = [p for p in procs if (p, nid) in d.tree.node]
    if not procs:
        print(f"no cct_node record of node {nid}" + (f" in process {pid}" if pid else ""))
        return 1
    if len(procs) > 1:
        print(f"node {nid} is in {len(procs)} processes ({', '.join(str(p[1]) for p in procs)}): "
              f"give one with --pid")
        return 1
    proc = procs[0]
    ids = d.tree.path(nid, proc)
    if ids is None:
        print(f"node {nid}: a node of its path has no cct_node record in this trace")
        return 1
    print(f"node {nid} of process {proc[1]}: {len(ids)} frames, innermost first")
    print(f"{'id':>8} {'parent':>8}  {'return address':>18}  {'in':<28} function, place")
    for x in reversed(ids):
        parent, ip = d.tree.node[(proc, x)][:2]
        fn, where, inl = d.tree.label(x, proc)
        pl = d.tree.where(x, proc)
        at = f"{os.path.basename(pl[0])}+{pl[1]:#x}" if pl else "?"
        extra = f"  (inlined: {', '.join(inl)})" if inl else ""
        print(f"{x:>8} {parent:>8}  {ip:>#18x}  {at:<28} {fn}  {where}{extra}")
    return 0

# neutral table contract (see pinsight_reader.py: --json/--csv)
TABLE_SPECS = {
    "paths": {"title": "Calling context: paths per event", "columns": [
        ("event", "string"), ("records", "int"), ("calls", "int"),
        ("time_s", "duration_s"), ("path", "string")]},
}

def main(argv):
    opt = {"event": [], "tree": False, "folded": None, "by": None, "node": None,
           "pid": None, "thread": None, "top": 10, "raw": False, "lines": False,
           "mode": "text"}
    paths_arg = []
    i = 0
    try:
        while i < len(argv):
            a = argv[i]
            if a == "--event": opt["event"] += argv[i + 1].split(","); i += 2
            elif a == "--tree": opt["tree"] = True; i += 1
            elif a == "--folded": opt["folded"] = argv[i + 1]; i += 2
            elif a == "--by": opt["by"] = argv[i + 1]; i += 2
            elif a == "--node": opt["node"] = int(argv[i + 1], 0); i += 2
            elif a == "--pid": opt["pid"] = int(argv[i + 1]); i += 2
            elif a == "--thread": opt["thread"] = int(argv[i + 1]); i += 2
            elif a == "--top": opt["top"] = int(argv[i + 1]); i += 2
            elif a == "--raw": opt["raw"] = True; i += 1
            elif a == "--lines": opt["lines"] = True; i += 1
            elif a == "--json": opt["mode"] = "json"; i += 1
            elif a == "--csv": opt["mode"] = "csv"; i += 1
            elif a.startswith("--"):
                print(f"unknown option {a}\n{USAGE}", file=sys.stderr); return 2
            else: paths_arg.append(a); i += 1
    except (IndexError, ValueError):
        print(USAGE, file=sys.stderr); return 2
    if opt["by"] not in (None, "time", "count"):
        print(f"--by takes time or count\n{USAGE}", file=sys.stderr); return 2
    if not paths_arg:
        print(USAGE, file=sys.stderr); return 2
    dirs = expand_dirs(paths_arg)
    if not dirs:
        return 1

    d = collect(dirs, None if opt["node"] is not None else opt["pid"], opt["thread"])
    if opt["node"] is not None:
        return print_node(d, opt["node"], opt["pid"])
    if not d.weights:
        total = sum(d.records.values())
        if total:
            print(f"no record has a calling context ({total:,} records have the field, all 0): "
                  f"the run did not have calling_context = on, or the session did not record "
                  f"pinsight_cct_lttng_ust")
        else:
            print("no record of this trace has the field calling_context")
        return 1
    paths = by_path(d, opt["raw"], opt["lines"])
    chosen = choose(paths, opt["event"])
    if not chosen:
        return 1

    if opt["mode"] != "text":
        rows = []
        for event, *_ in [r for r in event_rows(paths) if r[0] in chosen]:
            for path, w in sorted(paths[event].items(), key=lambda kv: (-kv[1][2], -kv[1][0], kv[0])):
                rows.append([event, w[0], w[1], w[2] / 1e9, " > ".join(path)])
        if opt["mode"] == "json":
            emit_json("calling_context", TABLE_SPECS, {"paths": rows}, d.span)
        else:
            emit_csv(TABLE_SPECS, {"paths": rows})
        if d.tree.unnamed:
            print_unnamed(d, sys.stderr)
        return 0

    if opt["tree"] or opt["folded"]:
        # one event: the one named, or the one with the most time
        one = [r for r in event_rows(paths) if r[0] in chosen][0]
        event = one[0]
        if len(chosen) > 1 and opt["event"]:
            print(f"--tree and --folded take one event: taking {event}", file=sys.stderr)
        by = opt["by"] or ("time" if one[3] else "count")
        if opt["tree"]:
            print_tree(event, paths[event], by)
        if opt["folded"]:
            write_folded(opt["folded"], paths[event], by)
            print(f"{'' if not opt['tree'] else chr(10)}folded stacks of {event} "
                  f"({'microseconds' if by == 'time' else 'records'}): {opt['folded']}")
        if d.tree.unnamed:
            print_unnamed(d, sys.stderr)
        return 0
    print_list(d, paths, set(chosen), opt["top"])
    if d.tree.unnamed:
        print()
        print_unnamed(d)
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
