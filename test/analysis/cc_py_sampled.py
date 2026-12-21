# Python calls an OpenMP library, on two threads, for SECONDS (default 2):
# for the calling context of OpenMP records with Python sampling on
# (analysis_test.sh, A10). compute() calls the library; busy() is Python
# work that the samples see.
#   usage: python3 -m pinsight cc_py_sampled.py <libompwork.so> [SECONDS]
import ctypes
import sys
import threading
import time

lib = ctypes.CDLL(sys.argv[1])
lib.ompwork.restype = ctypes.c_long
SECONDS = float(sys.argv[2]) if len(sys.argv) > 2 else 2.0


def compute(n):
    return lib.ompwork(n)


def busy(k):
    s = 0
    for i in range(k):
        s += i * i
    return s


def outer(seconds):
    end = time.time() + seconds
    t = 0
    while time.time() < end:
        t += compute(20000)
        t += busy(20000)
    return t


def run():
    return outer(SECONDS)


th = threading.Thread(target=outer, args=(SECONDS,))
th.start()
print(run() > 0)
th.join()
