# A Python program that imports an extension module while it runs: the module
# is a shared library the interpreter loads then.
import time
time.sleep(float(__import__("sys").argv[1]))
import decimal
print("decimal", decimal.Decimal(1) + 1, flush=True)
time.sleep(float(__import__("sys").argv[1]))
