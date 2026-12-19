"""ti_run.py IDS SCRIPT [ARG...]: for python_tool_id_test.sh. Another tool
holds the sys.monitoring tool ids IDS (e.g. "3,4"; "-" for none) before
PInsight starts, then SCRIPT runs under PInsight, as with
"python3 -m pinsight SCRIPT ARG...".

The tool with the lowest id of IDS counts the calls of the function work()
with a callback of its own. Prints, after SCRIPT:

    other_count N        the calls of work() that tool saw (if IDS is not "-")
    after [...]          the tools registered once PInsight has ended
"""
import runpy
import sys

ids = [] if sys.argv[1] == "-" else [int(x) for x in sys.argv[1].split(",")]
count = 0


def on_start(code, offset):
    global count
    if code.co_name == "work":
        count += 1


for i in ids:
    sys.monitoring.use_tool_id(i, "other%d" % i)
if ids:
    sys.monitoring.register_callback(
        ids[0], sys.monitoring.events.PY_START, on_start)
    sys.monitoring.set_events(ids[0], sys.monitoring.events.PY_START)

sys.argv = ["pinsight"] + sys.argv[2:]
try:
    runpy.run_module("pinsight", run_name="__main__", alter_sys=True)
finally:
    if ids:
        sys.monitoring.set_events(ids[0], 0)
        print("other_count %d" % count)
    print("after", [sys.monitoring.get_tool(i) for i in range(6)], flush=True)
