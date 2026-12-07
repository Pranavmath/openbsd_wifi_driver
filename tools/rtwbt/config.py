"""Paths and constants shared by the test harness."""

import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
VM = os.path.join(ROOT, "vm")            # all generated state (gitignored)
DL = os.path.join(VM, "dl")              # downloaded OpenBSD release files
RUN = os.path.join(VM, "run")            # per-VM sockets and logs
SSH_DIR = os.path.join(VM, "ssh")
SSH_KEY = os.path.join(SSH_DIR, "id_ed25519")

OBSD_REL = "8.0"
OBSD_SETS_REL = "80"

BASE_IMG = os.path.join(VM, "base.qcow2")    # pristine install, never written after setup
BUILD_IMG = os.path.join(VM, "build.qcow2")  # overlay on base: build VM
TEST_IMG = os.path.join(VM, "test.qcow2")    # overlay on base: test VM template

# Stock Realtek firmware, taken unmodified from the host's linux-firmware.
FW_NAME = "rtw8852b_fw-2.bin"
FW_HOST = "/lib/firmware/rtw89/" + FW_NAME + ".zst"
FW_DIR = os.path.join(VM, "fw")

# The laptop's RTL8852BE. Only ever handed to VMs via the rtwb-vfio helper.
WIFI_PCI = "0000:2b:00.0"
VFIO_HELPER = "/usr/local/sbin/rtwb-vfio"

# Host-side forwarded ports (bound to 127.0.0.1 only).
BUILD_SSH_PORT = 2201
TEST_SSH_PORT = 2202

# Address the guest uses to reach the harness' HTTP server (slirp guestfwd).
GUEST_HTTP_ADDR = "10.0.2.100"
