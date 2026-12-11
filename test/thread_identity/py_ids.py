# T13: the Python thread ids of threads started early and late in a run.
# Two threads at the start, a third after a pause (argv[1], seconds). Each
# runs a function of its own name, so that its records can be told apart.
import sys, threading, time

def first(): pass
def early(): pass
def late(): pass

first()                                   # the main thread
ts = [threading.Thread(target=early) for _ in range(2)]
[t.start() for t in ts]; [t.join() for t in ts]
time.sleep(float(sys.argv[1]) if len(sys.argv) > 1 else 1.0)
t = threading.Thread(target=late); t.start(); t.join()
