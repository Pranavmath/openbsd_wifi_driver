"""QEMU virtual machine launcher."""

import json
import os
import shutil
import socket
import subprocess
import time

from . import config, sarssdt
from .console import Console

# The laptop's WiFi root port is 00:1c.0; the test VMs mirror that.
RP_DEV, RP_FN = 0x1c, 0

RELAY = os.path.join(os.path.dirname(os.path.abspath(__file__)), "relay.py")


class Qemu:
    """One QEMU instance with a scriptable serial console and QMP socket.

    State lives in vm/run/<name>/: serial.sock, qmp.sock, serial.log
    (everything the guest printed), qemu.log (QEMU's own stderr and trace
    output).
    """

    def __init__(self, name, *, disk=None, snapshot=False, mem=4096, smp=8,
                 tftp=None, bootfile=None, netboot=False, httpd_port=None,
                 ssh_port=None, vfio=None, vfio_trace=False, kernel=None,
                 initrd=None, append=None, no_reboot=False, traces=(),
                 echo=False, daemon=False, s3=False):
        self.name = name
        self.rundir = os.path.join(config.RUN, name)
        self.disk = disk
        self.snapshot = snapshot
        self.mem = mem
        self.smp = smp
        self.tftp = tftp
        self.bootfile = bootfile
        self.netboot = netboot
        self.httpd_port = httpd_port
        self.ssh_port = ssh_port
        self.vfio = vfio
        self.vfio_trace = vfio_trace
        self.kernel = kernel
        self.initrd = initrd
        self.append = append
        self.no_reboot = no_reboot
        self.traces = traces
        self.echo = echo
        self.daemon = daemon
        self.s3 = s3
        self.proc = None
        self.console = None

    def path(self, f):
        return os.path.join(self.rundir, f)

    def args(self):
        a = ["qemu-system-x86_64",
             "-name", self.name,
             "-machine", "q35,accel=kvm",
             "-cpu", "host",
             "-smp", str(self.smp),
             "-m", str(self.mem),
             "-nodefaults", "-display", "none",
             "-serial", "chardev:ser0",
             "-qmp", f"unix:{self.path('qmp.sock')},server=on,wait=off"]
        if not self.s3:
            a += ["-device", "virtio-rng-pci"]
        if self.s3:
            # Offer ACPI S3 to the guest (QEMU's q35 hides it by default).
            # Waking resets the devices, the passed-through card included
            # (the reset VFIO does at every VM start), as a laptop's
            # suspend cuts the card's power.
            a += ["-global", "ICH9-LPC.disable_s3=0"]
        if self.daemon:
            # Long-lived VM: console goes straight to a file.
            a += ["-chardev", f"file,id=ser0,path={self.path('serial.log')}",
                  "-daemonize", "-pidfile", self.path("pid")]
        else:
            a += ["-chardev", f"socket,id=ser0,path={self.path('serial.sock')},"
                              "server=on,wait=on"]
        # OpenBSD's virtio drivers can't resume; ahci(4) and em(4) can.
        if self.disk:
            drive = f"file={self.disk},if=none,id=d0,format=qcow2,discard=unmap"
            disk = "ide-hd,bus=ide.0" if self.s3 else "virtio-blk-pci"
            a += ["-drive", drive, "-device", f"{disk},drive=d0"]
            if self.snapshot:
                a += ["-snapshot"]
        net = "user,id=n0"
        if self.tftp:
            net += f",tftp={self.tftp}"
        if self.bootfile:
            net += f",bootfile={self.bootfile}"
        if self.httpd_port:
            net += (f",guestfwd=tcp:{config.GUEST_HTTP_ADDR}:80-"
                    f"cmd:python3 -I {RELAY} {self.httpd_port}")
        if self.ssh_port:
            net += f",hostfwd=tcp:127.0.0.1:{self.ssh_port}-:22"
        nic = "e1000e" if self.s3 else "virtio-net-pci"
        a += ["-netdev", net, "-device", f"{nic},netdev=n0"]
        if self.netboot:
            a += ["-boot", "once=n"]
        if self.kernel:
            a += ["-kernel", self.kernel]
            if self.initrd:
                a += ["-initrd", self.initrd]
            if self.append:
                a += ["-append", self.append]
        if self.vfio:
            dev = f"vfio-pci,host={self.vfio}"
            if self.vfio_trace:
                # Trap every BAR access in QEMU so it can be traced.
                dev += ",x-no-mmap=on"
                for ev in ("vfio_region_read", "vfio_region_write",
                           "vfio_pci_read_config", "vfio_pci_write_config"):
                    a += ["-trace", ev]
            # Behind a PCIe root port at 00:1c.0, as on the laptop, so the
            # guest driver sees a normal PCIe endpoint with link
            # capabilities. The SSDT adds the laptop's WiFi SAR methods to
            # the card's ACPI node (see sarssdt.py).
            ssdt = self.path("sar-ssdt.aml")
            with open(ssdt, "wb") as f:
                f.write(sarssdt.build(
                    sarssdt.qemu_q35_path(RP_DEV << 3 | RP_FN), wake=self.s3))
            a += ["-device", f"pcie-root-port,id=rp0,chassis=1,slot=1,"
                  f"addr={RP_DEV:#x}.{RP_FN}",
                  "-device", dev + ",bus=rp0",
                  "-acpitable", f"file={ssdt}"]
        if self.no_reboot:
            a += ["-no-reboot"]
        for t in self.traces:
            a += ["-trace", t]
        return a

    def start(self):
        if os.path.exists(self.rundir):
            shutil.rmtree(self.rundir)
        os.makedirs(self.rundir)
        qlog = open(self.path("qemu.log"), "wb")
        if self.daemon:
            subprocess.run(self.args(), stdin=subprocess.DEVNULL, stdout=qlog,
                           stderr=subprocess.STDOUT, check=True)
            return None
        self.proc = subprocess.Popen(self.args(), stdin=subprocess.DEVNULL,
                                     stdout=qlog, stderr=subprocess.STDOUT)
        # wait=on: QEMU blocks until we connect, so no early output is lost.
        try:
            self.console = Console(self.path("serial.sock"),
                                   self.path("serial.log"), echo=self.echo)
        except Exception:
            self.kill()
            raise RuntimeError(f"QEMU failed to start; see {self.path('qemu.log')}:\n"
                               + open(self.path("qemu.log")).read())
        return self.console

    def qmp(self, cmd, **arguments):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(self.path("qmp.sock"))
        f = s.makefile("rw")
        f.readline()  # greeting
        f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n")
        f.flush()
        f.readline()
        msg = {"execute": cmd}
        if arguments:
            msg["arguments"] = arguments
        f.write(json.dumps(msg) + "\n")
        f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                s.close()
                return r

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def wait(self, timeout=None):
        return self.proc.wait(timeout)

    def stop(self, timeout=10):
        """Ask QEMU to quit (guest gets no chance to sync; fine for snapshots)."""
        if not self.running():
            return
        try:
            self.qmp("quit")
            self.proc.wait(timeout)
        except Exception:
            self.kill()

    def kill(self):
        if self.running():
            self.proc.kill()
            self.proc.wait()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.stop()
        if self.console:
            self.console.close()


def daemon_pid(name):
    """PID of a running daemonized VM called `name`, or None."""
    try:
        pid = int(open(os.path.join(config.RUN, name, "pid")).read())
        cmdline = open(f"/proc/{pid}/cmdline", "rb").read().split(b"\0")
    except (OSError, ValueError):
        return None
    return pid if name.encode() in cmdline else None


def daemon_kill(name):
    pid = daemon_pid(name)
    if pid:
        os.kill(pid, 15)
        for _ in range(100):
            if not os.path.exists(f"/proc/{pid}"):
                break
            time.sleep(0.1)

