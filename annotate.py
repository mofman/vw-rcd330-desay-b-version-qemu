#!/usr/bin/env python3
"""Add kernel function names to a dra7-lite register log (or any text with 8-digit hex addresses).

usage: annotate.py KALLSYMS_TXT [LOG]   (LOG defaults to stdin)
Every pc~XXXXXXXX / lr=XXXXXXXX becomes e.g. pc~c001edfa(_omap4_wait_target_ready+0x16).
"""
import bisect
import re
import sys

syms = []
for line in open(sys.argv[1]):
    a, t, name = line.split()
    if t.lower() in "tw":
        syms.append((int(a, 16), name))
syms.sort()
addrs = [a for a, _ in syms]


def name(addr):
    a = int(addr, 16) & ~1  # Thumb bit
    i = bisect.bisect_right(addrs, a) - 1
    if i < 0 or a - addrs[i] > 0x10000:
        return addr
    return "%s(%s+0x%x)" % (addr, syms[i][1], a - addrs[i])


src = open(sys.argv[2]) if len(sys.argv) > 2 else sys.stdin
for line in src:
    sys.stdout.write(re.sub(r"(?<=pc~|lr=)([0-9a-f]{8})", lambda m: name(m.group(1)), line))
