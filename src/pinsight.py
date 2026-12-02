"""
pinsight.py — Python launcher for PInsight sys.monitoring tracing.

Usage:
    python3 -m pinsight <your_script.py> [args...]

This module:
  1. Imports the _pinsight_python C extension (pysysmon_callback.c)
  2. Compiles the target script
  3. Registers sys.monitoring callbacks for function begin/end
     (PY_START/PY_RESUME/PY_THROW, PY_RETURN/PY_YIELD/PY_UNWIND) and C calls
     (CALL, C_RETURN/C_RAISE)
  4. Executes the script as __main__
  5. Deactivates tracing on exit

Requires Python 3.12+ (PEP 669 sys.monitoring).
"""
import sys
import runpy
import os

# Helper to find the compiled C-extension in the build directory during development.
# In a fully installed environment, this wouldn't be necessary.
__current_dir = os.path.dirname(os.path.abspath(__file__))
__build_dir = os.path.join(__current_dir, '..', 'build')
if os.path.exists(os.path.join(__build_dir, '_pinsight_python.so')):
    sys.path.insert(0, __build_dir)
elif os.path.exists(os.path.join(__current_dir, '_pinsight_python.so')):
    sys.path.insert(0, __current_dir)

try:
    import _pinsight_python
except ImportError as e:
    print(f"PInsight Error: Failed to import _pinsight_python C-extension: {e}")
    print("Make sure you have compiled PInsight with -DPINSIGHT_PYTHON=TRUE.")
    sys.exit(1)

TOOL_ID = 3
_PINSIGHT_TRACE_MODE_OFF = 1  # matches domain_trace_mode_t

# The sys.monitoring events behind each PInsight record type. Each event has
# its own C entry point (see activate()); the groups are used to unregister
# them all in deactivate().
_E = sys.monitoring.events
_FUNCTION_BEGIN_EVENTS = (_E.PY_START, _E.PY_RESUME, _E.PY_THROW)
_FUNCTION_END_EVENTS = (_E.PY_RETURN, _E.PY_YIELD, _E.PY_UNWIND)
_C_CALL_END_EVENTS = (_E.C_RETURN, _E.C_RAISE)

# Set when activate() registered sys.monitoring callbacks (the EVENT
# instrument); the SAMPLE instrument is independent (two-instrument rule).
_callbacks_registered = False

def activate(events=("function", "c_call")):
    """
    Activates PInsight's two instruments independently (hybrid design REV 10):

      EVENT instrument  — sys.monitoring callbacks, registered only when the
                          configured trace_mode is above OFF. A pure-sampler
                          config ([Python.tracing] trace_mode = OFF) never
                          registers callbacks and pays zero dispatch.
      SAMPLE instrument — the stack probe is always registered (bookkeeping
                          only); its thread spawns lazily iff
                          [Python.sampling] interval_us > 0, now or after a
                          SIGUSR1/window reload.

    Args:
        events: tuple of event categories to enable.
                "function" enables Python function tracing: PY_START,
                    PY_RESUME, PY_THROW (begin) and PY_RETURN, PY_YIELD,
                    PY_UNWIND (end).
                "c_call" enables C extension call tracing: CALL (begin) and
                    C_RETURN, C_RAISE (end).
                () disables callback registration regardless of trace_mode.

    Calling activate() again while active is a no-op.
    """
    global _callbacks_registered
    if _callbacks_registered:
        return
    intended_mode, sampling_interval_us = _pinsight_python.get_config()

    # SAMPLE instrument: register the probe (lazy; independent of modes).
    _pinsight_python.start_sampler()

    # EVENT instrument: only when the configured mode is above OFF.
    if intended_mode <= _PINSIGHT_TRACE_MODE_OFF or not events:
        return

    _callbacks_registered = True
    sys.monitoring.use_tool_id(TOOL_ID, "pinsight")
    E = sys.monitoring.events
    event_mask = 0

    # trace_during_import setting: everything a thread runs inside
    # importlib's _find_and_load is skipped by the callbacks unless the config
    # sets trace_during_import = on (see pysysmon_callback.c). This is not
    # import tracing: no record is written for the imports themselves.
    import importlib._bootstrap
    _pinsight_python.set_find_and_load_code(
        importlib._bootstrap._find_and_load.__code__)
    # deactivate() is entered while the events are still on but never seen to
    # return; keep that frame out of the trace.
    _pinsight_python.set_ignored_code(deactivate.__code__)

    cb = _pinsight_python
    if "function" in events:
        # Begin: a frame starts running (a call, or a generator/coroutine
        # resumed). End: it stops running (return, yield, or exit by an
        # exception). One C entry point per event, so each record carries
        # its kind.
        for ev, fn in ((E.PY_START, cb.on_py_start),
                       (E.PY_RESUME, cb.on_py_resume),
                       (E.PY_THROW, cb.on_py_throw),
                       (E.PY_RETURN, cb.on_py_return),
                       (E.PY_YIELD, cb.on_py_yield),
                       (E.PY_UNWIND, cb.on_py_unwind)):
            sys.monitoring.register_callback(TOOL_ID, ev, fn)
            event_mask |= ev

    if "c_call" in events:
        sys.monitoring.register_callback(TOOL_ID, E.CALL, cb.on_c_start)
        # C_RETURN and C_RAISE are "dependent" events in Python 3.12+: they
        # fire automatically when CALL is enabled and a callback is
        # registered. They must NOT be set explicitly in the event mask
        # (doing so raises ValueError on Python 3.14+).
        sys.monitoring.register_callback(TOOL_ID, E.C_RETURN, cb.on_c_return)
        sys.monitoring.register_callback(TOOL_ID, E.C_RAISE, cb.on_c_raise)
        event_mask |= E.CALL

    # Enabling the events opens the tracing window. The domain's trace mode is
    # not touched here: it is whatever the config file / env resolved.
    sys.monitoring.set_events(TOOL_ID, event_mask)

def deactivate():
    """
    Deactivates PInsight tracing/sampling for Python. Calling it again, or
    without a prior activate(), is a no-op.
    """
    global _callbacks_registered
    # Stop the sampler FIRST: the framework joins the sampler thread, which
    # must happen before any interpreter teardown (the probe takes the GIL).
    _pinsight_python.stop_sampler()

    if not _callbacks_registered:
        return

    # Clear the event mask: this is what stops the callbacks from firing.
    sys.monitoring.set_events(TOOL_ID, 0)
    # Unregister every callback activate() may have registered. Python 3.14+
    # does this in free_tool_id(), but 3.12/3.13 leave the callbacks registered
    # under the freed tool id, so do it explicitly on all versions.
    # Unregistering an event that was never registered is a no-op.
    for event in (_FUNCTION_BEGIN_EVENTS + _FUNCTION_END_EVENTS +
                  (sys.monitoring.events.CALL,) + _C_CALL_END_EVENTS):
        sys.monitoring.register_callback(TOOL_ID, event, None)
    sys.monitoring.free_tool_id(TOOL_ID)
    _pinsight_python.set_find_and_load_code(None)
    _callbacks_registered = False

def _run_script(script_name):
    """Run a script file as __main__ with tracing on.

    The script is compiled and executed here instead of through
    runpy.run_path(): run_path's own helper functions would be traced as the
    first ~25 function records of every run. Tracing is activated after the
    compile, so the first traced function is the script's <module>.

    A directory or zip file with a __main__.py still goes through
    runpy.run_path() (its helper frames are then traced).
    """
    import io
    import types

    if not os.path.isfile(script_name) or script_name.endswith((".zip", ".pyz")):
        activate()
        try:
            runpy.run_path(script_name, run_name="__main__")
        finally:
            deactivate()
        return

    with io.open_code(script_name) as f:
        source = f.read()
    code = compile(source, script_name, "exec", dont_inherit=True)

    # Same environment as "python script.py": a fresh __main__ module, and the
    # script's directory first on sys.path.
    main_module = types.ModuleType("__main__")
    main_module.__file__ = script_name
    main_module.__builtins__ = __builtins__
    sys.modules["__main__"] = main_module
    sys.path.insert(0, os.path.dirname(os.path.abspath(script_name)))

    activate()
    try:
        exec(code, main_module.__dict__)
    finally:
        deactivate()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python3 -m pinsight <your_script.py> [args...]")
        sys.exit(1)

    # Shift sys.argv so the target script sees itself as argv[0]
    script_name = sys.argv[1]
    sys.argv = sys.argv[1:]

    print(f"[PInsight] Tracing activated for: {script_name}")
    try:
        _run_script(script_name)
    finally:
        print("[PInsight] Tracing deactivated")
