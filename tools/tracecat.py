#!/usr/bin/env python3
"""Print an MMIO trace with register names: tools/tracecat.py <qemu.log> [--writes]"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rtwbt import regnames, trace  # noqa: E402

names = regnames.load()
only_w = "--writes" in sys.argv
prev = None
rep = 0
for op, region, off, size, val in trace.parse(sys.argv[1]):
    if only_w and op == "R":
        continue
    line = f"{op} {off:#07x}/{size} {val:#010x}  {regnames.name(names, off)}"
    if line == prev:          # collapse polling loops
        rep += 1
        continue
    if rep:
        print(f"    (x{rep + 1})")
        rep = 0
    print(line)
    prev = line
