"""For mode_switch_test.sh: a Python program whose mode is switched between
phases.

    python3 -m pinsight py_phases.py DIR PHASES K

Writes its process id to DIR/pid. Each phase is K calls of work(), which
calls len(). Before phase n (n >= 2) it waits until the file DIR/go<n>
exists: the test switches the mode, then creates the file.
"""
import os
import sys
import time

DATA = [1, 2, 3]


def work():
    return len(DATA)


def main(directory, phases, k):
    with open(os.path.join(directory, "pid"), "w") as f:
        f.write("%d\n" % os.getpid())
    total = 0
    for p in range(1, phases + 1):
        if p > 1:
            go = os.path.join(directory, "go%d" % p)
            for _ in range(3000):  # 60 s
                if os.path.exists(go):
                    break
                time.sleep(0.02)
            else:
                sys.exit("py_phases: no " + go)
        for _ in range(k):
            total += work()
    print("py_phases done %d" % total)


main(sys.argv[1], int(sys.argv[2]), int(sys.argv[3]))
