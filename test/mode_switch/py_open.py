"""For mode_switch_test.sh: the mode is switched while Python functions are
open, on the main thread and on a second thread.

    python3 -m pinsight py_open.py DIR K

outer() calls work() once, starts a thread, and calls hold(). The thread runs
tmain(), which calls work() once and then thold(). hold() and thold() return
when the file DIR/go2 exists; the test switches the mode while both are open
(it waits for DIR/in_hold), then creates the file. After that outer() and
tmain() call work() K times each.

Writes its process id to DIR/pid.
"""
import os
import sys
import threading
import time

DATA = [1, 2, 3]
DIR = sys.argv[1]
K = int(sys.argv[2])
GO = os.path.join(DIR, "go2")
ready = threading.Event()


def work():
    return len(DATA)


def wait_for_go():
    for _ in range(3000):  # 60 s
        if os.path.exists(GO):
            return
        time.sleep(0.02)
    os._exit(3)


def hold():
    wait_for_go()


def thold():
    ready.set()
    wait_for_go()


def tmain(result):
    n = work()
    thold()
    for _ in range(K):
        n += work()
    result.append(n)


def outer():
    n = work()
    result = []
    t = threading.Thread(target=tmain, args=(result,))
    t.start()
    ready.wait()
    open(os.path.join(DIR, "in_hold"), "w").close()
    hold()
    for _ in range(K):
        n += work()
    t.join()
    return n + result[0]


with open(os.path.join(DIR, "pid"), "w") as f:
    f.write("%d\n" % os.getpid())
print("py_open done %d" % outer())
