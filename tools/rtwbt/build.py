"""Build VM: a long-running OpenBSD VM (no card) that compiles test kernels."""

import os
import subprocess
import time

from . import config, ssh
from .vm import Qemu, daemon_kill, daemon_pid

NAME = "build"
KERNEL_OUT = os.path.join(config.VM, "tftp-test", "bsd")


def _ensure_overlay(img):
    if not os.path.exists(img):
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2",
                        "-b", config.BASE_IMG, img], check=True)


def up():
    """Start the build VM if needed and wait until ssh works."""
    if not daemon_pid(NAME):
        _ensure_overlay(config.BUILD_IMG)
        Qemu(NAME, disk=config.BUILD_IMG, mem=6144, smp=os.cpu_count() - 2,
             ssh_port=config.BUILD_SSH_PORT, daemon=True).start()
    ssh.wait_up(config.BUILD_SSH_PORT)


def down():
    if daemon_pid(NAME):
        try:
            ssh.run(config.BUILD_SSH_PORT, "shutdown -p now", check=False, timeout=10)
            for _ in range(60):
                if not daemon_pid(NAME):
                    return
                time.sleep(0.5)
        finally:
            daemon_kill(NAME)


# Kernel warning flags (sys/arch/amd64/conf/Makefile.amd64, CWARNFLAGS).
CWARNFLAGS = ["-Werror", "-Wall", "-Wpointer-arith", "-Wmissing-prototypes",
              "-Wno-uninitialized", "-Wno-pointer-sign",
              "-Wno-address-of-packed-member", "-Wno-constant-conversion",
              "-Wframe-larger-than=2047", "-Wno-unused-but-set-variable",
              "-Wno-gnu-folding-constant"]


def check():
    """Compile the driver sources on the host against the OpenBSD headers in
    vm/ref/obsd (syntax and warnings only, seconds instead of a VM build)."""
    obsd = os.path.join(config.VM, "ref", "obsd", "sys")
    inc = os.path.join(config.VM, "hostinc")
    machine = os.path.join(inc, "machine")
    if not os.path.islink(machine):
        os.makedirs(inc, exist_ok=True)
        os.symlink(os.path.join(obsd, "arch", "amd64", "include"), machine)
    # config(8) generates the device counts; GENERIC has all of these.
    for name, count in (("bpfilter", "NBPFILTER"), ("acpi", "NACPI"),
                        ("acpipwrres", "NACPIPWRRES")):
        with open(os.path.join(inc, f"{name}.h"), "w") as f:
            f.write(f"#define {count} 1\n")
    drv = os.path.join(config.ROOT, "sys", "dev", "pci")
    srcs = sorted(os.path.join(drv, f) for f in os.listdir(drv)
                  if f.endswith(".c") and "rtwb" in f)
    ok = True
    for src in srcs:
        r = subprocess.run(["clang", "-fsyntax-only", "-std=gnu99", "-nostdinc",
                            "-ffreestanding", "-D_KERNEL", "-DRTWB_DEBUG",
                            "-I", inc, "-I", os.path.join(config.ROOT, "sys"),
                            "-I", obsd] + CWARNFLAGS + [src])
        ok = ok and r.returncode == 0
    print("check: OK" if ok else "check: FAILED")
    return ok


def kernel():
    """Sync sources, build the RTWB kernel, copy it to vm/tftp-test/bsd."""
    up()
    port = config.BUILD_SSH_PORT
    t0 = time.monotonic()
    ssh.push_tree(port, os.path.join(config.ROOT, "sys"), "/usr/src/sys")
    ssh.push_tree(port, os.path.join(config.ROOT, "tools", "guest"), "/root/guest")
    r = ssh.run(port, "sh /root/guest/build-kernel.sh", check=False)
    if r.returncode != 0:
        raise SystemExit("kernel build failed")
    os.makedirs(os.path.dirname(KERNEL_OUT), exist_ok=True)
    ssh.fetch(port, "/usr/obj/rtwb/bsd.boot", KERNEL_OUT + ".new")
    os.replace(KERNEL_OUT + ".new", KERNEL_OUT)
    print(f"kernel built in {time.monotonic() - t0:.0f}s -> {KERNEL_OUT}")
