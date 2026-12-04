# T4: three Python threads. Each runs its own loop function for its whole
# life, so every stack sample of a thread contains that thread's function,
# and a sample and a function record of one thread can be told from the
# others' by the function name.
import sys, threading, time

def leaf(n):
    s = 0
    for i in range(n): s += i
    return s

def run(sec):
    t = time.time()
    while time.time() - t < sec:
        leaf(30000)
        time.sleep(0.002)

def fa_loop(sec): run(sec)
def fb_loop(sec): run(sec)
def fm_loop(sec): run(sec)

sec = float(sys.argv[1]) if len(sys.argv) > 1 else 1.5
ta = threading.Thread(target=fa_loop, args=(sec,))
tb = threading.Thread(target=fb_loop, args=(sec,))
ta.start(); time.sleep(0.05); tb.start()
fm_loop(sec)
ta.join(); tb.join()
