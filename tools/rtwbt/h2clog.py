"""H2C/C2H message logs: what the driver sent to the firmware and what came
back, with contents (the MMIO trace only shows ring index writes).

Linux: kprobes on rtw89_h2c_tx and rtw89_fw_c2h_irqsafe (linuxref.py),
printed from the ftrace buffer between RTWB-FTRACE-BEGIN/END on the
console. Lines look like

    ip-543 [001] ..... 0.863146: h2c: (rtw89_h2c_tx+0x4/...) len=88 fwdl=0 d0={0xd,0x58,...} d1={...}
    init-1 [000] ...1. 0.854247: tracing_mark_write: RTWB-STAGE up 1

rtwb (RTWB_DEBUG, interface flag `debug'): one console line per message,

    rtwb0: h2c 88 0000000d 00000058 ...
    rtwb0: c2h 12 11010001 0000000c ...

in 32-bit little-endian words, as the kprobes print them; stage markers
are the RTWB-STAGE lines the test script echoes to the console.

Both become a list of (kind, data) with kind "h2c", "c2h" or "mark"; data
is the message bytes (header included) or the marker text.
"""

import re
import struct

_FT = re.compile(r": (h2c|c2h): \([^)]*\) len=(\d+)(?: fwdl=\d+)?((?: d\d+=\{[^}]*\})+)")
_FT_MARK = re.compile(r"tracing_mark_write: RTWB-STAGE (.*)")
_OURS = re.compile(r"^rtwb\d: (h2c|c2h) (\d+)((?: [0-9a-f]{8})*)\s*$")
_OURS_MARK = re.compile(r"RTWB-STAGE (.*)")


def _words_to_bytes(words, n):
    return struct.pack(f"<{len(words)}I", *words)[:n]


# H2C_CAT_MAC / H2C_CL_MAC_SEC_CAM / H2C_FUNC_MAC_SEC_UPD carries a key in
# payload words 2-5 (rtw89_cam_get_sec_key_cmd). The logs hold session
# keys; nothing parsed from them should show those, so they are zeroed.
_SEC_UPD = (1, 0xa, 1)
_SEC_KEY = slice(8 + 8, 8 + 24)


def _redact(kind, data):
    if kind == "h2c" and len(data) >= _SEC_KEY.stop and hdr(kind, data)[:3] == _SEC_UPD:
        data = data[:_SEC_KEY.start] + bytes(_SEC_KEY.stop - _SEC_KEY.start) + \
            data[_SEC_KEY.stop:]
    return data


def parse_linux(path):
    out, inside = [], False
    with open(path, errors="replace") as f:
        for line in f:
            if "RTWB-FTRACE-BEGIN" in line:
                inside = True
                continue
            if "RTWB-FTRACE-END" in line:
                break
            if not inside:
                continue
            m = _FT_MARK.search(line)
            if m:
                out.append(("mark", m[1].strip()))
                continue
            m = _FT.search(line)
            if m:
                words = [int(w, 16) for chunk in re.findall(r"\{([^}]*)\}", m[3])
                         for w in chunk.split(",")]
                out.append((m[1], _redact(m[1], _words_to_bytes(words, int(m[2])))))
    return out


def parse_ours(path):
    out = []
    with open(path, errors="replace") as f:
        for line in f:
            line = line.rstrip("\r\n")
            m = _OURS.match(line)
            if m:
                words = [int(w, 16) for w in m[3].split()]
                out.append((m[1], _redact(m[1], _words_to_bytes(words, int(m[2])))))
                continue
            m = _OURS_MARK.search(line)
            if m and not line.startswith("+"):
                out.append(("mark", m[1].strip()))
    return out


def hdr(kind, data):
    """(cat, class, func, extra) of an H2C or C2H header."""
    w0, w1 = struct.unpack_from("<II", data)
    cat, cls, func = w0 & 3, (w0 >> 2) & 0x3f, (w0 >> 8) & 0xff
    if kind == "h2c":
        acks = ("r" if w1 & (1 << 14) else "") + ("d" if w1 & (1 << 15) else "")
        return cat, cls, func, acks
    return cat, cls, func, ""


# Names of the messages that matter for coex and scanning (fw.h, mac.h,
# coex.h); others print as cat/class/func numbers.
BTC_H2C = {0: "SET_REPORT_EN", 1: "SET_SLOT_TABLE", 2: "SET_MREG_TABLE",
           3: "SET_CX_POLICY", 4: "SET_GPIO_DBG", 5: "SET_DRV_INFO",
           6: "SET_DRV_EVENT", 7: "SET_BT_WREG_ADDR", 8: "SET_BT_WREG_VAL",
           9: "SET_BT_RREG_ADDR", 10: "SET_BT_WL_CH_INFO", 11: "SET_BT_INFO_REPORT",
           12: "SET_BT_IGNORE_WLAN_ACT", 13: "SET_BT_TX_PWR",
           14: "SET_BT_LNA_CONSTRAIN", 15: "SET_BT_GOLDEN_RX_RANGE",
           16: "SET_BT_PSD_REPORT", 17: "SET_H2C_TEST", 18: "SET_W2B"}
BTC_C2H = {0: "RPT", 1: "BT_INFO", 2: "BT_SCBD", 3: "BT_REG", 4: "CX_RUNINFO",
           5: "BT_PSD", 6: "BT_DEV_INFO", 7: "BT_LEAUDIO_INFO",
           8: "BUF_OVERFLOW", 9: "C2H_LOOPBACK"}
SCAN_RSN = {0: "DWELL", 1: "PRE_TX", 2: "POST_TX", 3: "ENTER_CH", 4: "LEAVE_CH",
            5: "END_SCAN", 6: "REPORT", 7: "CHKPT", 8: "ENTER_OP", 9: "LEAVE_OP"}


def describe(kind, data):
    cat, cls, func, acks = hdr(kind, data)
    body = data[8:]
    if kind == "h2c":
        name = f"{cat}/{cls}/{func}"
        if cat == 2 and cls == 0x10:		# H2C_CAT_OUTSRC, BTFC_SET
            name = "BTC " + BTC_H2C.get(func, str(func))
            if func == 5 and body:		# SET_DRV_INFO: type
                name += f"[{body[0]}]"
        elif (cat, cls) == (1, 9):		# H2C_CL_MAC_FW_OFLD
            name = {0x1: "PACKET_OFLD", 0x14: "OFLD_CFG",
                    0x16: "ADD_SCANOFLD_CH",
                    0x17: "SCANOFLD"}.get(func, f"FW_OFLD {func:#x}")
        return f"H2C {name:24s} {acks:2s} len {len(data)}"
    name = f"{cat}/{cls}/{func}"
    extra = ""
    if cat == 2 and 0x10 <= cls <= 0x17:	# BTC
        name = "BTC " + BTC_C2H.get(func & 0x7f, str(func))
        if func == 2 and len(body) >= 4:
            extra = f" scbd {struct.unpack_from('<I', body)[0]:#010x}"
        elif func == 0 and len(body) >= 3:
            extra = f" rpt type {body[0]} len {body[1] | body[2] << 8}"
        elif func == 1:
            extra = " " + body[:7].hex()
    elif cat == 1 and cls == 0:		# INFO
        name = {0: "REC_ACK", 1: "DONE_ACK", 2: "LOG", 3: "BCN_CNT"}.get(func, name)
        if func in (0, 1) and len(body) >= 4:
            w = struct.unpack_from("<I", body)[0]
            extra = f" for {w & 3}/{(w >> 2) & 0x3f}/{(w >> 8) & 0xff}"
            if func == 1:
                extra += f" ret {(w >> 16) & 0xff}"
    elif cat == 1 and cls == 1:		# OFLD
        if func == 9 and len(body) >= 4:	# SCANOFLD_RSP
            w2 = struct.unpack_from("<I", body, 0)[0]
            name = "SCANOFLD_RSP"
            pri, rsn = w2 & 0xff, (w2 >> 16) & 0xf
            extra = f" ch {pri} {SCAN_RSN.get(rsn, rsn)}"
        elif func == 2 and len(body) >= 4:
            w = struct.unpack_from("<I", body)[0]
            name = "PKT_OFLD_RSP"
            extra = f" id {w & 0xff} op {(w >> 8) & 7}"
    return f"C2H {name:24s}    len {len(data)}{extra}"


def show(events, start=None, stop=None, payload=False):
    """Print events between the markers `start' and `stop'."""
    on = start is None
    for kind, data in events:
        if kind == "mark":
            if start is not None and data == start:
                on = True
            elif stop is not None and data == stop and on:
                break
            print(f"== {data}")
            continue
        if not on:
            continue
        line = describe(kind, data)
        if payload:
            line += "  " + data[8:].hex()
        print(line)


def chinfo(data):
    """Decode an ADD_SCANOFLD_CH H2C (struct rtw89_h2c_chinfo, AX)."""
    body = data[8:]
    n, size = body[0], body[1] * 4
    out = []
    for k in range(n):
        w0, w1, w2, w3 = struct.unpack_from("<IIII", body, 4 + k * size)
        out.append(dict(
            period=w0 & 0xff, dwell=(w0 >> 8) & 0xff, center=(w0 >> 16) & 0xff,
            pri=w0 >> 24, bw=w1 & 7, action=(w1 >> 3) & 0x1f,
            num_pkt=(w1 >> 8) & 0xf, tx=(w1 >> 12) & 1,
            pause=(w1 >> 13) & 1, band=(w1 >> 14) & 3,
            probe_id=(w1 >> 16) & 0xff, dfs=(w1 >> 24) & 1,
            tx_null=(w1 >> 25) & 1, rand=(w1 >> 26) & 1,
            pkt=[(w2 >> s) & 0xff for s in (0, 8, 16, 24)] +
                [(w3 >> s) & 0xff for s in (0, 8, 16, 24)]))
    return out


def show_scan(events):
    """Per scan: the channel list sent and the channels probes went out on."""
    tx, cur = {}, None
    for kind, data in events:
        if kind == "mark":
            print(f"== {data}")
            continue
        cat, cls, func, _ = hdr(kind, data)
        if kind == "h2c" and (cat, cls, func) == (1, 9, 0x16):
            for c in chinfo(data):
                print("   ch {pri:3d} band {band} period {period:3d} dwell "
                      "{dwell:2d} tx {tx} dfs {dfs} pause {pause} num_pkt "
                      "{num_pkt} pkt {pkt} probe_id {probe_id:#x} "
                      "action {action:#x} tx_null {tx_null} "
                      "rand {rand}".format(**c))
        elif kind == "h2c" and (cat, cls, func) == (1, 9, 0x1):
            w = struct.unpack_from("<I", data, 8)[0]
            print(f"   PACKET_OFLD id {w & 0xff} op {(w >> 8) & 7} "
                  f"len {w >> 16}: {data[12:].hex()}")
        elif kind == "c2h" and (cat, cls, func) == (1, 1, 9):
            w2 = struct.unpack_from("<I", data, 8)[0]
            ch, rsn = w2 & 0xff, (w2 >> 16) & 0xf
            if rsn == 1:
                tx[ch] = tx.get(ch, 0) + 1
            elif rsn == 5:
                print(f"   probes sent (PRE_TX) per channel: {tx}")
                tx = {}
