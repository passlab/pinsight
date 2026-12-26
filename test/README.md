# The tests of PInsight

Most tests are a folder with a script (`..._test.sh`) and the small
programs the script builds. The script builds its programs, runs them under
PInsight with an LTTng session of its own, reads the trace and checks it. It
prints one line per check (`[PASS]`, `[FAIL]` or `[SKIP]`) and the counts at
the end.

Some tests are different. mode_window and thread_registry make no session
(thread_registry does not load the library at all). The parser test,
`test_config_parser`, is a program that CMake builds. `make all` in this
folder runs hello and jacobi.

`overhead/overhead.py` is not a test. It measures what PInsight costs per
event, in each domain and mode; see
[doc/user/overhead.md](../doc/user/overhead.md).

## Running a test

Build the library first. A script takes it from `PINSIGHT_LIB`; give an
absolute path. The cases for Python need a build with `-DPINSIGHT_PYTHON=ON`:
its extension (`_pinsight_python*.so`) and the `pinsight` package are next to
the library.

```
cd test/fork
PINSIGHT_LIB=/path/to/build/libpinsight.so CLANG=clang-21 ./fork_test.sh      # every case
PINSIGHT_LIB=/path/to/build/libpinsight.so ./fork_test.sh K1 K3               # two cases
```

A script finds its own folder, so it can be started from any directory (the
Python phase scripts are an exception, see below). Most scripts take names
of cases as arguments; openmp_mode_switch, openmp_recursion, mode_window,
thread_registry, the Python phase scripts and the scripts in cuda/ and rocm/
always run all of theirs.

| Variable | Default | What it is |
|---|---|---|
| `PINSIGHT_LIB` | `build/libpinsight.so` of this repository; `build_omp/` for mode_window, `build_cuda/` for cuda, `build_hip/` for rocm | the library under test |
| `CLANG` | `clang`; `clang-22` for mode_window | a C compiler with OpenMP that uses LLVM's libomp, the runtime with the OMPT interface PInsight uses. A test that uses it first checks that it can build an OpenMP program |
| `PYTHON` | `python3` | Python 3.12 or newer |
| `MPICC`, `MPIRUN` | `mpicc`, `mpirun` | for the MPI cases. analysis, config_default, domain_calling_context and thread_identity make mpicc use `$CLANG` (`OMPI_CC`, `MPICH_CC`) |
| `NVCC` | `nvcc` | for the CUDA cases of mode_switch and domain_calling_context |
| `LIMIT` | `60` | seconds a program of fork or sampler may take |
| `OMP_LIB` | the `libomp.so` of `$CLANG` | mode_window preloads it with the library |
| `CC`, `PINSIGHT_BUILD`, `REPEAT` | `gcc`, `build` of this repository, `50` | thread_registry: the compiler, a configured build directory (for `src/pinsight_config.h`), the runs per build |
| `CUPTI_LIB_DIR`, `LTTNG_HOME`, `NRANKS`, `OUT` | found in the usual places, none, `2`, a folder in `test/cuda` | the scripts in cuda/ |
| `ROCM_PATH`, `LTTNG_HOME` | `/opt/rocm-7.2.1`, `$HOME/local` | the scripts in rocm/ |

calling_context, manifest_library and fork (K1, K7) build their C programs
with `cc`. calling_context, domain_calling_context, manifest_library,
openmp_calling_context and openmp_mode_switch read the trace with `python3`,
not with `$PYTHON`.

## Rules every test script follows

Since 2026-12-21:

| Exit status | Meaning |
|---|---|
| 0 | the checks ran and every one passed |
| 1 | a check failed; or the test's own program (a source file in its folder) did not build while its compiler is there; or an unknown case was named; or the library under test (`PINSIGHT_LIB`) is missing |
| 77 | the test could not run: an optional prerequisite is missing (lttng, babeltrace2, Python 3.12 or the extension next to the library, a compiler with an OpenMP runtime, MPI, a GPU, a library built without the domain or without calling context), told by one line `<test>: SKIPPED (<reason>)`; or every case was skipped. 77 is the code of a skipped test in automake, meson and CTest |

- A prerequisite of one case only gives a `[SKIP]` line for that case, and
  the script goes on with the next one.
- thread_identity marks known failures `[XFAIL]`; they do not fail the
  script. A marked check that passes prints `[XPASS]` and the script exits
  with 1, so that the mark is removed in the same change.
- The scripts in cuda/ and rocm/ and mode_window always run their checks:
  they end with 0 or 1, or with 77 before they start.
- Each script names its own LTTng session (the last column of the table
  below) and passes the name to every `lttng` command. Before it creates the
  session it removes a leftover session of that name, and no other; it
  destroys its session when it exits. No script runs `lttng destroy -a`.
- The `make test` targets of cuda/ and rocm/ name their session too
  (`cuda-pinsight-test`, `hip-pinsight-test`), but destroy it as a step of
  the recipe: a step before it that fails leaves the session behind.
- An LTTng user-space session records every process of the user, not only
  the test's. Run the tests one at a time, and run no other traced program
  while one runs.
- Do not rebuild the library while a test runs: the test's programs load it.

## The tests

Every test in this table needs `lttng` and `babeltrace2` (most also take
babeltrace 1.x), except mode_window and thread_registry, which make no
session. "Python 3.12" means `$PYTHON` 3.12 or newer and the extension next
to the library.

| Folder | Script | What it checks | Needs as well | Session |
|---|---|---|---|---|
| `analysis` | `analysis_test.sh` | A1–A10: the trace readers in `analysis/`. A1: `analysis/tc/check_xml.py` finds every field that the TraceCompass XML analyses read in the records. A2–A5: `thread_table.py` and `phase_detect.py`. A6–A10: `calling_context.py` (paths, call tree, folded stacks, one node, a run without calling context, the Python functions in place of the interpreter's frames, with sampling on as well) | `$PYTHON`, `$CLANG` with OpenMP; MPI (A3, A5–A8); Python 3.12 (A2, A9, A10) | `antest` |
| `calling_context` | `calling_context_test.sh` | C1–C11: the tree of call paths (`src/calling_context.c`): the path a reader builds from the `cct_node` records is the stack, with many threads, a stack deeper than the library keeps, a signal handler, the limit of nodes, a session that begins late, manifest bursts, records taken without a walk, PInsight's own unwinder, a library unloaded and another loaded at its addresses | x86-64, `cc`, `python3`, a library with calling context | `cctxtest` |
| `config_default` | `config_default_test.sh` | D1–D5: `[Tracing.default]` and `[Sampling.default]` at run time, also after a reload. The parsing rules are in the parser test | Python 3.12 (D1–D3, D5); MPI and `$CLANG` with OpenMP (D4) | `cfgdef` |
| `cuda` | `cyclic_mode_test.sh`, `device_activity_test.sh`; `make test`, `make verify` | cyclic: TRACING and MONITORING in turn by reload, no crash, one kernel activity record per kernel launch record. device_activity A1–A6: `[CUDA.tracing] device_activity` off, on, `leader_per_node`, `anyone_per_node`, device ids with one GPU per rank, `rotate_per_node`. `make test` records `vecadd_pinsight` into `vecadd_cuda_traces/`; `make verify` runs `verify_trace.sh` on that trace (every CUDA event type is there) | an NVIDIA GPU, CUPTI, a library with CUDA; `looping_pinsight` built first (`make looping_pinsight`, else exit 1); `mpirun` (A3–A6), two GPUs (A5). `make cyclic` and `make activity` build what is missing and run the scripts | `cyclic-cuda`, `act-cuda` |
| `domain_calling_context` | `domain_calling_context_test.sh` | M1–M4: the field `calling_context` of MPI records (on for the program, no key, on for one function, off for MPI only). U1–U3: the same for CUDA records | `python3`, a library with calling context; MPI and `$CLANG` with OpenMP (M); `$NVCC`, a GPU and a library with CUDA (U) | `dcctest` |
| `fork` | `fork_test.sh` | K1–K8: PInsight is off in a forked child, which writes no record and ends cleanly; LTTng is carried over the fork. C, OpenMP, Python (also multiprocessing pools with fork and forkserver, 40 forks while another thread runs), with LTTng's `liblttng-ust-fork.so` preloaded, a grandchild | `cc` (K1, K7); `$CLANG` with OpenMP (K2, K7, K8); Python 3.12 (K3–K6); `liblttng-ust-fork.so` (K7) | `forktest` |
| `manifest_library` | `manifest_library_test.sh` | L1–L5: the library list of every manifest burst (`manifest_library` records): addresses, load base, build-id, libraries loaded and unloaded while the program runs, `[Manifest] libraries = off`, a reload, Python | `python3`; `cc` (L1–L4); Python 3.12 (L5) | `mlibtest` |
| `mode_switch` | `mode_switch_test.sh` | S1–S5 (MPI), C1–C7 (CUDA), P1–P6 (Python): a mode switched while the program runs takes effect at a consistent point; a unit that is open keeps the mode it began with; OFF stays OFF | MPI and a library with MPI (S); `$NVCC`, a GPU and a library with CUDA (C); Python 3.12 (P) | `modesw` |
| `mode_window` | `window_all_test.sh` | T1–T17: `window_timeout` and `window_end_trigger` (`first`, `all`) through OpenMP, a window end that leaves an OFF domain OFF (T7, T8: a library with MPI), a reload after it, the reload rules (T10–T17: an unchanged file, a changed one after, during and at the end of a window), from PInsight's messages; no session (see its README.md) | `$CLANG` with OpenMP, a library with OpenMP | none |
| `openmp_calling_context` | `openmp_calling_context_test.sh` | O1–O9: the field `calling_context` of OpenMP records: regions, loops, barriers on every thread, the key at each level, a reload, nesting 6 and 40 deep, a trace read from a later manifest burst, a thread that has exited | `python3`, `$CLANG` with OpenMP, a library with OpenMP and calling context | `occtest` |
| `openmp_mode_switch` | `mode_switch_test.sh` | M1–M15: the OpenMP mode switched while the program runs; every begin record has its end record | `python3`, `$CLANG` with OpenMP, a library with OpenMP | `ompsw` |
| `openmp_recursion` | `recursion_test.sh` | R1–R4: rate control (`max_num_traces`, `tracing_rate`) and begin/end balance of a region nested in itself; the records of a region 40 deep | `$CLANG` with OpenMP, a library with OpenMP, `setarch` | `omprec` |
| `python_ccall` | `python_ccall_test.sh` | C1, C2: the callee name of the C-call records is the callable's `__qualname__`; C2 with numpy | Python 3.12; numpy (C2, skipped without it) | `ccalltest` |
| `python_simple` | `test_phase3.sh` … `test_phase7.sh` | the Python domain. 3: `max_num_traces`, `tracing_rate`, `window_end_action`, INTROSPECT, a reload. 4: named lexgions `[Lexgion(Python:name)]`. 5: a thread filter. 6: begin/end balance, imports, `trace_during_import`, activate and deactivate again. 7: the `sys.monitoring` event mask follows the mode and the event switches | `python3` 3.12 (not `$PYTHON`); the extension in the build directory | `pinsight-phase3` … `pinsight-phase7` |
| `python_switch_off` | `switch_off_test.sh` | D1–D9, M1–M6: a Python function PInsight has no use for is switched off in the interpreter (`sys.monitoring.DISABLE`) until the events are restarted; MONITORING counts calls with one callback per call | Python 3.12 | `switchofftest` |
| `python_tool_id` | `python_tool_id_test.sh` | I1–I5: PInsight takes the first free `sys.monitoring` tool id of 3, 4 and 2; with none free it records no function and the program runs | Python 3.12 | `toolidtest` |
| `rocm` | `cyclic_mode_test.sh`, `window_timeout_test.sh`; `make test`, `make verify` | the HIP counterparts of cuda's cyclic test and of mode_window: activity records per kernel launch across mode changes, a `window_timeout` that ends the TRACING window | an AMD GPU (`/dev/kfd`; `looping_pinsight` is built for gfx942), ROCm, a library with HIP; `looping_pinsight` built first. `make cyclic` and `make window` build what is missing and run the scripts | `cyclic`, `window` |
| `sampler` | `sampler_test.sh` | N1–N6: every sampled code object has its name (`code_manifest`) in the trace before the sample. T1, T2, T5–T9, T11, T12: what the sampler does (ticks, threads, `interval_us`, reloads, `max_depth`, samples among function records, `sampler_thread`, `process_fraction`). T13 is not in the default list (64 MB sub-buffers); there is no T3, T4 or T10 | Python 3.12 | `samplertest`, `samplertestb` |
| `thread_identity` | `thread_identity_test.sh` | T1–T15: one identity per thread when several domains use it: `tid` is the OS thread id in every record, the `thread_info` records, Python's thread number, punit filters across domains | `$PYTHON`; `$CLANG` with OpenMP, Python 3.12, MPI, an NVIDIA GPU with CUDA headers, depending on the case | `thrid` |
| `thread_registry` | `thread_registry_test.sh` | G1–G4: the thread registry (`src/pinsight_thread.c`) compiled alone with `registry_test.c`: registration, binding, thread exit, reuse, fork; a default build, initial-exec TLS, the address and undefined-behaviour sanitizers, the thread sanitizer (the sanitizer builds are skipped if the compiler cannot build them) | `$CC`; a configured build directory (else exit 1) | none |

The Python phase scripts take the build directory as their argument, not
`PINSIGHT_LIB`; the default is `../../build`. test_phase3 to test_phase5 take
a relative path from `test/python_simple`, test_phase6 and test_phase7 from
the current directory, so run them from `test/python_simple` or give an
absolute path:

```
cd test/python_simple
./test_phase6.sh /path/to/build
```

### The parser test, and ctest

`test_config_parser` checks the parser of the configuration file. CMake
builds it with the library; run it in the build directory:

```
cd build && ./test_config_parser
```

The two tests that need no LTTng session, this one and thread_registry, are
also registered with CTest, so `ctest --test-dir build --output-on-failure`
runs both from any build directory (it tells the parser test where the
source tree is, `PINSIGHT_SOURCE_DIR`, and counts exit status 77 of
thread_registry as skipped). CI (`.github/workflows/ci.yml`) builds two
configurations without CUDA, runs `ctest` and compiles every Python file.

It copies `doc/trace_config_example.txt` to `trace_config.txt` in the
current directory (it finds the file from the build directory, from the root
of the source tree and from `test/trace_config_parse`). It needs no session.
It prints `N passed, N failed, N skipped` and exits with 1 on a failure, on a
skip (it always has the OpenMP, MPI and CUDA domains, so a skip is a bug) or
when nothing passed; it has no exit status 77.

### hello and jacobi

`make all` in this folder builds `hello` and `jacobi` and runs each once
under PInsight, without a session; it passes if the programs run.
`environment.mk` sets the compiler (`CLANG`, default `clang-22`), finds the
libomp of that compiler, and takes the library from `build/` of this
repository (`PINSIGHT_LIB_PATH`). Both can be set on the command line:

```
make CLANG=clang-21 all
```

## Folders that hold no test

- `calling_context/demo`: `run_demo.sh` records a small program and prints
  its call tree, with folded stacks and a picture; no checks (see its
  README.md).
- `cuda-samples`: a copy of NVIDIA's CUDA Samples (CUDA 12.2).
- `Fortran`: an OpenMP hello world in Fortran; its Makefile links a libomp
  from a fixed path.
- `jacobi/run_bench.sh`: an older overhead run of jacobi; the library path
  is written in the script. `overhead/overhead.py` replaces it.
- `LULESH`: the LULESH 2.0 proxy application (MPI and OpenMP), with its own
  Makefile and CMake files and no test target.
- `lttng`: an LTTng-UST example without PInsight (tracepoints in a pthread
  program); `make test` records it.
- `mpiomp_nested`: MPI and OpenMP programs: `test.c` (built by the
  Makefile), `test_mpi_full.c` (every MPI function of the wrapper, 4 ranks;
  exits with 1 when rank 0 prints FAIL), `test_mpi_overhead.c` (a halo
  exchange loop to time MPI calls).
- `vecadd`: a CUDA vector add with the intermediate files of nvcc.
  `vecadd.cu` in this folder is the same kind of program; `make vecaddcuda`
  builds it.
- `overhead`: `overhead.py`, the unit programs and `results/`; see above.
