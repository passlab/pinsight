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
| `omp_team_num` | OpenMP records | -1 on a thread OpenMP has not used, 0 otherwise |
| `python_thread_id` | Python records | CPython's own id of the thread; the main thread is 1 |

The host name is not in the records of events. An event's host is the host
of its trace (`babeltrace2` prints it on every line). The process-level
records `enter_pinsight`, `exit_pinsight`, `manifest_process` and the energy
records carry `hostname` with `pid`.

Examples (`babeltrace2` text, shortened):

```
ompt_pinsight_lttng_ust:parallel_begin: { pid = 904866, mpirank = -1, tid = 904866, omp_team_num = 0, omp_thread_num = 0, parallel_codeptr = 0x7F2A541A8, ... }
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

## 5. Reading traces written before 2026-12

| Older traces | Now |
|---|---|
| `global_thread_num`: PInsight's number of the thread, with a range per domain (OpenMP 0, 9, 10, ...; CUDA from 2000; HIP from 4000; PInsight's samplers from 5001) | `tid`: the OS thread id, in every domain. A reader that used the old field as a key needs only the new name; old and new traces cannot be compared by thread number |
| `hostname` in every record | only in `enter_pinsight`, `exit_pinsight`, `manifest_process` and the energy records. Take an event's host from its trace |
| `omp_thread_num`, `omp_team_num` unsigned, 0 on a thread OpenMP had not used | signed, -1 on such a thread. A view with one row per `omp_thread_num` gets a row -1 for those threads |
| `omp_thread_num`, `omp_team_num` in `enter_pinsight`, `exit_pinsight` | not in these two records |
| `omp_device_num` | removed |
| Python records with `python_thread_id` only, PInsight's count of Python threads, main thread 0 | `pid`, `mpirank`, `tid` as in every domain; `python_thread_id` is CPython's id, main thread 1 |
| no thread record | `thread_info` |

The TraceCompass XML analyses in `analysis/tc/` follow the current records.
`analysis/tc/check_xml.py --trace <trace_dir> analysis/tc/*.xml` lists every
event handler that reads a field its record does not have; run it after a
change to a record's fields.
