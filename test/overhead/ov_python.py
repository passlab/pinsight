"""Overhead unit programs for the Python domain (see overhead.py).

    ov_python.py call N    N calls of an empty Python function
    ov_python.py ccall N   N calls of len(), a function written in C. The
                           records of a C call follow the execution of the
                           Python function that makes it, so that function
                           first runs ENCLOSING_RUNS times with one call: with
                           a quota (max_num_traces) below that, the timed
                           execution is one that is no longer traced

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


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("call", "ccall"):
        sys.exit("usage: ov_python.py call|ccall N")
    n = int(sys.argv[2])
    if sys.argv[1] == "call":
        ns = run_call(n)
    else:
        for _ in range(ENCLOSING_RUNS):
            run_ccall(1)
        ns = run_ccall(n)
    print(f"OVERHEAD ns={ns} n={n}")


main()
