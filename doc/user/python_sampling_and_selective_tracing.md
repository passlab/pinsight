# Python: sampling and selective tracing

Tracing every function call of a Python program is expensive: the example
below runs eight times slower and writes more than a megabyte of trace per
step. This document describes the two ways PInsight offers to look at a
Python program at low cost, and how to use them together:

- **sampling**: PInsight reads the stack of every Python thread at a fixed
  interval. It shows where the time goes, in every function, at a cost that
  does not depend on how many calls the program makes;
- **selective tracing**: PInsight records the begin and the end of the
  functions you name, and nothing else. A function that is not recorded
  costs nothing.

The reference for every key is [trace_config_format.md](trace_config_format.md)
and [python_trace_config.md](python_trace_config.md). The numbers here were
measured on one workstation (Xeon W-2133, Python 3.14); they show the
proportions, not what your machine will give.

## The example

`train.py` stands for a training loop. A step calls three stages, and each
stage makes 2,000 small calls:

```python
def scale(x):
    return x * 1.0001

def load_batch(n):
    return [scale(float(i)) for i in range(n)]

def forward(batch):
    total = 0.0
    for x in batch:
        total += scale(x)
    return total

def backward(batch, loss):
    return [scale(x) - loss * 1e-9 for x in batch]

def train_step(n):
    batch = load_batch(n)
    loss = forward(batch)
    backward(batch, loss)
    return loss

def main(steps):
    for _ in range(steps):
        train_step(2000)
```

A program runs under PInsight with

```bash
export PINSIGHT_CONFIG_FILE=my.cfg
LD_PRELOAD=/path/to/libpinsight.so python3 -m pinsight train.py
```

and an LTTng session records what PInsight writes (`scripts/trace.sh`, or
`lttng enable-event -u 'pysysmon_pinsight_lttng_ust:*'` in a session of your
own).

| How | Time per step | Records per step |
|---|---|---|
| without PInsight | 0.63 ms | |
| every function traced (the default) | 5.08 ms | 12,008 (1.2 MB) |
| only `train_step` traced | as without PInsight (see below) | 2 |
| sampled every 10 ms, nothing traced | 0.65 ms | 1 per 16 steps |

## Sampling

```ini
[Python.tracing]
    # no function records, no cost per call
    trace_mode = OFF

[Python.sampling]
    # a sample every 10 ms
    interval_us = 10000
```

or, without a file, `PINSIGHT_TRACE_PYTHON=OFF PINSIGHT_SAMPLING_PYTHON=10000`.

Sampling does not depend on `trace_mode`: it works with tracing off, as
here, and next to tracing in any mode.

### What a sample is

At every tick PInsight's sampler thread writes one `stack_sample` record
for each Python thread that is running Python code:

```
stack_sample:  { tid = 3197347, python_thread_id = 1, truncated = 0,
                 code_ids = [ 131021078783536, 131021075783600, ... ] }
code_manifest: { code_id = 0x7729B8DBE630, qualname = "load_batch",
                 filename = "train.py", lineno = 9 }
```

`code_ids` is the stack, the innermost function first. Each element is a
number that stands for one function; its name, file and line are in a
`code_manifest` record with the same number in `code_id` (the text tools
print the one in decimal and the other in hex). The rule for a reader: the
name of a number in a sample is the last `code_manifest` of that number
before the sample, or the first one after it if there is none before. The
details, and why a number can have two names in one trace, are in
[python_trace_config.md](python_trace_config.md), "The names of sampled
functions".

`tid` is the operating system's id of the sampled thread, the same as in
every other record of that thread.

### Reading the samples

There is no analysis script for samples yet. This short one prints, for
each function, the share of the samples in which it is the innermost
function (self) and in which it is anywhere on the stack (total):

```python
"""top.py TRACE.txt   (babeltrace2 TRACE_DIR > TRACE.txt)"""
import collections, re, sys

names, self_n, total_n, n = {}, collections.Counter(), collections.Counter(), 0
for line in open(sys.argv[1]):
    if ":code_manifest:" in line:      # the name of a number, from here on
        m = re.search(r'code_id = (\w+), qualname = "([^"]*)"', line)
        names[int(m[1], 16)] = m[2]
    elif ":stack_sample:" in line:     # numbers, the innermost first
        ids = [int(x) for x in re.findall(r"\] = (\d+)", line)]
        stack = [names.get(i, hex(i)) for i in ids]
        n += 1
        self_n[stack[0]] += 1
        total_n.update(set(stack))
print("%d samples" % n)
for name, k in self_n.most_common(6):
    print("%5.1f%% self %5.1f%% total  %s" % (100 * k / n, 100 * total_n[name] / n, name))
```

For the example, 4 seconds of it:

```
401 samples
 33.7% self  35.7% total  load_batch
 19.2% self  27.4% total  backward
 18.7% self  18.7% total  scale
 18.0% self  26.4% total  forward
 10.5% self 100.0% total  main
```

### How to read the numbers

- **A sample shows the stack at the thread's next switch point, not at the
  tick.** To read a thread's stack the sampler takes the interpreter's lock
  (the GIL), and a thread gives the lock up only at certain points: where a
  function begins and at the end of a loop iteration. Time that passes
  between two such points is counted at the later one. The 10 % of `main`
  above are an example: they are the freeing of a step's 4,000 numbers when
  `train_step` returns, and the next switch point after that is the end of
  the loop in `main`. With a loop of one iteration added at the end of
  `train_step`, the same 10 % appear as `train_step`.
- **A long call into C that keeps the GIL is one switch point.** Its time is
  counted at the Python function that made the call. A C call that releases
  the GIL (most of NumPy and PyTorch, I/O, `time.sleep`) is sampled like
  any other moment: the stack ends at the Python function that made it.
- **Only Python functions are in a stack.** Functions written in C have no
  entry.
- **A thread that is not running Python code** (no Python frame) has no
  sample.

### Keys

| Key in `[Python.sampling]` | Default | Meaning |
|---|---|---|
| `interval_us` | 0 (off) | the time between two ticks; can be changed while the program runs |
| `max_depth` | 128 | the most functions of a stack that are written, the innermost ones; a longer stack has `truncated = 1` |
| `sampler_thread` | `shared` | `own` gives Python's sampler a thread of its own; taken when the program starts |
| `process_fraction` | 1.0 | sample only this share of the processes of a run (decided once per process, at random) |

`output` and `overhead_budget` are accepted and have no effect yet.

The interval can be changed while the program runs: edit the file and send
`SIGUSR1`, or name it in a window end action (`Python:sampling=10000`).

### What it costs, and its limits

- **The program.** At every tick the sampled threads wait while the sampler
  holds the GIL: 17 µs with one thread, about 50 µs with nine. The example
  ran 3 % slower sampled every 10 ms.
- **PInsight's sampler thread** uses about 13,000 instructions per tick for
  a stack of 68 functions.
- **Shorter intervals do not give more samples in proportion.** The sampler
  has to wait until a thread gives up the GIL, which takes up to the
  interpreter's switch interval (5 ms). An `interval_us` below 5,000 that
  comes from `[Sampling.default]` is raised to 5,000.
- **Several busy Python threads.** The sampler competes with them for the
  GIL and misses ticks: with two busy threads it got about a third of the
  ticks of a 10 ms interval. It counts what it missed and prints it when the
  program ends (`ticks=... missed=...`). The samples it does take are
  correct.
- **A child process made by `fork`** is not sampled.

## Selective tracing

```ini
[Python.tracing]
    trace_mode = TRACING

[Lexgion(Python).default]       ; every function: no record
    pysysmon_py_func = off
    pysysmon_c_func  = off

[Lexgion(Python:train_step)]    ; this one: function_begin and function_end
    pysysmon_py_func = on
```

The trace of the example then has two records per step, the begin and the
end of `train_step`, and no record of any other function.

A section can name several functions, a method by its qualified name, and
a file to tell two functions of the same name apart:

```ini
[Lexgion(Python:train_step, Python:Trainer.validate)]
    pysysmon_py_func = on

[Lexgion(Python:model.py:forward)]      ; forward() in model.py only
    pysysmon_py_func = on
```

A name matches one function; there are no patterns.

### A function that is not recorded costs nothing

The interpreter calls PInsight at the begin and the end of every function.
For a function that will not be recorded, PInsight tells the interpreter at
the function's first call to stop doing that. From then on the function
runs as without PInsight: the example executes the same number of
instructions with the configuration above as without PInsight (6.03 million
per step in both; the difference, 0.15 %, is the two records of
`train_step`).

The same happens to a function that has used up a quota:

```ini
[Lexgion(Python).default]
    # the first 100 calls of each function
    max_num_traces = 100
```

What to know:

- The quota is counted per thread, but a function is switched off for all
  threads by the first thread that uses up its quota. With several threads
  the number of recorded calls of a function is between the quota and the
  quota times the number of threads.
- A function limited by `tracing_rate` (1 call in N) is not switched off:
  PInsight has to see every call to count it.
- Everything is decided anew after a reload of a changed configuration file
  (`SIGUSR1`), a mode change and a window action. A changed file restarts
  every quota, whatever was changed in it: a function that had used up its
  100 calls is recorded for up to 100 more, also if only `interval_us` was
  changed. A window end action that sets a domain to TRACING does the same.
- A function is not switched off while a recorded call of it is still
  running, so every begin record has its end record.
- `trace_mode = MONITORING` (count the calls, write no record) costs one
  callback per call, about 500 instructions.

The full list of rules is in [python_trace_config.md](python_trace_config.md),
"A function that will not be recorded costs nothing".

### Calls of C functions

`pysysmon_c_func = on` in a function's section adds a `c_call_begin` and a
`c_call_end` for each call of a built-in function or method the function
makes (`len`, `list.append`, `numpy.zeros`). The interpreter then reports
every call that function makes, also calls of Python functions, at about
580 instructions each. Turn it on for the functions whose calls into C
you want to see, not in the default section.

## Using both

A way to work that keeps the cost low throughout:

1. **Sample** the program with tracing off. The profile shows the functions
   that matter.
2. **Trace those functions** by name, with everything else off, and keep
   sampling on. The trace then has the exact begin and end of every call of
   the chosen functions, and the samples say what happened inside them.

```ini
[Python.tracing]
    trace_mode = TRACING
[Python.sampling]
    interval_us = 10000
[Lexgion(Python).default]
    pysysmon_py_func = off
    pysysmon_c_func  = off
[Lexgion(Python:train_step)]
    pysysmon_py_func = on
```

### A sample among the function records

A function record and a sample carry the same `tid`, and the same number
for a function (`code_id` in a function record, an element of `code_ids`
in a sample). The sampler writes a thread's sample while it holds the GIL,
so the order in the trace is the order in which things happened:

**The recorded functions in a sample's stack are the functions that are
open on its thread**: those with a `function_begin` before the sample and
no `function_end` yet. In the example, a sample between the begin and the
end of a `train_step` has `train_step` on its stack, and a reader can
assign the sample to that step.

One exception to expect: a sample can show a recorded function whose
`function_begin` is the thread's next record. The interpreter can switch
threads at a function's entry, when the function is already on the stack
and its begin has not been reported yet.

## Not available

So that nobody looks for them:

- keys that select functions by pattern (`trace_scope`, `scope_include`,
  `scope_exclude`); a section names its functions one by one;
- a profile computed inside the program (`output = profile`), and an
  interval that adapts to a cost limit (`overhead_budget`);
- stacks of C and C++ code, and sampling in the other domains (OpenMP, MPI,
  CUDA);
- an analysis script and a TraceCompass view for samples;
- free-threaded Python (a build without the GIL).
