"""Build an SSDT carrying the laptop's WiFi SAR methods for the test VM.

On the laptop, the card's ACPI node (\\_SB_.PC00.RP03.PXSX) has Realtek's
SAR methods RWRD (dynamic SAR table), RWSI (table selector) and RWGS (geo
SAR). rtw89 on bare metal reads them and caps TX power at 19 dBm (2.4 GHz) /
15 dBm (5 GHz). Inside the VM neither Linux nor rtwb would see them, so the
same methods are injected into the guest under the passed-through card's
node. Both the Linux reference and rtwb then apply the laptop's limits, and
trace comparisons stay meaningful.

The method bodies are the laptop's own AML, copied byte for byte from the
DSDT (LENOVO CB-01). They are self-contained: each builds a package in a
local Name and returns it.
"""

import struct

# Method (RWRD), Method (RWSI), Method (RWGS), verbatim from the laptop DSDT.
SAR_METHODS_AML = bytes.fromhex(
    "144204525752440808525752591230180a520a5401010a980a780a780a780a780a98"
    "0a780a780a780a780a980a780a780a780a780a980a780a780a780a78a452575259"
    "14175257534908085257535912060401010101a452575359"
    "1437525747530808525747591226180a98000a78000a98000a78000a98000a78000a"
    "98000a78000a98000a78000a98000a7800a452574759")


def _pkglen(n):
    """AML PkgLength encoding of a package whose contents are n bytes."""
    for extra in range(4):
        total = n + 1 + extra
        if extra == 0 and total < 0x40:
            return bytes([total])
        if extra and total < (1 << (4 + 8 * extra)):
            out = [(extra << 6) | (total & 0x0f)]
            out += [(total >> (4 + 8 * k)) & 0xff for k in range(extra)]
            return bytes(out)
    raise ValueError("package too large")


def _namestring(path):
    """Absolute AML NameString for a dotted path like \\_SB.PCI0.S10.S00."""
    segs = path.lstrip("\\").split(".")
    segs = [s.ljust(4, "_").encode() for s in segs]
    if any(len(s) != 4 for s in segs):
        raise ValueError(f"bad ACPI path {path}")
    if len(segs) == 1:
        body = segs[0]
    elif len(segs) == 2:
        body = b"\x2e" + b"".join(segs)
    else:
        body = b"\x2f" + bytes([len(segs)]) + b"".join(segs)
    return b"\\" + body


# Name (_PRW, Package () { 0x0D, 0x03 }): the node can wake the system
# from S3, through GPE 0x0D, which QEMU never raises. Test VMs that
# suspend need it: OpenBSD only suspends with an ACPI wakeup device
# (sleep_state(), wakeup_devices), which a laptop has (lid, power
# button) and QEMU's q35 tables lack. The guest is woken with QMP.
WAKE_AML = bytes.fromhex("085f505257" "1206" "02" "0a0d" "0a03")


def build(path, wake=False):
    """SSDT with Scope (path) { RWRD RWSI RWGS }, path being the card's
    ACPI node in the guest; with `wake', also the _PRW above."""
    inner = _namestring(path) + SAR_METHODS_AML + (WAKE_AML if wake else b"")
    body = b"\x10" + _pkglen(len(inner)) + inner          # ScopeOp
    hdr = struct.pack("<4sIBB6s8sI4sI", b"SSDT", 36 + len(body), 2, 0,
                      b"RTWB  ", b"RTWBSAR ", 1, b"RTWB", 1)
    tbl = bytearray(hdr + body)
    tbl[9] = (-sum(tbl)) & 0xff
    return bytes(tbl)


def qemu_q35_path(rp_devfn):
    """ACPI path QEMU's q35 DSDT gives the device in slot 0 behind a PCIe
    root port at devfn rp_devfn on bus 0 (QEMU names bridge and slot nodes
    "S%02X" after their devfn)."""
    return rf"\_SB.PCI0.S{rp_devfn:02X}.S00"
