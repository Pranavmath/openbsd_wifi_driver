"""Comparison of connections, ours vs Linux.

Linux: `./t trace-linux` (linuxref.SCRIPT: scan, connect, DHCP, ping,
disconnect, down; vm/ref/traces/linux-connect-h2c.log and .console).
Ours: `./t boot --trace --connect N` (the same steps, N times).

Firmware messages are compared by phase:

    join      from the first address CAM H2C carrying the BSSID (the BSSID
              change before authentication) to the DHCP stage
    traffic   DHCP and ping
    leave     from disconnecting to the end of `down'

H2Cs are aligned by name (cat/class/func, done ack, length) and compared
by payload; C2Hs are counted. The receive ack is left out of the name:
rtw89 requests one with every fourth H2C (rtw89_h2c_pkt_set_hdr), so it
depends on the sequence number.

Register writes: the association segment runs from the kick of the
association request (the second management frame on CH8 after power-on)
to the first data frame (a kick of an AC queue).
"""

import difflib
from collections import Counter

from . import h2clog, regnames, trace
from .updown import _compare

R_CH8_TXBD_IDX = 0x1078
R_ACH_TXBD_IDX = (0x1058, 0x105c, 0x1060, 0x1064)
CAM_BSSID = slice(30, 36)	# rtw89_cam_fill_bssid_cam_info's BSSID


def _is_bssid_cam(kind, data):
    return (kind == "h2c" and h2clog.hdr(kind, data)[:3] == (1, 6, 0) and
            len(data) >= CAM_BSSID.stop and any(data[CAM_BSSID]))


def _stages(events):
    """{stage: [(kind, data)]}, stages named by their RTWB-STAGE marker."""
    out, cur = {}, None
    for kind, data in events:
        if kind == "mark":
            cur = data
            out.setdefault(cur, [])
        elif cur is not None:
            out[cur].append((kind, data))
    return out


def _join(msgs):
    i = next((k for k, m in enumerate(msgs) if _is_bssid_cam(*m)), None)
    return [] if i is None else msgs[i:]


def phases(events, cycle):
    """(join, traffic, leave) message lists; cycle None for Linux."""
    st = _stages(events)
    if cycle is None:
        return (_join(st.get("connect", [])),
                st.get("dhcp", []) + st.get("ping", []),
                st.get("disconnect", []) + st.get("down", []))
    return (_join(st.get(f"connect {cycle}", [])),
            st.get(f"dhcp {cycle}", []) + st.get(f"ping {cycle}", []),
            st.get(f"down {cycle}", []))


def _h2cs(msgs):
    return [d for k, d in msgs if k == "h2c"]


def _name(d):
    return h2clog.describe("h2c", d).replace(" rd ", " d  ").replace(
        " r  ", "    ")


def compare_msgs(title, lmsgs, omsgs, verbose):
    lh, oh = _h2cs(lmsgs), _h2cs(omsgs)
    a = [_name(d) for d in lh]
    b = [_name(d) for d in oh]
    sm = difflib.SequenceMatcher(None, a, b, autojunk=False)
    same = sum(lh[i1 + n][8:] == oh[j1 + n][8:]
               for i1, j1, size in sm.get_matching_blocks()
               for n in range(size))
    lc = sum(k == "c2h" for k, _ in lmsgs)
    oc = sum(k == "c2h" for k, _ in omsgs)
    print(f"== {title}: H2C linux {len(lh)}, ours {len(oh)}; "
          f"{sum(bl.size for bl in sm.get_matching_blocks())} aligned, "
          f"{same} identical in content; C2H linux {lc}, ours {oc}")
    if not verbose:
        return
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            for n in range(i2 - i1):
                if lh[i1 + n][8:] != oh[j1 + n][8:]:
                    print(f"   ~ {a[i1 + n]}")
                    print(f"     L {lh[i1 + n][8:].hex()}")
                    print(f"     O {oh[j1 + n][8:].hex()}")
            continue
        for who, seq in (("L", lh[i1:i2]), ("O", oh[j1:j2])):
            for d in seq:
                print(f"   {who} {_name(d)}  {d[8:40].hex()}")


def count_msgs(title, lmsgs, omsgs):
    lc = Counter(_name(d) for d in _h2cs(lmsgs))
    oc = Counter(_name(d) for d in _h2cs(omsgs))
    print(f"== {title}: H2C counts (linux, ours)")
    for name in sorted(set(lc) | set(oc)):
        print(f"   {lc[name]:4d} {oc[name]:4d}  {name}")


def _w(op, offs):
    return op[0] == "W" and op[2] in offs


def assoc_segments(ops):
    """Per power-on: [after the association request kick, first data kick)."""
    pons = [i for i, o in enumerate(ops) if o[0] == "W" and o[2] == 0xaf and
            o[4] == 0x81] + [len(ops)]
    segs = []
    for s, e in zip(pons, pons[1:]):
        kicks = [i for i in range(s, e) if _w(ops[i], (R_CH8_TXBD_IDX,))]
        if len(kicks) < 2:
            continue
        a = kicks[1] + 1
        b = next((i for i in range(a, e) if _w(ops[i], R_ACH_TXBD_IDX)), e)
        segs.append((a, b))
    return segs


def compare(linux_mmio, linux_console, ours_mmio, ours_console, cycle,
            verbose):
    names = regnames.load()
    lev = h2clog.parse_linux(linux_console)
    oev = h2clog.parse_ours(ours_console)
    lp = phases(lev, None)
    op = phases(oev, cycle)
    for title, l, o in zip(("join", "traffic", "leave"), lp, op):
        if title == "traffic":
            count_msgs(f"cycle {cycle} {title}", l, o)
        else:
            compare_msgs(f"cycle {cycle} {title}", l, o, verbose)

    lops = list(trace.parse(linux_mmio))
    oops = list(trace.parse(ours_mmio))
    lsegs, osegs = assoc_segments(lops), assoc_segments(oops)
    if not lsegs or len(osegs) < cycle:
        print(f"association segments: linux {len(lsegs)}, ours {len(osegs)}")
        return
    _compare(names, f"cycle {cycle} association registers", lops, lsegs[0],
             oops, osegs[cycle - 1], verbose, limit=200)
