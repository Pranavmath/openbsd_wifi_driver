"""Linux reference VM: the host's own kernel + stock rtw89 in a tiny initramfs.

Used to record ground truth: every MMIO access rtw89 makes to the card
(QEMU VFIO region trace with BAR mmap disabled), and its dmesg. Nothing is
written to disk; the VM is entirely RAM-based.
"""

import gzip
import os
import shutil
import subprocess

from . import btf, config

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
sleep 3		# let the console drain
poweroff -f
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

# Monitor mode on 40 and 80 MHz channels, nothing transmitted: the
# bandwidth paths of set_channel. `./t boot --monitor --wide` runs the same
# sequence: 36 HT40+, 44 at 80 MHz (center 42), 6 HT40+, then 1 at 20 MHz.
WIDE_SCRIPT = r"""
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
for c in "channel 36 HT40+" "freq 5220 80 5210" "channel 6 HT40+" "channel 1"; do
	mark "$c"
	iw dev wlan0 set $c
	rx
	sleep 5
	rx
done
mark down
ip link set wlan0 down
sleep 1
"""

# Kernel probes recording the contents of every H2C rtw89 sends (firmware
# download excluded) and every C2H it receives, in order, in the ftrace
# buffer; stage markers go there too. The buffer is printed to the console
# at the end (see h2clog.py). Frames handed to the PCI layer are recorded
# too: their TX descriptor info (struct rtw89_tx_desc_info) and the first
# 32 bytes of the frame. rtw89_h2c_tx(rtwdev, skb, fwdl) and
# rtw89_fw_c2h_irqsafe(rtwdev, skb) take the skb in %si; the sk_buff field
# offsets (@LEN@, @DATA@) are looked up in the kernel's BTF, since probes on
# these static module functions can't name fields themselves; so are those
# of rtw89_pci_ops_tx_write(rtwdev, tx_req)'s request (@SKB@, @DESC@).
FTRACE_SETUP = r"""
T=/sys/kernel/tracing
mount -t tracefs nodev $T
echo 32768 > $T/buffer_size_kb
chunks() {
	i=0
	while [ $i -lt $1 ]; do
		printf ' d%d=+%d(+@DATA@(%%si)):x32[64]' $i $((i * 256))
		i=$((i + 1))
	done
}
echo "p:rtwb/h2c rtw89_core:rtw89_h2c_tx len=+@LEN@(%si):u32 fwdl=%dx:u8$(chunks 6)" \
    >> $T/kprobe_events || cat $T/error_log
echo "p:rtwb/c2h rtw89_core:rtw89_fw_c2h_irqsafe len=+@LEN@(%si):u32$(chunks 4)" \
    >> $T/kprobe_events || cat $T/error_log
echo "p:rtwb/tx rtw89_pci:rtw89_pci_ops_tx_write desc=+@DESC@(%si):x8[@DESCLEN@] hdr=+0(+@DATA@(+@SKB@(%si))):x8[32]" \
    >> $T/kprobe_events || cat $T/error_log
echo 'fwdl==0' > $T/events/rtwb/h2c/filter
echo 1 > $T/events/rtwb/enable
mark() {
	echo "RTWB-STAGE $1"
	echo "RTWB-STAGE $1" > $T/trace_marker
	dd if=/sys/bus/pci/devices/0000:01:00.0/config of=/dev/null bs=1 skip=3 \
	    count=1 2>/dev/null
}
"""

FTRACE_DUMP = r"""
echo 0 > $T/events/rtwb/enable
echo RTWB-FTRACE-BEGIN
cat $T/trace
echo RTWB-FTRACE-END
"""

# Scans: up, two scans, down, up, one scan, down. Same sequence as
# `./t boot --scan`. The firmware transmits probe requests.
SCAN_SCRIPT = FTRACE_SETUP + r"""
scan() {
	mark "scan $1"
	iw dev wlan0 scan > /tmp/scan
	echo "RTWB: scan $1: $(grep -c '^BSS' /tmp/scan) BSS"
	awk '/^BSS/ {b=substr($2,1,17)} /freq:/ {f=int($2)} /signal:/ {s=$2}
	    /SSID:/ {print "RTWB:   " b, f, s, $2}' /tmp/scan
}
mark "up 1"
ip link set wlan0 up
sleep 2
scan 1
sleep 2
scan 2
sleep 2
mark "down 1"
ip link set wlan0 down
sleep 1
mark "up 2"
ip link set wlan0 up
sleep 2
scan 3
sleep 2
mark "down 2"
ip link set wlan0 down
sleep 1
""" + FTRACE_DUMP

# Joining a test network (config.Network), as shell functions:
#   pick    scan; the network's strongest BSS (5 GHz only if only_5ghz,
#           as `./t boot' picks it) in $FREQ/$BSS
#   join    associate with it: iw for an open network; wpa_supplicant
#           with /etc/wpa.conf (wpa_conf; the BSSID is filled in here)
#   rejoin  after a resume: cfg80211 disconnects on a suspend without
#           WoWLAN; for an open network join again, else wait until
#           wpa_supplicant has reconnected by itself
#   dhcp, leave
NET_FUNCS = r"""
SSID=@SSID@
MINF=@MINF@
WPA=@WPA@
pick() {
	iw dev wlan0 scan > /tmp/scan
	awk '/^BSS/ {b=substr($2,1,17)} /freq:/ {f=int($2)} /signal:/ {s=$2}
	    /^\tSSID: / {sub(/^\tSSID: /, ""); print "RTWB:   " b, f, s, $0}' \
	    /tmp/scan | head -60
	set -- $(awk -v ssid="$SSID" -v minf=$MINF '
	    /^BSS/ {b=substr($2,1,17)} /freq:/ {f=int($2)} /signal:/ {s=$2}
	    /^\tSSID: / {x=$0; sub(/^\tSSID: /, "", x); if (x == ssid && f > minf) print s, f, b}' \
	    /tmp/scan | sort -rn | head -1)
	echo "RTWB: best $*"
	FREQ=$2 BSS=$3
	[ -n "$BSS" ]
}
wpa_connected() {
	i=0
	until [ $(grep -c CTRL-EVENT-CONNECTED /tmp/wpa.log) -ge $1 ] || [ $i -ge 40 ]; do
		sleep 1; i=$((i+1))
	done
	grep -E 'CTRL-EVENT|WPA:' /tmp/wpa.log | sed 's/^/RTWB: wpa: /'
	[ $i -lt 40 ]
}
join() {
	if [ $WPA = 0 ]; then
		iw dev wlan0 connect -w "$SSID" $FREQ $BSS
	else
		sed "s/^#BSSID\$/	bssid=$BSS/" /etc/wpa.conf > /tmp/wpa.conf
		wpa_supplicant -D nl80211 -i wlan0 -c /tmp/wpa.conf > /tmp/wpa.log 2>&1 &
		wpa_connected 1
	fi
}
rejoin() {
	if [ $WPA = 0 ]; then
		pick && join
	else
		wpa_connected 2
	fi
}
dhcp() {
	udhcpc -i wlan0 -n -q -t 10 -s /usr/share/udhcpc/default.script
}
leave() {
	if [ $WPA = 0 ]; then
		iw dev wlan0 disconnect
		sleep 1
	else
		killall wpa_supplicant
		sleep 2
	fi
}
"""


def _shq(s):
    return "'" + s.replace("'", "'\\''") + "'"


def net_funcs(net):
    return (NET_FUNCS.replace("@SSID@", _shq(net.ssid))
            .replace("@MINF@", "5000" if net.only_5ghz else "0")
            .replace("@WPA@", "1" if net.wpa else "0"))


# Connect: bring-up, scan, connect, DHCP, ping, disconnect, down; with
# firmware messages and TX descriptors. The stages match
# `./t boot --connect'.
CONNECT_BODY = r"""
mark up
ip link set wlan0 up
sleep 1
mark scan
pick
mark connect
join
iw dev wlan0 link
mark dhcp
dhcp
mark ping
ping -c @PINGS@ -W 2 1.1.1.1
iw dev wlan0 link
iw dev wlan0 station dump
mark disconnect
leave
mark down
ip link set wlan0 down
sleep 1
"""


def connect_script(net):
    return (FTRACE_SETUP + net_funcs(net) +
            CONNECT_BODY.replace("@PINGS@", str(net.pings)) + FTRACE_DUMP)


# Suspend/resume (ACPI S3) with a connection, as `./t boot --suspend':
# connect, ping, suspend to RAM ("deep", which the VM offers with Qemu's
# s3; the host wakes it over QMP), reconnect, ping, disconnect, down.
# Stages are marked in the MMIO trace.
SUSPEND_BODY = r"""
mark() {
	echo "RTWB-STAGE $1"
	dd if=/sys/bus/pci/devices/0000:01:00.0/config of=/dev/null bs=1 skip=3 \
	    count=1 2>/dev/null
}
mark up
ip link set wlan0 up
sleep 1
mark connect
pick && join && dhcp
mark ping
ping -c @PINGS@ -W 2 1.1.1.1
echo "RTWB: mem_sleep $(cat /sys/power/mem_sleep)"
echo deep > /sys/power/mem_sleep
mark suspend
echo mem > /sys/power/state
mark resumed
iw dev wlan0 link
mark reconnect
rejoin && dhcp
mark "ping after"
ping -c @PINGS@ -W 2 1.1.1.1
mark disconnect
leave
mark down
ip link set wlan0 down
sleep 1
"""


def suspend_script(net):
    return net_funcs(net) + SUSPEND_BODY.replace("@PINGS@", str(min(net.pings, 10)))


def wpa_conf(ssid, psk, pmf=False, sae=False):
    """wpa_supplicant.conf with CCMP only: WPA2-PSK with management frame
    protection off, or with `pmf' used if the AP can (as net80211 does
    with IEEE80211_C_MFP), which brings in the SHA256 PSK AKM; or with
    `sae', WPA3-SAE with hash-to-element only (sae_pwe 1, as OpenBSD's
    `wpaprotos wpa3') and PMF required. The `#BSSID' line is replaced by
    the chosen BSS (NET_FUNCS's join)."""
    def q(s):
        if '"' in s or "\n" in s:
            raise SystemExit("unsupported character in SSID or passphrase")
        return '"' + s + '"'
    if sae:
        akm, mfp = "SAE", 2
    elif pmf:
        akm, mfp = "WPA-PSK WPA-PSK-SHA256", 1
    else:
        akm, mfp = "WPA-PSK", 0
    return (("sae_pwe=1\n" if sae else "") +
            f"network={{\n\tssid={q(ssid)}\n\tpsk={q(psk)}\n"
            f"\tkey_mgmt={akm}\n"
            "\tproto=RSN\n\tpairwise=CCMP\n\tgroup=CCMP\n"
            f"\tieee80211w={mfp}\n\tscan_ssid=0\n#BSSID\n}}\n")


# Throughput benchmark (see bench.py): join as the connect script does,
# start the listeners, report the address, wait for the host to say
# "done" on the console, report the link. No ftrace, and the VM runs
# untraced.
BENCH_JOIN = r"""
ip link set wlan0 up
sleep 1
pick && join && dhcp
ip=$(ip -4 addr show wlan0 | awk '/inet /{sub("/.*", "", $2); print $2}')
"""

BENCH_DONE = r"""
if [ -n "$ip" ]; then
	sleep 1
	echo "RTWB-BENCH ip $ip"
	read -t 600 line
else
	echo "RTWB-BENCH failed"
fi
iw dev wlan0 station dump
leave
ip link set wlan0 down
"""


def bench_script(net, listeners):
    return (net_funcs(net) + BENCH_JOIN + "[ -n \"$ip\" ] && {\n" +
            listeners + "}\n" + BENCH_DONE)


MODULES = ["af_packet", "rtw89_8852be"]


# mac80211 sets up its software crypto for every key, also those the
# hardware handles, and fails the key without these.
CRYPTO_MODULES = ["ccm", "ctr", "gcm", "cmac"]


def _modules(extra=()):
    paths = []
    for mod in MODULES + list(extra):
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


def _btf_offsets():
    """Byte offsets the probes need: @LEN@/@DATA@ of struct sk_buff,
    @SKB@/@DESC@ of struct rtw89_core_tx_request."""
    skb, _ = btf.struct_layout("sk_buff")
    req, _ = btf.struct_layout("rtw89_core_tx_request", "rtw89_core")
    desc, desc_size = btf.struct_layout("rtw89_tx_desc_info", "rtw89_core")
    return {"@LEN@": skb["len"][0] // 8, "@DATA@": skb["data"][0] // 8,
            "@SKB@": req["skb"][0] // 8, "@DESC@": req["desc_info"][0] // 8,
            "@DESCLEN@": desc_size}


def build_initramfs(script="", bins=(), files=None, modules=()):
    """The reference VM's initramfs: busybox, iw and `bins', the rtw89
    modules and firmware, the init and `script'. `files' maps paths in
    the image to contents; with any, the image is readable only by the
    user and the staging tree is removed afterwards."""
    root = os.path.join(config.VM, "linuxref", "root")
    shutil.rmtree(root, ignore_errors=True)
    for d in ["bin", "proc", "sys", "dev", "lib/modules", "lib/firmware/rtw89",
              "usr/share/udhcpc", "tmp", "etc"]:
        os.makedirs(os.path.join(root, d), exist_ok=True)
    shutil.copy("/bin/busybox", os.path.join(root, "bin/busybox"))
    _copy_lib_closure("/bin/busybox", root)
    for b in list(BINS) + list(bins):
        shutil.copy(b, os.path.join(root, "bin", os.path.basename(b)))
        _copy_lib_closure(b, root)
    shutil.copy("/usr/share/udhcpc/default.script",
                os.path.join(root, "usr/share/udhcpc/default.script"))
    order = []
    for m in _modules(modules):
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
    for path, data in (files or {}).items():
        dst = os.path.join(root, path.lstrip("/"))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        fd = os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(data)
    with open(os.path.join(root, "init"), "w") as f:
        f.write(INIT)
    os.chmod(os.path.join(root, "init"), 0o755)
    for k, v in _btf_offsets().items():
        script = script.replace(k, str(v))
    with open(os.path.join(root, "script.sh"), "w") as f:
        f.write(script)
    os.chmod(os.path.join(root, "script.sh"), 0o755)

    img = os.path.join(config.VM, "linuxref", "initramfs.cpio.gz")
    files = subprocess.run(["find", "."], cwd=root, capture_output=True,
                           text=True, check=True).stdout
    cpio = subprocess.run(["cpio", "-o", "-H", "newc"], cwd=root, input=files.encode(),
                          capture_output=True, check=True).stdout
    fd = os.open(img, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "wb") as raw, \
            gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=1) as f:
        f.write(cpio)
    if files:
        shutil.rmtree(root, ignore_errors=True)
    return img


# Hotspot throughput (bench.hotspot_script): wpa_supplicant joins any BSS
# of the hotspot; run the guest-initiated transfers, report the link. No
# ftrace, untraced.
HOTSPOT_BENCH = r"""
ip link set wlan0 up
sleep 1
wpa_supplicant -D nl80211 -i wlan0 -c /etc/wpa.conf > /tmp/wpa.log 2>&1 &
i=0
until grep -q CTRL-EVENT-CONNECTED /tmp/wpa.log || [ $i -ge 40 ]; do
	sleep 1; i=$((i+1))
done
iw dev wlan0 link
udhcpc -i wlan0 -n -q -t 10 -s /usr/share/udhcpc/default.script
if ip -4 addr show wlan0 | grep -q 'inet '; then
	echo RTWB-HOTSPOT-BEGIN
@XFER@
	echo RTWB-HOTSPOT-END
else
	echo "RTWB-BENCH failed"
fi
iw dev wlan0 station dump
killall wpa_supplicant
sleep 2
ip link set wlan0 down
"""


def hotspot_bench_script(xfer):
    return HOTSPOT_BENCH.replace("@XFER@", xfer)
