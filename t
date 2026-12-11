#!/usr/bin/env python3
"""rtwb test platform. Run `./t -h` for commands."""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools"))

from rtwbt import bench, build, card, config, fetch, install, linuxref, testvm  # noqa: E402
from rtwbt.vm import Qemu  # noqa: E402


def cmd_boot(args):
    """Boot the test VM, run `pcidump`/dmesg checks, then shut it down."""
    ok = True
    with testvm.TestVM(stock=args.stock, with_card=not args.no_card,
                       echo=args.verbose, trace=args.trace,
                       s3=bool(args.suspend)) as t:
        if t.panicked:
            print(f"KERNEL PANIC; see {t.vm.path('serial.log')}")
            return 1
        print(f"booted in {t.boot_secs:.0f}s")
        t.sh("dmesg | sed -n '/^OpenBSD/h; /^OpenBSD/,$p' | grep -iE 'rtwb|realtek|8852' || true")
        t.sh("pcidump -v | grep -B1 -A3 -i realtek || true")
        if args.updown:
            # Same timing as linuxref.UPDOWN_SCRIPT, so traces line up.
            t.sh("dmesg > /tmp/dmesg.boot")
            for i in range(args.updown):
                print(f"== up/down cycle {i + 1}")
                t.sh("ifconfig rtwb0 up && sleep 3 && ifconfig rtwb0 && "
                     "ifconfig rtwb0 down && sleep 1", timeout=60)
            t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p'")
        if args.monitor:
            monitor_test(t, args.wide)
        if args.scan:
            scan_test(t, args.scan)
        if args.suspend:
            ok = suspend_test(t, args.suspend,
                              hotspot("wpa2") if args.wpa else STANFORD)
        if args.connect:
            ok = connect_test(t, args.connect,
                              hotspot("wpa3") if args.wpa3 else
                              hotspot("wpa2") if args.wpa else STANFORD)
        if args.shell:
            os.system(f"ssh -i {config.SSH_KEY} -p {config.TEST_SSH_PORT} "
                      "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                      "-o LogLevel=ERROR root@127.0.0.1")
    return 0 if ok else 1


# Same channel order as linuxref.MONITOR_SCRIPT, so traces line up.
MONITOR_CHANNELS = [36, 6, 36, 1]
# linuxref.WIDE_SCRIPT's: the interface flags select the width of the next
# channel in RTWB_DEBUG kernels (rtwb_monitor_width): link0 40 MHz, link1
# 80 MHz.
WIDE_STEPS = [("link0", 36), ("-link0 link1", 44), ("-link1 link0", 6),
              ("-link0", 1)]
# Frames to capture per channel, and how long to wait for them.
MONITOR_FRAMES, MONITOR_SECS = 50, 20


def _capture(t, chan):
    """Capture radiotap frames on rtwb0 for a bounded time; print a summary."""
    r = t.sh(f"timeout {MONITOR_SECS} tcpdump -n -e -v -i rtwb0 "
             f"-y IEEE802_11_RADIO -c {MONITOR_FRAMES} 2>&1", check=False,
             capture=True, timeout=MONITOR_SECS + 30)
    out = r.stdout.decode(errors="replace")
    # Every frame's line carries the radiotap channel; only frames with
    # PHY status (not ACK/CTS) carry a signal.
    frames = [l for l in out.splitlines() if "radiotap" in l]
    signal = [l for l in frames if "dBm" in l]
    ssids = sorted({l.split("ssid (", 1)[1].split(")", 1)[0]
                    for l in out.splitlines() if "ssid (" in l})
    print(f"   chan {chan}: {len(frames)} frames ({len(signal)} with signal), "
          f"SSIDs {ssids}")
    for l in signal[:3]:
        print(f"     {l[:160]}")
    return out


def monitor_test(t, wide=False):
    """Monitor mode, receive only: tune, capture beacons, retune, capture."""
    t.sh("dmesg > /tmp/dmesg.boot")
    log = []
    # ifconfig applies media options last, so monitor mode is set first:
    # a station would start scanning on `up'.
    print("== monitor: up on channel 1")
    t.sh("ifconfig rtwb0 mediaopt monitor && ifconfig rtwb0 chan 1 up && "
         "sleep 2", timeout=60)
    log.append(_capture(t, 1))
    steps = WIDE_STEPS if wide else [("", c) for c in MONITOR_CHANNELS]
    for flags, c in steps:
        print(f"== monitor: channel {c} {flags}")
        if flags:
            t.sh(f"ifconfig rtwb0 {flags}", timeout=60)
        t.sh(f"ifconfig rtwb0 chan {c} && ifconfig rtwb0 | grep -E 'media|chan'",
             timeout=60)
        log.append(_capture(t, c))
    t.sh("ifconfig rtwb0 down && sleep 1", timeout=60)
    if not wide:
        print("== monitor: up directly on channel 36")
        t.sh("ifconfig rtwb0 mediaopt monitor && ifconfig rtwb0 chan 36 up && "
             "sleep 2", timeout=60)
        log.append(_capture(t, 36))
        t.sh("ifconfig rtwb0 down", timeout=60)
    t.sh("ifconfig rtwb0 -mediaopt monitor", timeout=60)
    with open(os.path.join(config.RUN, "test", "monitor.log"), "w") as f:
        f.write("\n".join(log))
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p'")


def _scan_summary(out):
    """Per SSID: the channels and signal levels `ifconfig scan' lists."""
    nets = {}
    for l in out.splitlines():
        m = re.search(r"nwid (\S+|\"[^\"]*\") chan (\d+) bssid \S+ (-?\d+)(?:dBm|%)", l)
        if m:
            nets.setdefault(m[1], []).append((int(m[2]), int(m[3])))
    print(f"   {sum(map(len, nets.values()))} BSSs, {len(nets)} SSIDs")
    for ssid, l in sorted(nets.items()):
        chans = sorted({c for c, _ in l})
        print(f"     {ssid}: {len(l)} BSSs, channels {chans}, "
              f"signal {min(r for _, r in l)}..{max(r for _, r in l)}%")


def scan_test(t, cycles):
    """Station mode: each `up' starts net80211's scans (probe requests on
    active channels); list the results, `down', repeat. Then scan for a
    network that does not exist, which makes net80211 scan continuously."""
    t.sh("dmesg > /tmp/dmesg.boot")
    for i in range(1, cycles + 1):
        print(f"== scan: up {i}")
        r = t.sh(f"echo RTWB-STAGE up {i} > /dev/console; "
                 "ifconfig rtwb0 debug up && sleep 8 && ifconfig rtwb0 scan",
                 capture=True, timeout=90)
        _scan_summary(r.stdout.decode(errors="replace"))
        t.sh(f"echo RTWB-STAGE down {i} > /dev/console; "
             "ifconfig rtwb0 down && sleep 1", timeout=60)
    print("== scan: continuous (nwid of no network), 20s")
    r = t.sh("echo RTWB-STAGE continuous > /dev/console; "
             "ifconfig rtwb0 nwid rtwb-no-such-network up && sleep 20 && "
             "ifconfig rtwb0 scan", capture=True, timeout=90)
    _scan_summary(r.stdout.decode(errors="replace"))
    t.sh("ifconfig rtwb0 down -nwid -debug", timeout=60)
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p' | "
         "grep -vE '^rtwb0: (h2c|c2h) ' | grep -vE 'hw scan: band' | tail -60")


class Network:
    """A network the connect test joins: its SSID, the WPA version used
    with it (None: open; "wpa2": WPA2-PSK; "wpa3": WPA3-SAE, hash-to-
    element only in OpenBSD; the passphrase comes from config.hotspot_psk),
    whether only its 5 GHz BSSs count, and how many pings go over it."""

    def __init__(self, ssid, wpa, only_5ghz, pings):
        self.ssid, self.wpa, self.only_5ghz, self.pings = \
            ssid, wpa, only_5ghz, pings


# The campus network (open), and the phone hotspot (WPA2/WPA3 transition
# mode) for WPA2 or WPA3: tiny traffic only there, it goes over the
# user's data plan.
STANFORD = Network("Stanford", wpa=None, only_5ghz=True, pings=20)


def hotspot(wpa):
    return Network(config.HOTSPOT_SSID, wpa=wpa, only_5ghz=False, pings=5)


def _wait(t, cond, secs):
    """Poll a guest shell condition once a second; True once it holds."""
    r = t.sh(f"i=0; until {cond}; do i=$((i+1)); [ $i -ge {secs} ] && "
             "exit 1; sleep 1; done", check=False, timeout=secs + 30)
    return r.returncode == 0


def _sh_quote(s):
    return "'" + s.replace("'", "'\\''") + "'"


# One BSS in `ifconfig scan' output; ifconfig quotes SSIDs with spaces.
_SCAN_BSS = re.compile(r'nwid ("(?:[^"\\]|\\.)*"|\S+) chan (\d+) bssid (\S+) '
                       r'(-?\d+)(dBm|%)')


def _pick_bss(t, net):
    """Scan from routing domain 1 and return the network's strongest BSS
    (5 GHz only for the campus network, as linuxref.SCRIPT picks it) as
    (bssid, chan, signal, unit), or None. rtwb0 stays in domain 1, which
    has no other interface, so all its traffic goes over the air (the
    test VM's own NIC is in domain 0)."""
    r = t.sh("echo RTWB-STAGE scan > /dev/console; "
             "ifconfig rtwb0 rdomain 1 nwid rtwb-no-such-network up && "
             "sleep 8 && ifconfig rtwb0 scan; ifconfig rtwb0 down -nwid",
             capture=True, timeout=90)
    best = None
    for l in r.stdout.decode(errors="replace").splitlines():
        m = _SCAN_BSS.search(l)
        if not m:
            continue
        ssid = m[1][1:-1] if m[1].startswith('"') else m[1]
        if ssid == net.ssid and (int(m[2]) > 14 or not net.only_5ghz) and \
                (best is None or int(m[4]) > best[2]):
            best = (m[3], int(m[2]), int(m[4]), m[5])
    band = "5 GHz " if net.only_5ghz else ""
    if best is None:
        print(r.stdout.decode(errors="replace"))
        print(f"no {band}BSS of {net.ssid} found")
        return None
    print(f"== {net.ssid}: strongest {band}BSS {best[0]}, "
          f"chan {best[1]}, signal {best[2]}{best[3]}")
    return best


def _put_psk(t):
    """Copy the WPA passphrase to /tmp/psk in the guest, over ssh's stdin
    (never on a command line or in a log)."""
    t.sh("umask 077 && cat > /tmp/psk", input=config.hotspot_psk().encode())


def _join(t, net, bss, tag, debug=True):
    """Associate with BSS and get a DHCP lease; True on success."""
    wpa = {None: "",
           "wpa2": 'wpakey "$(cat /tmp/psk)" wpaprotos wpa2 wpaakms psk ',
           "wpa3": 'wpakey "$(cat /tmp/psk)" wpaprotos wpa3 '}[net.wpa]
    t.sh(f"echo RTWB-STAGE connect {tag} > /dev/console; "
         f"ifconfig rtwb0 nwid {_sh_quote(net.ssid)} {wpa}bssid {bss[0]} "
         f"{'debug ' if debug else ''}up", timeout=60)
    if not _wait(t, "ifconfig rtwb0 | grep -q 'status: active'", 40):
        print("   FAIL: not associated after 40s")
        return False
    t.sh(f"echo RTWB-STAGE dhcp {tag} > /dev/console; "
         "ifconfig rtwb0 inet autoconf", timeout=30)
    if not _wait(t, "ifconfig rtwb0 | grep -q 'inet '", 40):
        print("   FAIL: no DHCP lease after 40s")
        return False
    t.sh("ifconfig rtwb0 | grep -E 'inet |media|status|ieee80211'", timeout=30)
    return True


def connect_test(t, cycles, net=STANFORD):
    """Station mode: connect to the network, get an address by DHCP and
    ping through it, then disconnect (`down'); N times."""
    t.sh("dmesg > /tmp/dmesg.boot")
    if net.wpa:
        _put_psk(t)
    best = _pick_bss(t, net)
    if best is None:
        print("connect: FAILED")
        return False
    ok = True
    for i in range(1, cycles + 1):
        print(f"== connect {i}")
        if not _join(t, net, best, i):
            ok = False
        else:
            t.sh("route -T 1 -n get 1.1.1.1 | grep -E 'gateway|interface'; "
                 "netstat -I rtwb0 -n | sed -n 2p > /tmp/pkts.0", timeout=30)
            r = t.sh(f"echo RTWB-STAGE ping {i} > /dev/console; "
                     f"ping -V 1 -c {net.pings} -w 2 1.1.1.1", check=False,
                     capture=True, timeout=90)
            out = r.stdout.decode(errors="replace")
            print("   " + "\n   ".join(l for l in out.splitlines()
                                        if "packets" in l or "round-trip" in l))
            if r.returncode != 0:
                print("   FAIL: ping")
                ok = False
            t.sh("echo '   rtwb0 counters (Ipkts Ierrs Opkts Oerrs), "
                 "before/after:'; for f in /tmp/pkts.0; do "
                 "awk '{print \"    \", $5, $6, $7, $8}' $f; done; "
                 "netstat -I rtwb0 -n | sed -n 2p | "
                 "awk '{print \"    \", $5, $6, $7, $8}'; "
                 "ifconfig rtwb0 | sed -n 's/^[[:space:]]*media: /    media: /p'",
                 timeout=30)
        t.sh(f"echo RTWB-STAGE down {i} > /dev/console; "
             "ifconfig rtwb0 down -inet && ifconfig rtwb0 -debug && "
             "sleep 1", timeout=60)
    t.sh("ifconfig rtwb0 -nwid -bssid -wpakey rdomain 0; rm -f /tmp/psk")
    t.sh("netstat -W rtwb0 | grep -iE 'ccmp|crypt|wep|replay|unencrypted' "
         "|| true", timeout=30)
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p' | "
         "grep -vE '^rtwb0: (h2c|c2h) ' | grep -vE 'hw scan: band' | tail -80")
    print("connect: " + ("OK" if ok else "FAILED"))
    return ok


def _suspend_resume(t, tag):
    """Suspend the guest to ACPI S3 (zzz, through apmd), wake it with QMP
    and wait for ssh; True on success. The kernel prints "wakeup event"
    on every resume. After a first S3, QEMU tends to wake the guest at
    once: the kernel then reports "acpi_sleep_pm failed" and resumes
    without the platform having slept, so the drivers' suspend and resume
    ran but no device was reset (unlike a real S3 here, and on a laptop,
    which cuts the card's power)."""
    log = t.vm.path("serial.log")
    text = open(log, errors="replace").read()
    wakes, aborts = text.count("wakeup event"), text.count("acpi_sleep_pm failed")
    t.sh(f"echo RTWB-STAGE suspend {tag} > /dev/console; "
         "pgrep -x apmd >/dev/null || apmd; sleep 1; "
         "(sleep 1; zzz) >/dev/null 2>&1 &", timeout=30)
    deadline = time.monotonic() + 60
    while True:
        if t.vm.qmp("query-status")["return"]["status"] == "suspended":
            print("   suspended; waking after 5 s")
            time.sleep(5)
            t.vm.qmp("system_wakeup")
            break
        text = open(log, errors="replace").read()
        if text.count("wakeup event") > wakes:
            if text.count("acpi_sleep_pm failed") > aborts:
                print("   suspend aborted by the VM (no S3, no device "
                      "reset); drivers suspended and resumed")
            else:
                print("   suspended; the VM woke by itself")
            break
        if time.monotonic() > deadline:
            print("   FAIL: guest did not suspend within 60s")
            return False
        time.sleep(0.2)
    for _ in range(60):
        try:
            if t.sh("true", check=False, timeout=10).returncode == 0:
                t.sh(f"echo RTWB-STAGE resumed {tag} > /dev/console",
                     timeout=10)
                return True
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1)
    print("   FAIL: no ssh within 60s of waking")
    return False


def _ping_net(t, net, tag):
    r = t.sh(f"echo RTWB-STAGE ping {tag} > /dev/console; "
             f"ping -V 1 -c {net.pings} -w 2 1.1.1.1", check=False,
             capture=True, timeout=90)
    out = r.stdout.decode(errors="replace")
    print("   " + "\n   ".join(l for l in out.splitlines() if "packets" in l))
    return r.returncode == 0


def suspend_test(t, cycles, net=STANFORD):
    """Suspend/resume (ACPI S3) with rtwb0 connected, N times: after each
    wakeup it must reconnect by itself (rtwb_activate brings it back up,
    dhcpleased renews) and pass traffic. Then once with rtwb0 down: it
    must stay down, and come up afterwards."""
    t.sh("dmesg > /tmp/dmesg.boot")
    if net.wpa:
        _put_psk(t)
    best = _pick_bss(t, net)
    if best is None or not _join(t, net, best, "suspend") or \
            not _ping_net(t, net, "before"):
        print("suspend: FAILED")
        return False
    ok = True
    for i in range(1, cycles + 1):
        print(f"== suspend {i} (connected)")
        if not _suspend_resume(t, i):
            ok = False
            break
        t0 = time.monotonic()
        if not _wait(t, "ifconfig rtwb0 | grep -q 'status: active'", 60) or \
                not _wait(t, "ifconfig rtwb0 | grep -q 'inet '", 40):
            print("   FAIL: not reconnected within 60s of resume")
            t.sh("ifconfig rtwb0", check=False, timeout=30)
            ok = False
            continue
        print(f"   reconnected in {time.monotonic() - t0:.0f}s")
        t.sh("ifconfig rtwb0 | sed -n 's/^[[:space:]]*media: /   media: /p'",
             timeout=30)
        if not _ping_net(t, net, f"after {i}"):
            print("   FAIL: ping")
            ok = False
    if ok:
        print("== suspend (rtwb0 down)")
        t.sh("ifconfig rtwb0 down", timeout=60)
        if not _suspend_resume(t, "down"):
            ok = False
        elif t.sh("ifconfig rtwb0 | grep -q RUNNING", check=False,
                  timeout=30).returncode == 0:
            print("   FAIL: rtwb0 came up by itself")
            ok = False
        else:
            t.sh("ifconfig rtwb0 up", timeout=60)
            if not _wait(t, "ifconfig rtwb0 | grep -q 'status: active'", 60):
                print("   FAIL: not reconnected after up")
                ok = False
            else:
                print("   up after resume: reconnected")
    t.sh("ifconfig rtwb0 down -nwid -bssid -wpakey rdomain 0; rm -f /tmp/psk",
         check=False, timeout=60)
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p' | "
         "grep -vE '^rtwb0: (h2c|c2h) |C2H .* ack|hw scan: |\\[(DPK|IQK|TSSI|RFK|DACK|RCK|LCK)' | "
         "grep -iE 'could not|fail|error|timeout|acpi|wakeup' | tail -40",
         check=False, timeout=30)
    print("suspend: " + ("OK" if ok else "FAILED"))
    return ok


def bench_obsd(verbose=False):
    """One benchmark run on OpenBSD/rtwb: boot, join, start the guest's
    listeners, run the phases. Returns the phases, or None."""
    with testvm.TestVM(echo=verbose) as t:
        if t.panicked:
            print(f"KERNEL PANIC; see {t.vm.path('serial.log')}")
            return None
        bss = _pick_bss(t, STANFORD)
        if bss is None or not _join(t, STANFORD, bss, "bench", debug=False):
            return None
        r = t.sh("ifconfig rtwb0 | awk '/inet /{print $2}'", capture=True)
        ip = r.stdout.decode().strip()
        t.sh("netstat -I rtwb0 -n | sed -n 2p > /tmp/pkts.0")
        t.sh(bench.listen_script("route -T 1 exec nc -l -d {port} </dev/null",
                                 "route -T 1 exec nc -l {port} </dev/zero"))
        t.sh("netstat -s -p tcp > /tmp/tcp.0; netstat -W rtwb0 > /tmp/w.0; "
             "(vmstat -w 1 -c 75 > /tmp/vmstat 2>&1 &) </dev/null >/dev/null 2>&1")
        time.sleep(1)
        res = bench.run(ip)
        t.sh("netstat -W rtwb0 > /tmp/w.1; echo '   net80211 counters changed:'; "
             "diff /tmp/w.0 /tmp/w.1 | sed -n 's/^> /     /p'; "
             "netstat -s -p tcp > /tmp/tcp.1; echo '   guest TCP counters changed:'; "
             "diff /tmp/tcp.0 /tmp/tcp.1 | sed -n 's/^> /     /p' | "
             "grep -iE 'order|dup|retrans|discard|window|after|bad|SACK'; "
             "echo '   vmstat (1 s per line; the phases in order, "
             f"{bench.DURATION} s each, ~2 s apart):'; sed 's/^/     /' /tmp/vmstat | "
             "cut -c1-140", timeout=30, check=False)
        t.sh("echo '   rtwb0 Ipkts Ifail Opkts Ofail before/after:'; "
             "for f in /tmp/pkts.0; do awk '{print \"    \", $5, $6, $7, $8}' $f; "
             "done; netstat -I rtwb0 -n | sed -n 2p | "
             "awk '{print \"    \", $5, $6, $7, $8}'; ifconfig rtwb0 | "
             "grep media", timeout=30)
        # Going down prints the driver's link statistics (RTWB_DEBUG).
        t.sh("ifconfig rtwb0 down", timeout=30)
        time.sleep(1)
    log = open(t.vm.path("serial.log"), errors="replace").read()
    for l in log.splitlines():
        if re.match(r"rtwb0: (rx data|rx MPDUs|tx: |crypto: |signal avg|cfo: )", l):
            print("   " + l.strip())
    _obsd_link(log, res.link)
    return res


def _obsd_link(log, link):
    """Fill a bench.Link from rtwb's link statistics (rtwb_print_link_stats),
    the last ones printed (every interface down prints them)."""
    i = log.rfind("rtwb0: rx data:")
    log = log[i:] if i >= 0 else log
    m = re.search(r"rtwb0: signal avg (-?\d+) dBm; rtw89 RSSI -?\d+ dBm, SNR (\d+)", log)
    if m:
        link.signal, link.snr = int(m[1]), int(m[2])
    m = re.search(r"last RA report: valid mode (\d) mcs (\d+) nss (\d) gi (\d) bw (\d)", log)
    if m:
        mode, mcs, nss, gi, bw = map(int, m.groups())
        if mode <= 2:
            link.tx = bench.phy_rate(("legacy", "ht", "vht")[mode], mcs, nss,
                                     gi != 0, (20, 40, 80)[min(bw, 2)])
    m = re.search(r"rx data: (\d+) legacy, (\d+) HT, (\d+) short GI; VHT 1SS:((?: \d+){10}) 2SS:((?: \d+){10})", log)
    if m:
        vht = [[int(x) for x in m[4].split()], [int(x) for x in m[5].split()]]
        total = sum(map(sum, vht))
        if total:
            nss, mcs = max(((n, i) for n in range(2) for i in range(10)),
                           key=lambda k: vht[k[0]][k[1]])
            # rtwb tunes 20 MHz only.
            link.rx = bench.phy_rate("vht", mcs, nss + 1, int(m[3]) * 2 > total, 20)


def _linux_link(log, link):
    """Fill a bench.Link from `iw dev wlan0 station dump'."""
    m = re.search(r"signal avg:\s*(-?\d+)", log)
    if m:
        link.signal = int(m[1])
    for key, attr in (("tx", "tx"), ("rx", "rx")):
        m = re.search(key + r" bitrate:\s*([\d.]+) MBit/s\s*(.*)", log)
        if m:
            setattr(link, attr, (float(m[1]), m[2].strip()))


def bench_linux(verbose=False):
    """One benchmark run on Linux/rtw89 (reference VM, untraced)."""
    script = linuxref.bench_script(bench.listen_script(
        "nc -l -p {port} </dev/null", "nc -l -p {port} </dev/zero"))
    img = linuxref.build_initramfs(script=script)
    card.to_vfio()
    res = None
    with Qemu("linuxref", kernel="/boot/vmlinuz-lts", initrd=img,
              append="console=ttyS0 loglevel=7", mem=1024, smp=2,
              vfio=config.WIFI_PCI, echo=verbose) as vm:
        con = vm.start()
        i, m = con.expect([r"RTWB-BENCH ip (\d+\.\d+\.\d+\.\d+)",
                           "RTWB-BENCH failed", "Kernel panic"], timeout=120)
        if i == 0:
            time.sleep(1)
            res = bench.run(m[1].decode())
            con.sendline("done")
        con.expect(["RTWB-LINUX-DONE", "Kernel panic"], timeout=120)
        vm.wait(30)
    log = open(vm.path("serial.log"), errors="replace").read()
    for l in log.splitlines():
        if re.search(r"tx bitrate|rx bitrate|signal:|signal avg|tx retries|"
                     r"tx failed|RTWB: best", l):
            print("   " + l.strip())
    if res:
        _linux_link(log, res.link)
    return res


def _hotspot_ip():
    """The speed test server's IPv4 address, resolved on the host."""
    import socket
    return socket.getaddrinfo(bench.HOTSPOT_SERVER, 443, socket.AF_INET)[0][4][0]


def hotspot_bench_obsd(verbose=False, debug=False):
    """bench.hotspot_script on OpenBSD/rtwb over the WPA2 hotspot; the
    parsed transfers, or None."""
    net = hotspot("wpa2")
    script = bench.hotspot_script(_hotspot_ip())
    with testvm.TestVM(echo=verbose) as t:
        if t.panicked:
            print(f"KERNEL PANIC; see {t.vm.path('serial.log')}")
            return None
        _put_psk(t)
        bss = _pick_bss(t, net)
        if bss is None or not _join(t, net, bss, "bench", debug=debug):
            return None
        t.sh("rm -f /tmp/psk; cat > /tmp/hs.sh", input=script.encode())
        t.sh("gw=$(route -T 1 -n show -inet | awk '$1 == \"default\" {print $2}'); "
             "ping -V 1 -c 3 -w 2 $gw | tail -2", check=False, timeout=30)
        r = t.sh("route -T 1 exec sh /tmp/hs.sh", capture=True, check=False,
                 timeout=300)
        out = r.stdout.decode(errors="replace")
        t.sh("ifconfig rtwb0 | grep media; netstat -W rtwb0 | "
             "grep -iE 'ccmp|replay' || true", timeout=30)
        t.sh("ifconfig rtwb0 down -nwid -wpakey", timeout=30)
        time.sleep(1)
    log = open(t.vm.path("serial.log"), errors="replace").read()
    i = log.rfind("rtwb0: rx data:")
    for l in log[max(i, 0):].splitlines():
        if re.match(r"rtwb0: (rx data|rx trigger|rx MPDUs|tx: |crypto: |"
                    r"signal avg)", l):
            print("   " + l.strip())
    return bench.hotspot_parse(out)


def hotspot_bench_linux(verbose=False):
    """bench.hotspot_script on Linux/rtw89 over the WPA2 hotspot."""
    script = linuxref.hotspot_bench_script(bench.hotspot_script(_hotspot_ip()))
    img = linuxref.build_initramfs(
        script=script, bins=["/sbin/wpa_supplicant", "/usr/bin/openssl"],
        modules=linuxref.CRYPTO_MODULES,
        files={"/etc/wpa.conf": linuxref.wpa_conf(
            config.HOTSPOT_SSID, config.hotspot_psk())})
    card.to_vfio()
    with Qemu("linuxref", kernel="/boot/vmlinuz-lts", initrd=img,
              append="console=ttyS0 loglevel=7", mem=1024, smp=2,
              vfio=config.WIFI_PCI, echo=verbose) as vm:
        con = vm.start()
        con.expect(["RTWB-LINUX-DONE", "Kernel panic"], timeout=400)
        vm.wait(30)
    log = open(vm.path("serial.log"), errors="replace").read()
    for l in log.splitlines():
        if re.search(r"tx bitrate|rx bitrate|signal avg|tx retries|tx failed|"
                     r"RTWB-BENCH failed", l):
            print("   " + l.strip())
    i, j = log.find("RTWB-HOTSPOT-BEGIN"), log.find("RTWB-HOTSPOT-END")
    return bench.hotspot_parse(log[i:j]) if 0 <= i < j else None


def cmd_bench_hotspot(args):
    """Small guest-initiated HTTPS transfers over the phone hotspot (see
    bench.hotspot_script); about 30 MB per run of each driver."""
    sides = {"obsd": hotspot_bench_obsd, "linux": hotspot_bench_linux}
    order = [s for s in ("obsd", "linux") if args.only in (None, s)]
    for rnd in range(1, args.rounds + 1):
        for side in order:
            print(f"== round {rnd}: {side} (hotspot)")
            res = (sides[side](args.verbose, args.debug) if side == "obsd"
                   else sides[side](args.verbose))
            if not res:
                print("   run FAILED")
                continue
            for l in bench.hotspot_summary(res):
                print(f"   {l}")
    return 0


def cmd_bench(args):
    """Interleaved A/B throughput: OpenBSD/rtwb and Linux/rtw89, same card,
    same access point, same host-side measurement."""
    if args.hotspot:
        return cmd_bench_hotspot(args)
    sides = {"obsd": bench_obsd, "linux": bench_linux}
    bench.PHASES = bench.FULL if args.full else bench.LIGHT
    total = 0
    order = [s for s in ("obsd", "linux") if args.only in (None, s)]
    results = {s: [] for s in order}
    for rnd in range(1, args.rounds + 1):
        for side in order:
            print(f"== round {rnd}: {side}")
            res = sides[side](args.verbose)
            if res is None:
                print("   run FAILED")
                continue
            print(f"   idle ping: {res.idle.summary()}")
            for ph in res.phases:
                print(f"   {ph.summary()}")
                total += ph.bytes()
            print(f"   link: {res.link.summary()}")
            results[side].append(res)

    def median(v):
        v = sorted(x for x in v if x is not None and x == x)
        return v[len(v) // 2] if v else None

    def row(label, get, fmt):
        cells = []
        for side in order:
            v = median(get(r) for r in results[side])
            cells.append(f"{side} {fmt.format(v) if v is not None else '-':>7}")
        print(f"   {label:<26}" + "  ".join(cells))

    print(f"== medians over {args.rounds} round(s)")
    for k, (d, n) in enumerate(bench.PHASES):
        row(f"{d} x{n} Mbps", lambda r: r.phases[k].mbps(), "{:.1f}")
    row("idle rtt median ms", lambda r: r.idle.pct(0.5), "{:.1f}")
    row("idle jitter ms", lambda r: r.idle.jitter(), "{:.1f}")
    row("idle loss %", lambda r: r.idle.loss(), "{:.0f}")
    for k, (d, n) in enumerate(bench.PHASES):
        row(f"{d} x{n} loaded rtt p50 ms",
            lambda r: r.phases[k].ping and r.phases[k].ping.pct(0.5), "{:.0f}")
        row(f"{d} x{n} loaded rtt p90 ms",
            lambda r: r.phases[k].ping and r.phases[k].ping.pct(0.9), "{:.0f}")
        row(f"{d} x{n} loaded loss %",
            lambda r: r.phases[k].ping and r.phases[k].ping.loss(), "{:.0f}")
    row("signal avg dBm", lambda r: r.link.signal, "{:.0f}")
    row("tx PHY rate Mbit/s", lambda r: r.link.tx and r.link.tx[0], "{:.1f}")
    row("rx PHY rate Mbit/s", lambda r: r.link.rx and r.link.rx[0], "{:.1f}")
    print(f"== traffic moved: {total / 1e9:.2f} GB")
    return 0


# The reference trace each `trace-linux' mode records, saved with --save
# as vm/ref/traces/<name>.log (MMIO) and <name>.console (serial console).
REF_NAMES = [("probe_only", "linux-probe"), ("updown", "linux-updown"),
             ("wide", "linux-wide"), ("monitor", "linux-monitor"),
             ("scan", "linux-scan"), ("suspend", "linux-suspend"),
             ("wpa3", "linux-wpa3"), ("pmf", "linux-wpa-pmf"),
             ("wpa", "linux-wpa")]
REF_DEFAULT = "linux-connect-h2c"


def ref_name(args):
    return next((n for a, n in REF_NAMES if getattr(args, a)), REF_DEFAULT)


def ref_command(name):
    flag = next((a for a, n in REF_NAMES if n == name), None)
    return "./t trace-linux --save" + (f" --{flag.replace('_', '-')}"
                                       if flag else "")


def _ref_run_ok(args, console):
    """A reference run counts only if Linux finished its script and, in
    the modes that connect, every ping round got replies."""
    out = open(console, errors="replace").read()
    if "RTWB-LINUX-DONE" not in out or "Kernel panic" in out:
        return False
    if (args.probe_only or args.updown or args.wide or args.monitor
            or args.scan):
        return True
    pings = re.findall(r"(\d+) packets transmitted, (\d+) packets received",
                       out)
    return bool(pings) and all(int(rx) > 0 for _, rx in pings)


def cmd_trace_linux(args):
    """Run stock Linux rtw89 against the card, recording all MMIO."""
    if args.save and args.no_trace:
        raise SystemExit("--save needs the trace")
    if args.probe_only:
        script = ""
    elif args.updown:
        script = linuxref.UPDOWN_SCRIPT
    elif args.wide:
        script = linuxref.WIDE_SCRIPT
    elif args.monitor:
        script = linuxref.MONITOR_SCRIPT
    elif args.scan:
        script = linuxref.SCAN_SCRIPT
    elif args.suspend:
        script = linuxref.SUSPEND_SCRIPT
    elif args.wpa or args.pmf or args.wpa3:
        script = linuxref.WPA_SCRIPT
    else:
        script = linuxref.SCRIPT
    if args.wpa or args.pmf or args.wpa3:
        img = linuxref.build_initramfs(
            script=script, bins=["/sbin/wpa_supplicant"],
            modules=linuxref.CRYPTO_MODULES,
            files={"/etc/wpa.conf": linuxref.wpa_conf(
                config.HOTSPOT_SSID, config.hotspot_psk(), pmf=args.pmf,
                sae=args.wpa3)})
    else:
        img = linuxref.build_initramfs(script=script)
    card.to_vfio()
    with Qemu("linuxref", kernel="/boot/vmlinuz-lts", initrd=img,
              append="console=ttyS0 loglevel=7", mem=1024, smp=2,
              vfio=config.WIFI_PCI, vfio_trace=not args.no_trace,
              echo=args.verbose, s3=args.suspend) as vm:
        con = vm.start()
        if args.suspend:
            con.expect(["RTWB-STAGE suspend"], timeout=args.timeout)
            deadline = time.monotonic() + 60
            while vm.qmp("query-status")["return"]["status"] != "suspended":
                if time.monotonic() > deadline:
                    raise SystemExit("Linux did not suspend within 60s")
                time.sleep(0.2)
            print("suspended; waking after 5 s")
            time.sleep(5)
            vm.qmp("system_wakeup")
        i, _ = con.expect(["RTWB-LINUX-DONE", "Kernel panic"], timeout=args.timeout)
        if args.suspend:
            # With S3 offered, QEMU ignores the guest's power-off; the
            # trace is complete at RTWB-LINUX-DONE.
            time.sleep(3)
            vm.stop()
        else:
            vm.wait(30)
    print(f"console: {vm.path('serial.log')}\nmmio trace: {vm.path('qemu.log')}")
    if args.save:
        name = ref_name(args)
        if not _ref_run_ok(args, vm.path("serial.log")):
            raise SystemExit(f"not saved as {name}: the run did not complete "
                             "(see the console above)")
        os.makedirs(config.TRACES, exist_ok=True)
        for src, ext in (("qemu.log", ".log"), ("serial.log", ".console")):
            dst = os.path.join(config.TRACES, name + ext)
            shutil.copyfile(vm.path(src), dst + ".part")
            os.chmod(dst + ".part", 0o600)
            os.replace(dst + ".part", dst)
        print(f"saved as reference {config.TRACES}/{name}.{{log,console}}")
    return 0


def cmd_tracecheck(args):
    """Check our last MMIO trace against the Linux reference allowlist."""
    from rtwbt import regnames, trace
    ours = args.trace or os.path.join(config.RUN, "test", "qemu.log")
    # linux-probe first: the trim check below uses its first reads.
    need = ["linux-probe", "linux-connect-h2c", "linux-updown", "linux-wpa",
            "linux-wpa-pmf", "linux-wpa3", "linux-suspend"]
    missing = [n for n in need
               if not os.path.exists(os.path.join(config.TRACES, n + ".log"))]
    if missing:
        print("missing Linux reference traces; record them with:")
        for n in missing:
            print(f"  {ref_command(n)}")
        return 1
    # Older recordings of the connect scenario, before the H2C kprobes,
    # if present; each only adds registers Linux wrote.
    extra = [n for n in ("linux-connect", "linux-connect-2")
             if os.path.exists(os.path.join(config.TRACES, n + ".log"))]
    refs = [os.path.join(config.TRACES, n + ".log") for n in need + extra]
    # Registers rtw89 writes only on data-dependent branches the reference
    # runs never took. Each entry must cite the rtw89 code that writes it.
    allowed = {
        # R_DPK_CFG3 (BB 0x80c0): _dpk_pas_read(), reached from _dpk_agc()
        # only when the measured gain-loss index is 0. DPK report select.
        (2, 0x180c0),
    }
    for r in refs:
        allowed |= trace.written_regs(r)
    names = regnames.load()
    bad = {}
    nwrites = 0
    for op, region, off, size, val in trace.parse(ours):
        if op != "W":
            continue
        nwrites += 1
        if (region, off & ~3) not in allowed:
            bad.setdefault(off, []).append(val)
    print(f"{nwrites} writes checked against {len(allowed)} Linux-written registers")
    for off, vals in sorted(bad.items()):
        print(f"  NOT IN LINUX: {off:#07x} {regnames.name(names, off)} "
              f"x{len(vals)} first={vals[0]:#x}")
    ok = not bad
    if bad:
        print("FAIL: writes to registers Linux never writes")
    else:
        print("OK: every register written is one Linux also writes")

    # Persistent analog trim must be at the state Linux found it in.
    ref = trace.first_reads(refs[0], trace.SYSON_TRIM_REGS)
    our = trace.first_reads(ours, trace.SYSON_TRIM_REGS)
    volatile = {}
    for r in refs:
        for off, bits in trace.changed_bits(r, trace.SYSON_TRIM_REGS).items():
            volatile[off] = volatile.get(off, 0) | bits
    for off in trace.SYSON_TRIM_REGS:
        if off not in ref or off not in our:
            continue
        mask = ~volatile.get(off, 0) & 0xffffffff
        if (ref[off] ^ our[off]) & mask:
            ok = False
            print(f"FAIL: {off:#07x} {regnames.name(names, off)} powered up "
                  f"as {our[off]:#010x}, Linux saw {ref[off]:#010x} "
                  f"(trim bits {mask:#010x} drifted; needs a full power-off)")
    return 0 if ok else 1


def cmd_updowncmp(args):
    """Compare our last up/down trace with Linux's, write by write."""
    from rtwbt import updown
    ours = args.trace or os.path.join(config.RUN, "test", "qemu.log")
    linux = os.path.join(config.VM, "ref", "traces", "linux-updown.log")
    cycles = [args.cycle] if args.cycle else [1, 2, 3]
    updown.compare(linux, ours, cycles, verbose=bool(args.cycle))
    return 0


def cmd_chancmp(args):
    """Compare our last monitor trace with Linux's, write by write."""
    from rtwbt import chancmp
    ours = args.trace or os.path.join(config.RUN, "test", "qemu.log")
    name = "linux-wide.log" if args.wide else "linux-monitor.log"
    linux = os.path.join(config.VM, "ref", "traces", name)
    chancmp.compare(linux, ours, args.segment, verbose=args.segment is not None,
                    labels=chancmp.WIDE_LABELS if args.wide else chancmp.LABELS)
    return 0


def cmd_connectcmp(args):
    """Compare our last connect test with Linux's (messages, registers)."""
    from rtwbt import connectcmp
    ref = os.path.join(config.VM, "ref", "traces")
    run = os.path.join(config.RUN, "test")
    name = ("linux-wpa3" if args.wpa3 else "linux-wpa-pmf" if args.pmf
            else "linux-wpa" if args.wpa else "linux-connect-h2c")
    connectcmp.compare(os.path.join(ref, name + ".log"),
                       os.path.join(ref, name + ".console"),
                       os.path.join(run, "qemu.log"),
                       os.path.join(run, "serial.log"),
                       args.cycle, args.verbose)
    return 0


def cmd_scancmp(args):
    """Compare our last scan test with Linux's (registers, firmware messages)."""
    from rtwbt import scancmp
    ref = os.path.join(config.VM, "ref", "traces")
    scancmp.compare(os.path.join(ref, "linux-scan.log"),
                    os.path.join(ref, "linux-scan.console"),
                    os.path.join(config.RUN, "test", "qemu.log"),
                    os.path.join(config.RUN, "test", "serial.log"),
                    args.scan, verbose=args.scan is not None)
    return 0


def main():
    p = argparse.ArgumentParser(prog="t")
    p.add_argument("-v", "--verbose", action="store_true",
                   help="echo VM serial consoles to stdout")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("make-base", help="install OpenBSD into vm/base.qcow2 (once)")
    sub.add_parser("check", help="compile-check the driver on the host (seconds)")
    sub.add_parser("build", help="build the RTWB kernel in the build VM")
    sub.add_parser("build-up", help="start the build VM")
    sub.add_parser("build-down", help="shut down the build VM")
    sub.add_parser("fetch", help="download and verify the selected OpenBSD's "
                   "install sets and kernel source (RTWB_OBSD), and the "
                   "Linux rtw89 reference source")
    b = sub.add_parser("boot", help="boot the test VM with the card and inspect it")
    b.add_argument("--stock", action="store_true", help="stock GENERIC.MP kernel from disk")
    b.add_argument("--no-card", action="store_true", help="don't pass the card through")
    b.add_argument("--trace", action="store_true", help="record MMIO trace in qemu.log")
    b.add_argument("--monitor", action="store_true",
                   help="monitor mode on channels 1, 36, 6, 36, 1, capturing "
                        "beacons (receive only)")
    b.add_argument("--wide", action="store_true",
                   help="with --monitor: 36 HT40+, 44 VHT80, 6 HT40+, 1 instead")
    b.add_argument("--shell", action="store_true", help="interactive ssh before shutdown")
    b.add_argument("--updown", type=int, metavar="N", default=0,
                   help="run N scripted `ifconfig rtwb0 up/down` cycles")
    b.add_argument("--scan", type=int, metavar="N", default=0,
                   help="station mode: N up/scan/down cycles, then continuous "
                        "scanning (probe requests are transmitted)")
    b.add_argument("--connect", type=int, metavar="N", default=0,
                   help="station mode: N times connect to Stanford, DHCP, "
                        "ping 1.1.1.1 over the air, down")
    b.add_argument("--suspend", type=int, metavar="N", default=0,
                   help="connect, then suspend/resume (ACPI S3) N times, "
                        "checking it reconnects; then once with rtwb0 down")
    b.add_argument("--wpa", action="store_true",
                   help="with --connect: the WPA2-PSK phone hotspot instead "
                        "(5 pings; ask the user to open its hotspot screen)")
    b.add_argument("--wpa3", action="store_true",
                   help="as --wpa, with WPA3-SAE (hash-to-element)")
    bn = sub.add_parser("bench", help="interleaved A/B throughput, rtwb vs "
                        "Linux rtw89, measured on the host's ethernet")
    bn.add_argument("--rounds", type=int, default=1)
    bn.add_argument("--full", action="store_true",
                    help="also 4 parallel streams each way (twice the traffic)")
    bn.add_argument("--only", choices=["obsd", "linux"])
    bn.add_argument("--debug", action="store_true",
                    help="with --hotspot: rtwb's debug output on the console")
    bn.add_argument("--hotspot", action="store_true",
                    help="the WPA2 phone hotspot instead: small guest-initiated "
                         "transfers to a public speed test server (~30 MB "
                         "per driver; it is the user's data plan)")
    tl = sub.add_parser("trace-linux", help="record Linux rtw89 reference trace")
    tl.add_argument("--no-trace", action="store_true")
    tl.add_argument("--save", action="store_true",
                    help="keep the trace as this mode's reference in "
                         "vm/ref/traces (see REF_NAMES)")
    tl.add_argument("--probe-only", action="store_true",
                    help="only load the driver (attach path), no interface bring-up")
    tl.add_argument("--updown", action="store_true",
                    help="interface up/down cycles only (no scan, no connect)")
    tl.add_argument("--suspend", action="store_true",
                    help="connect, suspend to RAM (S3) and resume, reconnect "
                         "(as ./t boot --suspend)")
    tl.add_argument("--monitor", action="store_true",
                    help="monitor mode on channels 36, 6, 36, 1 (nothing transmitted)")
    tl.add_argument("--wide", action="store_true",
                    help="monitor mode on 40/80 MHz channels: 36 HT40+, 44 VHT80, "
                         "6 HT40+, then 1 (nothing transmitted)")
    tl.add_argument("--wpa", action="store_true",
                    help="WPA2-PSK connect to the phone hotspot, DHCP, 5 pings "
                         "(ask the user to open its hotspot screen first)")
    tl.add_argument("--pmf", action="store_true",
                    help="as --wpa, with management frame protection if the "
                         "AP offers it")
    tl.add_argument("--wpa3", action="store_true",
                    help="as --wpa, with WPA3-SAE (hash-to-element, PMF "
                         "required)")
    tl.add_argument("--scan", action="store_true",
                    help="up, scan, scan, down, up, scan, down; records H2C/C2H "
                         "contents (probe requests are transmitted)")
    tl.add_argument("--timeout", type=int, default=240)
    sub.add_parser("host-restore", help="give the card back to Linux rtw89")
    tc = sub.add_parser("tracecheck", help="check last test trace against Linux allowlist")
    tc.add_argument("trace", nargs="?")
    uc = sub.add_parser("updowncmp",
                        help="compare last `boot --updown 3` trace with Linux's")
    uc.add_argument("--cycle", type=int, help="list the differences of one cycle")
    uc.add_argument("trace", nargs="?")
    cc = sub.add_parser("chancmp",
                        help="compare last `boot --trace --monitor` trace "
                             "with Linux's (vif setup, set_channel)")
    cc.add_argument("--segment", help="list the differences of one segment "
                    "(vif, or 0-4 for set_channel up/36/6/36/1)")
    cc.add_argument("--wide", action="store_true",
                    help="compare `boot --trace --monitor --wide` with "
                         "`trace-linux --wide`")
    cc.add_argument("trace", nargs="?")
    sc = sub.add_parser("scancmp",
                        help="compare last `boot --trace --scan N` with Linux's "
                             "`trace-linux --scan`")
    sc.add_argument("--scan", type=int, help="list the differences of one scan")
    nc = sub.add_parser("connectcmp",
                        help="compare last `boot --trace --connect N` with "
                             "Linux's `trace-linux`")
    nc.add_argument("--cycle", type=int, default=1)
    nc.add_argument("--wpa", action="store_true",
                    help="against `trace-linux --wpa' (for `boot --connect N --wpa')")
    nc.add_argument("--pmf", action="store_true",
                    help="against `trace-linux --pmf' (for `boot --connect N --wpa')")
    nc.add_argument("--wpa3", action="store_true",
                    help="against `trace-linux --wpa3' (for `boot --connect N --wpa3')")
    nc.add_argument("--verbose", action="store_true",
                    help="list the differences")
    args = p.parse_args()

    if args.cmd == "make-base":
        install.make_base(echo=args.verbose)
    elif args.cmd == "check":
        return 0 if build.check() else 1
    elif args.cmd == "build":
        build.kernel()
    elif args.cmd == "build-up":
        build.up()
    elif args.cmd == "build-down":
        build.down()
    elif args.cmd == "fetch":
        fetch.fetch()
    elif args.cmd == "boot":
        return cmd_boot(args)
    elif args.cmd == "bench":
        return cmd_bench(args)
    elif args.cmd == "trace-linux":
        return cmd_trace_linux(args)
    elif args.cmd == "tracecheck":
        return cmd_tracecheck(args)
    elif args.cmd == "updowncmp":
        return cmd_updowncmp(args)
    elif args.cmd == "chancmp":
        return cmd_chancmp(args)
    elif args.cmd == "connectcmp":
        return cmd_connectcmp(args)
    elif args.cmd == "scancmp":
        return cmd_scancmp(args)
    elif args.cmd == "host-restore":
        card.to_host()
        print(f"card bound to {card.driver()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
