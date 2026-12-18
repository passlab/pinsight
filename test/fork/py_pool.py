"""py_pool.py METHOD: a multiprocessing pool of two workers with the start
method METHOD (fork, forkserver, spawn)."""
import multiprocessing
import sys


def square(x):
    return x * x


if __name__ == "__main__":
    ctx = multiprocessing.get_context(sys.argv[1])
    with ctx.Pool(2) as pool:
        print("py_pool done", sum(pool.map(square, range(100))))
