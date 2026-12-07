"""Register address -> name lookup built from Linux rtw89 reg.h.

Only simple numeric `#define R_... 0x...` lines are used; that covers the
MAC registers (R_AX_*) and BB registers (R_*). Several names can share an
address (chip variants); all are kept.
"""

import os
import re
from collections import defaultdict

from . import config

_SRC = os.path.join(config.VM, "ref", "linux", "drivers", "net", "wireless",
                    "realtek", "rtw89")
HEADERS = [os.path.join(_SRC, h) for h in ("reg.h", "pci.h")]
_DEF = re.compile(r"^#define\s+(R_[A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+)\s*$")
_SKIP = re.compile(r"^R_(BE|AX_.*_V2$)")  # other chip generations


def load():
    names = defaultdict(list)
    for h in HEADERS:
        with open(h) as f:
            for line in f:
                m = _DEF.match(line)
                if m and not _SKIP.match(m[1]):
                    names[int(m[2], 16)].append(m[1])
    return names


def name(names, addr):
    """Best-effort name for an MMIO offset (exact, else base+offset)."""
    if addr in names:
        return "/".join(names[addr][:2])
    for delta in (1, 2, 3):
        if addr - delta in names:
            return f"{names[addr - delta][0]}+{delta}"
    return ""
