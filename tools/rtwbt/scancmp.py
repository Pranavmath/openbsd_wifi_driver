"""Comparison of firmware scans, ours vs Linux.

Linux: `./t trace-linux --scan` (iw scans; vm/ref/traces/linux-scan.log
and .console). Ours: `./t boot --trace --scan` (net80211 scans on up).

Register writes: a scan segment runs from rtw89_hw_scan_start's
rtw89_mac_port_cfg_rx_sync(false) (R_AX_PORT_CFG_P0 written with
B_AX_TSF_UDT_EN clear, then R_AX_INT_MIT_RX by rtw89_core_scan_start) to rtw89_hw_scan_complete_cb's rx_sync(true) and
the rtw89_phy_dig_resume writes after it.

Firmware messages: a scan is everything from its first probe request
upload (PACKET_OFLD add) to its last deletion; H2Cs are compared by
name, ADD_SCANOFLD_CH lists and probe request templates by content.
"""

import difflib
import struct

from . import h2clog, regnames, trace
from .updown import _compare

R_PORT_CFG_P0 = 0xc400
B_TSF_UDT_EN = 1 << 3
R_SEG0R_PD_V1 = 0x14860         # rtw89_phy_dig_resume
R_INT_MIT_RX = 0x10d4           # rtw89_core_scan_start's recalc_int_mit


def _w(op, off):
    return op[0] == "W" and op[2] == off


def mmio_segments(ops):
    """Each R_AX_INT_MIT_RX write marks a scan start; its segment begins
    at the R_AX_PORT_CFG_P0 write before it that clears TSF_UDT_EN."""
    segs, last_clr, i = [], None, 0
    while i < len(ops):
        o = ops[i]
        if _w(o, R_PORT_CFG_P0) and not o[4] & B_TSF_UDT_EN:
            last_clr = i
        if not _w(o, R_INT_MIT_RX) or last_clr is None:
            i += 1
            continue
        e = next((k for k in range(i, len(ops)) if _w(ops[k], R_PORT_CFG_P0)
                  and ops[k][4] & B_TSF_UDT_EN), None)
        if e is None:
            break
        # Up to two dig_resume writes follow within a few accesses.
        end = e + 1
        for k in range(e + 1, min(e + 12, len(ops))):
            if _w(ops[k], R_SEG0R_PD_V1):
                end = k + 1
        segs.append((last_clr, end))
        last_clr, i = None, end
    return segs


def _is_pkt_ofld(kind, data, op):
    if kind != "h2c" or h2clog.hdr(kind, data)[:3] != (1, 9, 0x1):
        return False
    return (struct.unpack_from("<I", data, 8)[0] >> 8) & 7 == op


def msg_scans(events):
    """Event lists of each scan: first PACKET_OFLD add to last delete."""
    scans, cur, dels = [], None, 0
    for kind, data in events:
        if kind == "mark":
            continue
        if cur is None:
            if _is_pkt_ofld(kind, data, 0):
                cur, dels = [], 0
            else:
                continue
        cur.append((kind, data))
        if _is_pkt_ofld(kind, data, 1):
            dels += 1
            adds = sum(_is_pkt_ofld(k, d, 0) for k, d in cur)
            if dels == adds:
                scans.append(cur)
                cur = None
    return scans


def _h2c_names(scan):
    return [h2clog.describe(k, d).split("  ")[0].strip()
            for k, d in scan if k == "h2c"]


def _pre_tx(scan):
    tx = {}
    for kind, data in scan:
        if kind == "c2h" and h2clog.hdr(kind, data)[:3] == (1, 1, 9):
            w2 = struct.unpack_from("<I", data, 8)[0]
            if (w2 >> 16) & 0xf == 1:
                tx[w2 & 0xff] = tx.get(w2 & 0xff, 0) + 1
    return tx


def _chinfo(scan):
    out = []
    for kind, data in scan:
        if kind == "h2c" and h2clog.hdr(kind, data)[:3] == (1, 9, 0x16):
            out += h2clog.chinfo(data)
    return out


def _templates(scan):
    return [data[12:] for kind, data in scan if _is_pkt_ofld(kind, data, 0)]


def compare_msgs(lscan, oscan, title):
    ln, on = _h2c_names(lscan), _h2c_names(oscan)
    sm = difflib.SequenceMatcher(None, ln, on, autojunk=False)
    print(f"== {title}: H2Cs linux {len(ln)}, ours {len(on)}")
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            print(f"   = {i2 - i1} in the same order "
                  f"({', '.join(sorted(set(ln[i1:i2])))})")
        else:
            print(f"   - linux: {ln[i1:i2]}")
            print(f"   + ours:  {on[j1:j2]}")
    lc, oc = _chinfo(lscan), _chinfo(oscan)
    print(f"   channel list: linux {len(lc)}, ours {len(oc)}")
    keys = ("period", "dwell", "tx", "dfs", "pause", "num_pkt", "band",
            "probe_id", "action", "tx_null", "rand", "bw")
    for lch, och in zip(lc, oc):
        d = [f"{k} {lch[k]}->{och[k]}" for k in keys + ("pri", "center")
             if lch[k] != och[k]]
        if d:
            print(f"     ch {lch['pri']}: " + ", ".join(d))
    lt, ot = _templates(lscan), _templates(oscan)
    for k, (a, b) in enumerate(zip(lt, ot)):
        if a != b:
            # Skip the SA (bytes 10-15 of the frame): a different MAC.
            print(f"     probe template {k}: linux {len(a)} bytes, ours "
                  f"{len(b)}; same up to the elements: "
                  f"{a[:10] + a[16:24] == b[:10] + b[16:24]}")
            print(f"       linux elements {a[24:].hex()}")
            print(f"       ours  elements {b[24:].hex()}")
    print(f"   probes (PRE_TX) linux: {_pre_tx(lscan)}")
    print(f"   probes (PRE_TX) ours:  {_pre_tx(oscan)}")


def compare(linux_mmio, linux_console, ours_mmio, ours_console, which,
            verbose):
    names = regnames.load()
    lops = list(trace.parse(linux_mmio))
    oops = list(trace.parse(ours_mmio))
    lsegs, osegs = mmio_segments(lops), mmio_segments(oops)
    lscans = msg_scans(h2clog.parse_linux(linux_console))
    oscans = msg_scans(h2clog.parse_ours(ours_console))
    print(f"scan segments: linux {len(lsegs)} (messages {len(lscans)}), "
          f"ours {len(osegs)} (messages {len(oscans)})")
    for k in range(min(len(lsegs), len(osegs))):
        if which is not None and which != k:
            continue
        _compare(names, f"scan {k} registers", lops, lsegs[k], oops,
                 osegs[k], verbose)
    for k in range(min(len(lscans), len(oscans))):
        if which is not None and which != k:
            continue
        compare_msgs(lscans[k], oscans[k], f"scan {k} firmware messages")
