# Calling context: where a record comes from

A PInsight record says what happened and at which place in the code: the
address of a parallel region, the call site of an `MPI_Sendrecv`. It does
not say how the program got there. A solver that calls the same `exchange()`
from its setup and from its main loop has one `MPI_Sendrecv` in its trace,
with one address, and no way to tell the two uses apart.

With calling context on, a record also carries the chain of calls that led
to it: `main > solve > exchange > halo`. This document shows how to turn it
on, how to read it, what it costs, and what to know. The reference for the
key is [trace_config_format.md](trace_config_format.md) ("Calling
Context"); for the records, [trace_records.md](trace_records.md), section 5.
The numbers were measured on one workstation (Xeon W-2133); they show the
proportions, not what your machine will give.

## The example

`solver.c` is an MPI and OpenMP program in the shape of a solver. It has one
`MPI_Sendrecv`, in `halo()`, and one parallel region, in `relax()`. Both are
reached on two paths, through `precondition()` and through `solve()`:

```c
static void halo(int tag) {          /* the one MPI_Sendrecv */
  MPI_Sendrecv(&out, 1, MPI_CHAR, rank, tag, &in, 1, MPI_CHAR, rank, tag,
               MPI_COMM_WORLD, MPI_STATUS_IGNORE);
}
static void exchange(void) { halo(1); halo(2); }

static void relax(void) {            /* the one parallel region */
#pragma omp parallel for
  for (int i = 1; i < N - 1; i++)
    b[i] = 0.5 * (a[i - 1] + a[i + 1]);
}

static double norm(void) { ... MPI_Allreduce ... }

static void precondition(void) { exchange(); relax(); }

static double solve(int sweeps) {
  for (int k = 0; k < sweeps; k++) { exchange(); relax(); }
  return norm();
}

int main(int argc, char **argv) {
  MPI_Init(&argc, &argv);
  for (int s = 0; s < steps; s++) { precondition(); solve(3); }
  MPI_Finalize();
}
```

It is compiled with `-g -O1 -fno-optimize-sibling-calls`, and its functions
are marked `noinline`; "What to know" below says why.

## Turning it on

Calling context is off unless the configuration turns it on. For the whole
program:

```ini
[Tracing.default]
    calling_context = on

[MPI.tracing]
    trace_mode = TRACING
[OpenMP.tracing]
    trace_mode = TRACING
```

The session must record one more provider, `pinsight_cct_lttng_ust`, which
has the call tree, and the manifest provider, which has the list of loaded
libraries that turns an address into a name. `scripts/trace.sh` enables
both. In a session of your own:

```bash
lttng enable-event -u 'pinsight_cct_lttng_ust:*'
lttng enable-event -u 'pinsight_manifest_lttng_ust:*'
```

The program runs as always:

```bash
export PINSIGHT_CONFIG_FILE=cc.cfg OMP_NUM_THREADS=3
mpirun -np 2 -x LD_PRELOAD=/path/to/libpinsight.so \
       -x OMP_TOOL_LIBRARIES=/path/to/libpinsight.so \
       -x PINSIGHT_CONFIG_FILE -x OMP_NUM_THREADS ./solver 100
```

## Reading it

`analysis/calling_context.py` lists every event that carries a calling
context, and for each the paths its records came from. A *call* is a begin
record and the end record that follows it on the same thread; its time is
the difference of the two. The numbers are added up over the threads and
the two ranks:

```
$ python3 analysis/calling_context.py --event parallel,work,MPI_Sendrecv,MPI_Allreduce trace/

event                                records    calls    time ms  paths
-----------------------------------------------------------------------
OpenMP parallel                        1,600      800     34.289      2
OpenMP work                            4,800    2,400      9.053      2
MPI_Allreduce                            400      200      7.571      1
MPI_Sendrecv                           3,200    1,600      2.661      2

== OpenMP parallel: 1,600 records, 800 calls, 34.289 ms, 2 path(s)
      calls    time ms  share  path
        600     24.567  71.6%  main > solve > relax
        200      9.722  28.4%  main > precondition > relax

== OpenMP work: 4,800 records, 2,400 calls, 9.053 ms, 2 path(s)
      calls    time ms  share  path
      1,800      6.426  71.0%  main > solve > relax > relax.omp_outlined
        600      2.627  29.0%  main > precondition > relax > relax.omp_outlined

== MPI_Allreduce: 400 records, 200 calls, 7.571 ms, 1 path(s)
      calls    time ms  share  path
        200      7.571 100.0%  main > solve > norm

== MPI_Sendrecv: 3,200 records, 1,600 calls, 2.661 ms, 2 path(s)
      calls    time ms  share  path
      1,200      2.010  75.6%  main > solve > exchange > halo
        400      0.650  24.4%  main > precondition > exchange > halo
```

The one region and the one `MPI_Sendrecv` are now two rows each: three
quarters of the time of both is in `solve()`. The loop inside the region
(`OpenMP work`) is recorded on every thread of the team; its path goes
through the region's function to the function the compiler made for the
region's body, `relax.omp_outlined`.

Other views of the same trace:

**The call tree of one event**, each function with what is below it and
what is at it:

```
$ python3 analysis/calling_context.py --tree --event MPI_Sendrecv trace/
MPI_Sendrecv: the call tree of its records, by time
   time ms  share       here  function
     2.660 100.0%             main
     2.010  75.6%               solve
     2.010  75.6%                 exchange
     2.010  75.6%      2.010        halo
     0.650  24.4%               precondition
     0.650  24.4%                 exchange
     0.650  24.4%      0.650        halo
```

**Folded stacks**, one line per path with its microseconds, the input of the
usual flame graph tools:

```
$ python3 analysis/calling_context.py --folded mpi.folded --event MPI_Sendrecv trace/
$ cat mpi.folded
main;precondition;exchange;halo 650
main;solve;exchange;halo 2010
```

The tools that read this format are `flamegraph.pl` of Brendan Gregg's
[FlameGraph](https://github.com/brendangregg/FlameGraph),
`inferno-flamegraph` of [inferno](https://github.com/jonhoo/inferno) (the
same in Rust), and [speedscope](https://www.speedscope.app), which opens the
file as it is. Here the numbers are microseconds (with `--by count`, or for
an event without end records, they are records); `--countname=us` puts that
in the labels in place of "samples":

```
flamegraph.pl --countname=us mpi.folded > mpi.svg
```

**One record.** A record in the trace has a number, and the tree is in the
trace as `cct_node` records, each a node with its parent and a return
address:

```
pinsight_cct:cct_node: { pid = 2958254, id = 23, parent = 22, ip = 0x5E3A7B6A730F }
pinsight_cct:cct_node: { pid = 2958254, id = 22, parent = 21, ip = 0x5E3A7B6A729B }
   ...
pmpi_pinsight:MPI_Sendrecv_begin: { pid = 2958254, mpirank = 1, tid = 2958254, ...,
                                    mpi_codeptr = 0x5E3A7B6A730F, calling_context = 23, ... }
```

`--node` follows one number to the start of the program, with the file and
the line of every frame:

```
$ python3 analysis/calling_context.py --node 23 --pid 2958254 trace/
node 23 of process 2958254: 7 frames, innermost first
      id   parent      return address  in                           function, place
      23       22      0x5e3a7b6a730f  solver+0x130f                halo  solver.c:11
      22       21      0x5e3a7b6a729b  solver+0x129b                exchange  solver.c:16
      21       20      0x5e3a7b6a7256  solver+0x1256                precondition  solver.c:33
      20       18      0x5e3a7b6a7235  solver+0x1235                main  solver.c:50
      18       17      0x7c509a62a1ca  libc.so.6+0x2a1ca            __libc_start_call_main  libc-start.c:58
      17       16      0x7c509a62a28b  libc.so.6+0x2a28b            __libc_start_main_impl  libc-start.c:360
      16        0      0x5e3a7b6a7105  solver+0x1105                _start  solver
```

A node's number belongs to its process: in a trace of several processes
`--node` needs `--pid`. `--lines` adds the file and the line to every
function of a path, `--raw` shows every frame (see below), `--thread` and
`--pid` choose records, `--json` and `--csv` give the list as a table.

## Turning it on for a part of the program

The key can be written at five levels, and the most specific one that is
written wins:

| Section | It holds for |
|---|---|
| `[Lexgion(address)]`, `[Lexgion(Domain:name)]` | that region |
| `[Lexgion(Domain).default]` | the regions of the domain |
| `[Lexgion.default]` | the regions of every domain |
| `[Domain.tracing]` | the domain |
| `[Tracing.default]` | the program |

So it can be on for one thing only, or on for everything but one:

```ini
[Lexgion(MPI:MPI_Allreduce)]        ; this MPI function, nothing else
    calling_context = on
```

```ini
[OpenMP.tracing]                    ; OpenMP, but not one hot region
    calling_context = on
[Lexgion(0x401C52)]
    calling_context = off
```

A reload of a changed file (`SIGUSR1`) takes effect at the next region or call that begins.

## What each kind of record carries

The stack is looked at where a construct or a call begins. Its later
records carry the same node.

- **A parallel region**: where the program is when it begins the region.
  The region's end has the same node, and so have the implicit task and the
  join barrier of every thread of the team: they belong to the region.
- **A worksharing loop, a `masked` construct, a barrier**: the path to it
  on the thread that runs it, through the region and the function of the
  region's body. A loop in a function that the region's body calls has that
  function in its path.
- **A worker thread.** A worker's stack starts where the OpenMP runtime
  started the thread, not at `main`. PInsight roots a worker's paths at the
  region it works for, so the path of a loop on a worker is the same as on
  the thread that began the region: `main > solve > relax >
  relax.omp_outlined`.
- **An MPI call**: the path to the function that makes the call. An MPI
  call inside a parallel region has the region in its path, on every
  thread.
- **A CUDA runtime call** (`cudaMemcpy`, a kernel launch, ...): the path to
  the program's call. PInsight knows a CUDA region by the runtime function
  or the kernel, not by the call site, so the calling context is what tells
  two `cudaMemcpy` calls apart:

  ```
  == cudaMemcpy: 50 records, 25 calls, 0.224 ms, 3 path(s)
        calls    time ms  share  path
           10      0.109  48.6%  main > solve(int) > download() > cudaMemcpy
           10      0.069  30.6%  main > solve(int) > upload() > cudaMemcpy
            5      0.047  20.8%  main > checkpoint() > download() > cudaMemcpy
  ```

  The device activity records (the time a kernel or a copy took on the
  device) have no calling context; `correlationId` leads from them to the
  call's record.
- **Python.** The records of Python functions carry no calling context:
  the context of a function is the function records around it. An OpenMP,
  MPI or CUDA record on a thread that runs Python has the Python functions
  in its path, in place of the interpreter's own:

  ```
  == OpenMP parallel: 16 records, 8 calls, 1.378 ms, 2 path(s)
        calls    time ms  share  path
            5      0.977  70.9%  py:<module> > py:run > py:outer > py:compute > ompwork
  ```

  They are the Python functions that are recorded
  ([python_trace_config.md](python_trace_config.md), section 1.10).
- **HIP**: not yet.

A path shows the program's functions. Left out are the start of the program
before `main`, the frames of the OpenMP runtime, and the start of a worker
thread, which lies in the middle of a worker's path. `--raw` shows a path as
it is in the trace.

## What it costs

With the key off, nothing is looked at; the field is in the record, 4
bytes, with the value 0.

With the key on, PInsight walks the stack where a construct or a call
begins. A walk does not go to the bottom of the stack: it stops where the
stack meets the one the thread had at its last walk, so its cost does not
grow with the depth of the stack. And where PInsight knows the calling
frame without a walk (an MPI call; the begin of a parallel region), a call
made again from the same place, with the same callers, takes no walk at
all.

One unit of each kind, recorded, without and with calling context
(`test/overhead/overhead.py`, [overhead.md](overhead.md)):

| Unit | Recorded | With calling context | Walks |
|---|---|---|---|
| parallel region, 1 thread | 865 ns | 904 ns | none: begun again from the same place |
| parallel region, 4 threads (26 records) | 3,077 ns | 3,131 ns | none |
| worksharing loop in a region | 1,524 ns | 1,624 ns | 2: the loop, its barrier |
| `MPI_Sendrecv` | 518 ns | 535 ns | none: called again from the same place |
| `cudaDeviceSynchronize` | 1,013 ns | 1,092 ns | 1 |
| kernel launch, then a synchronization | 5,886 ns | 5,953 ns | 2 |

A walk costs about 600 instructions, 40 to 80 ns. PInsight unwinds a frame
by a rule it keeps per code address (where the frame's caller is), made
from the unwind information of the program and its libraries at the first
walk that passes the address; a frame is then a lookup in a table and two
or three loads. Frames it has no rule for (a signal handler's frame, for
one) are left to libgcc's unwinder, which reads the unwind information
again at every frame: about 1,200 instructions a frame, and that was the
cost of every walk before 2026-12-21 (1.25 microseconds in OpenMP, 2 in
CUDA). These units do one thing in a loop, which is the best case for an
MPI call and a region. The example above is the other case: every record
there comes after one from another place (`exchange()`, then `relax()`), so
every region, loop and MPI call walks, 25 walks per step. 3,000 steps of
it on one rank with three threads took 0.60 s without PInsight, 1.41 s
recorded (122 records per step) and 1.44 s recorded with calling context
with libgcc's walk: 2.6 % more.

On real applications, with the walk of 2026-12-21: LULESH with 8 threads
begins 6.7 million OpenMP constructs in about 20 s, and every one of them
walks; with calling context it took from 0.8 s less to 2.0 s more than
recorded without it (10 runs, interleaved), where libgcc's walk added 3.1
to 7.0 s. AMG2023 with MPI and OpenMP or with MPI and CUDA shows no
difference.

A region or a call that is not recorded (the mode, rate control) costs
nothing more, whatever the key says.

## What to know

- **Tail calls and inlined functions have no frame.** A path has the
  functions that are on the stack. A function whose last action is a call
  is, with optimization, gone from the stack when the callee runs: the
  same example compiled without `-fno-optimize-sibling-calls` gives `main >
  solve` for the region (`relax()` ends with the call into the OpenMP
  runtime) and `main > solve > halo` for the second `halo()` of
  `exchange()`. An inlined function has no frame of its own either;
  `--node` names the functions that were inlined at a frame. Compile with
  `-fno-optimize-sibling-calls` to keep every caller in the path.
- **Names need the files, and the build that ran.** The trace has
  addresses. The tool finds the file of an address in the trace's library
  list and takes the function and the line from that file, so run it where
  the program and its libraries are, and build with `-g` for lines. A file
  that is missing, or that was built again since the run, gives no names:
  its frames are written as file and address, and the tool says so. A
  library without debugging information gives the names of its exported
  functions only.
- **The first record of a thread after a manifest burst walks the whole
  stack** (every 10 s by default), and the nodes in use are written again
  after it, so that a part of a trace that begins there can be read by
  itself.
- **A thread's tree has a limit of 65,536 nodes**
  (`PINSIGHT_CALLING_CONTEXT_MAX_NODES` raises it). Records past it carry 1
  in place of a node, and one message at the end of the run says how many.
  A path of more than 512 frames keeps its outermost 512.
- **x86-64.** Stopping a walk early, and taking none, rely on where a
  return address is on the stack, and PInsight's own unwinder (see What it
  costs) knows the x86-64 frames only. On another architecture every record
  with calling context walks its whole stack with libgcc: correct, and
  slower. That includes a parallel region or an MPI call made again from
  the same place, which takes no walk on x86-64. On x86-64 libgcc's walk
  costs about 1,200 instructions a frame; on other architectures it has not
  been measured. The library compiles for aarch64 and ppc64le (checked with
  clang, not with GCC). There `test/calling_context` reports itself skipped
  (exit status 77), and `test/openmp_calling_context` and
  `test/domain_calling_context` skip their checks of records taken without
  a walk.
- **A library unloaded and another one loaded at its addresses.** The
  unwinder keeps how to unwind a frame by its code address. PInsight
  defines `dlclose`: when a library is unloaded, every thread makes its
  rules again at its next walk, and `PINSIGHT_CALLING_CONTEXT_STATS` counts
  the unloads seen. That `dlclose` is the program's when PInsight is
  preloaded (`LD_PRELOAD`) or linked. An unload that does not go through it
  (PInsight loaded only through `OMP_TOOL_LIBRARIES` or by the CUDA driver,
  the C library's own unloads of its character-set modules), and code that
  a JIT compiler frees and fills again, are covered when the rules are made
  again after each manifest burst; until then (with `[Manifest] interval =
  0`, until the next burst of the program's start, `MPI_Init` or a window)
  a path through code that was loaded at the addresses of unloaded code can
  be wrong, although most such walks notice it and are done by libgcc.
- **CUDA**: a program linked with the static CUDA runtime, which `nvcc`
  does by default, has the runtime function as the last frame of a path
  (`... > upload() > cudaMemcpy`); with the shared runtime the path ends at
  the program's function.
- **`PINSIGHT_CALLING_CONTEXT_STATS=1`** prints, at the end of the run, the
  number of records with calling context, of nodes, of frames walked per
  record and of records that took no walk.
- **The build option** `PINSIGHT_CALLING_CONTEXT` is on by default. A
  library built without it has no such field in its records and reports
  `calling_context = on` as having no effect.
- `test/calling_context/demo` is a small program with its own record that
  shows the mechanism without OpenMP, MPI or CUDA.
