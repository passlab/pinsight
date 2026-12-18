"""py_fork_many.py N: N forks, one after the other, while a second thread
runs Python code; each child does a little work and ends with sys.exit."""
import os
import sys
import threading

N = int(sys.argv[1])
stop = False


def busy():
    x = 0
    while not stop:
        x += len("ab")


def work(n):
    return sum(len("ab") for _ in range(n))


t = threading.Thread(target=busy)
t.start()
bad = 0
for i in range(N):
    work(200)
    pid = os.fork()
    if pid == 0:
        work(200)
        sys.exit(0)
    _, status = os.waitpid(pid, 0)
    bad += status != 0
stop = True
t.join()
print(f"py_fork_many done forks {N} bad {bad}")
