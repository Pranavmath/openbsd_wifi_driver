"""Struct layouts from the running kernel's BTF (vmlinux and modules).

Kernel probes can't name the fields of structs that live in modules, so
the harness looks up member offsets here and fetches raw bytes. Module
BTF is split BTF: its type ids and string offsets continue those of
vmlinux.
"""

import os
import struct

BTF_DIR = "/sys/kernel/btf"

# Bytes following the common 12-byte header, per BTF kind: (fixed, per vlen).
_EXTRA = {1: (4, 0), 3: (12, 0), 4: (0, 12), 5: (0, 12), 6: (0, 8),
          13: (0, 8), 14: (4, 0), 15: (0, 12), 17: (4, 0), 19: (0, 12)}
_SIZED = (1, 4, 5, 6, 16, 19)       # INT, STRUCT, UNION, ENUM, FLOAT, ENUM64
_REF = (2, 7, 8, 9, 10, 11, 18)     # kinds whose third word is a type id


class _Btf:
    def __init__(self, path, base=None):
        d = open(path, "rb").read()
        hdr_len, type_off, type_len, str_off, str_len = struct.unpack_from("<IIIII", d, 4)
        types = d[hdr_len + type_off:hdr_len + type_off + type_len]
        self.strs = d[hdr_len + str_off:hdr_len + str_off + str_len]
        self.base = base
        self.str_base = len(base.all_strs()) if base else 0
        self.types = list(base.types) if base else [None]   # id 0 is void
        i = 0
        while i < len(types):
            name_off, info, sz = struct.unpack_from("<III", types, i)
            kind, vlen, kflag = (info >> 24) & 0x1f, info & 0xffff, info >> 31
            fixed, per = _EXTRA.get(kind, (0, 0))
            body = types[i + 12:i + 12 + fixed + per * vlen]
            self.types.append((name_off, kind, vlen, kflag, sz, body))
            i += 12 + fixed + per * vlen

    def all_strs(self):
        return (self.base.all_strs() if self.base else b"") + self.strs

    def name(self, off):
        if off >= self.str_base:
            s, off = self.strs, off - self.str_base
        else:
            s = self.base.all_strs()
        return s[off:s.index(b"\0", off)].decode()

    def size(self, tid):
        while True:
            _, kind, _, _, sz, body = self.types[tid]
            if kind in _SIZED:
                return sz
            if kind == 2:                       # pointer
                return 8
            if kind == 3:                       # array: elem type, index, n
                elem, _, n = struct.unpack_from("<III", body)
                return self.size(elem) * n
            if kind in _REF:
                tid = sz
                continue
            raise ValueError(f"no size for BTF kind {kind}")

    def struct_layout(self, name):
        for tid, t in enumerate(self.types):
            if t and t[1] == 4 and t[0] and self.name(t[0]) == name:
                return self._members(t)
        raise LookupError(name)

    def _members(self, t):
        _, _, vlen, kflag, sz, body = t
        out = {}
        for j in range(vlen):
            mn, mt, mo = struct.unpack_from("<III", body, 12 * j)
            bits = (mo >> 24) if kflag else 0
            off = (mo & 0xffffff) if kflag else mo
            out[self.name(mn)] = (off, bits, self.size(mt))
        return out, sz


def struct_layout(name, module=None):
    """{member: (bit offset, bitfield width or 0, byte size)}, struct size."""
    base = _Btf(os.path.join(BTF_DIR, "vmlinux"))
    btf = _Btf(os.path.join(BTF_DIR, module), base) if module else base
    return btf.struct_layout(name)


def decode(layout, data):
    """Values of a struct's integer members from its raw bytes."""
    out = {}
    for name, (off, bits, size) in layout.items():
        if bits:
            v = int.from_bytes(data[off // 8:off // 8 + 4].ljust(4, b"\0"), "little")
            out[name] = (v >> (off % 8)) & ((1 << bits) - 1)
        elif off % 8 == 0 and size <= 8 and off // 8 + size <= len(data):
            out[name] = int.from_bytes(data[off // 8:off // 8 + size], "little")
    return out
