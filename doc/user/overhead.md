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

Machine: Intel Xeon W-2133 (3.6 GHz), TITAN RTX, LTTng 2.13.11, Open MPI
4.1.6, CPython 3.14, clang 21; build `RelWithDebInfo` with OpenMP, MPI, CUDA
and Python. Every unit was measured on 2026-12-20, after the records got the
field `calling_context` (governor `powersave`, the machine in use: the times
vary by 5 to 20 % from run to run, the instruction counts by less than
1 %). Full result:
[`test/overhead/results/Precision5820.csv`](../../test/overhead/results/Precision5820.csv)
(`overhead.py --show` prints its tables).

On 2026-12-21 a field that was always 0 was taken out of `work_begin`,
`masked_begin` and the four join-barrier records (`parallel_join_sync_*`).
The two recorded cases of `openmp.for.1` were measured again, against the
code just before the change: 81 instructions fewer in both, 15,605 with a
session and 16,822 with calling context (the full run had 15,686 and
16,901). The tables below use these two numbers (in the table of
instructions, 11,253 more than without PInsight); the other columns of the
row, and the result file, are from the full run. `openmp.parallel.4` writes
16 join records per region: about 1,170 instructions fewer per region by the
cost of a field ("What a field costs" below). That was not measured: the
script counts no instructions for this unit, and its time moves by more
than that from run to run.

**Time.** What PInsight adds to one unit, in nanoseconds; in parentheses, as
a percentage of the unit without PInsight:

| Unit | Without PInsight (ns) | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session | Records |
|---|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 152 | -8 (-6 %) | 30 (20 %) | 67 (44 %) | 113 (75 %) | 121 (80 %) | 727 (479 %) | 4 |
| `openmp.parallel.4` | 875 | 25 (3 %) | 143 (16 %) | 175 (20 %) | 429 (49 %) | 396 (45 %) | 2,431 (278 %) | 26 |
| `openmp.for.1` | 398 | -5 (-1 %) | 9 (2 %) | 8 (2 %) | 109 (27 %) | 135 (34 %) | 1,128 (283 %) | 6 |
| `mpi.sendrecv` | 124 | 3 (3 %) | 3 (2 %) | 29 (23 %) | 32 (26 %) | 37 (30 %) | 408 (329 %) | 2 |
| `cuda.sync` | 388 | 0 (0 %) | 35 (9 %) | 180 (46 %) | 194 (50 %) | 243 (63 %) | 664 (171 %) | 2 |
| `cuda.launch` (see below) | 5,138 | 80 (2 %) | 585 (11 %) | 843 (16 %) | 793 (15 %) | 1,096 (21 %) | 1,611 (31 %) | 4 |
| `python.call` | 40 | 3 (7 %) | 0 (0 %) | 41 (102 %) | 50 (123 %) | 147 (364 %) | 577 (1,427 %) | 2 |
| `python.ccall` | 31 | 1 (4 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 93 (294 %) | 530 (1,684 %) | 2 |
| `python.cmethod` | 47 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 91 (194 %) | 559 (1,188 %) | 2 |

**Instructions.** The same for instructions in user space:

| Unit | Without PInsight | OFF | STANDBY | MONITORING | TRACING, quota used up | TRACING, no session | TRACING, session |
|---|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 1,424 | 0 (0 %) | 378 (27 %) | 725 (51 %) | 1,198 (84 %) | 1,315 (92 %) | 7,370 (518 %) |
| `openmp.for.1` | 4,352 | 0 (0 %) | 237 (5 %) | 237 (5 %) | 1,123 (26 %) | 1,394 (32 %) | 11,253 (259 %) |
| `mpi.sendrecv` | 1,279 | 65 (5 %) | 64 (5 %) | 256 (20 %) | 323 (25 %) | 350 (27 %) | 3,698 (289 %) |
| `cuda.sync` | 3,372 | -19 (-1 %) | -6 (0 %) | 1,524 (45 %) | 1,592 (47 %) | 1,864 (55 %) | 5,613 (166 %) |
| `python.call` | 516 | 0 (0 %) | 0 (0 %) | 513 (99 %) | 575 (111 %) | 1,712 (332 %) | 6,186 (1,199 %) |
| `python.ccall` | 400 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 1,108 (277 %) | 5,907 (1,477 %) |
| `python.cmethod` | 583 | 0 (0 %) | 0 (0 %) | 0 (0 %) | 0 (0 %) | 1,086 (186 %) | 6,229 (1,068 %) |

**OpenMP after a switch to a lower mode.** The case "TRACING, then STANDBY"
against a program that was in STANDBY all along:

| Unit | STANDBY: ns | TRACING, then STANDBY: ns | STANDBY: instructions | TRACING, then STANDBY: instructions |
|---|---|---|---|---|
| `openmp.parallel.1` | 30 (20 %) | 50 (33 %) | 378 (27 %) | 453 (32 %) |
| `openmp.parallel.4` | 143 (16 %) | 200 (23 %) |  |  |
| `openmp.for.1` | 9 (2 %) | 76 (19 %) | 237 (5 %) | 624 (14 %) |

**With calling context.** What `calling_context = on` adds to a unit that
is traced and recorded. The two cases were measured together on
2026-12-21, after PInsight got its own unwinder (the rows "context" of the
CSV), except the instructions of `openmp.for.1`, which are from after the
field was taken out of `work_begin` (see above); the walk with libgcc,
before it, is in the last column:

| Unit | TRACING, session: ns | with calling context: ns | TRACING, session: instructions | with calling context | Stack walks per unit | with calling context, libgcc's walk (2026-12-20) |
|---|---|---|---|---|---|---|
| `openmp.parallel.1` | 865 | 904 | 8,794 | 9,065 | none: the region is begun again from the same place | 902 ns, 9,065 |
| `openmp.parallel.4` | 3,077 | 3,131 | | | none (the workers take the region's node and hang their own paths under it) | 3,356 ns |
| `openmp.for.1` | 1,524 | 1,624 | 15,605 | 16,822 | 2 (the loop's begin, its barrier) | 4,247 ns, 41,483 |
| `mpi.sendrecv` | 518 | 535 | 4,978 | 5,115 | none: the call is made again from the same place | 561 ns, 5,115 |
| `cuda.sync` | 1,013 | 1,092 | 9,020 | 9,683 | 1 | 3,020 ns, 27,810 |
| `cuda.launch` | 5,886 | 5,953 | | | 2 (the launch, the synchronization) | 10,093 ns |

How to read these:

- **A walk costs about 600 instructions, 40 to 80 ns**, whatever the depth
  of the stack: it stops where the stack meets the one the thread had at
  its last walk, and it unwinds the frames before that point with rules
  that the thread keeps per code address (where the frame's caller is),
  a lookup in a table and two or three loads per frame. The frames are two
  of PInsight's own, one or two of the OpenMP runtime, and five of CUPTI,
  the CUDA driver and the CUDA runtime. A thread makes the rule of a code
  address at the first walk that passes it, from the address's unwind
  information (CFI), and again after each manifest burst. With libgcc's
  unwinder, which reads the unwind information again at every frame, a
  frame cost about 1,200 instructions and a walk 1.25 microseconds in
  OpenMP and 2 in CUDA (last column).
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
  units, which do one thing in a loop: about 140 instructions per MPI call
  and 270 per region, 20 to 30 ns. The first call from a place, and a call after a record from
  another place, walk: a program that alternates between two call paths
  walks at each. A compiler that unrolls a loop of calls makes two call
  sites of one, which take turns.
- **A worksharing loop and a CUDA call always walk.** PInsight is not told
  the frame that makes the call there.
- **On real applications** (recorded, against recorded with calling
  context, 5 runs each, interleaved; pinsight-eval
  `tools/mode_overhead/run_cc_overhead.sh`): LULESH with 8 threads, 6.7
  million calling contexts in about 20 s, takes from 0.8 s less to 2.0 s
  more with calling context than without, in two series of 5 runs (the
  median of the ten differences is 0.0 s), where libgcc's walk added 3.1
  to 7.0 s (median 4.2 s, about 20 % of the recorded run); AMG2023 with
  MPI and OpenMP or with MPI and CUDA shows no difference either way.

With the key off (the default) an OpenMP record costs what it cost before
2026-12-20: it has the field `calling_context` and no longer has
`omp_team_num`, which was 0 in every record of an OpenMP thread.
`openmp.parallel.1` with a session: 8,740 instructions before, 8,794 now;
`openmp.for.1`: 15,497 and 15,686 (15,605 since 2026-12-21, see above). A
region that is not recorded: 2,609 and 2,622 with the quota used up, 2,715
and 2,739 without a session. An MPI and a
CUDA record have one field more than before: `mpi.sendrecv` with
a session went from 4,827 to 4,976 instructions for its two records,
`cuda.sync` from 8,821 to 8,985; without a session they are unchanged
(1,622 and 1,629; 5,199 and 5,237).

**What a field costs.** A program that writes LTTng records of 1 to 12
integer fields and nothing else: 946 instructions for a record of one
field, 1,176 for 4, 1,462 for 8, 1,753 for 12. That is about 870
instructions per record and 73 per field; each field is a call of its own
into LTTng's buffer code. Eight numbers written as one array field cost
963, as much as one field. The four records of `openmp.parallel.1` have 34
fields, about 2,480 of the 6,060 instructions the records cost. With
`calling_context` added and nothing removed the unit was 9,072
instructions.

How to read it:

- **The percentages are those of the worst case.** The units are as small as
  an operation of the domain can be: an empty function, a region that adds
  one to a counter. A program whose regions do work has the same added
  nanoseconds per event on a larger base: a parallel region that runs for 10
  microseconds and is no longer traced loses 113 ns, about 1.1 %, not 75 %.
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
  that stay registered**: 75 instructions per region and 387 per worksharing
  loop more than a program that was in STANDBY all along. The OpenMP runtime
  calls every registered callback, and each returns after one test.
- **A record costs 150 to 200 ns** (1,500 to 1,900 instructions) in OpenMP,
  MPI and CUDA, and about 210 to 250 ns in Python, for a function (2,240
  instructions) and for a C call (2,400). A C-call record was 3,990
  instructions, about 380 ns, until 2026-12-19: PInsight read the callee's
  `__qualname__` for every record, which makes two string objects in the
  interpreter. The name is now taken from the method definition and the
  type, and it is the same name. A recorded call of `len()` went from 9,492
  to 6,309 instructions (1,102 to 691 ns in one comparison on the same day),
  a call of a method (`d.get(1)`) from 8,933 to 6,814.
- **A region that is no longer traced still costs** 32 ns per MPI call, 113
  ns per parallel region, 194 ns per CUDA call: the callback runs, finds the
  region and decides. In CUDA most of this is already there in MONITORING.
- **A Python function that is no longer traced costs nothing.** PInsight
  switches it off in the interpreter, which then stops calling PInsight for
  it (`python_trace_config.md`, section 1.2). `python.ccall` shows it: with
  the quota used up, a call of `len()` takes the 400 instructions it takes
  without PInsight (1,415 before the change). The 575 instructions that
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
