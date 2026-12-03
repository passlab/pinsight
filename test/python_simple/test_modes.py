"""Mode and event-switch changes at run time, for test_phase7.sh.

usage: test_modes.py <config-file>   (run under "python3 -m pinsight")

Rewrites the config file, reloads it with SIGUSR1 and waits until the
sys.monitoring event mask of the PInsight tool reaches the expected state.
After each step it prints

    STATE <step> <function-events-on> <CALL-on> <tool-registered>

and runs work_<step>(), so the trace shows what was recorded in that state.
"""
import os
import signal
import sys
import time

import _pinsight_python

TOOL_ID = 3
OFF, STANDBY, MONITORING, TRACING = 1, 2, 3, 4   # domain_trace_mode_t
E = sys.monitoring.events
CFG = sys.argv[1]


def state():
    if sys.monitoring.get_tool(TOOL_ID) is None:
        return (0, 0, 0)
    m = sys.monitoring.get_events(TOOL_ID)
    return (int(bool(m & E.PY_START)), int(bool(m & E.CALL)), 1)


def reload(text, expect, mode):
    """Rewrite the config, reload it, and wait until the domain's mode is
    `mode` and the event mask is in the `expect` state (the reload is done by
    the control thread; the mask is then set on this thread)."""
    with open(CFG, "w") as f:
        f.write(text)
    os.kill(os.getpid(), signal.SIGUSR1)
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if _pinsight_python.get_trace_state()[0] == mode and state() == expect:
            break
        time.sleep(0.01)


def work_start():   len("ab")
def work_tracing(): len("ab")
def work_noc():     len("ab")
def work_monitor(): len("ab")
def work_standby(): len("ab")
def work_bothoff(): len("ab")
def work_again():   len("ab")
def work_off():     len("ab")
def work_after():   len("ab")


def step(name, fn):
    print("STATE", name, *state(), flush=True)
    for _ in range(5):
        fn()


T = "[Python.tracing]\n    trace_mode = %s\n"
BOTH_ON = "    pysysmon_py_func = on\n    pysysmon_c_func = on\n"
step("start", work_start)                      # as configured by the test
reload(T % "TRACING", (1, 1, 1), TRACING)
step("tracing", work_tracing)
reload(T % "TRACING" + "    pysysmon_c_func = off\n", (1, 0, 1), TRACING)
step("noc", work_noc)
reload(T % "MONITORING", (1, 0, 1), MONITORING)
step("monitor", work_monitor)
reload(T % "STANDBY", (0, 0, 1), STANDBY)
step("standby", work_standby)
reload(T % "TRACING" + "    pysysmon_py_func = off\n    pysysmon_c_func = off\n",
       (0, 0, 1), TRACING)
step("bothoff", work_bothoff)
# a reload keeps switches it does not mention, so turn them on again
reload(T % "TRACING" + BOTH_ON, (1, 1, 1), TRACING)
step("again", work_again)
reload(T % "OFF", (0, 0, 0), OFF)
step("off", work_off)
reload(T % "TRACING" + BOTH_ON, (0, 0, 0), TRACING)   # OFF is permanent
step("after", work_after)
