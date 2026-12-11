#!/usr/bin/env python3
# The threads of a PInsight trace: one line per thread, with what PInsight
# knows about it and how many records it wrote.
#
#   usage: python3 thread_table.py [--json|--csv] <trace_dir> [<trace_dir> ...]
#          (pass every node's trace dir of one run; they are time-merged)
#
# A thread is (host, pid, tid): tid is the OS thread id, the field every
# record carries. What PInsight knows about a thread comes from its
# thread_info records (provider pinsight_thread_lttng_ust; enable it in the
# session, scripts/trace.sh does): its role (application, or utility for
# PInsight's own threads), whether it is the main thread, and the domains
# that have used it, with the domain's own number of the thread where it has
# one (OpenMP:3, Python:2). A thread that has records but no thread record
# (a session without that provider) is listed with what its records show.
#
# Columns:
#   num      the thread's number in its process, by first appearance (0, 1,
#            ...). For reading the table: OS thread ids differ from run to run
#   label    a short name: main, Python 2, OpenMP 3, MPI, CUDA, HIP, PInsight,
#            thread (pinsight_reader.thread_label)
#   start_s, end_s   first and last record of the thread, seconds from the
#            first record of the trace; end is the exit record when there is
#            one ("exited" says which)
#   records  per provider, e.g. ompt:120 pmpi:6. A stack sample counts for
#            the thread it was taken of.
#
# TraceCompass integration lives in tc/ (adapters + wrapper), NOT here.
import sys
from collections import defaultdict
from pinsight_reader import events, ThreadTable, thread_label

def analyze(dirs):
    table = ThreadTable()
    counts = defaultdict(lambda: defaultdict(int))  # id(life) -> provider -> n
    last = {}                                       # id(life) -> t_ns
    t0 = t1 = None
    for ev in events(dirs):
        if t0 is None: t0 = ev.t_ns
        t1 = ev.t_ns
        if ev.provider == "pinsight_thread":
            table.add(ev)
            life = table.life_of(ev.host, ev.i("pid"), ev.i("tid"))
            if life is not None: last[id(life)] = ev.t_ns
            continue
        tid, pid = ev.i("tid"), ev.i("pid")
        if tid is None or pid is None:
            continue          # a record about the process or a device
        life = table.life_of(ev.host, pid, tid, ev.t_ns)
        counts[id(life)][ev.provider] += 1
        last[id(life)] = ev.t_ns
    rows = []
    for life in table.lives:
        c = counts.get(id(life), {})
        rows.append({
            "host": life["host"], "pid": life["pid"], "num": life["num"],
            "tid": life["tid"], "label": thread_label(life),
            "role": life["role"] or "?",
            "domains": ",".join(n if v is None else f"{n}:{v}"
                                for n, v in sorted(life["domains"].items())),
            "start": (life["first_ns"] - t0) / 1e9,
            "end": ((life["exit_ns"] or last.get(id(life), life["first_ns"])) - t0) / 1e9,
            "exited": 1 if life["exit_ns"] is not None else 0,
            "n": sum(c.values()),
            "records": " ".join(f"{p}:{n}" for p, n in sorted(c.items()))})
    rows.sort(key=lambda x: (x["host"], x["pid"], x["num"]))
    return rows, ((t0 or 0), (t1 or 0))

def print_text(rows):
    print(f"{'host':>14} {'pid':>8} {'num':>3} {'tid':>8}  {'label':<10} {'role':<11} "
          f"{'start(s)':>9} {'end(s)':>9} {'records':>8}  domains | records per provider")
    print("-" * 118)
    proc = None
    for x in rows:
        if proc is not None and proc != (x["host"], x["pid"]):
            print()
        proc = (x["host"], x["pid"])
        end = f"{x['end']:9.3f}" + ("" if x["exited"] else "+")
        print(f"{x['host']:>14} {x['pid']:>8} {x['num']:>3} {x['tid']:>8}  {x['label']:<10} "
              f"{x['role']:<11} {x['start']:9.3f} {end:>10} {x['n']:>7}  "
              f"{x['domains'] or '-'} | {x['records'] or '-'}")
    print("-" * 118)
    procs = len({(x["host"], x["pid"]) for x in rows})
    none = sum(1 for x in rows if x["role"] == "?")
    print(f"{len(rows)} threads in {procs} process(es); '+' after the end time: no exit "
          f"record (the main thread, or alive when the trace ended)")
    if none:
        print(f"{none} thread(s) without a thread record: enable pinsight_thread_lttng_ust "
              f"in the session to get role and domains")

# neutral table contract (see pinsight_reader.py: --json/--csv + adapters)
TITLE = "PInsight: threads of the run"
DESCRIPTION = "One row per thread: identity, role, domains, life span, records"
TABLE_SPECS = {
    "threads": {"title": "Threads", "columns": [
        ("host","string"), ("pid","int"), ("num","int"), ("tid","int"),
        ("label","string"), ("role","string"), ("domains","string"),
        ("start_s","duration_s"), ("end_s","duration_s"), ("exited","int"),
        ("records","int"), ("records_per_provider","string")]},
}

def build_tables(dirs):
    rows, span = analyze(dirs)
    data = [[x["host"], x["pid"], x["num"], x["tid"], x["label"], x["role"],
             x["domains"], x["start"], x["end"], x["exited"], x["n"],
             x["records"]] for x in rows]
    return {"threads": data}, span

if __name__ == "__main__":
    from pinsight_reader import cli_main
    sys.exit(cli_main(sys.argv[1:], "thread_table", TABLE_SPECS, build_tables,
                      lambda dirs: print_text(analyze(dirs)[0]),
                      "usage: thread_table.py [--json|--csv] <trace_or_folder>..."))
