"""Write-by-write comparison of interface up/down cycles, ours vs Linux.

Both traces come from the same scripted cycles (`./t boot --trace --updown
3` and `./t trace-linux --updown`). Cycle k is the k-th power-on after the
attach-time one, split into:

    up   = [W 0xaf=0x81 (power on), core_stop)
    down = [core_stop, end of hci_reset)

core_stop is located by rtw89_btc_ntfy_radio_state(WL_OFF): its scoreboard
write (0xac) right before the cycle's last set_ant(WOFF) writes LTE
0xdaf4 = 0xdd00dd00.
hci_reset (rtw89_pci_reset_trx_rings) ends with the RPQ base address.

Interrupt handler writes depend on timing and are counted, not compared;
DMA ring addresses are host memory and compare as equal.
"""

import difflib

from . import regnames, trace

ISR_REGS = {0x1a0, 0x10b0, 0x13b0,      # HIMR0, PCIE_HIMR00, PCIE_HIMR10
            0x1a4, 0x10b4, 0x13b4,      # the matching ISRs
            0x1050, 0x1054}             # RXQ/RPQ host index
DMA_REGS = {0x1100, 0x1108, 0x1110, 0x1118, 0x1120, 0x1128, 0x1150,
            0x1158, 0x1160}             # *_DESA_L
R_SCOREBOARD = 0xac
R_RPQ_RXBD_DESA_H = 0x110c


def _w(op, off, val=None):
    return op[0] == "W" and op[2] == off and (val is None or op[4] == val)


def segments(ops, k):
    """(up, down) index ranges of cycle k (1-based) in a parsed trace."""
    pons = [i for i, o in enumerate(ops) if _w(o, 0xaf, 0x81)]
    s = pons[k]
    off = next(i for i in range(s, len(ops)) if _w(ops[i], 0xaf, 0x80))
    # The last set_ant(WOFF) before power-off; after a scan, coex init
    # also sets it.
    woff = max(i for i in range(s, off) if _w(ops[i], 0xdaf4, 0xdd00dd00))
    d = max(i for i in range(s, woff) if _w(ops[i], R_SCOREBOARD))
    e = next(i for i in range(off, len(ops)) if _w(ops[i], R_RPQ_RXBD_DESA_H))
    return (s, d), (d, e + 1)


def _writes(ops, rng):
    w, isr = [], 0
    for i in range(*rng):
        op, _, off, size, val = ops[i]
        if op != "W":
            continue
        if off in ISR_REGS:
            isr += 1
        else:
            w.append((i, off, size, "dma" if off in DMA_REGS else val))
    return w, isr


def _fmt(names, x):
    val = x[3] if x[3] == "dma" else f"{x[3]:#010x}"
    return f"{x[0]:6d} {x[1]:#07x}/{x[2]} {val} {regnames.name(names, x[1])}"


def _compare(names, title, lops, lr, oops, orr, verbose, limit=40):
    lw, li = _writes(lops, lr)
    ow, oi = _writes(oops, orr)
    a = [x[1:] for x in lw]
    b = [x[1:] for x in ow]
    sm = difflib.SequenceMatcher(None, a, b, autojunk=False)
    same = sum(bl.size for bl in sm.get_matching_blocks())
    print(f"== {title}: linux {len(lw)} writes (+{li} ISR) at [{lr[0]},{lr[1]}), "
          f"ours {len(ow)} (+{oi} ISR) at [{orr[0]},{orr[1]}); {same} identical")
    if not verbose:
        return
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            continue
        print(f"-- {tag} linux[{i1}:{i2}] ours[{j1}:{j2}]")
        for who, seq in (("L", lw[i1:i2]), ("O", ow[j1:j2])):
            for x in seq[:limit]:
                print(f"  {who} {_fmt(names, x)}")
            if len(seq) > limit:
                print(f"  {who} ... {len(seq)} in all")


def compare(linux, ours, cycles, verbose):
    names = regnames.load()
    lops = list(trace.parse(linux))
    oops = list(trace.parse(ours))
    for k in cycles:
        lu, ld = segments(lops, k)
        ou, od = segments(oops, k)
        _compare(names, f"cycle {k} up", lops, lu, oops, ou, verbose)
        _compare(names, f"cycle {k} down", lops, ld, oops, od, verbose)
