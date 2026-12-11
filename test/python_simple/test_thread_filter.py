"""
PInsight Phase 5 — Thread/Punit Filtering Workload

Provides two function classes for per-thread config filtering tests:
  - main_work(i)   called only by the main thread  (Python thread 1)
  - worker(i)      called by NWORKERS explicit threads (2 to NWORKERS+1)

Thread numbers (python_thread_id, the Python.thread punit):
  CPython's own id of the thread (PyThreadState_GetID): the main thread is 1,
  and each threading.Thread gets the next id when it is started
  (2, 3, ..., NWORKERS+1).

Usage (via pinsight launcher):
  python3 -m pinsight test_thread_filter.py [N [NWORKERS]]
  N        = iterations per function per thread (default 30)
  NWORKERS = number of threading.Thread workers (default 4)
"""
import sys
import threading

N        = int(sys.argv[1]) if len(sys.argv) > 1 else 30
NWORKERS = int(sys.argv[2]) if len(sys.argv) > 2 else 4


# ── Functions ────────────────────────────────────────────────────────────────

def main_work(i):
    """Called only by the main thread (Python thread 1)."""
    pass

def worker(i):
    """Called by each threading.Thread worker (Python threads 2 to NWORKERS+1)."""
    pass


# ── Execution ────────────────────────────────────────────────────────────────

# The main thread (Python thread 1) calls main_work, then starts the workers.
for i in range(N):
    main_work(i)


def run_worker(_):
    """Each threading.Thread target: calls worker(i) N times."""
    for i in range(N):
        worker(i)


# Start NWORKERS independent threads.  Each threading.Thread is a distinct
# OS thread with its own Python thread id (2, 3, ..., NWORKERS+1).
threads = [threading.Thread(target=run_worker, args=(None,))
           for _ in range(NWORKERS)]
for t in threads:
    t.start()
for t in threads:
    t.join()
