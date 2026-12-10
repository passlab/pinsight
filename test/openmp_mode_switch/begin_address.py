#!/usr/bin/env python3
"""The begin address in the end records of work and masked constructs.

usage: begin_address.py TRACE.txt

An end record carries the address at which its construct began
(work_begin_codeptr, masked_begin_codeptr). For every thread the begin records
are followed in order; an end record's address is
  right  the address of the innermost open begin record of the thread that has
         the same kind (and, for work, the same wstype),
  null   0: PInsight does not know where the construct began,
  wrong  anything else.
Prints "right,null,wrong".
"""
import collections
import re
import sys

REC = re.compile(r'ompt_pinsight_lttng_ust:(work|masked)_(begin|end): ')
TID = re.compile(r'\btid = (\d+)')
WSTYPE = re.compile(r'\bwstype = (\d+)')
BEGIN = re.compile(r'\b(?:work|masked)_begin_codeptr = 0x([0-9A-Fa-f]+)')

open_begins = collections.defaultdict(list)   # tid -> [(kind, address)]
right = null = wrong = 0
for line in open(sys.argv[1], errors='replace'):
    m = REC.search(line)
    if not m:
        continue
    w = WSTYPE.search(line)
    kind = (m.group(1), w.group(1) if w else '')
    stack = open_begins[TID.search(line).group(1)]
    address = int(BEGIN.search(line).group(1), 16)
    if m.group(2) == 'begin':
        stack.append((kind, address))
        continue
    if address == 0:
        null += 1
        continue
    for i in range(len(stack) - 1, -1, -1):
        if stack[i][0] == kind:
            if stack[i][1] == address:
                right += 1
            else:
                wrong += 1
            del stack[i:]
            break
    else:
        wrong += 1
print('%d,%d,%d' % (right, null, wrong))
