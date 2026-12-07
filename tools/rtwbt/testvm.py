"""Test VM: boots a kernel with the real card passed through and runs a
guest test script. The disk is a throw-away snapshot, so every run starts
from identical state.
"""

import os
import shutil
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


class TestVM:
    """Context manager: boots, waits for ssh, kills the VM on exit."""

    def __init__(self, stock=False, with_card=True, echo=False, trace=False):
        self.stock = stock
        self.with_card = with_card
        self.echo = echo
        self.trace = trace
        self.vm = None
        self.panicked = False

    def __enter__(self):
        build._ensure_overlay(config.TEST_IMG)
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
                       vfio_trace=self.trace, **kw)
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
