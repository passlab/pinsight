"""Overhead unit programs for the Python domain (see overhead.py).

    ov_python.py call N    N calls of an empty Python function
    ov_python.py ccall N   N calls of len(), a function written in C. The
                           records of a C call follow the execution of the
                           Python function that makes it, so that function
                           first runs ENCLOSING_RUNS times with one call: with
                           a quota (max_num_traces) below that, the timed
                           execution is one that is no longer traced
    ov_python.py cmethod N N calls of d.get(1), a method of a built-in type
                           (its name in a record has two parts, "dict.get")

Prints the time of the loop:  OVERHEAD ns=<nanoseconds> n=<N>
"""
import sys
import time

ENCLOSING_RUNS = 20


def empty():
    pass


def run_call(n):
    f = empty
    t0 = time.perf_counter_ns()
    for _ in range(n):
        f()
    return time.perf_counter_ns() - t0


def run_ccall(n):
    x = ()
    t0 = time.perf_counter_ns()
    for _ in range(n):
        len(x)
    return time.perf_counter_ns() - t0


def run_cmethod(n):
    d = {1: 2}
    t0 = time.perf_counter_ns()
    for _ in range(n):
        d.get(1)
    return time.perf_counter_ns() - t0


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("call", "ccall", "cmethod"):
        sys.exit("usage: ov_python.py call|ccall|cmethod N")
    n = int(sys.argv[2])
    if sys.argv[1] == "call":
        ns = run_call(n)
    else:
        run = run_ccall if sys.argv[1] == "ccall" else run_cmethod
        for _ in range(ENCLOSING_RUNS):
            run(1)
        ns = run(n)
    print(f"OVERHEAD ns={ns} n={n}")


main()
