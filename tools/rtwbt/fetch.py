"""Download what an OpenBSD version needs: install sets and kernel source;
and the Linux rtw89 source the harness uses as its reference.

The sets come from the OpenBSD mirror and are checked against SHA256.sig,
whose signature the host verifies itself (signify.py: Ed25519 via
openssl, OpenBSD's public keys pinned in the repository).

A release has sys.tar.gz on the mirror, signed in the release
directory's own SHA256.sig. A snapshot has no source tarball: its kernel
source is the tree at the last commit before the snapshot's build
(BUILDINFO), taken from the GitHub mirror of the OpenBSD tree, so that
the kernel we build matches the snapshot's userland (ifconfig and the
net80211 ioctls in particular).
"""

import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import tarfile
import urllib.request

from . import config, signify

MIRROR = "https://cdn.openbsd.org/pub/OpenBSD"
GIT = "https://github.com/openbsd/src.git"
API = "https://api.github.com/repos/openbsd/src/commits"

# Snapshots are built from a tree updated shortly before the kernel build;
# taking the source this long before BUILDINFO's date errs on the old side.
SNAPSHOT_SRC_MARGIN = datetime.timedelta(hours=1)


def _get(url, dest):
    tmp = dest + ".part"
    with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f, 1 << 20)
    os.replace(tmp, dest)


def _verify_sig(sigfile):
    """Verify SHA256.sig; return the signed SHA256 list."""
    signed, key = signify.verify_embedded(sigfile)
    print(f"{os.path.basename(sigfile)}: signature verified with {key}")
    return signed


def _check_sums(signed, names, d=None):
    sums = dict(re.findall(r"SHA256 \((\S+)\) = ([0-9a-f]{64})", signed))
    for n in names:
        h = hashlib.sha256()
        with open(os.path.join(d or config.DL, n), "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        if sums.get(n) != h.hexdigest():
            raise SystemExit(f"{n}: checksum mismatch")
    print(f"checksums OK: {', '.join(names)}")


def _unpack_sys(tgz):
    """Unpack sys.tar.gz into config.OBSD_SYS for the host compile check."""
    top = os.path.dirname(config.OBSD_SYS)
    shutil.rmtree(top, ignore_errors=True)
    os.makedirs(top)
    with tarfile.open(tgz) as t:
        t.extractall(top, filter="data")


def _release_sys():
    """A release's sys.tar.gz, checked against the release directory's
    signed SHA256 list."""
    tgz = os.path.join(config.DL, "sys.tar.gz")
    sig = os.path.join(config.DL, "src-SHA256.sig")
    base = f"{MIRROR}/{config.OBSD_REL}"
    if not os.path.exists(sig):
        _get(f"{base}/SHA256.sig", sig)
    if not os.path.exists(tgz):
        print("fetching sys.tar.gz")
        _get(f"{base}/sys.tar.gz", tgz)
    _check_sums(_verify_sig(sig), ["sys.tar.gz"])
    _unpack_sys(tgz)


def _snapshot_sys(build_date):
    """sys/ at the last commit before the snapshot build, as sys.tar.gz
    (laid out like a release's) and unpacked for the host compile check."""
    until = (build_date - SNAPSHOT_SRC_MARGIN).strftime("%Y-%m-%dT%H:%M:%SZ")
    with urllib.request.urlopen(f"{API}?until={until}&per_page=1",
                                timeout=60) as r:
        commit = json.load(r)[0]
    sha, date = commit["sha"], commit["commit"]["committer"]["date"]
    print(f"kernel source: openbsd/src {sha[:12]} ({date})")
    git = os.path.join(config.OBSD_DIR, "src.git")
    shutil.rmtree(git, ignore_errors=True)
    run = lambda *a: subprocess.run(["git", "-C", git] + list(a), check=True)
    os.makedirs(git)
    run("init", "-q")
    run("remote", "add", "origin", GIT)
    run("sparse-checkout", "set", "sys")
    run("fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", sha)
    run("checkout", "-q", "FETCH_HEAD")
    with open(os.path.join(config.OBSD_DIR, "src-commit"), "w") as f:
        f.write(f"{sha} {date}\n")

    tgz = os.path.join(config.DL, "sys.tar.gz")
    with tarfile.open(tgz + ".part", "w:gz") as t:
        t.add(os.path.join(git, "sys"), arcname="sys",
              filter=lambda ti: None if ti.name.endswith("/.git") else ti)
    os.replace(tgz + ".part", tgz)
    shutil.rmtree(os.path.dirname(config.OBSD_SYS), ignore_errors=True)
    os.makedirs(os.path.dirname(config.OBSD_SYS))
    shutil.move(os.path.join(git, "sys"), config.OBSD_SYS)
    shutil.rmtree(git)


def fetch():
    from .install import SETS
    os.makedirs(config.DL, exist_ok=True)
    base = f"{MIRROR}/{config.OBSD_REL}/amd64"
    names = [s for s in SETS if s not in ("SHA256", "SHA256.sig")]
    for n in ["SHA256.sig", "pxeboot"] + names:
        dest = os.path.join(config.DL, n)
        if not os.path.exists(dest):
            print(f"fetching {n}")
            _get(f"{base}/{n}", dest)
    signed = _verify_sig(os.path.join(config.DL, "SHA256.sig"))
    with open(os.path.join(config.DL, "SHA256"), "w") as f:
        f.write(signed)
    _check_sums(signed, ["pxeboot"] + names)

    info = open(os.path.join(config.DL, "BUILDINFO")).read()
    print(info.strip())
    if config.OBSD == "snapshot":
        stamp = int(re.search(r"Build date: (\d+)", info)[1])
        _snapshot_sys(datetime.datetime.fromtimestamp(stamp, datetime.UTC))
    else:
        _release_sys()
    fetch_linux()


# The Linux source the reference traces come from: rtw89 (ported from,
# and the register names tracecheck prints), cfg80211's regulatory code
# and mac80211 (the parts of it rtwb ports where net80211 has none). It must be the version of the host kernel the reference VM boots
# (linuxref.py uses the host's own kernel and modules).
LINUX_GIT = "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git"
LINUX_PATHS = ["drivers/net/wireless/realtek/rtw89", "net/wireless",
               "net/mac80211"]


def fetch_linux():
    dest = config.LINUX_SRC
    tag = "v" + os.uname().release.split("-")[0]
    run = lambda *a, **k: subprocess.run(["git", "-C", dest] + list(a),
                                         check=True, **k)
    if os.path.isdir(os.path.join(dest, ".git")):
        have = run("describe", "--tags", "--exact-match", capture_output=True,
                   text=True).stdout.strip()
        if have == tag:
            # The fetch has every path's objects; a new path only needs
            # checking out.
            run("sparse-checkout", "set", "--no-cone", *LINUX_PATHS)
            print(f"linux reference source: {tag} (present)")
            return
        print(f"linux reference source is {have}, host kernel is {tag}: "
              "refetching")
        shutil.rmtree(dest)
    print(f"fetching linux reference source {tag} ({', '.join(LINUX_PATHS)})")
    os.makedirs(dest)
    run("init", "-q")
    run("remote", "add", "origin", LINUX_GIT)
    run("sparse-checkout", "set", "--no-cone", *LINUX_PATHS)
    # kernel.org has no partial clone; a depth 1 fetch is ~300 MB.
    run("fetch", "-q", "--depth", "1", "origin",
        f"refs/tags/{tag}:refs/tags/{tag}")
    run("checkout", "-q", tag)
