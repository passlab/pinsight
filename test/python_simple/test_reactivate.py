"""activate()/deactivate() may be called repeatedly. Used by test_phase6.sh.

Run with plain python3 (not `-m pinsight`); the script drives the launcher
module itself. Expected: work() traced exactly twice, no exception.
"""
import pinsight


def work():
    return len("abc")


pinsight.deactivate()           # before any activate(): no-op
pinsight.activate()
pinsight.activate()             # already active: no-op
work()                          # traced
pinsight.deactivate()
pinsight.deactivate()           # already inactive: no-op (used to raise)
work()                          # not traced
pinsight.activate()             # re-activation
work()                          # traced
pinsight.deactivate()
print("reactivate OK")
