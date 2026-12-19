"""sm_cases.py: programs of sampler_test.sh.

  spin SECONDS     the main thread runs outer() -> inner() -> step() for
                   SECONDS
  reuse            a function made by exec is run, freed, and another one is
                   made until one gets the address of the freed code object;
                   prints 'reused ADDRESS NAME1 NAME2', or 'not reused'
  two SECONDS      two threads: one runs work_a() -> leaf_a(), the other
                   work_b() -> leaf_b(), for SECONDS; the main thread waits
  deep N SECONDS   down() calls itself N deep, then bottom() runs for SECONDS
  nest SECONDS     the main thread and a second thread run phase() -> mid()
                   -> leaf() for SECONDS; each leaf() takes about 2 ms and
                   ends with a burst of 20 calls of tick()

Every program writes its process id to the file $SM_PIDFILE, if that is set,
and prints the tools registered with sys.monitoring ('tools [...]').
"""
import gc
import os
import sys
import threading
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


def leaf_a(n):
    return n + 1


def work_a(end):
    n = 0
    while time.monotonic() < end:
        n = leaf_a(n)
    return n


def leaf_b(n):
    return n + 2


def work_b(end):
    n = 0
    while time.monotonic() < end:
        n = leaf_b(n)
    return n


def two(seconds):
    end = time.monotonic() + seconds
    threads = [threading.Thread(target=work_a, args=(end,)),
               threading.Thread(target=work_b, args=(end,))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()


def bottom(end):
    n = 0
    while time.monotonic() < end:
        for i in range(20000):
            n += i
    return n


def down(n, end):
    if n > 1:
        return down(n - 1, end)
    return bottom(end)


def tick(n):
    return n + 1


def leaf(n):
    for i in range(30000):  # about 2 ms
        n += i
    for i in range(20):
        n = tick(n)
    return n


def mid(n):
    return leaf(leaf(n))


def phase(end):
    n = 0
    while time.monotonic() < end:
        n = mid(n)
    return n


def nest(seconds):
    end = time.monotonic() + seconds
    t = threading.Thread(target=phase, args=(end,))
    t.start()
    phase(end)
    t.join()


if __name__ == "__main__":
    if os.environ.get("SM_PIDFILE"):
        with open(os.environ["SM_PIDFILE"], "w") as f:
            f.write("%d\n" % os.getpid())
    print("tools", [sys.monitoring.get_tool(i) for i in range(6)], flush=True)
    if sys.argv[1] == "spin":
        outer(float(sys.argv[2]))
    elif sys.argv[1] == "reuse":
        reuse()
    elif sys.argv[1] == "two":
        two(float(sys.argv[2]))
    elif sys.argv[1] == "deep":
        down(int(sys.argv[2]), time.monotonic() + float(sys.argv[3]))
    elif sys.argv[1] == "nest":
        nest(float(sys.argv[2]))
    print("done", flush=True)
