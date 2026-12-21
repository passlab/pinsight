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
| `python.cmethod` | a call of `d.get(1)`, a method of a dict |

Each unit runs in seven cases (the MPI and CUDA units in eight, the OpenMP
units in nine):

| Case | What it shows |
|---|---|
| no PInsight | the cost of the operation itself |
| OFF, STANDBY, MONITORING | the cost of PInsight being loaded, in each mode |
| TRACING, then STANDBY (OpenMP units only) | the program starts in TRACING and is switched to STANDBY before the loop. The OpenMP callbacks that TRACING registered stay registered, so this costs more than a program that was in STANDBY all along |
| TRACING, quota used up | a region whose `max_num_traces` is reached: it is no longer traced. This is most of a long run. A session is recording |
| TRACING, no session | every event goes as far as the tracepoint; no session records it |
| TRACING, session | every event is written to a session |
| TRACING, calling context (OpenMP, MPI and CUDA units) | the same with `calling_context = on`: the records carry the node of their calling context, and the stack is walked where a construct or a call begins, unless PInsight knows without a walk that the place is the one of the last record |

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
of `openmp.for.1`, `python.ccall` and `python.cmethod` first run the enclosing
region 20 times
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
2026-12-13. The OpenMP rows are of 2026-12-16, after the change that made a
mode switch take effect at the begin of a region tree; the machine was in use
then, and their times are about 12 % above those of the first run (the
instruction counts are not affected). The Python rows are of 2026-12-18,
after the change that switches a function off in the interpreter when it is
no longer recorded; the machine was busy then (load 7), so their times are
not comparable with the other rows and the instruction counts are the
numbers to read. The MONITORING number of `python.call` was measured once
more that day, after the change that switches the end of a function off in
MONITORING. The Python rows were measured again on 2026-12-19 (load 5),
after the change that takes the callee's name of a C-call record from the
method definition; `python.cmethod` is new with it. Full result:
[`test/overhead/results/Precision5820.csv`](../../test/overhead/results/Precision5820.csv)
(`overhead.py --show` prints its tables).

**Time.** What PInsight adds to one unit, in nanoseconds; in parentheses, as
a percentage of the unit without PInsight:

| Unit | Without PInsight (ns) | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session | Records |
|---|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 162 | 3 (2 %) | 45 (28 %) | 88 (55 %) | 143 (89 %) | 166 (103 %) | 837 (517 %) | 4 |
| `openmp.parallel.4` | 1,013 | 9 (1 %) | 85 (8 %) | 104 (10 %) | 386 (38 %) | 385 (38 %) | 3,344 (330 %) | 26 |
| `openmp.for.1` | 458 | -13 (-3 %) | 31 (7 %) | 35 (8 %) | 148 (32 %) | 166 (36 %) | 1,315 (287 %) | 6 |
| `mpi.sendrecv` | 116 | 5 (4 %) | 6 (5 %) | 26 (23 %) | 34 (29 %) | 35 (30 %) | 359 (310 %) | 2 |
| `cuda.sync` | 390 | -15 (-4 %) | 2 (1 %) | 149 (38 %) | 186 (48 %) | 217 (56 %) | 612 (157 %) | 2 |
| `cuda.launch` (see below) | 4,542 | 351 (8 %) | 596 (13 %) | 550 (12 %) | 898 (20 %) | 1,005 (22 %) | 1,588 (35 %) | 4 |
| `python.call` (busy machine) | 47 | 4 (8 %) | 3 (7 %) | 47 (100 %) | 54 (116 %) | 184 (392 %) | 675 (1,443 %) | 2 |
| `python.ccall` (busy machine) | 31 | 0 (0 %) | 0 (1 %) | 4 (14 %) | 1 (2 %) | 116 (369 %) | 625 (1,990 %) | 2 |
| `python.cmethod` (busy machine) | 51 | -4 (-8 %) | 5 (9 %) | 5 (10 %) | 4 (7 %) | 107 (209 %) | 654 (1,271 %) | 2 |

**Instructions.** The same for instructions in user space:

| Unit | Without PInsight | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session |
|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 1,424 | 0 (0 %) | 378 (27 %) | 730 (51 %) | 1,196 (84 %) | 1,302 (91 %) | 7,327 (515 %) |
| `openmp.for.1` | 4,352 | 0 (0 %) | 237 (5 %) | 237 (5 %) | 1,106 (25 %) | 1,357 (31 %) | 11,145 (256 %) |
| `mpi.sendrecv` | 1,278 | 66 (5 %) | 66 (5 %) | 268 (21 %) | 344 (27 %) | 364 (28 %) | 3,569 (279 %) |
| `cuda.sync` | 3,382 | -26 (-1 %) | 21 (1 %) | 1,522 (45 %) | 1,598 (47 %) | 1,818 (54 %) | 5,358 (158 %) |
| `python.call` | 516 | 0 (0 %) | 0 (0 %) | 513 (99 %) | 577 (112 %) | 1,718 (333 %) | 6,192 (1,200 %) |
| `python.ccall` | 400 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 1,110 (278 %) | 5,909 (1,477 %) |
| `python.cmethod` | 583 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 1,088 (187 %) | 6,231 (1,069 %) |

**OpenMP after a switch to a lower mode.** The case "TRACING, then STANDBY"
against a program that was in STANDBY all along:

| Unit | STANDBY: ns | TRACING, then STANDBY: ns | STANDBY: instructions | TRACING, then STANDBY: instructions |
|---|---|---|---|---|
| `openmp.parallel.1` | 45 (28 %) | 63 (39 %) | 378 (27 %) | 453 (32 %) |
| `openmp.parallel.4` | 85 (8 %) | 143 (14 %) | | |
| `openmp.for.1` | 31 (7 %) | 87 (19 %) | 237 (5 %) | 620 (14 %) |

**With calling context** (2026-12-20, the machine in use; the columns of a
row were measured in the same minutes). What `calling_context = on` adds to
a unit that is traced and recorded:

| Unit | TRACING, session: ns | with calling context: ns | TRACING, session: instructions | with calling context | Stack walks per unit |
|---|---|---|---|---|---|
| `openmp.parallel.1` | 883 | 924 | 8,794 | 9,065 | none: the region is begun again from the same place |
| `openmp.parallel.4` | 3,582 | 3,436 | | | none (the workers take the region's node and hang their own paths under it) |
| `openmp.for.1` | 1,601 | 4,091 | 15,647 | 41,160 | 2 (the loop's begin, its barrier) |
| `mpi.sendrecv` | 525 | 535 | 4,978 | 5,115 | none: the call is made again from the same place |
| `cuda.sync` | 1,035 | 3,332 | 9,157 | 27,877 | 1 |
| `cuda.launch` | 6,812 | 10,006 | | | 2 (the launch, the synchronization) |

How to read these:

- **A walk costs 1.25 microseconds in OpenMP and about 2 in CUDA**, as much
  as six to ten records, whatever the depth of the stack: it stops where
  the stack meets the one the thread had at its last walk. What it costs
  is the frames between PInsight's callback and the program, about 1,200
  instructions each: two of PInsight's own, one or two of the OpenMP
  runtime, five of CUPTI, the CUDA driver and the CUDA runtime.
- **It is paid per construct or call that begins, not per record.** A
  parallel region of 4 threads writes 26 records and walks once at most;
  the end record of a call has the node of its begin record. A library
  that walked at every OpenMP record was measured the same day: 5,426,
  20,153 and 8,717 ns for the three OpenMP units.
- **An MPI call and a parallel region that are made again from the same
  place take no walk.** PInsight knows the frame that makes the call there
  without unwinding (its own wrapper is called by it; OMPT reports it), and
  if it is the frame of the thread's last record, with the same callers at
  the same call sites, the node is the same. That is the whole of these
  units, which do one thing in a loop: 10 ns per MPI call and 40 ns per
  region. The first call from a place, and a call after a record from
  another place, walk: a program that alternates between two call paths
  walks at each. A compiler that unrolls a loop of calls makes two call
  sites of one, which take turns.
- **A worksharing loop and a CUDA call always walk.** PInsight is not told
  the frame that makes the call there.

With the key off (the default) an OpenMP record costs what it cost before
2026-12-20: it has the field `calling_context` and no longer has
`omp_team_num`, which was 0 in every record of an OpenMP thread.
`openmp.parallel.1` with a session: 8,740 instructions before, 8,794 now;
`openmp.for.1`: 15,497 and 15,647. A region that is not recorded: 2,609
and 2,622 with the quota used up, 2,715 and 2,739 without a session. An
MPI and a CUDA record have one field more than before: `mpi.sendrecv` with
a session went from 4,827 to 4,978 instructions for its two records,
`cuda.sync` from 8,821 to 9,157; without a session they are unchanged
(1,622 and 1,628; 5,199 and 5,200). The rows of these units in the two
tables above are from before the field.

**What a field costs.** A program that writes LTTng records of 1 to 12
integer fields and nothing else: 946 instructions for a record of one
field, 1,176 for 4, 1,462 for 8, 1,753 for 12. That is about 870
instructions per record and 73 per field; each field is a call of its own
into LTTng's buffer code. Eight numbers written as one array field cost
963, as much as one field. The four records of `openmp.parallel.1` have 38
fields, about 2,770 of the 6,060 instructions the records cost. With
`calling_context` added and nothing removed the unit was 9,072
instructions.

How to read it:

- **The percentages are those of the worst case.** The units are as small as
  an operation of the domain can be: an empty function, a region that adds
  one to a counter. A program whose regions do work has the same added
  nanoseconds per event on a larger base: a parallel region that runs for 10
  microseconds and is no longer traced loses 143 ns, about 1.4 %, not 89 %.
- **OFF costs nothing in OpenMP, Python and CUDA's runtime calls, and a few
  instructions in MPI** (the wrapper and one test of the mode). With OpenMP
  OFF when the program starts, PInsight does not attach to the OpenMP
  runtime. STANDBY costs nothing in Python and CUDA.
- **Most of OpenMP's STANDBY is not PInsight's.** An OpenMP tool that
  registers no callback at all costs 337 instructions per region and 237 per
  worksharing loop: it is what the OpenMP runtime does once any tool is
  attached. PInsight adds 41 per region (the `parallel_begin` callback, which
  it needs so that a switch to a higher mode can take effect) and nothing
  per loop.
- **A program that was traced and then put to STANDBY pays for the callbacks
  that stay registered**: 75 instructions per region and 383 per worksharing
  loop more than a program that was in STANDBY all along. The OpenMP runtime
  calls every registered callback, and each returns after one test.
- **A record costs 150 to 200 ns** (1,500 to 1,800 instructions) in OpenMP,
  MPI and CUDA, and about 210 to 250 ns in Python, for a function (2,240
  instructions) and for a C call (2,400). A C-call record was 3,990
  instructions, about 380 ns, until 2026-12-19: PInsight read the callee's
  `__qualname__` for every record, which makes two string objects in the
  interpreter. The name is now taken from the method definition and the
  type, and it is the same name. A recorded call of `len()` went from 9,492
  to 6,309 instructions (1,102 to 691 ns in one comparison on the same day),
  a call of a method (`d.get(1)`) from 8,933 to 6,814.
- **A region that is no longer traced still costs** 34 ns per MPI call, 125
  ns per parallel region, 186 ns per CUDA call: the callback runs, finds the
  region and decides. In CUDA most of this is already there in MONITORING.
- **A Python function that is no longer traced costs nothing.** PInsight
  switches it off in the interpreter, which then stops calling PInsight for
  it (`python_trace_config.md`, section 1.2). `python.ccall` shows it: with
  the quota used up, a call of `len()` takes the 400 instructions it takes
  without PInsight (1,415 before the change). The 577 instructions that
  remain in `python.call` are not the empty function's, which is off: they
  are the call event of the loop around it, a function that is still
  recorded with C-call records on, and the interpreter reports every call
  such a function makes. With C-call records off, or once the calling
  function is off too, they are gone. Before the change the row was 1,533.
- **MONITORING costs one callback per Python call, not two.** The mode
  counts the calls of a function, which needs the begin of a call and not
  its end, so PInsight switches the end of a function off in the interpreter
  at the function's first call. A call of an empty function: 513
  instructions more than without PInsight (1,007 before the change). In a
  profile of that run about two thirds of the 513 are the interpreter's own
  work to report the event; the rest is PInsight's callback, which finds
  the function and counts.
- **The switch-off has a price where the callback still runs**: each
  callback looks up PInsight's record of the function, 30 to 50
  instructions. Per call: 150 more when the call is recorded (6,558 to
  6,708), 50 to 65 more for a recorded call of `len()` (9,438 to about
  9,500, before the callee name was made cheaper).

How far to trust a number:

- **Instructions**: two full runs of the same build differed by at most 1
  instruction per unit in OpenMP, MPI and Python, and by up to 50 in CUDA
  (the CUDA runtime has threads of its own).
- **Time**: the lowest of five runs differed by 1 to 5 % between full runs.
  Within a case the slowest run was up to 40 % above the lowest, most often
  one slow run among the five; the frequency governor made no visible
  difference to either (the same build under `powersave` and under
  `performance`).
- **The same instructions can take a different time.** On an Intel
  processor that lowers its clock when wide vector instructions are used
  (the Xeon W-2133 of these measurements is one), a program can run 7 to 8 %
  slower with the same instructions and the same cycles. It was seen in one
  Python example with functions switched off, in every run, and went away
  when one unused function was added to the script; the cause was not
  found. Before a time difference below 10 % on such a machine is taken as
  PInsight's, compare the instruction counts, and look at the share of
  cycles at the lower clock:
  `perf stat -e core_power.lvl0_turbo_license,core_power.lvl1_turbo_license`.
- **`cuda.launch` is the exception.** The time of a launch without PInsight
  was between 4.5 and 7.6 microseconds from one run of the script to the
  next, which is more than what PInsight adds in any case but the last. Take
  its row as "PInsight adds on the order of one microsecond to a traced
  launch"; differences between its cases below one microsecond mean nothing.

The numbers are those of small operations called in a tight loop. What a
program loses is the number of its events times these costs;
[domain_trace_modes.md](domain_trace_modes.md) has measurements of whole
applications.
