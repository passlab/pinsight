"""ti_prog.py [SECONDS]: for python_tool_id_test.sh. Prints the tools
registered with sys.monitoring ('tools [...]'), calls work() five times, and
with SECONDS runs a loop for that long."""
import sys
import time


def work(n):
    return n + 1


def spin(seconds):
    end = time.monotonic() + seconds
    n = 0
    while time.monotonic() < end:
        for i in range(20000):
            n += i
    return n


print("tools", [sys.monitoring.get_tool(i) for i in range(6)], flush=True)
total = 0
for k in range(5):
    total = work(total)
if len(sys.argv) > 1:
    spin(float(sys.argv[1]))
print("done", total, flush=True)
