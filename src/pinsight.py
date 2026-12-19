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

# The sys.monitoring tool id PInsight holds while its callbacks are registered
# (None: it holds none). The interpreter has six ids. 0, 1, 2 and 5 have names
# (debugger, coverage, profiler, optimizer) and 3 and 4 are for other tools:
# PInsight takes the first free one of 3, 4 and 2. It does not take 0, 1 or 5:
# a debugger or coverage tool started later would fail.
TOOL_ID = None
_TOOL_ID_CHOICES = (3, 4, sys.monitoring.PROFILER_ID)
# domain_trace_mode_t values
_PINSIGHT_TRACE_MODE_OFF = 1
_PINSIGHT_TRACE_MODE_MONITORING = 3
_PINSIGHT_TRACE_MODE_TRACING = 4

# The sys.monitoring events behind each PInsight record type. Each event has
# its own C entry point (see activate()).
_E = sys.monitoring.events
_FUNCTION_BEGIN_EVENTS = (_E.PY_START, _E.PY_RESUME, _E.PY_THROW)
_FUNCTION_END_EVENTS = (_E.PY_RETURN, _E.PY_YIELD, _E.PY_UNWIND)
_C_CALL_END_EVENTS = (_E.C_RETURN, _E.C_RAISE)
_FUNCTION_MASK = (_E.PY_START | _E.PY_RESUME | _E.PY_THROW |
                  _E.PY_RETURN | _E.PY_YIELD | _E.PY_UNWIND)
# C_RETURN and C_RAISE are "dependent" events: they fire when CALL is enabled
# and a callback is registered, and must NOT be in the event mask themselves
# (ValueError on Python 3.14+).
_C_CALL_MASK = _E.CALL

# Set when activate() registered sys.monitoring callbacks (the EVENT
# instrument); the SAMPLE instrument is independent (two-instrument rule).
_callbacks_registered = False
_registered_mask = 0   # events that have a callback registered
_current_mask = 0      # the event mask last given to sys.monitoring


def _wanted_mask():
    """The event mask for the domain's current mode and event switches.

    The interpreter calls us only for events in the mask, so a state that
    needs no callback costs nothing per call:

      STANDBY                          0
      MONITORING                       function events (C-call callbacks only
                                       write records, which this mode does not)
      TRACING, pysysmon_c_func on      function events + CALL (a C-call record
                                       needs its enclosing function's decision)
      TRACING, only pysysmon_py_func   function events
      TRACING, both off                0

    The domain's switches are the master switches: a Lexgion section cannot
    turn on an event that is off here (the callbacks check the domain's
    switch before the region's).
    """
    mode, py_on, c_on = _pinsight_python.get_trace_state()
    if mode >= _PINSIGHT_TRACE_MODE_TRACING:
        if c_on:
            return _FUNCTION_MASK | _C_CALL_MASK
        return _FUNCTION_MASK if py_on else 0
    if mode == _PINSIGHT_TRACE_MODE_MONITORING:
        return _FUNCTION_MASK if (py_on or c_on) else 0
    return 0


def _apply_mode():
    """Make the event mask follow the domain's mode and event switches.

    Called from activate(), and on the main thread after every config reload
    or window action (scheduled by the C extension, see "The sys.monitoring
    event mask follows the mode" in pysysmon_callback.c).
    """
    global _current_mask
    if not _callbacks_registered:
        return
    mode, _, _ = _pinsight_python.get_trace_state()
    if mode <= _PINSIGHT_TRACE_MODE_OFF:
        # OFF is a permanent teardown, as in the other domains.
        _teardown_events()
        return
    mask = _wanted_mask() & _registered_mask
    if mask != _current_mask:
        if (mask ^ _current_mask) & _FUNCTION_MASK:
            # running functions lose their begin or end: threads drop their
            # per-thread state at their next callback
            _pinsight_python.mask_changed()
        sys.monitoring.set_events(TOOL_ID, mask)
        _current_mask = mask
    if mask:
        # The callbacks switch off the functions PInsight has no use for
        # (they return sys.monitoring.DISABLE; see "A function PInsight has
        # no use for" in pysysmon_callback.c). The configuration, the mode
        # or the tracing window may have changed: arm every place again and
        # let the callbacks decide anew. restart() calls
        # sys.monitoring.restart_events() itself, in one step with the
        # extension's own reset.
        _pinsight_python.restart()


def _take_tool_id():
    """Register PInsight under the first free tool id of _TOOL_ID_CHOICES.

    Returns the id, or None with a message if every one is held by another
    tool: the program then runs without Python function and C-call records
    (sampling does not use sys.monitoring and is not affected).
    """
    for tool_id in _TOOL_ID_CHOICES:
        try:
            sys.monitoring.use_tool_id(tool_id, "pinsight")
            return tool_id
        except ValueError:  # in use
            continue
    held = ", ".join("%d by %r" % (i, sys.monitoring.get_tool(i))
                     for i in _TOOL_ID_CHOICES)
    print("PInsight: no free sys.monitoring tool id (%s): Python functions "
          "and C calls are not traced" % held, file=sys.stderr)
    return None


def activate(events=("function", "c_call")):
    """
    Activates PInsight's two instruments independently (hybrid design REV 10):

      EVENT instrument  — sys.monitoring callbacks, registered unless the
                          configured trace_mode is OFF. OFF is permanent: no
                          callback is registered and a later reload cannot
                          turn tracing on. In any other mode the callbacks
                          are registered and the event mask follows the mode
                          and the event switches (see _wanted_mask), now and
                          after every reload.
                          PInsight registers under the first free tool
                          id of 3, 4 and 2 (TOOL_ID); if another tool holds
                          all three, nothing is registered, with a message.
      SAMPLE instrument — the stack probe is always registered (bookkeeping
                          only); its thread spawns lazily iff
                          [Python.sampling] interval_us > 0, now or after a
                          SIGUSR1/window reload.

    Args:
        events: tuple of event categories to register callbacks for.
                "function": Python function tracing — PY_START, PY_RESUME,
                    PY_THROW (begin) and PY_RETURN, PY_YIELD, PY_UNWIND (end).
                "c_call": C extension call tracing — CALL (begin) and
                    C_RETURN, C_RAISE (end).
                () registers nothing regardless of trace_mode.

    Calling activate() again while active is a no-op.
    """
    global _callbacks_registered, _registered_mask, _current_mask, TOOL_ID
    if _callbacks_registered:
        return
    intended_mode, sampling_interval_us = _pinsight_python.get_config()

    # SAMPLE instrument: register the probe (lazy; independent of modes).
    _pinsight_python.start_sampler()

    # EVENT instrument: not when the configured mode is OFF.
    if intended_mode <= _PINSIGHT_TRACE_MODE_OFF or not events:
        return

    TOOL_ID = _take_tool_id()
    if TOOL_ID is None:
        return
    _callbacks_registered = True
    E = sys.monitoring.events
    _registered_mask = 0
    _current_mask = 0

    # trace_during_import setting: everything a thread runs inside
    # importlib's _find_and_load is skipped by the callbacks unless the config
    # sets trace_during_import = on (see pysysmon_callback.c). This is not
    # import tracing: no record is written for the imports themselves.
    import importlib._bootstrap
    _pinsight_python.set_find_and_load_code(
        importlib._bootstrap._find_and_load.__code__)
    # The launcher's own functions that run while events are on (the last
    # three can run in the middle of user code, or are never seen to return):
    # they and what they call stay out of the trace.
    _pinsight_python.set_internal_code(
        (deactivate.__code__, _teardown_events.__code__,
         _apply_mode.__code__, _wanted_mask.__code__))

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
        _registered_mask |= _FUNCTION_MASK

    if "c_call" in events:
        sys.monitoring.register_callback(TOOL_ID, E.CALL, cb.on_c_start)
        sys.monitoring.register_callback(TOOL_ID, E.C_RETURN, cb.on_c_return)
        sys.monitoring.register_callback(TOOL_ID, E.C_RAISE, cb.on_c_raise)
        _registered_mask |= _C_CALL_MASK

    # Set the event mask for the current mode and event switches, and keep it
    # following them. A non-empty mask opens the tracing window.
    _pinsight_python.set_apply_mode_callback(_apply_mode)
    _apply_mode()


def _teardown_events():
    """Remove the EVENT instrument: no events, no callbacks, tool id freed."""
    global _callbacks_registered, _registered_mask, _current_mask, TOOL_ID
    if not _callbacks_registered:
        return
    _pinsight_python.set_apply_mode_callback(None)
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
    TOOL_ID = None
    _pinsight_python.set_find_and_load_code(None)
    _callbacks_registered = False
    _registered_mask = 0
    _current_mask = 0


def _after_fork_in_child():
    """A fork is not supported: PInsight is off in the child (see
    pinsight_fork_child in enter_exit.c). Remove the callbacks, so that the
    child runs as without PInsight. The C side has already set the domain OFF
    and stopped sampling."""
    _teardown_events()


os.register_at_fork(after_in_child=_after_fork_in_child)


def deactivate():
    """
    Deactivates PInsight tracing/sampling for Python. Calling it again, or
    without a prior activate(), is a no-op.
    """
    # Stop the sampler FIRST: the framework joins the sampler thread, which
    # must happen before any interpreter teardown (the probe takes the GIL).
    _pinsight_python.stop_sampler()
    _teardown_events()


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
