"""py_fork.py: work() 20 times, a fork, work() 20 times in the child (which
ends with sys.exit, through the launcher's deactivate()), work() 20 times in
the parent. With an argument: each phase also spins that many seconds, for
the sampler."""
import os
import sys
import time

SPIN = float(sys.argv[1]) if len(sys.argv) > 1 else 0.0


def work():
    return len("ab")


def phase():
    for _ in range(20):
        work()
    end = time.monotonic() + SPIN
    while time.monotonic() < end:
        pass


phase()
sys.stdout.flush()
pid = os.fork()
if pid == 0:
    phase()
    print("child done", flush=True)
    sys.exit(0)
_, status = os.waitpid(pid, 0)
phase()
print(f"child {pid} status {status}")
print("py_fork done")
