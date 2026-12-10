"""Test VM: boots a kernel with the real card passed through and runs a
guest test script. The disk is a throw-away snapshot, so every run starts
from identical state.
"""

import hashlib
import os
import shutil
import subprocess
import time

from . import build, card, config, ssh
from .console import Timeout
from .vm import Qemu

TFTP = os.path.dirname(build.KERNEL_OUT)

PXE_BOOT_CONF = """\
stty com0 115200
set tty com0
boot bsd
"""

# Kernel trouble shows up as one of these on the console.
PANIC = r"panic: |ddb\{\d+\}> |kernel: page fault trap|uvm_fault\("


def _stage_tftp():
    os.makedirs(os.path.join(TFTP, "etc"), exist_ok=True)
    shutil.copy(os.path.join(config.DL, "pxeboot"), os.path.join(TFTP, "pxeboot"))
    with open(os.path.join(TFTP, "etc", "boot.conf"), "w") as f:
        f.write(PXE_BOOT_CONF)


def _ddb_dump(con):
    """We are at a ddb prompt: collect what's useful for debugging."""
    for cmd in ("show panic", "trace", "show registers", "ps"):
        con.sendline(cmd)
        try:
            con.expect(r"ddb\{\d+\}> ", timeout=10)
        except Timeout:
            break


def _install_firmware():
    """Make sure the test VM template has the stock firmware in
    /etc/firmware, and an /etc/hostname.em0 for the e1000e NIC of VMs that
    suspend (see Qemu's s3). The firmware is decompressed from the host's
    linux-firmware package and never modified; a stamp holding its sha256
    (and the template revision) avoids redoing this on every run."""
    os.makedirs(config.FW_DIR, exist_ok=True)
    fw = os.path.join(config.FW_DIR, config.FW_NAME)
    data = subprocess.run(["zstd", "-dc", config.FW_HOST], check=True,
                          capture_output=True).stdout
    with open(fw, "wb") as f:
        f.write(data)
    digest = hashlib.sha256(data).hexdigest()
    want = digest + " em0"
    stamp = config.TEST_IMG + ".fw"
    if os.path.exists(stamp) and open(stamp).read().strip() == want:
        return
    print(f"installing {config.FW_NAME} ({digest[:12]}) into test template")
    vm = Qemu("test-setup", disk=config.TEST_IMG, mem=1024, smp=2,
              ssh_port=config.TEST_SSH_PORT)
    con = vm.start()
    try:
        con.expect(r"login: ", timeout=180)
        ssh.wait_up(config.TEST_SSH_PORT, timeout=60)
        ssh.run(config.TEST_SSH_PORT,
                f"install -d /etc/firmware && cat > /etc/firmware/{config.FW_NAME}",
                input=data)
        r = ssh.run(config.TEST_SSH_PORT, f"sha256 -q /etc/firmware/{config.FW_NAME}",
                    capture=True)
        if r.stdout.decode().strip() != digest:
            raise RuntimeError("firmware checksum mismatch in guest")
        ssh.run(config.TEST_SSH_PORT,
                "echo 'inet autoconf' > /etc/hostname.em0")
        ssh.run(config.TEST_SSH_PORT, "sync; shutdown -p now", check=False, timeout=20)
        vm.wait(60)
    finally:
        vm.kill()
        if vm.console:
            vm.console.close()
    with open(stamp, "w") as f:
        f.write(want + "\n")


class TestVM:
    """Context manager: boots, waits for ssh, kills the VM on exit."""

    def __init__(self, stock=False, with_card=True, echo=False, trace=False,
                 s3=False):
        self.stock = stock
        self.s3 = s3
        self.with_card = with_card
        self.echo = echo
        self.trace = trace
        self.vm = None
        self.panicked = False

    def __enter__(self):
        build._ensure_overlay(config.TEST_IMG)
        _install_firmware()
        if self.with_card:
            card.to_vfio()
        kw = {}
        if not self.stock:
            if not os.path.exists(build.KERNEL_OUT):
                raise SystemExit("no test kernel; run ./t build first")
            _stage_tftp()
            kw = dict(tftp=TFTP, bootfile="pxeboot", netboot=True)
        self.vm = Qemu("test", disk=config.TEST_IMG, snapshot=True, mem=2048,
                       smp=4, ssh_port=config.TEST_SSH_PORT, echo=self.echo,
                       vfio=config.WIFI_PCI if self.with_card else None,
                       vfio_trace=self.trace, s3=self.s3, **kw)
        con = self.vm.start()
        t0 = time.monotonic()
        try:
            i, _ = con.expect([r"login: ", PANIC], timeout=180)
        except Timeout:
            self.__exit__(None, None, None)
            raise
        if i == 1:
            self.panicked = True
            con.expect(r"ddb\{\d+\}> ", timeout=20)
            _ddb_dump(con)
            return self
        ssh.wait_up(config.TEST_SSH_PORT, timeout=60)
        self.boot_secs = time.monotonic() - t0
        return self

    def sh(self, cmd, **kw):
        return ssh.run(config.TEST_SSH_PORT, cmd, **kw)

    def __exit__(self, *exc):
        if self.vm:
            self.vm.kill()
            if self.vm.console:
                self.vm.console.close()
