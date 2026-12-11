"""Paths and constants shared by the test harness."""

import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
VM = os.path.join(ROOT, "vm")            # all generated state (gitignored)
RUN = os.path.join(VM, "run")            # per-VM sockets and logs
SSH_DIR = os.path.join(VM, "ssh")
SSH_KEY = os.path.join(SSH_DIR, "id_ed25519")

# The OpenBSD the driver is built and tested on: "snapshot" (-current, the
# default) or "8.0" (the release), chosen with RTWB_OBSD. Each has its own
# downloads, images, kernel source tree and built kernel under
# vm/obsd/<version>; the Linux reference and the traces are shared.
OBSD = os.environ.get("RTWB_OBSD", "snapshot")
RELEASES = {
    # version: (directory on the mirror, set name suffix)
    "8.0": ("8.0", "80"),
    "snapshot": ("snapshots", "80"),
}
if OBSD not in RELEASES:
    raise SystemExit(f"RTWB_OBSD={OBSD}: not one of {', '.join(RELEASES)}")
OBSD_REL, OBSD_SETS_REL = RELEASES[OBSD]
OBSD_DIR = os.path.join(VM, "obsd", OBSD)
DL = os.path.join(OBSD_DIR, "dl")              # downloaded install sets, sys.tar.gz
OBSD_SYS = os.path.join(OBSD_DIR, "src", "sys")  # kernel source (host compile check)
HOSTINC = os.path.join(OBSD_DIR, "hostinc")    # generated headers for the check
KERNEL_OUT = os.path.join(OBSD_DIR, "tftp-test", "bsd")  # last built test kernel

BASE_IMG = os.path.join(OBSD_DIR, "base.qcow2")    # pristine install, never written after setup
BUILD_IMG = os.path.join(OBSD_DIR, "build.qcow2")  # overlay on base: build VM
TEST_IMG = os.path.join(OBSD_DIR, "test.qcow2")    # overlay on base: test VM template

# Stock Realtek firmware, taken unmodified from the host's linux-firmware.
FW_NAME = "rtw8852b_fw-2.bin"
FW_HOST = "/lib/firmware/rtw89/" + FW_NAME + ".zst"
FW_DIR = os.path.join(VM, "fw")

# Linux reference: rtw89 source (`./t fetch') and the MMIO traces of stock
# rtw89 (`./t trace-linux --save').
LINUX_SRC = os.path.join(VM, "ref", "linux")
TRACES = os.path.join(VM, "ref", "traces")

# The laptop's RTL8852BE. Only ever handed to VMs via the rtwb-vfio helper.
WIFI_PCI = "0000:2b:00.0"
VFIO_HELPER = "/usr/local/sbin/rtwb-vfio"

# Host-side forwarded ports (bound to 127.0.0.1 only).
BUILD_SSH_PORT = 2201
TEST_SSH_PORT = 2202

# Address the guest uses to reach the harness' HTTP server (slirp guestfwd).
GUEST_HTTP_ADDR = "10.0.2.100"

# The WPA2/WPA3 test network: the user's phone hotspot (only visible while
# its Personal Hotspot screen is open; traffic goes over their data plan,
# so tests over it stay tiny). The passphrase lives only in this file
# (gitignored, mode 600) and must never be printed, logged or committed.
HOTSPOT_SSID = "Pranav Phone"
HOTSPOT_PSK_FILE = os.path.join(VM, "secrets", "hotspot-psk")


def hotspot_psk():
    with open(HOTSPOT_PSK_FILE) as f:
        psk = f.read().strip()
    if not 8 <= len(psk) <= 63:
        raise SystemExit(f"{HOTSPOT_PSK_FILE}: not a WPA passphrase")
    return psk
