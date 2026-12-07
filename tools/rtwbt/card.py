"""Moving the WiFi card between Linux (rtw89) and VMs (vfio-pci).

All privileged work goes through the root-owned rtwb-vfio helper.
"""

import os
import subprocess

from . import config


def _helper(*args):
    if not os.path.exists(config.VFIO_HELPER):
        raise SystemExit(f"{config.VFIO_HELPER} missing: run "
                         "`doas sh tools/host-setup.sh` once")
    subprocess.run(["doas", "-n", config.VFIO_HELPER, *args], check=True)


def driver():
    link = f"/sys/bus/pci/devices/{config.WIFI_PCI}/driver"
    return os.path.basename(os.readlink(link)) if os.path.exists(link) else None


def to_vfio():
    """Hand the card to vfio-pci and allow this process to pin guest RAM."""
    if driver() != "vfio-pci":
        _helper("to-vfio")
    # QEMU (our child) inherits the raised RLIMIT_MEMLOCK.
    _helper("memlock", str(os.getpid()))


def to_host():
    if driver() != "rtw89_8852be":
        _helper("to-host")
