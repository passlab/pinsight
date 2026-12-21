# A demonstration of the calling context

`./run_demo.sh` builds a small program, records one run of it and prints the
call tree that the trace holds.

```
PINSIGHT_LIB=<build dir>/libpinsight.so ./run_demo.sh [steps]
```

It needs a library built with `PINSIGHT_CALLING_CONTEXT` (the default),
`lttng`, `babeltrace2`, `addr2line` and `nm`. The trace and the outputs go to
a new directory under `/tmp`, or to `$OUT`.

| File | What it is |
|---|---|
| `cct_demo.c` | The program: the shape of a time-stepping solver. `kernel()`, `send_halo()` and `write_file()` each write one record when they are done: what it was, how long it took, and a node number. `kernel()` is called from four places. |
| `cct_demo_tp.h` | The program's record, `work { what, ns, calling_context }`. |
| `show_tree.py` | Builds the tree from the `cct_node` records, finds the file and the address in the file of each return address in the library list of the trace (`manifest_library`), and takes the function and the line from the file. |
| `run_demo.sh` | Session, run, and the output. |

What it prints:

0. the first records of the main thread, as `babeltrace2` prints them;
1. how many records and nodes the trace has, and the bytes they take;
2. one record followed node by node to the start of its thread;
3. the call tree of the records, with the number of records and their time;
4. each kind of record split by its calling context.

It also writes the paths as folded stacks (`cct_demo.folded`, one line per
path with its microseconds, the input of the usual flame graph tools) and a
picture (`cct_demo.svg`).

With `PINSIGHT_CALLING_CONTEXT_STATS=1` the library prints its counters at
the end of the run, among them the number of frames it walked per record.

The program asks for the calling context through the library's test entry
and writes a record of its own, so that the demonstration needs no OpenMP,
MPI or CUDA. The records of those domains carry the same node number when
the configuration has `calling_context = on`, and
`analysis/calling_context.py` prints their paths, their call tree and their
folded stacks from any such trace (`doc/user/trace_records.md`, section 5).
