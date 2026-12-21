#!/usr/bin/env python3
# Shared reader for PInsight CTF traces (via babeltrace2 text output).
# Used by the analysis scripts in this folder. App-agnostic.
#
# Feed it one or more trace directories (e.g. the per-node output dirs of a
# multi-node run); babeltrace2 merges them into one time-ordered stream.
#
#   from pinsight_reader import events
#   for ev in events(["/path/node1", "/path/node2"]):
#       ev.t_ns, ev.host, ev.provider, ev.name, ev.fields (dict of str->str)
import bisect, os, re, subprocess, sys
from collections import defaultdict
from dataclasses import dataclass

_ts_re  = re.compile(r'^\[(\d\d):(\d\d):(\d\d)\.(\d{9})\]')
# All PInsight providers end in _lttng_ust; most are named <X>_pinsight_lttng_ust
# (provider reported as "<X>"), but three are pinsight_<X>_lttng_ust
# (pinsight_enter_exit, pinsight_manifest, pinsight_thread — reported with
# that full prefix).
# The old pattern (\S+?)_pinsight_lttng_ust silently dropped those two.
_ev_re  = re.compile(r'(\S+?)_lttng_ust:(\w+):')
_host_re= re.compile(r'hostname = "([^"]*)"')
# The records of events carry no hostname field (since 2026-12-10; the
# manifest, enter/exit and energy records do, with the pid). The host of an
# event is the host of its trace: babeltrace prints the trace's host name
# after the time and the delta on every line.
_tracehost_re = re.compile(r'^\[[^\]]*\] \([^)]*\) (\S+) \S+:\w+: ')
# generic "key = value" fields; values may be numbers, hex, quoted strings, or
# enum-like ( "label" : container = N ) blobs -- keep the raw string, callers
# int()/strip as needed.
_fld_re = re.compile(r'(\w+) = (0x[0-9A-Fa-f]+|-?\d+|"[^"]*"|\( "[^"]*" : container = \d+ \))')

@dataclass
class Event:
    t_ns: int
    host: str
    provider: str   # pmpi | roctracer | cupti | ompt | pysysmon | energy |
                    # pinsight_enter_exit | pinsight_manifest | pinsight_thread
    name: str       # e.g. MPI_Isend_begin, hipKernelActivity, manifest_kv
    fields: dict    # raw string values keyed by field name

    def i(self, key, default=None):
        v = self.fields.get(key)
        if v is None: return default
        try: return int(v, 0)
        except ValueError: return default

    def s(self, key, default=None):
        v = self.fields.get(key)
        return v.strip('"') if v is not None else default

def _to_ns(h, mi, s, f):
    return ((int(h)*3600+int(mi)*60+int(s))*1_000_000_000)+int(f)

def _parse_line(line):
    """One line of babeltrace2 text -> Event, or None if it is not a record."""
    tm = _ts_re.match(line)
    if not tm: return None
    em = _ev_re.search(line)
    if not em: return None
    hm = _host_re.search(line) or _tracehost_re.match(line)
    prov = em.group(1)
    if prov.endswith("_pinsight"):
        prov = prov[:-9]   # pmpi_pinsight -> pmpi (etc.)
    return Event(t_ns=_to_ns(*tm.groups()),
                 host=hm.group(1) if hm else "",
                 provider=prov, name=em.group(2),
                 fields=dict(_fld_re.findall(line)))

def events_from_text(path):
    """Events of a file that holds babeltrace2's text output of a trace."""
    with open(path, errors="replace") as f:
        for line in f:
            ev = _parse_line(line)
            if ev is not None:
                yield ev

def _events_one(trace_dirs, babeltrace="babeltrace2"):
    """Sequential path: one babeltrace2 over the given dirs (merged stream)."""
    proc = subprocess.Popen([babeltrace] + list(trace_dirs),
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                            text=True, bufsize=1<<20)
    try:
        for line in proc.stdout:
            ev = _parse_line(line)
            if ev is not None:
                yield ev
    finally:
        # No orphaned decoders: kill on abnormal exit (harmless after normal
        # completion). Workers convert SIGTERM to SystemExit so this runs.
        proc.kill()
        proc.wait()

# ---------------- parallel decode (default) --------------------------------
# babeltrace2 decode + regex parse dominate analysis wall time. Each trace dir
# is decoded/parsed in its OWN worker process (batched tuples over a bounded
# queue), and the parent heap-merges the per-dir streams by timestamp. Each
# single dir's stream is already time-ordered, so the merged stream is
# IDENTICAL to the sequential one — analyses need no changes and results are
# byte-identical by construction.
#   Worker count: PEAM_PAR env if set, else min(#dirs, cpu/2); <=1 dir or
#   PEAM_PAR=1 falls back to the sequential path.
_BATCH = 4096

def _decode_worker(dirs, babeltrace, q):
    import signal
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # run finallys
    try:
        batch = []
        for ev in _events_one(dirs, babeltrace):
            batch.append((ev.t_ns, ev.host, ev.provider, ev.name, ev.fields))
            if len(batch) >= _BATCH:
                q.put(batch); batch = []
        if batch: q.put(batch)
    finally:
        q.put(None)                       # sentinel: this worker is done

def _queue_stream(q):
    while True:
        batch = q.get()
        if batch is None: return
        for t in batch:
            yield t

def events(trace_dirs, babeltrace="babeltrace2", parallel=None):
    """Yield Event for every PInsight event across the given trace dirs,
    time-ordered. Decodes dirs in parallel by default (see above);
    parallel=1 forces the sequential single-babeltrace2 path."""
    import os as _os, heapq
    dirs = list(trace_dirs)
    if parallel is None:
        parallel = int(_os.environ.get("PEAM_PAR", 0)) or \
                   max(1, min(len(dirs), (_os.cpu_count() or 8) // 2))
    if parallel <= 1 or len(dirs) <= 1:
        yield from _events_one(dirs, babeltrace)
        return
    import multiprocessing as mp
    ctx = mp.get_context("fork")
    n = min(parallel, len(dirs))
    groups = [dirs[i::n] for i in range(n)]   # round-robin; each worker's own
    qs, procs = [], []                        # babeltrace2 merge keeps its
    try:                                      # sub-stream time-ordered
        for g in groups:
            q = ctx.Queue(maxsize=8)      # bounded: backpressure, ~modest RAM
            p = ctx.Process(target=_decode_worker, args=(g, babeltrace, q),
                            daemon=True)
            p.start(); qs.append(q); procs.append(p)
        for t in heapq.merge(*(_queue_stream(q) for q in qs),
                             key=lambda t: t[0]):
            yield Event(*t)
    finally:
        for p in procs:
            if p.is_alive(): p.terminate()
            p.join()

class BeginEndMatcher:
    """Pair *_begin/*_end events per (rank) into durations.
    add() returns (base_name, duration_ns, begin_event) on each completed pair."""
    def __init__(self):
        self.open = {}
    def add(self, ev, rank):
        if ev.name.endswith("_begin"):
            self.open[(rank, ev.name[:-6])] = ev
            return None
        if ev.name.endswith("_end"):
            base = ev.name[:-4]
            b = self.open.pop((rank, base), None)
            if b is not None:
                return base, ev.t_ns - b.t_ns, b
        return None

def find_traces(path):
    """A CTF trace dir is one containing a `metadata` file. If `path` is
    itself a trace dir, return just it; otherwise return every trace dir
    beneath it (so a run folder expands to all of its per-node traces)."""
    import os
    if os.path.isfile(os.path.join(path, "metadata")):
        return [path]
    out = []
    for root, subdirs, files in os.walk(path):
        if "metadata" in files:
            out.append(root)
            subdirs[:] = []          # a trace dir has no nested traces
    return sorted(out)

def expand_dirs(paths):
    """Expand each argument to CTF trace dirs (see find_traces), warn about
    and skip non-directories, and deduplicate while preserving order. This is
    the standard argument semantic for all the analysis scripts: pass exact
    trace dirs, node folders, run folders, or any mix."""
    import os
    out = []
    for d in paths:
        if os.path.isdir(d):
            traces = find_traces(d)
            if traces:
                out.extend(traces)
            else:
                print(f"[pinsight] no CTF trace (metadata file) under '{d}'",
                      file=sys.stderr)
        else:
            print(f"[pinsight] skipping '{d}': not a directory",
                  file=sys.stderr)
    seen = set(); uniq = []
    for d in out:
        if d not in seen:
            seen.add(d); uniq.append(d)
    return uniq

# ---------------- manifest access (WS1 Step 5) ----------------------------
# The manifest makes traces self-describing (doc/user/manifest.md): each
# process periodically emits a BURST — manifest_process + N manifest_kv
# (key, value) events sharing `seq`. Consumption rule: LATEST-WINS PER KEY
# per (hostname, pid); bursts are idempotent and full (no deltas), so a
# window sliced mid-burst still resolves from the previous burst's keys.

def manifests(trace_dirs, at_ns=None, babeltrace="babeltrace2"):
    """Manifest facts per process: {(hostname, pid): {key: value}}.
    Latest-wins per key over the time-ordered stream; with at_ns, only
    bursts at or before that timestamp count ("what was true then" — e.g.
    pinsight.config_hash identifies the config epoch of a window).
    manifest_process fields appear as mpirank/exe/window_gen/nprocs_hint;
    kv values are plain strings. Missing manifests => {} (analyses must
    degrade gracefully — manifest facts are additive)."""
    out = {}
    for ev in events(trace_dirs, babeltrace):
        if ev.provider != "pinsight_manifest":
            continue
        if at_ns is not None and ev.t_ns > at_ns:
            continue
        d = out.setdefault((ev.host, ev.i("pid")), {})
        if ev.name == "manifest_process":
            for f in ("mpirank", "window_gen", "nprocs_hint"):
                v = ev.i(f)
                if v is not None:
                    d[f] = v
            v = ev.s("exe")
            if v:
                d["exe"] = v
        elif ev.name == "manifest_kv":
            k = ev.s("key")
            if k:
                d[k] = ev.s("value", "")
    return out

# ---------------- loaded libraries -------------------------------------------
# A record holds addresses of code as they were in the process: a region's
# codeptr, the frames of a calling context. Names are in the files, by the
# address in the file, and the loader puts each file at another place in every
# run. Every manifest burst therefore lists the loaded objects (the
# executable, the shared libraries, the vDSO), one manifest_library record
# each: base, start, end, build_id, path (doc/user/manifest.md). An address
# belongs to the object with start <= address < end, and address - base is
# its address in that object's file.
#   A library can be loaded and unloaded while the program runs, so the list
# of a burst holds for the time around the burst. The rule for an address of
# a record written at time t: the last burst at or before t whose list has an
# object that contains the address; if there is none (the library was loaded
# after that burst), the first burst after t that has one.

class LibraryTable:
    """The library lists of a trace. add(ev) takes the Events in time order
    (other records than manifest_library are ignored). bursts[(host, pid)] is
    the list of bursts in time order, each a dict: seq, t_ns (time of its
    first library record) and libs, a list of dicts base, start, end,
    build_id, path."""
    def __init__(self):
        self.bursts = {}
        self._open = {}     # (host, pid) -> the burst being read

    def add(self, ev):
        if ev.provider != "pinsight_manifest" or ev.name != "manifest_library":
            return
        key = (ev.host, ev.i("pid"))
        seq = ev.i("seq")
        b = self._open.get(key)
        if b is None or b["seq"] != seq:
            b = {"seq": seq, "t_ns": ev.t_ns, "libs": []}
            self.bursts.setdefault(key, []).append(b)
            self._open[key] = b
        b["libs"].append({"base": ev.i("base"), "start": ev.i("start"),
                          "end": ev.i("end"), "build_id": ev.s("build_id", ""),
                          "path": ev.s("path", "")})

    @staticmethod
    def _in(burst, address):
        for lib in burst["libs"]:
            if lib["start"] <= address < lib["end"]:
                return lib
        return None

    def find(self, host, pid, address, t_ns=None):
        """(lib, address in the file) of an address of process (host, pid) in
        a record written at t_ns, by the rule above; with t_ns None, by the
        last burst that has it. None if no list has an object for it."""
        bursts = self.bursts.get((host, pid), [])
        before = [b for b in bursts if t_ns is None or b["t_ns"] <= t_ns]
        after = [b for b in bursts if t_ns is not None and b["t_ns"] > t_ns]
        for b in list(reversed(before)) + after:
            lib = self._in(b, address)
            if lib is not None:
                return lib, address - lib["base"]
        return None

def libraries(trace_dirs, babeltrace="babeltrace2"):
    """The LibraryTable of a trace."""
    table = LibraryTable()
    for ev in events(trace_dirs, babeltrace):
        table.add(ev)
    return table

def file_build_id(path):
    """The GNU build-id of an ELF file in hex, "" if it has none or the file
    cannot be read: what manifest_library's build_id is compared with before
    names are taken from the file."""
    try:
        out = subprocess.run(["readelf", "-n", path], capture_output=True,
                             text=True).stdout
    except OSError:
        return ""
    m = re.search(r"Build ID: ([0-9a-f]+)", out)
    return m.group(1) if m else ""

# ---------------- calling context -------------------------------------------
# A record's field calling_context is the id of a node of a tree of call
# paths. The tree is in the trace as cct_node records (provider pinsight_cct):
# id, parent and ip, the return address of the node's frame: where its
# function goes on when the frame it called returns. parent 0 is the start of
# a thread. Ids below 16 are not nodes: 0 no calling context, 1 the thread's
# tree was full. A node with ip 0 marks a path that was cut (the frames
# between it and its parent are missing). An id is never used for two nodes,
# so a cct_node record anywhere in a trace holds for every record of that id;
# it is written again after each manifest burst.
#   A thread that works for a region another thread began (a worker of an
# OpenMP team) hangs its own frames under the region's node: its path is the
# region's path, then the frames from the start of the worker thread, then
# the frames inside the region. It writes cct_node records of the region's
# path itself, so a node can have records from several threads; they are the
# same.
#   The file and the address in the file of an ip come from the library list
# (LibraryTable), the function and the line from the file (AddressNames).

class AddressNames:
    """(function, file:line, inlined functions) of addresses in files, asked
    in one addr2line run per file. The addresses are return addresses, so
    the line asked for is that of the byte before: the call. For a file
    without debugging information the function comes from `nm -D` if it is
    an exported one, else it is written as file+address; the place is the
    file's name."""
    def __init__(self):
        self.want = defaultdict(set)    # path -> offsets
        self.got = {}                   # (path, offset) -> (function, where, inlined)
        self.dyn = {}                   # path -> (sorted addresses, symbols)
        self.symtab = {}                # path -> the file has a symbol table

    def ask(self, path, offset):
        self.want[path].add(offset)

    def _has_symtab(self, path):
        if path not in self.symtab:
            try:
                out = subprocess.run(["nm", "--defined-only", path],
                                     capture_output=True, text=True).stdout
            except OSError:
                out = ""
            self.symtab[path] = bool(out.strip())
        return self.symtab[path]

    def _nm(self, path, offset):
        """The exported function that holds the address, or None: an address
        in a function that is not exported lies after another one's end."""
        if path not in self.dyn:
            syms = []
            try:
                out = subprocess.run(["nm", "-D", "-S", "--defined-only", path],
                                     capture_output=True, text=True).stdout
            except OSError:
                out = ""
            for line in out.splitlines():
                p = line.split()
                if len(p) == 4 and p[2] in "TtWw":
                    syms.append((int(p[0], 16), int(p[1], 16), p[3].split("@")[0]))
            syms.sort()
            self.dyn[path] = ([a for a, _, _ in syms], syms)
        addrs, syms = self.dyn[path]
        k = bisect.bisect_right(addrs, offset) - 1
        if k >= 0 and offset < syms[k][0] + syms[k][1]:
            return syms[k][2]
        return None

    def run(self):
        """Look up everything asked for since the last run."""
        for path, offs in self.want.items():
            offs = sorted(o for o in offs if (path, o) not in self.got)
            if not offs:
                continue
            out = []
            if os.path.isfile(path):
                try:
                    out = subprocess.run(
                        ["addr2line", "-a", "-f", "-C", "-i", "-e", path] +
                        [hex(o - 1) for o in offs],
                        capture_output=True, text=True).stdout.splitlines()
                except OSError:
                    out = []
            blocks = []     # per address: [function, place] pairs, innermost first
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
                    fn = pairs[-1][0]
                    where = pairs[-1][1] if len(pairs[-1]) > 1 else ""
                    inl = [p[0] for p in pairs[:-1]]
                where = where.split(" (discriminator")[0]
                if not where or where.startswith("??"):
                    # No debugging information for the address. In a file
                    # that has only its exported symbols left, addr2line's
                    # function is the nearest exported symbol before the
                    # address, which need not be the function that holds it.
                    if fn == "??" or not self._has_symtab(path):
                        fn = (self._nm(path, o - 1) or
                              f"{os.path.basename(path)}+{o:#x}")
                    where = os.path.basename(path)
                else:
                    f, _, l = where.rpartition(":")
                    where = f"{os.path.basename(f)}:{l}"
                self.got[(path, o)] = (fn, where, inl)
        self.want.clear()

    def of(self, path, offset):
        return self.got.get((path, offset), ("??", "", []))

# The functions between the system's start of a thread and the program's own
# first function, and the libraries of the OpenMP runtime: what
# CallTree.program_functions() leaves out of a path.
STARTUP_FUNCTIONS = ("_start", "__libc_start_main", "__libc_start_main_impl",
                     "__libc_start_call_main", "start_thread", "clone3",
                     "__clone3", "clone")
RUNTIME_LIBRARIES = ("libomp.", "libiomp5.", "libgomp.")
# The files whose frames are the Python interpreter at work, and the glue
# between it and a C function called through ctypes or cffi: what
# CallTree.program_path() replaces by the Python functions of the thread.
# An extension module (numpy's, an application's own) is not one of them:
# its frames are the program's.
PYTHON_LIBRARIES = ("python", "libpython", "_ctypes.", "libffi.", "_cffi_backend.")

class CallTree:
    """The calling-context nodes of a trace. add(ev) takes the Events in any
    order (other records than cct_node are ignored).
      A node belongs to a process: ids start again in every process, so a
    node is known by (host, pid) and id. The methods take the process as
    `proc`, a pair (host, pid); with proc None they take the trace's first
    process, which is the only one in a trace of one process.
      nodes(proc)[id] is (parent, ip, t_ns, tid): the first record of the
    id; tid is the thread that wrote it, if the session has the vtid context,
    else None."""
    FIRST_ID = 16

    def __init__(self):
        self.node = {}          # (proc, id) -> (parent, ip, t_ns, tid)
        self.procs = []         # the processes, in the order of their first node
        self.records = 0        # cct_node records read
        self.conflicts = set()  # (proc, id) with two records that differ
        self.writes = defaultdict(int)  # (proc, id, tid) -> records of the id by the thread
        self.place = {}         # (proc, id) -> (path of the file, address in it) or None
        self.names = AddressNames()
        # why nodes have no name: {"no library list": n, "<file>: not on this
        # machine": n, "<file>: another build than the one that ran": n}
        self.unnamed = defaultdict(int)
        self._file_ok = {}      # (path, build-id of the trace) -> names can be taken

    def _proc(self, proc):
        return proc if proc is not None else (self.procs[0] if self.procs else None)

    def add(self, ev):
        if ev.provider != "pinsight_cct" or ev.name != "cct_node":
            return
        self.records += 1
        proc = (ev.host, ev.i("pid"))
        nid, parent, ip, tid = ev.i("id"), ev.i("parent"), ev.i("ip"), ev.i("vtid")
        self.writes[(proc, nid, tid)] += 1
        have = self.node.get((proc, nid))
        if have is None:
            if proc not in self.procs:
                self.procs.append(proc)
            self.node[(proc, nid)] = (parent, ip, ev.t_ns, tid)
        elif (have[0], have[1]) != (parent, ip):
            self.conflicts.add((proc, nid))

    def nodes(self, proc=None):
        """{id: (parent, ip, t_ns, tid)} of one process."""
        proc = self._proc(proc)
        return {k[1]: v for k, v in self.node.items() if k[0] == proc}

    def path(self, nid, proc=None):
        """The node ids of the path of node `nid`, outermost first. [] for an
        id that is not a node (0, 1), None if a node of the path has no
        cct_node record in the trace."""
        proc = self._proc(proc)
        p = []
        while nid is not None and nid >= self.FIRST_ID:
            n = self.node.get((proc, nid))
            if n is None:
                return None
            p.append(nid)
            nid = n[0]
        return p[::-1]

    def resolve(self, libs):
        """Find the file and the address in it of every node's ip in the
        LibraryTable `libs`, and the names. Call it when the trace is read.
        Names are taken from a file only if it is on this machine and is
        the build that ran (the build-id of the trace's library list); the
        nodes of other files are written as file+address, and `unnamed`
        says how many there are of each kind."""
        for key, (parent, ip, t_ns, tid) in self.node.items():
            if key in self.place or not ip:
                continue
            (host, pid), nid = key
            hit = libs.find(host, pid, ip, t_ns)
            if hit is None:
                self.place[key] = None
                self.unnamed["no library list in the trace" if not libs.bursts.get((host, pid))
                             else "in no listed library"] += 1
                continue
            lib, off = hit
            path, want = lib["path"], lib["build_id"]
            self.place[key] = (path, off)
            ok = self._file_ok.get((path, want))
            if ok is None:
                if not os.path.isfile(path):
                    ok = f"{path}: not on this machine"
                else:
                    have = file_build_id(path) if want else ""
                    ok = True if (not want or not have or have == want) else \
                        f"{path}: another build than the one that ran"
                self._file_ok[(path, want)] = ok
            if ok is True:
                self.names.ask(path, off)
            else:
                self.unnamed[ok] += 1
        self.names.run()

    def where(self, nid, proc=None):
        """(path of the file, address in the file) of a node's ip, or None
        if no listed file has it."""
        return self.place.get((self._proc(proc), nid))

    def label(self, nid, proc=None):
        """(function, file:line, inlined functions) of a node; the function is
        the ip in hex if no listed file has it, "(cut)" for the marker of a
        path that was cut."""
        proc = self._proc(proc)
        n = self.node.get((proc, nid))
        if n is None:
            return ("??", "", [])
        if n[1] == 0:
            return ("(cut)", "", [])
        pl = self.place.get((proc, nid))
        if pl is None:
            return (f"{n[1]:#x}", "", [])
        if pl not in self.names.got:    # a file whose names are not taken
            return (f"{os.path.basename(pl[0])}+{pl[1]:#x}", os.path.basename(pl[0]), [])
        return self.names.of(*pl)

    def functions(self, nid, proc=None):
        """The functions of the path of node `nid`, outermost first; None as
        path() gives it. Every frame is there."""
        p = self.path(nid, proc)
        return None if p is None else [self.label(x, proc)[0] for x in p]

    def program_frames(self, nid, proc=None):
        """The nodes of the path that are the program's, outermost first:
        without the start of a thread (the program's start before main, the
        start of a worker thread in the middle of a path that goes through
        an OpenMP region) and without the frames of the OpenMP runtime. None
        as path() gives it."""
        p = self.path(nid, proc)
        if p is None:
            return None
        proc = self._proc(proc)
        keep = []
        for x in p:
            pl = self.place.get((proc, x))
            if pl and os.path.basename(pl[0]).startswith(RUNTIME_LIBRARIES):
                continue
            if self.label(x, proc)[0] in STARTUP_FUNCTIONS:
                continue
            keep.append(x)
        return keep

    def program_functions(self, nid, proc=None):
        """The functions of program_frames(); None as path() gives it."""
        p = self.program_frames(nid, proc)
        return None if p is None else [self.label(x, proc)[0] for x in p]

    def program_path(self, nid, proc=None, python=()):
        """The path of a node as the program's functions, outermost first:
        a list of (function, file:line). As program_frames(), and on a
        thread that runs Python the frames of the interpreter are replaced
        by `python`, the Python functions that are open on the thread, a
        sequence of (name, file:line), outermost first: what a native frame
        of the interpreter shows is the interpreter, not the program. With
        no Python function known, one entry "(python)" stands for them.
        Where a C function called from Python calls back into Python, all of
        `python` is at the first of the two places. None as path() gives
        it."""
        ids = self.program_frames(nid, proc)
        if ids is None:
            return None
        proc = self._proc(proc)
        out = []; placed = False
        for x in ids:
            pl = self.place.get((proc, x))
            if pl and os.path.basename(pl[0]).startswith(PYTHON_LIBRARIES):
                if not placed:
                    out.extend(python if python else [("(python)", "")])
                    placed = True
                continue
            fn, where, _ = self.label(x, proc)
            out.append((fn, where))
        return out

# ---------------- threads ---------------------------------------------------
# What PInsight knows about a thread is the record thread_info (provider
# pinsight_thread): tid, role, is_main and the domains that have used the
# thread, each with the domain's own number where it has one
# ("Python:1,OpenMP:0,CUDA"). Every record is complete. Its `reason` says why
# it was written: register (the thread's first call into PInsight), bind (a
# domain used it for the first time or set its number), exit, or manifest
# (every manifest burst lists every live thread, so a session that starts
# late still gets the table).
#   A burst is written by one thread about the others, without a lock, so a
# manifest record about a thread can come just after that thread's exit
# record, or carry an older domain list than the record before it. The rule:
#   - a thread's life starts with a register record, or with the first record
#     about its (host, pid, tid) when the session started later;
#   - it ends with an exit record; after that only a register record starts a
#     thread with this tid again (the OS reuses thread ids), and a manifest
#     record is ignored;
#   - domains are only added: a life's domains are the union over its
#     records, and a domain's number is the one any record gives.

def _domains_parse(text):
    out = {}
    for item in (text or "").split(","):
        if not item:
            continue
        name, _, num = item.partition(":")
        out[name] = int(num) if num else None
    return out

class ThreadTable:
    """The threads of a trace, built record by record by the rule above.
    add(ev) takes the Events in time order (other records than thread_info
    are ignored); lives is the list of dicts, one per life of a thread, in
    the order the lives start: host, pid, tid, role, is_main, domains
    ({name: number or None}), first_ns (time of the first record about it),
    exit_ns (time of the exit record; None if the trace has none: the main
    thread, a thread alive at the end), and num."""
    def __init__(self):
        self.lives = []
        self._cur = {}      # (host, pid, tid) -> the life that is open
        self._count = {}    # (host, pid) -> lives started so far

    def _start(self, key, t_ns, role="", is_main=0):
        proc = key[:2]
        # num: the thread's number in its process, 0, 1, 2, ... in the order
        # the threads first appear. For display only: it is not in the trace,
        # and a thread's OS thread id differs from run to run.
        life = {"host": key[0], "pid": key[1], "tid": key[2], "role": role,
                "is_main": is_main, "domains": {}, "first_ns": t_ns,
                "exit_ns": None, "num": self._count.get(proc, 0)}
        self._count[proc] = life["num"] + 1
        self.lives.append(life)
        self._cur[key] = life
        return life

    def add(self, ev):
        if ev.provider != "pinsight_thread" or ev.name != "thread_info":
            return
        key = (ev.host, ev.i("pid"), ev.i("tid"))
        reason = ev.s("reason")
        life = self._cur.get(key)
        if life is not None and life["exit_ns"] is not None and reason != "register":
            return                        # after its exit: not this thread
        # A register record starts a new life, unless the open one was begun
        # by life_of() for a record that came before the thread's own first
        # record (a stack sample of a thread that had not called PInsight
        # yet): that one is the same thread.
        if life is None or (reason == "register" and life["role"]):
            life = self._start(key, ev.t_ns)
        if not life["role"]:
            life["role"] = ev.s("role") or ""
            life["is_main"] = ev.i("is_main", 0)
        for name, num in _domains_parse(ev.s("domains")).items():
            if num is not None or name not in life["domains"]:
                life["domains"][name] = num
        if reason == "exit":
            life["exit_ns"] = ev.t_ns

    def life_of(self, host, pid, tid, t_ns=None):
        """The life a record of thread (host, pid, tid) belongs to: the one
        that is open. With t_ns, a thread that has a record but no thread
        record yet (a session without the thread provider, or the record
        comes first) gets a life with an empty role and no domains."""
        key = (host, pid, tid)
        life = self._cur.get(key)
        if t_ns is not None and (life is None or life["exit_ns"] is not None):
            life = self._start(key, t_ns)
        return life

def thread_table(evs):
    """The threads of a trace, from its thread_info records. evs: Events in
    time order (events(...) or events_from_text(...)). Returns
    ThreadTable.lives."""
    table = ThreadTable()
    for ev in evs:
        table.add(ev)
    return table.lives

def thread_label(life):
    """A short name for a thread, from its thread record: "main", "Python 2",
    "OpenMP 3" (the domain's own number of the thread), "MPI", "CUDA" or
    "HIP" (a domain that has no number for it), "PInsight" (one of
    PInsight's own threads), "thread" (no domain has used it, or it has no
    thread record). The OpenMP number is the thread's number in its team when
    OpenMP first used it: threads of nested teams can share one."""
    if life["role"] == "utility":
        return "PInsight"
    if life["is_main"]:
        return "main"
    d = life["domains"]
    for name in ("Python", "OpenMP"):
        if d.get(name) is not None:
            return f"{name} {d[name]}"
    for name in ("OpenMP", "Python", "MPI", "CUDA", "HIP"):
        if name in d:
            return name
    return "thread"

def threads(trace_dirs, babeltrace="babeltrace2"):
    """thread_table of the traces in trace_dirs."""
    return thread_table(events(trace_dirs, babeltrace))

def load_run_manifest(path):
    """The run-level sidecar (run_manifest.json, written by
    scripts/pinsight-manifest.sh): given a run dir, a trace dir inside one,
    or the JSON path itself, ascend looking for it (a CTF dir sits at least
    4 levels — ust/uid/<uid>/64-bit — below its node dir, plus run layout).
    Returns the parsed dict, or None (traces never depend on the sidecar)."""
    import json, os
    p = os.path.abspath(path)
    if os.path.isfile(p) and os.path.basename(p) == "run_manifest.json":
        return json.load(open(p))
    for _ in range(9):
        cand = os.path.join(p, "run_manifest.json")
        if os.path.isfile(cand):
            return json.load(open(cand))
        parent = os.path.dirname(p)
        if parent == p:
            break
        p = parent
    return None

# ---------------- neutral machine-readable output (--json / --csv) --------
# Every analysis script declares TABLE SPECS: an ordered dict
#   {table_name: {"title": str, "columns": [(col_name, col_type), ...]}}
# with col_type in: int | string | number | duration_s | ratio | bytes.
# Rows carry PLAIN values in natural units (seconds as float, bytes as int,
# ratio as 0..1 float). Tool adapters (e.g. tc/lami_adapter.py) convert from
# this one contract; --json/--csv emit it directly.

def emit_json(analysis, specs, tables_rows, span):
    import json
    out = {"analysis": analysis, "span_ns": list(span), "tables": []}
    for name, spec in specs.items():
        out["tables"].append({
            "name": name, "title": spec["title"],
            "columns": [{"name": n, "type": t} for n, t in spec["columns"]],
            "rows": tables_rows.get(name, [])})
    print(json.dumps(out, indent=2))

def emit_csv(specs, tables_rows):
    import csv
    w = csv.writer(sys.stdout)
    multi = len(specs) > 1
    for name, spec in specs.items():
        if multi: print(f"# table: {name}")
        w.writerow([n for n, _ in spec["columns"]])
        for r in tables_rows.get(name, []):
            w.writerow(r)
        if multi: print()

def cli_main(argv, analysis, specs, build_tables, text_fn, usage):
    """Standard CLI for the analysis scripts: paths (dirs expand to all CTF
    traces beneath), --json, --csv; default = human-readable text.
    build_tables(dirs) -> ({table_name: rows}, (t0_ns, t1_ns))."""
    mode = "text"; paths = []
    for a in argv:
        if a == "--json":   mode = "json"
        elif a == "--csv":  mode = "csv"
        elif a.startswith("--"):
            print(f"unknown option {a}\n{usage}", file=sys.stderr); return 1
        else:
            paths.append(a)
    if not paths:
        print(usage); return 1
    dirs = expand_dirs(paths)
    if not dirs:
        return 1
    if mode == "text":
        text_fn(dirs); return 0
    tables_rows, span = build_tables(dirs)
    if mode == "json":
        emit_json(analysis, specs, tables_rows, span)
    else:
        emit_csv(specs, tables_rows)
    return 0

def fmt_bytes(n):
    for unit in ("B","KB","MB","GB","TB"):
        if n < 1024 or unit == "TB": return f"{n:.1f} {unit}" if unit!="B" else f"{n} B"
        n /= 1024

def percentile(sorted_vals, p):
    if not sorted_vals: return 0
    k = (len(sorted_vals)-1) * p / 100
    lo = int(k)
    hi = min(lo+1, len(sorted_vals)-1)
    return sorted_vals[lo] + (sorted_vals[hi]-sorted_vals[lo]) * (k-lo)
