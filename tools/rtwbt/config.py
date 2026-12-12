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

# The networks the tests join. RTWB_NET picks the default one for
# `./t boot --connect', `--suspend', `trace-linux' and `bench' (`--net'
# overrides it): "stanford" on campus, "home" at home. WPA passphrases
# live only in vm/secrets/ (gitignored, mode 600) and must never be
# printed, logged or committed.
SECRETS = os.path.join(VM, "secrets")


class Network:
    """A test network: its SSID, its passphrase file (None: open), whether
    only its 5 GHz BSSs count, how many pings a connect test sends over
    it, whether the host can reach a guest on it from its ethernet (the
    LAN benchmark; else only small guest-initiated transfers), and
    whether its WPA3 offers SAE hash-to-element (an RSNX element), the
    only SAE OpenBSD's net80211 implements."""

    def __init__(self, name, ssid, psk_file, only_5ghz, pings, lan_bench,
                 sae_h2e=False):
        self.name, self.ssid, self.only_5ghz, self.pings, self.lan_bench = \
            name, ssid, only_5ghz, pings, lan_bench
        self.sae_h2e = sae_h2e
        self.psk_file = psk_file and os.path.join(SECRETS, psk_file)

    @property
    def wpa(self):
        return self.psk_file is not None

    def psk(self):
        try:
            with open(self.psk_file) as f:
                psk = f.read().strip()
        except FileNotFoundError:
            raise SystemExit(f"{self.psk_file} is missing; see TESTING.md")
        if not 8 <= len(psk) <= 63:
            raise SystemExit(f"{self.psk_file}: not a WPA passphrase")
        return psk


NETWORKS = {n.name: n for n in [
    # Campus: open, 5 GHz ch36 at 20 MHz, VHT. Shared, so benchmarks
    # there stay light.
    Network("stanford", "Stanford", None, only_5ghz=True, pings=20,
            lan_bench=True),
    # The user's home router: WPA2/WPA3 transition (MFP capable), HE,
    # 5 GHz ch157 at 80 MHz. The host's ethernet is on the same LAN. Its
    # SAE is hunting-and-pecking only (no RSNX), so no WPA3 for OpenBSD.
    Network("home", "NETGEAR63", "home-psk", only_5ghz=True, pings=20,
            lan_bench=True),
    # The user's phone hotspot (only visible while its Personal Hotspot
    # screen is open; traffic goes over their data plan, so tests over it
    # stay tiny).
    Network("hotspot", "Pranav Phone", "hotspot-psk", only_5ghz=False,
            pings=5, lan_bench=False, sae_h2e=True),
]}
NET = os.environ.get("RTWB_NET", "stanford")
if NET not in NETWORKS:
    raise SystemExit(f"RTWB_NET={NET}: not one of {', '.join(NETWORKS)}")
