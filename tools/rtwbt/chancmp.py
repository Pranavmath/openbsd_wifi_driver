"""Write-by-write comparison of monitor-mode bring-up and channel switches.

Both traces come from the same channel sequence: `./t boot --trace
--monitor` and `./t trace-linux --monitor` (up, then channels 36, 6, 36, 1,
down), or with --wide on both, 40 and 80 MHz channels (up, then 36 HT40+,
44 at 80 MHz, 6 HT40+, 1). Segments:

    vif   = [first R_AX_PORT_CFG_P0 write after the interface's power-on,
             start of the first set_channel)
    chan  = [set_channel start, next set_channel start or power-off)

A set_channel starts with rtw8852b_set_channel_help(enter), whose
rtw89_mac_stop_sch_tx is an H2C register command (R_AX_H2CREG_DATA0,
function SCH_TX_EN) right before rtw8852b_set_channel_mac's first write
(R_AX_TXRATE_CHK = 0x0f000000 at 0x120fc).

mac80211 makes Linux program the old channel once more (with calibration)
before every switch and once at interface down; those segments have no
counterpart here and are skipped, so Linux's 10 segments map onto our 5.
"""

from . import regnames, trace
from .updown import _compare

R_PORT_CFG_P0 = 0xc400
R_SETCH_FIRST = 0x120fc
R_H2CREG_DATA0 = 0x8140
R_PWR = 0xaf
# Linux segment index for each of ours: up (ch1), 36, 6, 36, 1.
LINUX_FOR_OURS = [0, 2, 4, 6, 8]
LABELS = ["up ch1", "ch36", "ch6", "ch36 again", "ch1"]
WIDE_LABELS = ["up ch1", "ch36 HT40+", "ch44 VHT80", "ch6 HT40+", "ch1"]


def _is_w(op, off, val=None):
    return op[0] == "W" and op[2] == off and (val is None or op[4] == val)


def chan_segments(ops):
    """Index ranges of every set_channel, through the next one."""
    marks = [i for i, o in enumerate(ops)
             if _is_w(o, R_SETCH_FIRST, 0x0f000000)]
    starts = []
    for m in marks:
        starts.append(max(i for i in range(max(0, m - 1000), m)
                          if _is_w(ops[i], R_H2CREG_DATA0)))
    segs = []
    for k, s in enumerate(starts):
        end = starts[k + 1] if k + 1 < len(starts) else len(ops)
        off = next((i for i in range(s, end) if _is_w(ops[i], R_PWR, 0x80)),
                   end)
        segs.append((s, off))
    return segs


def vif_segment(ops, chan_start):
    """From the last power-on before the first set_channel."""
    pon = max(i for i in range(chan_start) if _is_w(ops[i], R_PWR, 0x81))
    s = next(i for i in range(pon, chan_start)
             if _is_w(ops[i], R_PORT_CFG_P0))
    return (s, chan_start)


def compare(linux, ours, which, verbose, labels=LABELS):
    names = regnames.load()
    lops = list(trace.parse(linux))
    oops = list(trace.parse(ours))
    lsegs = chan_segments(lops)
    osegs = chan_segments(oops)
    print(f"set_channel segments: linux {len(lsegs)}, ours {len(osegs)}")
    if which in (None, "vif"):
        _compare(names, "vif setup", lops, vif_segment(lops, lsegs[0][0]),
                 oops, vif_segment(oops, osegs[0][0]), verbose)
    for k, lk in enumerate(LINUX_FOR_OURS):
        if which not in (None, str(k)) or k >= len(osegs):
            continue
        _compare(names, f"set_channel {k} ({labels[k]})", lops, lsegs[lk],
                 oops, osegs[k], verbose)
