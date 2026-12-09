"""Download what an OpenBSD version needs: install sets and kernel source.

The sets come from the OpenBSD mirror and are checked against SHA256.sig.
The host has no signify(1), so the signature is verified by the OpenBSD
8.0 build VM, whose keys came with a signed release; the host then checks
each file against the verified SHA256 list.

A release has sys.tar.gz on the mirror. A snapshot has no source tarball:
its kernel source is the tree at the last commit before the snapshot's
build (BUILDINFO), taken from the GitHub mirror of the OpenBSD tree, so
that the kernel we build matches the snapshot's userland (ifconfig and
the net80211 ioctls in particular).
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

from . import config, ssh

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
    """Have the 8.0 build VM verify SHA256.sig; return the signed list."""
    if config.OBSD == "8.0":
        raise SystemExit("the 8.0 sets cannot verify themselves")
    port = config.BUILD_SSH_PORT
    subprocess.run([os.path.join(config.ROOT, "t"), "build-up"],
                   env=dict(os.environ, RTWB_OBSD="8.0"), check=True)
    ssh.run(port, "cat > /tmp/SHA256.sig", input=open(sigfile, "rb").read())
    for key in ("openbsd-81-base.pub", "openbsd-80-base.pub"):
        r = ssh.run(port, f"signify -V -e -p /etc/signify/{key} "
                    f"-x /tmp/SHA256.sig -m /tmp/SHA256", check=False,
                    capture=True)
        if r.returncode == 0:
            print(f"SHA256.sig: signature verified with {key}")
            return ssh.run(port, "cat /tmp/SHA256", capture=True).stdout.decode()
    raise SystemExit("SHA256.sig: signature verification FAILED")


def _check_sums(signed, names):
    sums = dict(re.findall(r"SHA256 \((\S+)\) = ([0-9a-f]{64})", signed))
    for n in names:
        h = hashlib.sha256()
        with open(os.path.join(config.DL, n), "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        if sums.get(n) != h.hexdigest():
            raise SystemExit(f"{n}: checksum mismatch")
    print(f"checksums OK: {', '.join(names)}")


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
