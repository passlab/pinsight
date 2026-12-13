# What PInsight Costs per Event

`test/overhead/overhead.py` measures what PInsight adds to one event of each
domain in each trace mode. It is run before and after every change to code
that runs per event, and it is how to find out what PInsight costs on your
own machine.

## What is measured

A *unit* is one small operation of a domain. A unit program runs it N times
in a loop.

| Unit | Operation |
|---|---|
| `openmp.parallel.1`, `openmp.parallel.4` | a parallel region whose threads each add one to a counter, with 1 and with 4 threads |
| `openmp.for.1` | a worksharing loop of one iteration inside a parallel region, 1 thread |
| `mpi.sendrecv` | `MPI_Sendrecv` of one byte from a rank to itself |
| `cuda.sync` | `cudaDeviceSynchronize()` with nothing pending |
| `cuda.launch` | the launch of an empty kernel, then a `cudaDeviceSynchronize()` |
| `python.call` | a call of an empty Python function |
| `python.ccall` | a call of `len()` |

Each unit runs in seven cases:

| Case | What it shows |
|---|---|
| no PInsight | the cost of the operation itself |
| OFF, STANDBY, MONITORING | the cost of PInsight being loaded, in each mode |
| TRACING, quota used up | a region whose `max_num_traces` is reached: it is no longer traced. This is most of a long run. A session is recording |
| TRACING, no session | every event goes as far as the tracepoint; no session records it |
| TRACING, session | every event is written to a session |

Two numbers per unit and case:

- **ns/unit**: the program times its loop; the lowest of five runs, divided
  by N. `spread` is how far the slowest run was above the lowest.
- **instr/unit**: instructions in user space, counted with `perf stat` for
  the whole program at N and at N/2. The difference divided by N/2 is the
  cost of one unit; the start and the end of the program cancel. This number
  hardly changes from run to run (see below), so it is the one to compare
  between two builds. Units whose program has working threads besides the
  measured one (`openmp.parallel.4`, `cuda.launch`) have no instruction
  count.

`+ns` and `+instr` are what a case has more than "no PInsight"; `+%` is the
same as a percentage of the unit without PInsight.

`rec/unit` is the number of records one unit writes, counted in the traces
of the same runs. A run in which LTTng discarded a record is reported as
failed.

The records of a worksharing loop follow the decision of the parallel region
around it, and those of a C call the decision of the Python function that
makes it. So that "quota used up" means the same for every unit, the programs
of `openmp.for.1` and `python.ccall` first run the enclosing region 20 times
(the quota of the case is 10).

## Running it

```bash
cd test/overhead
PINSIGHT_LIB=/path/to/libpinsight.so ./overhead.py            # every unit, about 10 minutes
./overhead.py python mpi.sendrecv                             # some domains or units
./overhead.py --quick                                         # one run per case
./overhead.py --list                                          # the units and their N
```

A unit is skipped, with the reason, when the library was built without its
domain or the machine has no compiler for it. The script needs `lttng` and
`babeltrace2`; instruction counts need a `perf` that may count user-space
instructions. No other recording session may exist while it runs. It changes
no system setting; the header of its output shows the CPU frequency governor.

Environment variables: `PINSIGHT_LIB` (default `build/libpinsight.so`),
`CLANG`, `MPICC`, `NVCC`, `PYTHON`, and `MPIRUN` (a launcher prefix such as
`"mpirun -np 1"` where an MPI program cannot start without one).

### Before and after a change

```bash
./overhead.py --csv before.csv          # with the old build
./overhead.py --csv after.csv           # with the new build
./overhead.py --compare before.csv after.csv
```

`--compare` prints time and instructions of the two files side by side with
the change. `--show FILE` prints the tables of a result file. `--note TEXT`
puts a line into the header of a result.

`test/overhead/results/` holds one result per machine for the current code.
It is updated in the commit of a change that moves a number, so the history
of the file is the history of the cost.

## The numbers of the current code

Machine: Intel Xeon W-2133 (3.6 GHz, governor `performance`), TITAN RTX,
LTTng 2.13.11, Open MPI 4.1.6, CPython 3.14, clang 21; build
`RelWithDebInfo` with OpenMP, MPI, CUDA and Python; commit `f82a6ba`,
2026-12-13. Full result:
[`test/overhead/results/Precision5820.csv`](../../test/overhead/results/Precision5820.csv)
(`overhead.py --show` prints its tables).

**Time.** What PInsight adds to one unit, in nanoseconds; in parentheses, as
a percentage of the unit without PInsight:

| Unit | Without PInsight (ns) | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session | Records |
|---|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 142 | 35 (25 %) | 34 (24 %) | 75 (53 %) | 125 (88 %) | 136 (96 %) | 738 (519 %) | 4 |
| `openmp.parallel.4` | 930 | 38 (4 %) | 36 (4 %) | 85 (9 %) | 293 (31 %) | 246 (27 %) | 2,075 (223 %) | 26 |
| `openmp.for.1` | 370 | 29 (8 %) | 30 (8 %) | 29 (8 %) | 127 (34 %) | 163 (44 %) | 1,146 (310 %) | 6 |
| `mpi.sendrecv` | 116 | 5 (4 %) | 6 (5 %) | 26 (23 %) | 34 (29 %) | 35 (30 %) | 359 (310 %) | 2 |
| `cuda.sync` | 390 | -15 (-4 %) | 2 (1 %) | 149 (38 %) | 186 (48 %) | 217 (56 %) | 612 (157 %) | 2 |
| `cuda.launch` (see below) | 4,542 | 351 (8 %) | 596 (13 %) | 550 (12 %) | 898 (20 %) | 1,005 (22 %) | 1,588 (35 %) | 4 |
| `python.call` | 40 | 0 (1 %) | 0 (0 %) | 74 (185 %) | 126 (318 %) | 131 (331 %) | 549 (1,383 %) | 2 |
| `python.ccall` | 31 | 0 (1 %) | 0 (1 %) | 1 (2 %) | 82 (263 %) | 93 (300 %) | 858 (2,766 %) | 2 |

**Instructions.** The same for instructions in user space:

| Unit | Without PInsight | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session |
|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 1,425 | 337 (24 %) | 337 (24 %) | 731 (51 %) | 1,264 (89 %) | 1,370 (96 %) | 7,401 (519 %) |
| `openmp.for.1` | 4,346 | 242 (6 %) | 242 (6 %) | 242 (6 %) | 1,170 (27 %) | 1,420 (33 %) | 11,206 (258 %) |
| `mpi.sendrecv` | 1,278 | 66 (5 %) | 66 (5 %) | 268 (21 %) | 344 (27 %) | 364 (28 %) | 3,569 (279 %) |
| `cuda.sync` | 3,382 | -26 (-1 %) | 21 (1 %) | 1,522 (45 %) | 1,598 (47 %) | 1,818 (54 %) | 5,358 (158 %) |
| `python.call` | 516 | 0 (0 %) | 0 (0 %) | 931 (180 %) | 1,541 (299 %) | 1,569 (304 %) | 6,045 (1,172 %) |
| `python.ccall` | 400 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 1,015 (254 %) | 1,048 (262 %) | 9,042 (2,261 %) |

How to read it:

- **The percentages are those of the worst case.** The units are as small as
  an operation of the domain can be: an empty function, a region that adds
  one to a counter. A program whose regions do work has the same added
  nanoseconds per event on a larger base: a Python function that runs for 10
  microseconds and is no longer traced loses 126 ns, about 1 %, not 318 %.
- **OFF and STANDBY cost nothing in Python and in CUDA's runtime calls, and a
  few instructions in MPI** (the wrapper and one test of the mode).
- **The OpenMP numbers in OFF and STANDBY are not PInsight's.** An OpenMP
  tool that registers no callback at all costs the same 337 and 242
  instructions: it is what the OpenMP runtime does once any tool is attached.
- **A record costs 150 to 200 ns** (1,500 to 1,800 instructions) in OpenMP,
  MPI and CUDA, about 210 ns in a Python function, and about 380 ns for a
  Python C call.
- **A region that is no longer traced still costs** 34 ns per MPI call, 125
  ns per parallel region, 126 ns per Python call, 186 ns per CUDA call: the
  callback runs, finds the region and decides. In Python and CUDA most of
  this is already there in MONITORING.

How far to trust a number:

- **Instructions**: two full runs of the same build differed by at most 1
  instruction per unit in OpenMP, MPI and Python, and by up to 50 in CUDA
  (the CUDA runtime has threads of its own).
- **Time**: the lowest of five runs differed by 1 to 5 % between full runs.
  Within a case the slowest run was up to 40 % above the lowest, most often
  one slow run among the five; the frequency governor made no visible
  difference to either (the same build under `powersave` and under
  `performance`).
- **`cuda.launch` is the exception.** The time of a launch without PInsight
  was between 4.5 and 7.6 microseconds from one run of the script to the
  next, which is more than what PInsight adds in any case but the last. Take
  its row as "PInsight adds on the order of one microsecond to a traced
  launch"; differences between its cases below one microsecond mean nothing.

The numbers are those of small operations called in a tight loop. What a
program loses is the number of its events times these costs;
[domain_trace_modes.md](domain_trace_modes.md) has measurements of whole
applications.
