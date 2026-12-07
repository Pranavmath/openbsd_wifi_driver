"""MMIO trace parsing and comparison.

Traces come from QEMU's vfio_region_read/vfio_region_write trace events
(BAR mmap disabled, so every access is seen). Lines look like:

    vfio_region_write  (0000:2b:00.0:region2+0x270, 0x81000041, 4)
    vfio_region_read  (0000:2b:00.0:region2+0x270, 4) = 0xa1000041
"""

import re
from collections import Counter

_W = re.compile(r"vfio_region_write\s+\(\S+:region(\d+)\+0x([0-9a-f]+), 0x([0-9a-f]+), (\d)\)")
_R = re.compile(r"vfio_region_read\s+\(\S+:region(\d+)\+0x([0-9a-f]+), (\d)\) = 0x([0-9a-f]+)")


def parse(path):
    """Yield (op, region, offset, size, value) tuples in order."""
    with open(path, errors="replace") as f:
        for line in f:
            m = _W.search(line)
            if m:
                yield ("W", int(m[1]), int(m[2], 16), int(m[4]), int(m[3], 16))
                continue
            m = _R.search(line)
            if m:
                yield ("R", int(m[1]), int(m[2], 16), int(m[3]), int(m[4], 16))


def written_regs(path):
    """Set of (region, 4-byte-aligned offset) the trace ever writes."""
    return {(r, off & ~3) for op, r, off, _, _ in parse(path) if op == "W"}


def summary(path):
    ops = list(parse(path))
    reads = sum(1 for o in ops if o[0] == "R")
    writes = len(ops) - reads
    regs = Counter((o[1], o[2] & ~3) for o in ops if o[0] == "W")
    return {"reads": reads, "writes": writes, "distinct_written": len(regs),
            "top_written": regs.most_common(15)}


def check_allowlist(ref_path, our_path):
    """Writes in `our_path` to registers `ref_path` (Linux) never writes."""
    allowed = written_regs(ref_path)
    bad = Counter()
    for op, r, off, size, val in parse(our_path):
        if op == "W" and (r, off & ~3) not in allowed:
            bad[(r, off & ~3)] += 1
    return bad


# Always-on (SYSON) registers holding analog trim: switching regulator and
# HCI LDO. They survive FLR and VM reboots, so a stray write persists until
# the laptop is powered off. Bits Linux never changes must power up as Linux
# saw them (bits the normal power sequence toggles are excluded).
SYSON_TRIM_REGS = (0x200, 0x78)


def changed_bits(path, offsets):
    """Map aligned offset -> bits some write changed relative to the last
    4-byte read of that register."""
    last, out = {}, {}
    for op, r, off, size, val in parse(path):
        if off not in offsets or size != 4:
            continue
        if op == "R":
            last[off] = val
        elif off in last:
            out[off] = out.get(off, 0) | (val ^ last[off])
            last[off] = val
    return out


def first_reads(path, offsets):
    """Map aligned offset -> value of the first 4-byte read of it."""
    out = {}
    for op, r, off, size, val in parse(path):
        if op == "R" and size == 4 and off in offsets and off not in out:
            out[off] = val
    return out
