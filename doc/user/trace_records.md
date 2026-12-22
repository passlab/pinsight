# Trace Records: Common Fields, Threads, and the Thread Table

What every PInsight record carries, how a thread is identified in a trace,
and the record that describes a thread (`thread_info`). For the manifest
records see [manifest.md](manifest.md); for the config file see
[trace_config_format.md](trace_config_format.md).

## 1. Fields every record carries

The records of events of every domain (OpenMP, MPI, CUDA, HIP, Python) begin
with the same fields.

| Field | In | Meaning |
|---|---|---|
| `pid` | every record, every build | the process id |
| `mpirank` | every record of a build with MPI | the MPI rank of the process. -1 until it is known: the launcher's value from the environment (`PMI_RANK`, `OMPI_COMM_WORLD_RANK`) from the start if there is one, the real rank from `MPI_Init` on. -1 for a program that does not use MPI |
| `tid` | every record, every build | the OS thread id of the thread the record is about. This is the identity of a thread |
| `omp_thread_num` | OpenMP, MPI, CUDA and HIP records of a build with OpenMP | the thread's number in its current OpenMP team. -1 on a thread OpenMP has not used |
| `calling_context` | OpenMP, MPI and CUDA records of a build with `PINSIGHT_CALLING_CONTEXT` (the default); not the CUDA device activity records | the id of a node of the call tree in the trace: where the program was (section 5). 0: none |
| `python_thread_id` | Python records | CPython's own id of the thread; the main thread is 1 |

The host name is not in the records of events. An event's host is the host
of its trace (`babeltrace2` prints it on every line). The process-level
records `enter_pinsight`, `exit_pinsight`, `manifest_process` and the energy
records carry `hostname` with `pid`.

Examples (`babeltrace2` text, shortened):

```
ompt_pinsight_lttng_ust:parallel_begin: { pid = 904866, mpirank = -1, tid = 904866, omp_thread_num = 0, parallel_codeptr = 0x7F2A541A8, calling_context = 0, ... }
pmpi_pinsight_lttng_ust:MPI_Send_begin: { pid = 41210, mpirank = 1, tid = 41213, omp_thread_num = 1, mpi_codeptr = 0x401C52, ... }
pysysmon_pinsight_lttng_ust:function_begin: { pid = 904866, mpirank = -1, tid = 904872, qualname = "compute", ..., python_thread_id = 2, ... }
```

## 2. The identity of a thread

A thread is the triple **host, `pid`, `tid`**. `tid` is the OS thread id, the
number `ps -L` and `top -H` show, and the same number as LTTng's `vtid`
context if the session adds it.

- **One thread, one `tid`, in every domain.** A Python thread that calls an
  OpenMP library and makes CUDA calls has the same `tid` in its Python,
  OpenMP and CUDA records.
- **PInsight's own threads have one too.** The control thread and the
  sampler threads are told apart by their `role` in the thread record
  (section 3), not by a range of numbers.
- **The ids differ from run to run**, and the OS can give the id of a thread
  that has ended to a new thread of the same process. Use the thread table
  (section 4) for a stable small number and a readable label.
- **`omp_thread_num` and `python_thread_id` are not identities.** They are
  numbers a domain gives the thread. `omp_thread_num` is the position in
  the current team: it changes from region to region, and the threads of
  two nested teams share numbers. `python_thread_id` is fixed for a thread
  CPython started; a thread that Python did not start and that calls into
  Python keeps the id of its first call in its function records.

## 3. The thread record: `thread_info`

Provider `pinsight_thread_lttng_ust`, one event, `thread_info`. Enable it in
the session to get the thread table (`scripts/trace.sh` does):

```bash
lttng enable-event -u 'pinsight_thread_lttng_ust:*'
```

| Field | Meaning |
|---|---|
| `pid`, `mpirank` | as in every record |
| `tid` | the thread the record is about (not always the thread that wrote it) |
| `reason` | why the record was written: `register`, `bind`, `exit`, `manifest` |
| `seq` | for `manifest`: the number of the manifest burst the record belongs to; 0 otherwise |
| `role` | `application`, or `utility` for one of PInsight's own threads |
| `is_main` | 1 for the main thread of the process |
| `domains` | the domains that have used the thread, each with the domain's own number of the thread where it has one: `Python:1,OpenMP:0,CUDA` |

Every record is complete: it carries all the fields, whatever its reason.

| `reason` | Written |
|---|---|
| `register` | when the thread first calls into PInsight, before any other record of the thread |
| `bind` | when a domain uses the thread for the first time (its first OpenMP callback, Python callback, MPI call, CUDA or HIP call) |
| `exit` | when the thread ends. The main thread writes none |
| `manifest` | for every live thread, in every manifest burst, so a session that starts after the threads exist still gets the table |

The domain's number: for OpenMP, `omp_get_thread_num()` at the time OpenMP
first used the thread; for Python, CPython's id of the thread. MPI, CUDA
and HIP have no number of their own for a thread.

The record is written whatever the trace modes of the domains are. Its cost
is one record per thread at its start, one per domain that uses it, one at
its end, and one per live thread in each manifest burst (every 10 s by
default, [manifest.md](manifest.md)).

### How to read the records into a table

A manifest burst is written by one thread about the others, without stopping
them, so a `manifest` record about a thread can come just after that
thread's `exit` record, or carry an older `domains` text than the record
before it. A reader follows three rules:

1. A thread's life starts with its `register` record, or with the first
   record about its (host, `pid`, `tid`) if the session started later.
2. It ends with its `exit` record. After that, only a `register` record
   starts a thread with this `tid` again; a `manifest` record is ignored.
3. Domains are only added: a life's domains are the union over its records.

`analysis/pinsight_reader.py` does this (`ThreadTable`, `thread_table()`).

## 4. The thread table of a trace

```bash
python3 analysis/thread_table.py <trace_dir> [<trace_dir> ...]     # or --json, --csv
```

```
          host      pid num      tid  label      role         start(s)    end(s)  records  domains | records per provider
 Precision5820   904866   0   904866  main       application     0.000     0.071+     172  OpenMP:0,Python:1 | ompt:44 pinsight_enter_exit:2 pysysmon:126
 Precision5820   904866   1   904870  PInsight   utility         0.011      0.071       0  - | -
 Precision5820   904866   2   904871  OpenMP 1   application     0.058      0.071      32  OpenMP:1 | ompt:32
 Precision5820   904866   3   904872  Python 2   application     0.059      0.060      92  OpenMP:0,Python:2 | ompt:28 pysysmon:64
 Precision5820   904866   4   904873  OpenMP 1   application     0.059      0.071      20  OpenMP:1 | ompt:20
```

(A Python program whose main thread and one more Python thread each call an
OpenMP library; each call starts a team of two.)

| Column | Meaning |
|---|---|
| `num` | the thread's number in its process, in the order the threads first appear: 0, 1, 2, ... It is made by the reader for display and is not in the trace |
| `label` | `main`; `Python N` or `OpenMP N` (the domain's number of the thread); `MPI`, `CUDA`, `HIP` (a domain without a number for it); `PInsight` (one of PInsight's own threads); `thread` (no domain has used it, or it has no thread record) |
| `start`, `end` | first and last record of the thread, in seconds from the first record of the trace. `+` after the end: no `exit` record (the main thread, or a thread alive when the trace ended) |
| `records` | the thread's records, and per provider. A Python stack sample counts for the thread it was taken of |

A trace recorded without `pinsight_thread_lttng_ust` still lists every
thread that wrote a record, with role `?` and no domains.

In Python:

```python
from pinsight_reader import events, thread_table, thread_label
for life in thread_table(events(dirs)):
    print(life["host"], life["pid"], life["tid"], life["num"], thread_label(life), life["domains"])
```

## 5. The calling context of a record

(A guide with an example, the cost and what to know:
[calling_context.md](calling_context.md).)

A record with the field `calling_context` says where in the program it
happened: not only the address of the region (`parallel_codeptr`), which is
the same however the region was reached, but the chain of calls that led
there.

The field is the id of a **node**. A node is one frame of a call path:

```
pinsight_cct_lttng_ust:cct_node: { pid = 328047, id = 22, parent = 21, ip = 0x566D3FAA4A0B }
```

| Field | Meaning |
|---|---|
| `id` | the node's number. One number is one path of the process: it is never used for another, also not by another thread. Two threads can write the record of the same node (see the worker threads of OpenMP below); the records are the same |
| `parent` | the node of the calling frame; 0: the start of a thread |
| `ip` | a return address: where the node's function goes on when the frame it called returns. The byte before it belongs to the call |

Following `parent` from a record's node to 0 gives the path, innermost frame
first. A `cct_node` record is written before the first record that uses the
node, and again at the node's first use after each manifest burst, so that
a part of a trace that begins at a burst has the nodes its records use. The
end of a parallel region and of an implicit task write their node again if
a burst came since the region began.

| `calling_context` | Meaning |
|---|---|
| 0 | none: the configuration has `calling_context` off for the record's region (the default), no session records `cct_node`, or the record has none (a thread's begin and end, a thread's initial region) |
| 1 | the thread's tree reached its limit of nodes (65,536; `PINSIGHT_CALLING_CONTEXT_MAX_NODES` raises it). One message at the end of the run says so |
| 16 and above | a node |

A node whose `ip` is 0 marks a path that was cut: a stack deeper than 512
frames keeps its outermost 512, and the marker is the innermost node.

**From an address to a name.** `ip` is an address of the process. The
library list of the trace says which file it is in and where
([manifest.md](manifest.md), "The library list"); the function and the line
come from that file. In Python:

```python
from pinsight_reader import events, LibraryTable, CallTree
libs, tree = LibraryTable(), CallTree()
for ev in events(dirs):
    libs.add(ev)
    tree.add(ev)
tree.resolve(libs)                 # runs addr2line once per file
tree.functions(22)                 # ['_start', ..., 'main', 'step', 'assemble', 'kernel']
tree.label(22)                     # ('kernel', 'cct_demo.c:61', ['record'])
```

**The tool.** `analysis/calling_context.py <trace>` does this for a whole
trace: it lists every event that carries a calling context with the paths
its records came from, the calls per path and their time (from a begin
record to its end record), added up over threads and processes:

```
== MPI_Sendrecv: 248 records, 124 calls, 0.161 ms, 4 path(s)
      calls    time ms  share  path
         60      0.067  42.0%  main > solve > exchange > halo
         40      0.039  24.3%  main > burst > halo
         20      0.033  20.3%  main > precondition > exchange > halo
          4      0.022  13.4%  main > threaded > threaded.omp_outlined > halo
```

`--tree` prints the call tree of one event, `--folded FILE` its paths as
folded stacks for a flame graph tool, `--node 22` the path of one node
frame by frame with file and line (add `--pid` in a trace of several
processes: node ids start again in each). A path has the program's
functions only; `--raw` gives every frame. Run it on the machine that has
the program and its libraries: the names come from those files. A file
that is not there, or is another build than the one that ran (its build-id
is in the trace), gives no names: its frames are written as file and
address, and a note says why. A trace without the library list (a session
without `pinsight_manifest_lttng_ust`) has addresses only.

`label()` gives the function, the place and the functions that were inlined
at it. A frame of a library without debugging information is named only if
it is in an exported function; otherwise it is written as file and address
(`libomp.so.5+0x87721`). `test/calling_context/demo` is a complete example.

**What the OpenMP records carry.** The stack is walked where a construct
begins, on the thread that begins it. The construct's later records carry
the same node.

| Records | Node |
|---|---|
| `parallel_begin` | where the program is when it begins the region: `main > ... > the function with the construct`. The frames of the OpenMP runtime at the innermost end are left out |
| `parallel_end`; `implicit_task_begin`, `implicit_task_end` and the four `parallel_join_sync_*` records on every thread of the team | the region's node, the one of its `parallel_begin` |
| `work_begin`, `masked_begin` | the path to the construct on the thread that runs it: the region's path, then through the region's outlined function and whatever it called (an orphaned construct in a called function has that function in its path) |
| `work_end`, `masked_end` | the node of the construct's begin record |
| the four records of a barrier that is not the join barrier | one node, taken at the barrier's first record |
| `thread_begin`, `thread_end`, the records of a thread's initial region | 0 |

The path of a construct inside a region leads to the start of the program
on every thread. On the thread that began the region it is that thread's
stack: `main`, the function with the region, the runtime's call of the
outlined function, the construct. A worker thread's stack starts at the
start of the thread, so the worker hangs its own frames under the region's
node when it begins its part of the region:

```
main > basic > solve > relax                      the region's path
  > clone3 > start_thread > (runtime frames)      the start of the worker thread
  > relax.omp_outlined                            the worker inside the region
```

The frames of the worker thread's start in the middle are the worker's real
stack; a reader that wants the program's functions only leaves them out,
with the runtime's frames. The worker writes `cct_node` records of the
region's path itself (with the same ids as the thread that began the
region, so a node can have records from several threads, all the same). A
part of a trace that begins at a manifest burst therefore has the whole
path of a worker's record even if the thread that began the region writes
nothing in that part. A region nested in a worker's part of another region
works the same way, level by level.

A later record carries 0 if the construct's first record was not written,
for example when the session began in between.

**What the MPI records carry.** The begin record of an MPI call has the
path to the call: its innermost frame is the function that makes the call,
at the call. The end record has the same node. An MPI call inside an OpenMP
region has the region's path in its own, on a worker thread too. In a
Fortran program the innermost frame is the MPI library's Fortran binding,
which calls PInsight's wrapper.

**What the CUDA records carry.** The begin record of a runtime call
(`cudaMemcpy_begin`, `cudaKernelLaunch_begin`, ...) has the path to the
call, the end record the same node. The frames of CUPTI, the CUDA driver
and the CUDA runtime library between the program's call and PInsight are
left out; a program linked with the static CUDA runtime, which `nvcc` does
by default, has the runtime function as its innermost frame (`... > upload
> cudaMemcpy`). A kernel launch ends in the stub the compiler makes for the
kernel (`... > kernel_step > __device_stub__...`). A CUDA region is a
runtime function or a kernel, not a call site (`cuda_codeptr` is the same
for every `cudaMemcpy`), so the calling context is what tells two calls
apart. The device activity records (`cudaKernelActivity`,
`cudaMemcpyActivity`), which another thread writes later, have no calling
context; `correlationId` leads from them to the call's record.

**On a thread that runs Python** the native path of an OpenMP, MPI or CUDA
record is the interpreter's own functions. `calling_context.py` puts the
Python functions that were open on the thread in their place, from the
function records of the trace (`py:<module> > py:run > py:compute >
ompwork`): see [python_trace_config.md](python_trace_config.md), section
1.10. The Python records themselves have no `calling_context` field.

**Records without a stack walk.** Where PInsight knows the frame that makes
the call without unwinding, a call made again from the same place, with
the same callers at the same call sites, takes its node without a walk: an
MPI call (the wrapper is called by that frame) and the begin of an OpenMP
parallel region (OMPT reports that frame). The callers may have returned
and been called again in between. The path is the same as with a walk.

## 6. Reading traces written before 2026-12

| Older traces | Now |
|---|---|
| `global_thread_num`: PInsight's number of the thread, with a range per domain (OpenMP 0, 9, 10, ...; CUDA from 2000; HIP from 4000; PInsight's samplers from 5001) | `tid`: the OS thread id, in every domain. A reader that used the old field as a key needs only the new name; old and new traces cannot be compared by thread number |
| `hostname` in every record | only in `enter_pinsight`, `exit_pinsight`, `manifest_process` and the energy records. Take an event's host from its trace |
| `omp_thread_num`, `omp_team_num` unsigned, 0 on a thread OpenMP had not used | signed, -1 on such a thread. A view with one row per `omp_thread_num` gets a row -1 for those threads |
| `omp_thread_num`, `omp_team_num` in `enter_pinsight`, `exit_pinsight` | not in these two records |
| `omp_team_num` in the OpenMP records | removed on 2026-12-20. It was 0 in every record of a thread OpenMP uses; a record without it costs what one with `calling_context` in its place costs |
| `work_end_codeptr` in `work_begin`, `masked_end_codeptr` in `masked_begin`, `useless` in the four `parallel_join_sync_*` records | removed on 2026-12-21. They were 0 in every record. `work_end` and `masked_end` still carry the begin and the end address; the join records carry the fields every OpenMP record has, nothing more |
| no `calling_context` | the OpenMP, MPI and CUDA records have it, 0 unless the configuration turns it on (section 5) |
| `omp_device_num` | removed |
| Python records with `python_thread_id` only, PInsight's count of Python threads, main thread 0 | `pid`, `mpirank`, `tid` as in every domain; `python_thread_id` is CPython's id, main thread 1 |
| no thread record | `thread_info` |

The TraceCompass XML analyses in `analysis/tc/` follow the current records.
`analysis/tc/check_xml.py --trace <trace_dir> analysis/tc/*.xml` lists every
event handler that reads a field its record does not have; run it after a
change to a record's fields.
