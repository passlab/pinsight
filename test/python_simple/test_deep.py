"""Deep call chains and recursion for test_phase6.sh (6.5, 6.6).

usage: test_deep.py <depth>
  rec(depth)        direct recursion, one C call (len) per frame
  chain_a(depth/2)  mutual recursion chain_a <-> chain_b
  rec(3)            shallow again: the lexgion stack must be usable afterwards
"""
import sys


def rec(n):
    len("ab")
    if n > 0:
        rec(n - 1)
    return n


def chain_a(n):
    return chain_b(n)


def chain_b(n):
    return chain_a(n - 1) if n > 0 else 0


def main():
    depth = int(sys.argv[1]) if len(sys.argv) > 1 else 40
    rec(depth)
    chain_a(depth // 2)
    rec(3)


main()
