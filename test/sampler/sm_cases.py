"""sm_cases.py: programs of sampler_test.sh.

  spin SECONDS     the main thread runs outer() -> inner() -> step() for
                   SECONDS
  reuse            a function made by exec is run, freed, and another one is
                   made until one gets the address of the freed code object;
                   prints 'reused ADDRESS NAME1 NAME2', or 'not reused'
"""
import gc
import sys
import time


def step(n):
    return n + 1


def inner(end):
    n = 0
    while time.monotonic() < end:
        n = step(n)
    return n


def outer(seconds):
    return inner(time.monotonic() + seconds)


SOURCE = """
def NAME(end):
    import time
    n = 0
    while time.monotonic() < end:
        n += 1
    return n
"""


def make(name):
    ns = {}
    exec(SOURCE.replace("NAME", name), ns)
    return ns[name]


def run_first(f, seconds):
    return f(time.monotonic() + seconds)


def run_second(f, seconds):
    return f(time.monotonic() + seconds)


def reuse():
    for k in range(200):
        first, second = "first_%03d" % k, "secnd_%03d" % k
        f = make(first)
        address = id(f.__code__)
        run_first(f, 0.2)
        del f
        gc.collect()
        g = make(second)
        if id(g.__code__) == address:
            run_second(g, 0.2)
            print("reused 0x%x %s %s" % (address, first, second))
            return
        del g
        gc.collect()
    print("not reused")


if __name__ == "__main__":
    if sys.argv[1] == "spin":
        outer(float(sys.argv[2]))
    elif sys.argv[1] == "reuse":
        reuse()
    print("done", flush=True)
