"""Programs for switch_off_test.sh: one case per run.

    python3 -m pinsight so_cases.py CASE

Each case prints lines "name=value" that the test checks, next to what the
trace holds. The configuration is the file PINSIGHT_CONFIG_FILE; a case that
reloads rewrites that file and sends SIGUSR1 to itself.
"""
import os
import signal
import sys
import threading
import time

import _pinsight_python as pp


def is_off(f):
    return pp.is_off(f.__code__)


def settle():
    """Let a restart of the events that is on its way arrive: the first time
    the quota of a config section is used up, the window end is reported to
    PInsight's control thread, and the events are restarted."""
    time.sleep(0.3)


def reload(text):
    """Write the configuration, reload it, wait for the restart."""
    settle()
    before = pp.switch_off_stats()[2]
    with open(os.environ["PINSIGHT_CONFIG_FILE"], "w") as f:
        f.write(text)
    os.kill(os.getpid(), signal.SIGUSR1)
    for _ in range(1000):
        if pp.switch_off_stats()[2] > before:
            return
        time.sleep(0.01)
    sys.exit("so_cases: no restart after the reload")


# ---- D1: a quota is used up -------------------------------------------
def f1():
    pass


def case_quota():
    for _ in range(10):
        f1()
    settle()
    f1()
    print("off_after_quota=%s" % is_off(f1))
    a = pp.switch_off_stats()
    for _ in range(200000):
        f1()
    b = pp.switch_off_stats()
    print("off_at_end=%s" % is_off(f1))
    print("switched_off_again=%d" % (b[0] - a[0]))
    print("places_off_again=%d" % (b[1] - a[1]))


# ---- D2: functions that the configuration turns off --------------------
def keep():
    return len("abc")


def case_config_off():
    funcs = []
    for i in range(2000):
        ns = {}
        exec("def g%d():\n    return %d\n" % (i, i), ns)
        funcs.append(ns["g%d" % i])
    total = 0
    for _ in range(2):
        for g in funcs:
            total += g()
    for _ in range(5):
        keep()
    print("sum=%d" % total)
    print("off_first=%s" % is_off(funcs[0]))
    print("off_last=%s" % is_off(funcs[-1]))
    print("off_keep=%s" % is_off(keep))


# ---- D3: recursion ------------------------------------------------------
seen_off_inside = []


def rec(n):
    if n == 0:
        seen_off_inside.append(is_off(rec))
        return 0
    return 1 + rec(n - 1)


def case_recursion():
    for _ in range(3):
        rec(10)
    # in the first descent the quota is used up while instances are open;
    # the second descent begins with none open and switches the function off
    print("off_inside=%s" % seen_off_inside[0])
    print("descents_seen=%d" % len(seen_off_inside))
    settle()
    rec(0)
    print("off_after=%s" % is_off(rec))


# ---- D4: two threads ------------------------------------------------------
inside = threading.Event()
release = threading.Event()


def g4(wait):
    if wait:
        inside.set()
        release.wait()


def case_threads():
    t = threading.Thread(target=g4, args=(True,))
    t.start()
    inside.wait()
    # this thread uses up its quota while the other thread is inside g4
    for _ in range(6):
        g4(False)
    settle()
    g4(False)
    print("off_while_open=%s" % is_off(g4))
    release.set()
    t.join()
    g4(False)
    print("off_after=%s" % is_off(g4))


# ---- D5: generators -------------------------------------------------------
def gen5():
    for i in range(6):
        try:
            yield i
        except ValueError:
            yield -1


def case_generator():
    first = gen5()
    got = [next(first), next(first)]         # activations 1 and 2
    second = gen5()
    got += [next(second), next(second), next(second)]  # 3, then no quota
    settle()
    got.append(next(second))
    print("off_after_quota=%s" % is_off(gen5))
    # the first generator was suspended when its function was switched off
    got.append(next(first))
    got.append(first.throw(ValueError))
    got += list(first)
    print("values=%s" % ",".join(str(v) for v in got))
    print("off_at_end=%s" % is_off(gen5))


# ---- D6: exceptions -------------------------------------------------------
def boom6():
    raise KeyError("x")


def case_exception():
    caught = 0
    for _ in range(6):
        try:
            boom6()
        except KeyError:
            caught += 1
    settle()
    for _ in range(3):
        try:
            boom6()
        except KeyError:
            caught += 1
    print("caught=%d" % caught)
    print("off=%s" % is_off(boom6))


# ---- D7: a reload turns functions on again -----------------------------------
def f7():
    pass


def h7():
    pass


CONFIG7_AFTER = """[Lexgion(Python:f7)]
    max_num_traces = 5
[Lexgion(Python:h7)]
    max_num_traces = 4
"""


def case_reload():
    for _ in range(10):
        f7()
        h7()
    settle()
    f7()
    h7()
    print("off_before=%s,%s" % (is_off(f7), is_off(h7)))
    reload(CONFIG7_AFTER)
    print("off_after_reload=%s,%s" % (is_off(f7), is_off(h7)))
    for _ in range(10):
        f7()
        h7()
    settle()
    f7()
    h7()
    print("off_at_end=%s,%s" % (is_off(f7), is_off(h7)))


# ---- D8: C calls ----------------------------------------------------------
DATA = (1, 2, 3)


def c8():
    return len(DATA) + len(DATA) + len(DATA)


def q8():
    return len(DATA) + len(DATA)


def case_ccall():
    a = pp.switch_off_stats()
    c8()
    b = pp.switch_off_stats()
    for _ in range(49):
        c8()
    c = pp.switch_off_stats()
    print("call_places_off_first=%d" % (b[1] - a[1]))
    print("call_places_off_later=%d" % (c[1] - b[1]))
    print("off_c8=%s" % is_off(c8))
    for _ in range(10):
        q8()
    settle()
    q8()
    print("off_q8=%s" % is_off(q8))


# ---- D9: deeper than the lexgion stack, a restart while a function that is
# off is running there -------------------------------------------------------
def leaf9(restart):
    if restart:
        reload(open(os.environ["PINSIGHT_CONFIG_FILE"]).read())


def deep9(n):
    if n == 0:
        leaf9(True)
        return 0
    return 1 + deep9(n - 1)


def case_deep():
    for _ in range(4):
        leaf9(False)
    settle()
    leaf9(False)
    print("off_leaf=%s" % is_off(leaf9))
    print("depth=%d" % deep9(300))
    # once more, after the restart: all of it is followed again
    print("depth=%d" % deep9(300))


# ==== MONITORING: the begins count, the ends are switched off ================
TRACING = "[Python.tracing]\n    trace_mode = TRACING\n"
MONITORING = "[Python.tracing]\n    trace_mode = MONITORING\n"


def ends_off(f):
    return pp.ends_off(f.__code__)


def executions(f):
    return pp.executions(f.__code__)


# ---- M1: MONITORING from the start ------------------------------------------
def fm1():
    pass


def deep_m1(n):
    return 0 if n == 0 else 1 + deep_m1(n - 1)


def case_m_count():
    for _ in range(1000):
        fm1()
    print("executions=%d" % executions(fm1))
    print("ends_off=%s" % ends_off(fm1))
    print("off=%s" % is_off(fm1))
    a = pp.switch_off_stats()
    for _ in range(200000):
        fm1()
    b = pp.switch_off_stats()
    print("executions_at_end=%d" % executions(fm1))
    print("places_off_again=%d" % (b[1] - a[1]))
    print("ends_off_again=%d" % (b[3] - a[3]))
    # nothing is pushed: a chain deeper than the lexgion stack (256)
    print("depth=%d" % deep_m1(400))
    print("executions_deep=%d" % executions(deep_m1))


# ---- M2: generators and exceptions, then TRACING -------------------------------
def gen_m2():
    for i in range(4):
        yield i


def boom_m2():
    raise KeyError("x")


def case_m_generator():
    got = list(gen_m2())            # 5 activations
    suspended = gen_m2()
    got.append(next(suspended))     # 1 activation, suspended over the switch
    caught = 0
    for _ in range(6):
        try:
            boom_m2()
        except KeyError:
            caught += 1
    print("executions_gen=%d" % executions(gen_m2))
    print("executions_boom=%d" % executions(boom_m2))
    print("ends_off=%s,%s" % (ends_off(gen_m2), ends_off(boom_m2)))
    reload(TRACING)
    print("ends_off_after=%s,%s" % (ends_off(gen_m2), ends_off(boom_m2)))
    got += list(suspended)          # 4 activations, recorded
    got += list(gen_m2())           # 5 activations, recorded
    for _ in range(2):
        try:
            boom_m2()
        except KeyError:
            caught += 1
    print("values=%s" % ",".join(str(v) for v in got))
    print("caught=%d" % caught)


# ---- M3: MONITORING to TRACING while functions are open --------------------------
switched_m3 = False


def leaf_m3():
    return len(DATA)


def rec_m3(n):
    """Six instances begin in MONITORING; at the bottom the mode is raised and
    three more begin inside them."""
    global switched_m3
    if n == 0:
        if not switched_m3:
            switched_m3 = True
            import colorsys  # an import in MONITORING: its end is still seen
            reload(TRACING)
            rec_m3(2)
            for _ in range(3):
                leaf_m3()
        return 0
    r = 1 + rec_m3(n - 1)
    leaf_m3()
    return r


def wait_m3():
    inside.set()
    release.wait()
    for _ in range(4):
        leaf_m3()


def case_m_raise():
    t = threading.Thread(target=wait_m3)
    t.start()
    inside.wait()
    print("depth=%d" % rec_m3(5))
    release.set()
    t.join()
    print("depth=%d" % rec_m3(1))
    print("executions_rec=%d" % executions(rec_m3))


# ---- M4: TRACING to MONITORING while an instance is open on another thread ----
def g_m4(wait):
    if wait:
        inside.set()
        release.wait()


def case_m_lower():
    t = threading.Thread(target=g_m4, args=(True,))
    t.start()
    inside.wait()
    for _ in range(3):
        g_m4(False)
    reload(MONITORING)
    for _ in range(5):
        g_m4(False)
    print("ends_off_while_open=%s" % ends_off(g_m4))
    release.set()
    t.join()
    for _ in range(5):
        g_m4(False)
    print("ends_off_after=%s" % ends_off(g_m4))
    print("executions=%d" % executions(g_m4))


# ---- M5: two threads run calls while the mode changes ----------------------------
stop_m5 = False


def a_m5():
    return len(DATA)


def gen_m5():
    yield a_m5()
    yield a_m5()


def b_m5(n):
    if n > 0:
        b_m5(n - 1)
    return sum(gen_m5())


def worker_m5():
    while not stop_m5:
        a_m5()
        b_m5(3)


def case_m_stress():
    global stop_m5
    threads = [threading.Thread(target=worker_m5) for _ in range(2)]
    for t in threads:
        t.start()
    switches = 0
    for text in (TRACING, MONITORING) * 4:
        before = pp.switch_off_stats()[2]
        with open(os.environ["PINSIGHT_CONFIG_FILE"], "w") as f:
            f.write(text)
        os.kill(os.getpid(), signal.SIGUSR1)
        for _ in range(1000):
            if pp.switch_off_stats()[2] > before:
                switches += 1
                break
            time.sleep(0.01)
        time.sleep(0.05)
    stop_m5 = True
    for t in threads:
        t.join()
    print("switches=%d" % switches)


# ---- M6: a chain deeper than the lexgion stack begins in MONITORING, the mode
# is raised at its bottom ------------------------------------------------------
def leaf_m6(switch):
    if switch:
        reload(TRACING)


def deep_m6(n, switch):
    if n == 0:
        leaf_m6(switch)
        return 0
    return 1 + deep_m6(n - 1, switch)


def case_m_deep():
    print("depth=%d" % deep_m6(300, True))
    print("depth=%d" % deep_m6(300, False))


CASES = {
    "quota": case_quota, "config_off": case_config_off,
    "recursion": case_recursion, "threads": case_threads,
    "generator": case_generator, "exception": case_exception,
    "reload": case_reload, "ccall": case_ccall, "deep": case_deep,
    "m_count": case_m_count, "m_generator": case_m_generator,
    "m_raise": case_m_raise, "m_lower": case_m_lower,
    "m_stress": case_m_stress, "m_deep": case_m_deep,
}

if len(sys.argv) != 2 or sys.argv[1] not in CASES:
    sys.exit("usage: so_cases.py " + "|".join(CASES))
CASES[sys.argv[1]]()
print("so_cases done")
