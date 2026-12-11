"""Unattended creation of the OpenBSD base image.

Flow: PXE-boot bsd.rd from QEMU's TFTP server -> autoinstall fetches
install.conf and the sets from our HTTP server -> reboot (QEMU exits because
of -no-reboot) -> boot the installed system once to finish setup over the
serial console -> power off. The result, vm/base.qcow2, is then made
read-only; build/test VMs use copy-on-write overlays on top of it.
"""

import os
import secrets
import shutil
import subprocess
import time

from . import config
from .httpd import Httpd
from .vm import Qemu

INSTALL_CONF = """\
System hostname = rtwb
Password for root account = {rootpw}
Allow root ssh login = prohibit-password
Start sshd(8) by default = yes
Do you expect to run the X Window System = no
Change the default console to com0 = yes
Which speed should com0 use = 115200
Setup a user = no
What timezone are you in = UTC
Which disk is the root disk = sd0
Use (A)uto layout, (E)dit auto layout, or create (C)ustom layout = a
Location of sets = http
HTTP proxy URL = none
HTTP Server = {http}
Server directory = pub/OpenBSD/{rel}/amd64
Set name(s) = -all bsd bsd.mp bsd.rd base{srel}.tgz comp{srel}.tgz man{srel}.tgz done
Network interface to configure = vio0
IPv4 address for vio0 = autoconf
IPv6 address for vio0 = none
"""

PXE_BOOT_CONF = """\
stty com0 115200
set tty com0
boot bsd.rd
"""

SETS = ["bsd", "bsd.mp", "bsd.rd", "SHA256", "SHA256.sig", "BUILDINFO",
        f"base{config.OBSD_SETS_REL}.tgz", f"comp{config.OBSD_SETS_REL}.tgz",
        f"man{config.OBSD_SETS_REL}.tgz"]


def _rootpw():
    p = os.path.join(config.VM, "root.pw")
    if not os.path.exists(p):
        with open(p, "w") as f:
            f.write(secrets.token_urlsafe(18) + "\n")
        os.chmod(p, 0o600)
    return open(p).read().strip()


def _stage_tree():
    """Build vm/install/{tftp,http} from the downloaded release files."""
    stage = os.path.join(config.VM, "install")
    shutil.rmtree(stage, ignore_errors=True)
    tftp = os.path.join(stage, "tftp")
    http = os.path.join(stage, "http")
    setdir = os.path.join(http, "pub", "OpenBSD", config.OBSD_REL, "amd64")
    os.makedirs(os.path.join(tftp, "etc"))
    os.makedirs(setdir)
    # Naming the boot file auto_install makes bsd.rd go straight to
    # autoinstall (it reads the DHCP filename option).
    shutil.copy(os.path.join(config.DL, "pxeboot"), os.path.join(tftp, "auto_install"))
    shutil.copy(os.path.join(config.DL, "bsd.rd"), os.path.join(tftp, "bsd.rd"))
    with open(os.path.join(tftp, "etc", "boot.conf"), "w") as f:
        f.write(PXE_BOOT_CONF)
    for s in SETS:
        os.link(os.path.join(config.DL, s), os.path.join(setdir, s))
    os.link(os.path.join(config.DL, "sys.tar.gz"), os.path.join(http, "sys.tar.gz"))
    with open(os.path.join(http, "install.conf"), "w") as f:
        f.write(INSTALL_CONF.format(rootpw=_rootpw(), http=config.GUEST_HTTP_ADDR,
                                    rel=config.OBSD_REL, srel=config.OBSD_SETS_REL))
    _ssh_key()
    shutil.copy(config.SSH_KEY + ".pub", os.path.join(http, "authorized_keys"))
    return tftp, http


def _ssh_key():
    """The harness' key for root ssh into the VMs (no passphrase; the VMs
    only listen on 127.0.0.1)."""
    if not os.path.exists(config.SSH_KEY):
        os.makedirs(config.SSH_DIR, mode=0o700, exist_ok=True)
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "",
                        "-C", "rtwb-harness", "-f", config.SSH_KEY], check=True)


def _install(tftp, http, echo):
    with Httpd(http) as srv, Qemu("install", disk=config.BASE_IMG, tftp=tftp,
                                  bootfile="auto_install", netboot=True,
                                  httpd_port=srv.port, no_reboot=True,
                                  echo=echo) as vm:
        con = vm.start()
        url = f"http://{config.GUEST_HTTP_ADDR}/install.conf"
        while True:
            i, _ = con.expect([r"Response file location\? \[[^\]]*\] ",
                               r"\(I\)nstall, \(U\)pgrade, \(A\)utoinstall or \(S\)hell\? ",
                               r"CONGRATULATIONS!",
                               r"failed; check /tmp/ai/ai.log"], timeout=900)
            if i == 0:
                con.sendline(url)
            elif i == 1:
                con.sendline("a")
            elif i == 2:
                break
            else:
                time.sleep(3)
                raise RuntimeError(f"install failed; see {vm.path('serial.log')}")
        # The installer reboots; -no-reboot turns that into QEMU exiting.
        vm.wait(300)


SETUP_SCRIPT = """\
set -e
mkdir -p -m 700 /root/.ssh
ftp -Vo /root/.ssh/authorized_keys http://{http}/authorized_keys || true
ftp -Vo - http://{http}/sys.tar.gz | tar -C /usr/src -xzf -
# No boot-time relinking of libraries/kernel: wasted CPU on every VM boot.
echo library_aslr=NO >> /etc/rc.conf.local
rm -rf /usr/share/relink/kernel
echo 'set timeout 1' >> /etc/boot.conf
echo SETUP-OK
"""


def _setup(http, echo):
    script = os.path.join(http, "setup.sh")
    with open(script, "w") as f:
        f.write(SETUP_SCRIPT.format(http=config.GUEST_HTTP_ADDR))
    with Httpd(http) as srv, Qemu("setup", disk=config.BASE_IMG,
                                  httpd_port=srv.port, echo=echo) as vm:
        con = vm.start()
        con.expect(r"login: ", timeout=300)
        con.sendline("root")
        con.expect(r"Password:", timeout=30)
        con.sendline(_rootpw())
        con.expect(r"# ", timeout=30)
        con.sendline(f"ftp -Vo - http://{config.GUEST_HTTP_ADDR}/setup.sh | sh")
        con.expect(r"\nSETUP-OK", timeout=900)
        con.sendline("shutdown -p now")
        vm.wait(120)


def make_base(echo=False):
    if os.path.exists(config.BASE_IMG):
        raise SystemExit(f"{config.BASE_IMG} exists; delete it to reinstall")
    tftp, http = _stage_tree()
    tmp = config.BASE_IMG
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", tmp, "32G"], check=True)
    try:
        _install(tftp, http, echo)
        _setup(http, echo)
    except BaseException:
        os.unlink(tmp)
        raise
    os.chmod(config.BASE_IMG, 0o444)
    print(f"base image ready: {config.BASE_IMG}")
