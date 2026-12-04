# T7: Python + MPI + OpenMP (+ CUDA). Two Python threads; each calls CUDA, MPI
# and an OpenMP parallel region whose threads call MPI and CUDA again. The
# OpenMP runtime starts late, inside step(), on a thread that Python, MPI and
# CUDA already use.
import ctypes, sys, threading

lib = ctypes.CDLL(sys.argv[1])

def step(tag):
    lib.mix_cuda()
    a = lib.mix_mpi_self(tag)
    b = lib.mix_omp()
    lib.mix_cuda()
    return a + b

def work(n, tag):
    t = 0
    for i in range(n):
        t += step(tag)
    return t

def main():
    rank = lib.mix_init()
    total = work(3, 10)
    res = []
    th = threading.Thread(target=lambda: res.append(work(2, 20)))
    th.start(); th.join()
    s = lib.mix_mpi_all(1)
    print("py_mix rank %d: %d %d %d" % (rank, total, res[0], s), flush=True)
    lib.mix_fini()

main()
