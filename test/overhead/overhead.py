#!/usr/bin/env python3
"""The cost of PInsight per event, for each domain and each mode.

A unit is one small operation of a domain (a parallel region, an MPI call, a
CUDA call, a Python call). A unit program runs the unit N times in a loop and
prints the time of the loop. This script runs every unit in seven cases:

    no PInsight               the floor
    OFF, STANDBY, MONITORING  the cost of being loaded, in each mode
    TRACING, then STANDBY     (OpenMP only, an eighth case) the program starts
                              in TRACING and is switched to STANDBY before the
                              loop: the callbacks that TRACING registered stay
                              registered, so this is not the cost of STANDBY
    TRACING, quota used up    a region that is no longer traced
                              (max_num_traces reached, session on)
    TRACING, no session       the cost up to the tracepoint
    TRACING, session          the cost with the records written
    TRACING, calling context  (OpenMP, MPI, CUDA) the same with calling_context =
                              on: the records carry the node of their calling
                              context, and a construct's begin walks the stack

and prints, per unit and case:

    ns/unit      time of the loop / N, the lowest of the runs (and the spread)
    instr/unit   user-space instructions, counted with `perf stat` for the
                 whole run at N and at N/2: (I(N) - I(N/2)) / (N/2), so start
                 and end of the program cancel. Units with several threads
                 have no instruction count (idle threads spin).
    rec/unit     records per unit, counted in the traces of the same runs
    +ns, +instr  the overhead: what the case has more than 'no PInsight'
    +%           the overhead as a percentage of the unit without PInsight.
                 The units are small on purpose (an empty function, an empty
                 region), so the percentage is that of the worst case: a
                 program whose regions do work has the same +ns per event on
                 a larger base.

It is not a test: the numbers depend on the machine. Run it before and after
a change to a path that runs per event and compare the two results:

    overhead.py --csv before.csv                 (on the old build)
    overhead.py --csv after.csv                  (on the new build)
    overhead.py --compare before.csv after.csv
    overhead.py --show before.csv                (the tables of a result)

Usage: overhead.py [options] [unit or domain ...]      default: every unit
       overhead.py --list
  env: PINSIGHT_LIB  libpinsight.so (default ../../build/libpinsight.so); the
                     Python units need the pinsight package next to it
       CLANG         C compiler with OpenMP that uses libomp (default clang)
       MPICC         default mpicc; it is made to use $CLANG
       MPIRUN        launcher prefix of the MPI unit, e.g. "mpirun -np 1"
                     (default: none, the program runs as an MPI singleton)
       NVCC          default nvcc
       PYTHON        default python3
The session of the cases with one writes to /dev/shm (LTTNG_HOME is honoured);
no other recording session may exist while the script runs.
"""
import argparse
import csv
import os
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SESSION = f"pinsight-overhead-{os.getpid()}"
QUOTA = 10  # max_num_traces of the case 'quota'
# The domains with the case 'lowered': those in which a program that was
# traced and then switched to STANDBY does not cost what STANDBY costs.
LOWERED_DOMAINS = ("OpenMP",)
# The domains with the case 'context': those whose records can carry a
# calling context.
CONTEXT_DOMAINS = ("OpenMP", "MPI", "CUDA")
PROVIDERS = ["pinsight_enter_exit", "pinsight_manifest", "pinsight_thread",
             "pinsight_cct",
             "ompt_pinsight", "pmpi_pinsight", "cupti_pinsight",
             "roctracer_pinsight", "pysysmon_pinsight"]

CASES = [  # key, title, mode, session
    ("none", "no PInsight", None, False),
    ("off", "OFF", "OFF", False),
    ("standby", "STANDBY", "STANDBY", False),
    ("lowered", "TRACING, then STANDBY", "TRACING", False),
    ("monitoring", "MONITORING", "MONITORING", False),
    ("quota", "TRACING, quota used up", "TRACING", True),
    ("nosession", "TRACING, no session", "TRACING", False),
    ("session", "TRACING, session", "TRACING", True),
    ("context", "TRACING, calling context", "TRACING", True),
]


class Unit:
    def __init__(self, key, domain, title, prog, arg, n, n_session, env=None,
                 pin=True, instr=True):
        self.key, self.domain, self.title = key, domain, title
        self.prog, self.arg = prog, arg
        self.n, self.n_session = n, n_session  # N without and with records
        self.env = env or {}
        self.pin = pin      # run on one CPU (programs with one thread)
        self.instr = instr  # report instructions


UNITS = [
    Unit("openmp.parallel.1", "OpenMP", "parallel region, 1 thread",
         "ov_openmp", "parallel", 2000000, 400000, {"OMP_NUM_THREADS": "1"}),
    Unit("openmp.parallel.4", "OpenMP", "parallel region, 4 threads",
         "ov_openmp", "parallel", 500000, 100000,
         {"OMP_NUM_THREADS": "4", "OMP_PROC_BIND": "true"},
         pin=False, instr=False),
    Unit("openmp.for.1", "OpenMP",
         "worksharing loop of one iteration in a region, 1 thread",
         "ov_openmp", "for", 1000000, 400000, {"OMP_NUM_THREADS": "1"}),
    Unit("mpi.sendrecv", "MPI", "MPI_Sendrecv of one byte to self",
         "ov_mpi", "sendrecv", 2000000, 400000),
    # CUDA keeps threads of its own: not pinned to one CPU
    Unit("cuda.sync", "CUDA", "cudaDeviceSynchronize()",
         "ov_cuda", "sync", 1000000, 400000, pin=False),
    # no instruction count: the threads of the CUDA runtime work during a launch
    Unit("cuda.launch", "CUDA", "launch of an empty kernel, then a sync",
         "ov_cuda", "launch", 100000, 100000, pin=False, instr=False),
    Unit("python.call", "Python", "call of an empty Python function",
         "ov_python.py", "call", 4000000, 1000000),
    Unit("python.ccall", "Python", "call of len()",
         "ov_python.py", "ccall", 4000000, 1000000),
    Unit("python.cmethod", "Python", "call of d.get(1), a method of a dict",
         "ov_python.py", "cmethod", 4000000, 1000000),
]


def sh(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, **kw)


def out_of(cmd):
    try:
        return sh(cmd).stdout.strip()
    except OSError:
        return ""


class Env:
    """What the machine and the library have; the built unit programs."""

    def __init__(self, args):
        self.lib = os.path.abspath(args.lib)
        self.libdir = os.path.dirname(self.lib)
        self.clang = os.environ.get("CLANG", "clang")
        self.mpicc = os.environ.get("MPICC", "mpicc")
        self.mpirun = shlex.split(os.environ.get("MPIRUN", ""))
        self.nvcc = os.environ.get("NVCC", "nvcc")
        self.python = os.environ.get("PYTHON", "python3")
        self.work = tempfile.mkdtemp(prefix="pinsight-overhead-")
        shm = "/dev/shm" if os.access("/dev/shm", os.W_OK) else self.work
        self.tracedir = tempfile.mkdtemp(prefix="pinsight-overhead-", dir=shm)
        self.cpu = args.cpu if args.cpu is not None else max(os.sched_getaffinity(0))
        self.pin = not args.no_pin and shutil.which("taskset") is not None
        self.bt = shutil.which("babeltrace2")
        self.perf = self.perf_works()
        self.built = {}
        self.missing = {}  # domain -> why its units are skipped
        deps = out_of(["ldd", self.lib])
        syms = out_of(["nm", "-D", "--defined-only", self.lib])
        if "ompt_start_tool" not in syms:
            self.missing["OpenMP"] = "library built without OpenMP"
        elif not shutil.which(self.clang):
            self.missing["OpenMP"] = f"no compiler {self.clang}"
        if " MPI_Sendrecv" not in syms:
            self.missing["MPI"] = "library built without MPI"
        elif not shutil.which(self.mpicc):
            self.missing["MPI"] = f"no compiler {self.mpicc}"
        if "libcupti" not in deps:
            self.missing["CUDA"] = "library built without CUDA"
        elif not shutil.which(self.nvcc):
            self.missing["CUDA"] = f"no compiler {self.nvcc}"
        if not any(f.startswith("_pinsight_python") and f.endswith(".so")
                   for f in os.listdir(self.libdir)):
            self.missing["Python"] = "no Python support next to the library"
        elif sh([self.python, "-c", "import sys; sys.exit(sys.version_info < (3, 12))"]).returncode:
            self.missing["Python"] = f"{self.python} is older than 3.12"

    def perf_works(self):
        if not shutil.which("perf"):
            return False
        r = sh(["perf", "stat", "-x,", "-e", "instructions:u", "--", "true"])
        return r.returncode == 0 and re.search(r"^\d+,", r.stdout, re.M) is not None

    def cupti_dir(self):
        cuda = os.environ.get("CUDA_PATH", "/usr/local/cuda")
        for d in ("/usr/lib/x86_64-linux-gnu", cuda + "/extras/CUPTI/lib64",
                  cuda + "/targets/x86_64-linux/lib"):
            if os.path.exists(d + "/libcupti.so"):
                return d
        return None

    def build(self, unit):
        """Path of the unit's program; None (and a reason) if it cannot be built."""
        if unit.prog in self.built:
            return self.built[unit.prog]
        src = os.path.join(HERE, unit.prog)
        exe = os.path.join(self.work, unit.prog)
        if unit.domain == "Python":
            self.built[unit.prog] = src
            return src
        if unit.domain == "OpenMP":
            cmd = [self.clang, "-fopenmp", "-g", "-O2", "-o", exe, src + ".c"]
        elif unit.domain == "MPI":
            cmd = [self.mpicc, "-g", "-O2", "-o", exe, src + ".c"]
        else:
            cmd = [self.nvcc, "-g", "-O2", "-o", exe, src + ".cu"]
        r = sh(cmd, env=dict(os.environ, OMPI_CC=self.clang, MPICH_CC=self.clang))
        if r.returncode:
            self.missing[unit.domain] = "compile failed: " + (r.stdout.strip().splitlines() or ["?"])[-1]
            exe = None
        self.built[unit.prog] = exe
        return exe

    def cleanup(self):
        sh(["lttng", "destroy", SESSION])
        shutil.rmtree(self.work, ignore_errors=True)
        shutil.rmtree(self.tracedir, ignore_errors=True)


def session_start(env):
    tr = os.path.join(env.tracedir, "tr")
    shutil.rmtree(tr, ignore_errors=True)
    r = sh(["lttng", "create", SESSION, "--output=" + tr])
    if r.returncode:
        raise RuntimeError("lttng create: " + r.stdout.strip())
    sh(["lttng", "enable-channel", "-u", "ch", "--subbuf-size=4M", "--num-subbuf=8", "-s", SESSION])
    for p in PROVIDERS:
        sh(["lttng", "enable-event", "-u", "-c", "ch", "-s", SESSION, p + "_lttng_ust:*"])
    r = sh(["lttng", "start", SESSION])
    if r.returncode:
        raise RuntimeError("lttng start: " + r.stdout.strip())
    return tr


def session_end(env, tr):
    """Destroys the session; returns (records, discarded) of its trace."""
    sh(["lttng", "destroy", SESSION])
    r = sh([env.bt, tr, "--component=sink.utils.counter"])
    shutil.rmtree(tr, ignore_errors=True)
    # the counter prints its counts several times while it reads: the last
    # ones are those of the whole trace
    def last(what):
        found = re.findall(rf"^\s*(\d+) {what} messages", r.stdout, re.M)
        return int(found[-1]) if found else 0  # no record written: no trace
    return last("Event"), last("Discarded event") + last("Discarded packet")


def run_once(env, unit, case, n):
    """One run of the unit program: (ns of the loop, instructions or None,
    records or None). Raises RuntimeError with the reason if the run fails."""
    key, _, mode, session = case
    exe = env.build(unit)
    e = {k: v for k, v in os.environ.items()
         if not k.startswith("PINSIGHT_") and k not in ("LD_PRELOAD", "OMP_TOOL_LIBRARIES")}
    e.update(unit.env)
    cmd = [exe, unit.arg, str(n)]
    if unit.domain == "Python":
        cmd = [env.python] + (["-m", "pinsight"] if mode else []) + cmd
    if unit.domain == "MPI":
        cmd = env.mpirun + cmd
    if mode:
        cfg = os.path.join(env.work, "config.txt")
        with open(cfg, "w") as f:
            f.write(f"[{unit.domain}.tracing]\n    trace_mode = {mode}\n")
            if key == "context":
                f.write("    calling_context = on\n")
            if key == "quota":
                f.write(f"[Lexgion({unit.domain}).default]\n    max_num_traces = {QUOTA}\n")
        e["PINSIGHT_CONFIG_FILE"] = cfg
        if key == "lowered":  # the unit program switches before its loop
            e["OV_SWITCH_TO"] = "STANDBY"
        if unit.domain == "OpenMP":
            e["OMP_TOOL_LIBRARIES"] = env.lib
        else:
            e["LD_PRELOAD"] = env.lib
        if unit.domain == "Python":
            e["PYTHONPATH"] = env.libdir + (os.pathsep + e["PYTHONPATH"] if e.get("PYTHONPATH") else "")
        if unit.domain == "CUDA" and env.cupti_dir():
            e["LD_LIBRARY_PATH"] = env.cupti_dir() + (os.pathsep + e["LD_LIBRARY_PATH"] if e.get("LD_LIBRARY_PATH") else "")
    if unit.pin and env.pin:
        cmd = ["taskset", "-c", str(env.cpu)] + cmd
    perf_out = os.path.join(env.work, "perf.txt")
    if env.perf and unit.instr:
        cmd = ["perf", "stat", "-x,", "-e", "instructions:u", "-o", perf_out, "--"] + cmd
    tr = session_start(env) if session else None
    try:
        r = subprocess.run(cmd, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           text=True, timeout=600)
    except subprocess.TimeoutExpired:
        raise RuntimeError("timeout")
    finally:
        records, discarded = session_end(env, tr) if session else (None, 0)
    m = re.search(r"^OVERHEAD ns=(\d+) n=(\d+)", r.stdout, re.M)
    if r.returncode or not m:
        raise RuntimeError(f"exit {r.returncode}: " + ((r.stderr.strip() or r.stdout.strip()).splitlines() or ["?"])[-1])
    if discarded:
        raise RuntimeError(f"LTTng discarded {discarded} records or packets")
    instr = None
    if env.perf and unit.instr:
        with open(perf_out) as f:
            p = re.search(r"^(\d+),[^,]*,instructions", f.read(), re.M)
        instr = int(p.group(1)) if p else None
    return int(m.group(1)), instr, records


def measure(env, unit, case, reps):
    """A result row (dict) of the unit in the case."""
    key, _, _, session = case
    n = unit.n_session if key in ("session", "context") else unit.n
    row = {"unit": unit.key, "case": key, "n": n}
    try:
        full = [run_once(env, unit, case, n) for _ in range(reps)]
        # at N/2: for the instructions and the records of N/2 units
        half = [run_once(env, unit, case, n // 2) for _ in range(min(reps, 2))] \
            if (env.perf and unit.instr) or session else []
    except RuntimeError as ex:
        row["error"] = str(ex)
        return row
    ns = sorted(r[0] / n for r in full)
    row["ns"], row["ns_median"], row["ns_max"] = ns[0], statistics.median(ns), ns[-1]
    d = n - n // 2
    if half and full[0][1] is not None and half[0][1] is not None:
        row["instr"] = (min(r[1] for r in full) - min(r[1] for r in half)) / d
    if session:
        row["records"] = (full[0][2] - half[0][2]) / d
    return row


FIELDS = ["unit", "case", "n", "ns", "ns_median", "ns_max", "instr", "records", "error"]


def fmt(v, digits=1, sign=False):
    if v is None or v == "":
        return "-"
    v = round(float(v), digits) + 0.0  # + 0.0: no '-0'
    return f"{v:{'+' if sign and v else ''},.{digits}f}"


def pct(v, base):
    """v as a percentage over base, e.g. '+85%'."""
    if v is None or not base:
        return "-"
    p = round(100 * (v - base) / base)
    return f"{p:+,d}%" if p else "0%"


def print_unit(key, title, rows):
    """The table of one unit. The overhead of a case is what it has more than
    the case without PInsight: absolute (+ns, +instr) and as a percentage of
    the cost of the unit without PInsight (+%)."""
    print(f"\n{key}: {title}")
    print(f"  {'case':<24}{'ns/unit':>10}{'+ns':>10}{'+%':>8}{'spread':>8}"
          f"{'instr/unit':>12}{'+instr':>10}{'+%':>8}{'rec/unit':>10}")
    base = next((r for r in rows if r["case"] == "none" and "error" not in r), {})
    for r in rows:
        title = next((c[1] for c in CASES if c[0] == r["case"]), r["case"])
        if "error" in r:
            print(f"  {title:<24}  failed: {r['error']}")
            continue
        first = r["case"] == "none"
        bns, bin_ = base.get("ns"), base.get("instr")
        ns, instr = r["ns"], r.get("instr")
        dns = None if first or bns is None else ns - bns
        din = None if first or bin_ is None or instr is None else instr - bin_
        spread = f"{100 * (r['ns_max'] - ns) / ns:.0f}%"
        print(f"  {title:<24}{fmt(ns):>10}{fmt(dns, sign=True):>10}"
              f"{pct(None if dns is None else ns, bns):>8}{spread:>8}"
              f"{fmt(instr, 0):>12}{fmt(din, 0, True):>10}"
              f"{pct(None if din is None else instr, bin_):>8}{fmt(r.get('records'), 2):>10}")


def show(path):
    """Prints the tables of a result file."""
    info, rows = read_csv(path)
    print("PInsight overhead per event")
    for k, v in info.items():
        print(f"  {k:<14}{v}")
    for r in rows:
        for k in ("ns", "ns_median", "ns_max", "instr", "records"):
            if k in r:
                r[k] = float(r[k])
    titles = {u.key: u.title for u in UNITS}
    for key in dict.fromkeys(r["unit"] for r in rows):
        print_unit(key, titles.get(key, ""), [r for r in rows if r["unit"] == key])


def machine_info(env, note):
    def first(path, pat):
        try:
            with open(path) as f:
                m = re.search(pat, f.read(), re.M)
            return m.group(1).strip() if m else "?"
        except OSError:
            return "?"
    # the commit of the source tree the library is in (its build directory is
    # in the tree); unknown for a library somewhere else
    r = sh(["git", "-C", env.libdir, "rev-parse", "--short", "HEAD"])
    commit = r.stdout.strip() if r.returncode == 0 else "unknown"
    if r.returncode == 0 and out_of(["git", "-C", env.libdir, "status", "--porcelain", "--untracked-files=no"]):
        commit += "+changes"
    info = {"note": note} if note else {}
    info.update({
        "date": time.strftime("%Y-%m-%d"),
        "commit": commit,
        "library": os.path.relpath(env.lib, ROOT) if env.lib.startswith(ROOT + os.sep) else env.lib,
        "build": first(os.path.join(env.libdir, "CMakeCache.txt"), r"^CMAKE_BUILD_TYPE:\w+=(.*)$"),
        "cpu": first("/proc/cpuinfo", r"^model name\s*:\s*(.*)$"),
        "governor": first("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", r"^(.*)$"),
        "pinned_to_cpu": str(env.cpu) if env.pin else "no",
        "lttng": out_of(["lttng", "--version"]).split(" - ")[0],
        "instructions": "perf stat" if env.perf else "not available",
    })
    return info


def read_csv(path):
    info, rows = {}, []
    with open(path) as f:
        lines = f.readlines()
    for ln in lines:
        if ln.startswith("# ") and "=" in ln:
            k, v = ln[2:].rstrip("\n").split("=", 1)
            info[k] = v
    for r in csv.DictReader(ln for ln in lines if not ln.startswith("#")):
        rows.append({k: v for k, v in r.items() if v != ""})
    return info, rows


def write_csv(path, info, rows):
    with open(path, "w", newline="") as f:
        for k, v in info.items():
            f.write(f"# {k}={v}\n")
        w = csv.DictWriter(f, FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow({k: (f"{v:.2f}" if isinstance(v, float) else v) for k, v in r.items()})


def compare(a_path, b_path):
    ia, ra = read_csv(a_path)
    ib, rb = read_csv(b_path)
    for name, info in (("before", ia), ("after", ib)):
        print(f"{name + ':':<8}{info.get('commit', '?')}  {info.get('build', '?')}  {info.get('cpu', '?')}  {info.get('date', '?')}"
              + (f"  ({info['note']})" if info.get("note") else ""))
    b = {(r["unit"], r["case"]): r for r in rb}
    unit = None
    for r in ra:
        o = b.get((r["unit"], r["case"]))
        if o is None:
            continue
        if r["unit"] != unit:
            unit = r["unit"]
            print(f"\n{unit}")
            print(f"  {'case':<24}{'ns before':>10}{'after':>10}{'change':>10}{'instr before':>14}{'after':>10}{'change':>10}")
        title = next((c[1] for c in CASES if c[0] == r["case"]), r["case"])
        if "error" in r or "error" in o:
            print(f"  {title:<24}  failed in one of the two")
            continue
        dn = float(o["ns"]) - float(r["ns"])
        di = float(o["instr"]) - float(r["instr"]) if "instr" in r and "instr" in o else None
        print(f"  {title:<24}{fmt(r['ns']):>10}{fmt(o['ns']):>10}{fmt(dn, sign=True):>10}"
              f"{fmt(r.get('instr'), 0):>14}{fmt(o.get('instr'), 0):>10}{fmt(di, 0, True):>10}")


def main():
    ap = argparse.ArgumentParser(description="The cost of PInsight per event, for each domain and mode.",
                                 epilog="See the top of this file for the cases, the columns and the environment variables.")
    ap.add_argument("units", nargs="*", help="unit keys or domains (default: all); see --list")
    ap.add_argument("--list", action="store_true", help="list the units and exit")
    ap.add_argument("--lib", default=os.environ.get("PINSIGHT_LIB", os.path.join(ROOT, "build", "libpinsight.so")))
    ap.add_argument("--cases", help="comma-separated case keys (default: all): " + ",".join(c[0] for c in CASES))
    ap.add_argument("--reps", type=int, default=5, help="runs per case at N (default 5)")
    ap.add_argument("--quick", action="store_true", help="one run per case")
    ap.add_argument("--csv", metavar="FILE", help="also write the numbers to FILE")
    ap.add_argument("--compare", nargs=2, metavar=("BEFORE", "AFTER"), help="compare two CSV files and exit")
    ap.add_argument("--show", metavar="FILE", help="print the tables of a CSV file and exit")
    ap.add_argument("--note", help="a line for the header of the result, e.g. what the build is")
    ap.add_argument("--cpu", type=int, help="CPU for the programs with one thread (default: the highest allowed)")
    ap.add_argument("--no-pin", action="store_true", help="do not pin programs with one thread to a CPU")
    args = ap.parse_args()

    if args.compare:
        compare(*args.compare)
        return 0
    if args.show:
        show(args.show)
        return 0
    if args.list:
        for u in UNITS:
            print(f"{u.key:<20}{u.title}  (N = {u.n:,}; with records {u.n_session:,})")
        return 0
    want = [w.lower() for w in args.units]
    units = [u for u in UNITS if not want or u.key in want or u.domain.lower() in want]
    unknown = [w for w in want if not any(w in (u.key, u.domain.lower()) for u in UNITS)]
    cases = [c for c in CASES if not args.cases or c[0] in args.cases.split(",")]
    if unknown or not units or not cases:
        sys.exit(f"nothing to run (unknown: {' '.join(unknown)}); see --list")
    if not os.path.exists(args.lib):
        sys.exit(f"missing {args.lib}")
    if not shutil.which("lttng") or not shutil.which("babeltrace2"):
        sys.exit("lttng and babeltrace2 are needed")
    if "Currently no available recording session" not in out_of(["lttng", "list"]):
        sys.exit("a recording session exists (lttng list): its events would be recorded in the "
                 "cases without a session. Destroy it first.")

    env = Env(args)
    reps = 1 if args.quick else args.reps
    info = machine_info(env, args.note)
    print("PInsight overhead per event")
    for k, v in info.items():
        print(f"  {k:<14}{v}")
    if info["build"].lower() == "debug":
        print("  WARNING: a Debug build is not optimized; its numbers are not PInsight's cost")
    rows = []
    try:
        for u in units:
            if u.domain not in env.missing:
                env.build(u)
            if u.domain in env.missing:
                print(f"\n{u.key}: skipped ({env.missing[u.domain]})")
                continue
            urows = []
            for c in cases:
                if c[0] == "context" and u.domain not in CONTEXT_DOMAINS:
                    continue
                if c[0] == "lowered" and u.domain not in LOWERED_DOMAINS:
                    continue
                print(f"  {u.key}: {c[1]} ...", end="\r", file=sys.stderr, flush=True)
                urows.append(measure(env, u, c, reps))
            print(" " * 70, end="\r", file=sys.stderr, flush=True)
            print_unit(u.key, u.title, urows)
            rows += urows
    finally:
        env.cleanup()
    if args.csv:
        write_csv(args.csv, info, rows)
        print(f"\nwritten: {args.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
