"""Exercises every way a Python frame or a C call can end, plus imports.

Used by test_phase6.sh. Each function below is called N times (N = argv[1]).
Expected function_begin/function_end counts per call of the driver loop:
  catcher 1, raiser 4 (exits by exception), c_raiser 1 (2 of its 4 C calls
  raise), use_gen 1, gen 10 (see comments), gen_throw 1, coro 1, use_coro 1.
"""
import sys


def raiser(n):
    if n == 0:
        raise ValueError("boom")
    return raiser(n - 1)        # every activation exits by PY_UNWIND


def catcher():
    try:
        raiser(3)               # 4 activations of raiser
    except ValueError:
        pass


def c_raiser():
    for s in ("ab", 1, "cd", 2):
        try:
            len(s)              # C call; C_RAISE for 1 and 2 (TypeError)
        except TypeError:
            pass


def gen(n):
    for i in range(n):
        yield i


def use_gen():
    return sum(gen(5))          # gen: 1 start + 5 resumes = 6 activations


def gen_throw():
    g = gen(10)
    next(g)                     # 1 activation (start .. first yield)
    try:
        g.throw(KeyError("x"))  # 1 activation (PY_THROW .. PY_UNWIND)
    except KeyError:
        pass
    g2 = gen(10)
    next(g2)                    # 1 activation
    g2.close()                  # 1 activation (GeneratorExit thrown in)


async def coro():
    return 1


def use_coro():
    c = coro()
    try:
        c.send(None)
    except StopIteration:
        pass


def late_import():
    import json                 # an import made from user code
    return json.dumps([1])


if __name__ == "__main__":
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    for _ in range(n):
        catcher()
        c_raiser()
        use_gen()
        gen_throw()
        use_coro()
    late_import()
