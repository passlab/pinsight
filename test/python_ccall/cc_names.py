"""cc_names.py: for python_ccall_test.sh. work() calls C functions and methods
of every kind; the program prints the __qualname__ of each callable in the
order of the calls ('expect NAME NAME ...'). The callee_name of the C-call
records of work() has to be the same list.

  cc_names.py           the calls
  cc_names.py numpy     the same and calls of numpy (if it can be imported)
"""
import math
import sys
import time


class Outer:
    class Inner(list):
        pass


def work(data, inner, s, d, bound, inner_bound):
    len(data)                        # a function of a module (builtins)
    data.append(4)                   # a method, called on an object
    bound(5)                         # a method bound to an object
    s.join(["a"])
    str.join(s, ["a"])               # a method, called on the type
    math.sqrt(2.0)                   # a function of an extension module
    dict.fromkeys(data)              # a class method
    str.maketrans("a", "b")          # a static method
    inner.append(1)                  # a method of a base type, on a subclass
    inner_bound(2)                   # bound to an object of a nested class
    d.get(1)
    sorted(data)
    data.sort()
    isinstance(d, dict)
    int.from_bytes(b"\x01", "big")
    time.monotonic()
    try:
        data.index(99)               # leaves by an exception
    except ValueError:
        pass


def work_numpy(np, a):
    np.zeros(3)
    a.sum()


def main():
    data, inner, s, d = [3, 1, 2], Outer.Inner(), "-", {1: 2}
    bound, inner_bound = data.append, inner.append
    expect = [len, list.append, bound, str.join, str.join, math.sqrt,
              dict.fromkeys, str.maketrans, list.append, inner_bound,
              dict.get, sorted, list.sort, isinstance, int.from_bytes,
              time.monotonic, list.index]
    names = [c.__qualname__ for c in expect]
    work(data, inner, s, d, bound, inner_bound)
    print("expect " + " ".join(names), flush=True)
    if len(sys.argv) > 1 and sys.argv[1] == "numpy":
        try:
            import numpy as np
        except ImportError:
            print("no numpy", flush=True)
            return
        a = np.ones(4)
        names = [c.__qualname__ for c in (np.zeros, a.sum)]
        work_numpy(np, a)
        print("expect_numpy " + " ".join(names), flush=True)


main()
