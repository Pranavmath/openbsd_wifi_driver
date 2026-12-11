"""Verify OpenBSD's signify(1) signatures on the host.

The host has no signify, but a signify signature is plain Ed25519, which
openssl(1) can check. The public keys below are OpenBSD's, as shipped in
/etc/signify of the 8.0 release and of the 2026-12 snapshots (identical
in both). Snapshots are signed with the base key of the release they
follow or precede, so both are listed.
"""

import base64
import os
import subprocess
import tempfile

KEYS = {
    "openbsd-80-base.pub": "RWSMSt0erHTctUxq2JDAgQRo64ztikp8JvQeiSPte3NZ0Geou0TkTEiE",
    "openbsd-81-base.pub": "RWQirufSCy10G6Y9Ou9ao2R9RbhzN6E+2hgB6n0Cbj3Eq1aEssZaeHJu",
}

# DER SubjectPublicKeyInfo prefix for a raw 32-byte Ed25519 key (RFC 8410).
_ED25519_SPKI = bytes.fromhex("302a300506032b6570032100")


def verify_embedded(path):
    """Check a `signify -S -e' file (e.g. SHA256.sig) against KEYS; return
    the signed message (the SHA256 list) and the key that signed it."""
    data = open(path, "rb").read()
    comment, sigline, msg = data.split(b"\n", 2)
    if not comment.startswith(b"untrusted comment: "):
        raise SystemExit(f"{path}: not a signify file")
    sig = base64.b64decode(sigline)
    if len(sig) != 74 or sig[:2] != b"Ed":
        raise SystemExit(f"{path}: bad signature line")
    for name, b64 in KEYS.items():
        key = base64.b64decode(b64)
        # Key number (bytes 2-10) must match the signature's.
        if key[2:10] != sig[2:10]:
            continue
        with tempfile.TemporaryDirectory() as d:
            files = {"pub.der": _ED25519_SPKI + key[10:], "sig": sig[10:],
                     "msg": msg}
            for f, b in files.items():
                with open(os.path.join(d, f), "wb") as fh:
                    fh.write(b)
            r = subprocess.run(
                ["openssl", "pkeyutl", "-verify", "-pubin", "-keyform", "DER",
                 "-inkey", os.path.join(d, "pub.der"), "-rawin",
                 "-in", os.path.join(d, "msg"),
                 "-sigfile", os.path.join(d, "sig")],
                capture_output=True)
        if r.returncode == 0:
            return msg.decode(), name
        raise SystemExit(f"{path}: signature verification FAILED ({name})")
    raise SystemExit(f"{path}: signed with a key not in signify.KEYS")
