"""Linux reference VM: the host's own kernel + stock rtw89 in a tiny initramfs.

Used to record ground truth: every MMIO access rtw89 makes to the card
(QEMU VFIO region trace with BAR mmap disabled), and its dmesg. Nothing is
written to disk; the VM is entirely RAM-based.
"""

import gzip
import os
import shutil
import subprocess

from . import config

KVER = os.uname().release
MODDIR = f"/lib/modules/{KVER}"
FW_FILES = ["rtw89/rtw8852b_fw-2.bin.zst", "regulatory.db", "regulatory.db.p7s"]
BINS = ["/usr/sbin/iw"]

INIT = r"""#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
mount -t debugfs debugfs /sys/kernel/debug
echo 8 > /proc/sys/kernel/printk
for m in $(cat /modules.order); do
	insmod /lib/modules/$m || echo "RTWB: insmod $m failed"
done
i=0
while [ ! -e /sys/class/net/wlan0 ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
echo "RTWB: wlan0 $(cat /sys/class/net/wlan0/address 2>/dev/null || echo missing)"
echo "RTWB: acpi $(cat /sys/class/net/wlan0/device/firmware_node/path 2>/dev/null || echo none)"
[ -x /script.sh ] && . /script.sh
echo RTWB-LINUX-DONE
poweroff -f
"""

# Default script: bring-up, scan, connect to the campus network, DHCP, ping.
SCRIPT = r"""
ip link set wlan0 up
sleep 1
echo RTWB-STAGE scan
iw dev wlan0 scan > /tmp/scan
grep -E '^BSS|SSID:|freq:|signal:' /tmp/scan | head -80
# Strongest 5 GHz BSS of the campus network.
set -- $(awk '/^BSS/ {b=substr($2,1,17)} /freq:/ {f=int($2)}
    /signal:/ {s=$2} /SSID: Stanford$/ && f > 5000 {print s, f, b}' /tmp/scan |
    sort -rn | head -1)
echo "RTWB: best $*"
echo RTWB-STAGE connect
iw dev wlan0 connect -w Stanford $2 $3
iw dev wlan0 link
echo RTWB-STAGE dhcp
udhcpc -i wlan0 -n -q -t 10 -s /usr/share/udhcpc/default.script
echo RTWB-STAGE ping
ping -c 5 -W 2 1.1.1.1
iw dev wlan0 link
iw dev wlan0 station dump
"""

# Interface lifecycle only: up/down cycles, nothing transmitted.
UPDOWN_SCRIPT = r"""
for i in 1 2 3; do
	echo RTWB-STAGE up $i
	ip link set wlan0 up
	sleep 3
	echo RTWB-STAGE down $i
	ip link set wlan0 down
	sleep 1
done
"""

# Monitor mode on fixed channels: nothing is transmitted. Each stage is
# also marked in the MMIO trace by a 1-byte config space read at offset 3,
# which nothing else does (see trace.markers).
MONITOR_SCRIPT = r"""
mark() {
	echo "RTWB-STAGE $1"
	dd if=/sys/bus/pci/devices/0000:01:00.0/config of=/dev/null bs=1 skip=3 \
	    count=1 2>/dev/null
}
rx() { echo "RTWB: rx_packets $(cat /sys/class/net/wlan0/statistics/rx_packets)"; }
iw dev wlan0 set type monitor
mark up
ip link set wlan0 up
sleep 2
for c in 36 6 36 1; do
	mark "chan $c"
	iw dev wlan0 set channel $c
	rx
	sleep 5
	rx
done
mark down
ip link set wlan0 down
sleep 1
"""

MODULES = ["af_packet", "rtw89_8852be"]


def _modules():
    paths = []
    for mod in MODULES:
        out = subprocess.run(["modprobe", "--show-depends", mod],
                             capture_output=True, text=True, check=True).stdout
        for line in out.splitlines():
            if line.startswith("insmod") and line.split()[1] not in paths:
                paths.append(line.split()[1])
    return paths


def _copy_lib_closure(binary, root):
    out = subprocess.run(["ldd", binary], capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = line.split()
        path = parts[2] if "=>" in parts and len(parts) > 2 else parts[0]
        if path.startswith("/"):
            dst = os.path.join(root, path.lstrip("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy(path, dst)


def build_initramfs(script=SCRIPT):
    root = os.path.join(config.VM, "linuxref", "root")
    shutil.rmtree(root, ignore_errors=True)
    for d in ["bin", "proc", "sys", "dev", "lib/modules", "lib/firmware/rtw89",
              "usr/share/udhcpc", "tmp", "etc"]:
        os.makedirs(os.path.join(root, d), exist_ok=True)
    shutil.copy("/bin/busybox", os.path.join(root, "bin/busybox"))
    _copy_lib_closure("/bin/busybox", root)
    for b in BINS:
        shutil.copy(b, os.path.join(root, "bin", os.path.basename(b)))
        _copy_lib_closure(b, root)
    shutil.copy("/usr/share/udhcpc/default.script",
                os.path.join(root, "usr/share/udhcpc/default.script"))
    order = []
    for m in _modules():
        name = os.path.basename(m)
        if name.endswith(".gz"):
            name = name[:-3]
            with gzip.open(m) as src, open(os.path.join(root, "lib/modules", name), "wb") as dst:
                shutil.copyfileobj(src, dst)
        else:
            shutil.copy(m, os.path.join(root, "lib/modules", name))
        order.append(name)
    with open(os.path.join(root, "modules.order"), "w") as f:
        f.write("\n".join(order) + "\n")
    for fw in FW_FILES:
        shutil.copy(os.path.join("/lib/firmware", fw), os.path.join(root, "lib/firmware", fw))
    with open(os.path.join(root, "init"), "w") as f:
        f.write(INIT)
    os.chmod(os.path.join(root, "init"), 0o755)
    with open(os.path.join(root, "script.sh"), "w") as f:
        f.write(script)
    os.chmod(os.path.join(root, "script.sh"), 0o755)

    img = os.path.join(config.VM, "linuxref", "initramfs.cpio.gz")
    files = subprocess.run(["find", "."], cwd=root, capture_output=True,
                           text=True, check=True).stdout
    cpio = subprocess.run(["cpio", "-o", "-H", "newc"], cwd=root, input=files.encode(),
                          capture_output=True, check=True).stdout
    with gzip.open(img, "wb", compresslevel=1) as f:
        f.write(cpio)
    return img
