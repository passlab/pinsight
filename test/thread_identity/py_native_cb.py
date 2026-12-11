# T14: a native thread calls into Python. The C library (argv[1]) starts a
# thread that calls from_native() three times. Each call prints the OS
# thread id and CPython's id of the thread state the call runs with.
import ctypes, sys

api = ctypes.pythonapi
api.PyThreadState_Get.restype = ctypes.c_void_p
api.PyThreadState_GetID.restype = ctypes.c_uint64
api.PyThreadState_GetID.argtypes = [ctypes.c_void_p]

def from_native(tid):
    print("callback", tid, api.PyThreadState_GetID(api.PyThreadState_Get()), flush=True)

lib = ctypes.CDLL(sys.argv[1])
CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_long)
cb = CALLBACK(from_native)
lib.call_from_native_thread(cb)
