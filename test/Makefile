include environment.mk


# hello and jacobi, run under PInsight (no session). Their build goals are
# named: the first target of their Makefiles is environment.mk's check-omp.
# LULESH is built from its own Makefile (MPI); the other tests are scripts in
# their own folders.
.PHONY: all build test clean

all: build test

vecaddcuda: vecadd.cu
	nvcc -g $< -o $@ -lcuda

# '&&': the first folder that fails stops the target with its status
build:
	$(MAKE) -C hello default && $(MAKE) -C jacobi jacobi

test:
	$(MAKE) -C hello test && $(MAKE) -C jacobi test

clean:
	$(MAKE) -C hello clean; $(MAKE) -C jacobi clean
