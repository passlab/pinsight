# T1: Python calls an OpenMP library. The OpenMP runtime starts at the first
# call of compute(), while <module>, run, outer and compute are open. A second
# Python thread then does the same and becomes an OpenMP initial thread too.
import ctypes, os, sys, threading

lib = None

def load():
    global lib
    lib = ctypes.CDLL(sys.argv[1])
    lib.ompwork.restype = ctypes.c_long

def compute(n):
    return lib.ompwork(n)

def outer(k):
    t = 0
    for i in range(k):
        t += compute(1000)
    return t

def run():
    load()
    return outer(5)

print(run())
th = threading.Thread(target=outer, args=(3,))
th.start()
th.join()
