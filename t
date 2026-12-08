#!/usr/bin/env python3
"""rtwb test platform. Run `./t -h` for commands."""

import argparse
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools"))

from rtwbt import build, card, config, install, linuxref, testvm  # noqa: E402
from rtwbt.vm import Qemu  # noqa: E402


def cmd_boot(args):
    """Boot the test VM, run `pcidump`/dmesg checks, then shut it down."""
    ok = True
    with testvm.TestVM(stock=args.stock, with_card=not args.no_card,
                       echo=args.verbose, trace=args.trace) as t:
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
            monitor_test(t)
        if args.scan:
            scan_test(t, args.scan)
        if args.connect:
            ok = connect_test(t, args.connect)
        if args.shell:
            os.system(f"ssh -i {config.SSH_KEY} -p {config.TEST_SSH_PORT} "
                      "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                      "-o LogLevel=ERROR root@127.0.0.1")
    return 0 if ok else 1


# Same channel order as linuxref.MONITOR_SCRIPT, so traces line up.
MONITOR_CHANNELS = [36, 6, 36, 1]
# Frames to capture per channel, and how long to wait for them.
MONITOR_FRAMES, MONITOR_SECS = 50, 20


def _capture(t, chan):
    """Capture radiotap frames on rtwb0 for a bounded time; print a summary."""
    r = t.sh(f"timeout {MONITOR_SECS} tcpdump -n -e -v -i rtwb0 "
             f"-y IEEE802_11_RADIO -c {MONITOR_FRAMES} 2>&1", check=False,
             capture=True, timeout=MONITOR_SECS + 30)
    out = r.stdout.decode(errors="replace")
    frames = [l for l in out.splitlines() if " MHz" in l or "dBm" in l]
    ssids = sorted({l.split("ssid (", 1)[1].split(")", 1)[0]
                    for l in out.splitlines() if "ssid (" in l})
    print(f"   chan {chan}: {len(frames)} frames, SSIDs {ssids}")
    for l in frames[:3]:
        print(f"     {l[:160]}")
    return out


def monitor_test(t):
    """Monitor mode, receive only: tune, capture beacons, retune, capture."""
    t.sh("dmesg > /tmp/dmesg.boot")
    log = []
    # ifconfig applies media options last, so monitor mode is set first:
    # a station would start scanning on `up'.
    print("== monitor: up on channel 1")
    t.sh("ifconfig rtwb0 mediaopt monitor && ifconfig rtwb0 chan 1 up && "
         "sleep 2", timeout=60)
    log.append(_capture(t, 1))
    for c in MONITOR_CHANNELS:
        print(f"== monitor: channel {c}")
        t.sh(f"ifconfig rtwb0 chan {c} && ifconfig rtwb0 | grep -E 'media|chan'",
             timeout=60)
        log.append(_capture(t, c))
    t.sh("ifconfig rtwb0 down && sleep 1", timeout=60)
    print("== monitor: up directly on channel 36")
    t.sh("ifconfig rtwb0 mediaopt monitor && ifconfig rtwb0 chan 36 up && "
         "sleep 2", timeout=60)
    log.append(_capture(t, 36))
    t.sh("ifconfig rtwb0 down -mediaopt monitor", timeout=60)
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


CONNECT_SSID = "Stanford"


def _wait(t, cond, secs):
    """Poll a guest shell condition once a second; True once it holds."""
    r = t.sh(f"i=0; until {cond}; do i=$((i+1)); [ $i -ge {secs} ] && "
             "exit 1; sleep 1; done", check=False, timeout=secs + 30)
    return r.returncode == 0


def connect_test(t, cycles):
    """Station mode: connect to the campus network's strongest 5 GHz BSS
    (as linuxref.SCRIPT picks it), get an address by DHCP and ping
    through it, then disconnect (`down'); N times. rtwb0 lives in routing
    domain 1, which has no other interface, so the ping can only go over
    the air (the test VM's own NIC is in domain 0)."""
    t.sh("dmesg > /tmp/dmesg.boot")
    r = t.sh("echo RTWB-STAGE scan > /dev/console; "
             "ifconfig rtwb0 rdomain 1 nwid rtwb-no-such-network up && "
             "sleep 8 && ifconfig rtwb0 scan; ifconfig rtwb0 down -nwid",
             capture=True, timeout=90)
    best = None
    for l in r.stdout.decode(errors="replace").splitlines():
        m = re.search(r"nwid (\S+) chan (\d+) bssid (\S+) (-?\d+)(dBm|%)", l)
        if m and m[1] == CONNECT_SSID and int(m[2]) > 14 and \
                (best is None or int(m[4]) > best[2]):
            best = (m[3], int(m[2]), int(m[4]), m[5])
    if best is None:
        print(r.stdout.decode(errors="replace"))
        print(f"connect: FAILED (no 5 GHz BSS of {CONNECT_SSID} found)")
        return False
    print(f"== {CONNECT_SSID}: strongest 5 GHz BSS {best[0]}, "
          f"chan {best[1]}, signal {best[2]}{best[3]}")
    ok = True
    for i in range(1, cycles + 1):
        print(f"== connect {i}")
        t.sh(f"echo RTWB-STAGE connect {i} > /dev/console; "
             f"ifconfig rtwb0 nwid {CONNECT_SSID} bssid {best[0]} debug up",
             timeout=60)
        if not _wait(t, "ifconfig rtwb0 | grep -q 'status: active'", 40):
            print("   FAIL: not associated after 40s")
            ok = False
        else:
            t.sh(f"echo RTWB-STAGE dhcp {i} > /dev/console; "
                 "ifconfig rtwb0 inet autoconf", timeout=30)
            if not _wait(t, "ifconfig rtwb0 | grep -q 'inet '", 40):
                print("   FAIL: no DHCP lease after 40s")
                ok = False
            else:
                t.sh("ifconfig rtwb0 | grep -E 'inet |media|status|ieee80211'; "
                     "route -T 1 -n get 1.1.1.1 | grep -E 'gateway|interface'; "
                     "netstat -I rtwb0 -n | sed -n 2p > /tmp/pkts.0",
                     timeout=30)
                r = t.sh(f"echo RTWB-STAGE ping {i} > /dev/console; "
                         "ping -V 1 -c 20 -w 2 1.1.1.1", check=False,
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
                     "awk '{print \"    \", $5, $6, $7, $8}'", timeout=30)
        t.sh(f"echo RTWB-STAGE down {i} > /dev/console; "
             "ifconfig rtwb0 down -inet && ifconfig rtwb0 -debug && "
             "sleep 1", timeout=60)
    t.sh("ifconfig rtwb0 -nwid -bssid rdomain 0")
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p' | "
         "grep -vE '^rtwb0: (h2c|c2h) ' | grep -vE 'hw scan: band' | tail -80")
    print("connect: " + ("OK" if ok else "FAILED"))
    return ok


def cmd_trace_linux(args):
    """Run stock Linux rtw89 against the card, recording all MMIO."""
    if args.probe_only:
        script = ""
    elif args.updown:
        script = linuxref.UPDOWN_SCRIPT
    elif args.monitor:
        script = linuxref.MONITOR_SCRIPT
    elif args.scan:
        script = linuxref.SCAN_SCRIPT
    else:
        script = linuxref.SCRIPT
    img = linuxref.build_initramfs(script=script)
    card.to_vfio()
    with Qemu("linuxref", kernel="/boot/vmlinuz-lts", initrd=img,
              append="console=ttyS0 loglevel=7", mem=1024, smp=2,
              vfio=config.WIFI_PCI, vfio_trace=not args.no_trace,
              echo=args.verbose) as vm:
        con = vm.start()
        i, _ = con.expect(["RTWB-LINUX-DONE", "Kernel panic"], timeout=args.timeout)
        vm.wait(30)
    print(f"console: {vm.path('serial.log')}\nmmio trace: {vm.path('qemu.log')}")
    return 0


def cmd_tracecheck(args):
    """Check our last MMIO trace against the Linux reference allowlist."""
    from rtwbt import regnames, trace
    ours = args.trace or os.path.join(config.RUN, "test", "qemu.log")
    refs = [os.path.join(config.VM, "ref", "traces", f)
            for f in ("linux-probe.log", "linux-connect.log",
                      "linux-connect-2.log", "linux-connect-h2c.log",
                      "linux-updown.log")]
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
    linux = os.path.join(config.VM, "ref", "traces", "linux-monitor.log")
    chancmp.compare(linux, ours, args.segment, verbose=args.segment is not None)
    return 0


def cmd_connectcmp(args):
    """Compare our last connect test with Linux's (messages, registers)."""
    from rtwbt import connectcmp
    ref = os.path.join(config.VM, "ref", "traces")
    run = os.path.join(config.RUN, "test")
    connectcmp.compare(os.path.join(ref, "linux-connect-h2c.log"),
                       os.path.join(ref, "linux-connect-h2c.console"),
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
    sub.add_parser("build-down", help="shut down the build VM")
    b = sub.add_parser("boot", help="boot the test VM with the card and inspect it")
    b.add_argument("--stock", action="store_true", help="stock GENERIC.MP kernel from disk")
    b.add_argument("--no-card", action="store_true", help="don't pass the card through")
    b.add_argument("--trace", action="store_true", help="record MMIO trace in qemu.log")
    b.add_argument("--monitor", action="store_true",
                   help="monitor mode on channels 1, 36, 6, 36, 1, capturing "
                        "beacons (receive only)")
    b.add_argument("--shell", action="store_true", help="interactive ssh before shutdown")
    b.add_argument("--updown", type=int, metavar="N", default=0,
                   help="run N scripted `ifconfig rtwb0 up/down` cycles")
    b.add_argument("--scan", type=int, metavar="N", default=0,
                   help="station mode: N up/scan/down cycles, then continuous "
                        "scanning (probe requests are transmitted)")
    b.add_argument("--connect", type=int, metavar="N", default=0,
                   help=f"station mode: N times connect to {CONNECT_SSID}, "
                        "DHCP, ping 1.1.1.1 over the air, down")
    tl = sub.add_parser("trace-linux", help="record Linux rtw89 reference trace")
    tl.add_argument("--no-trace", action="store_true")
    tl.add_argument("--probe-only", action="store_true",
                    help="only load the driver (attach path), no interface bring-up")
    tl.add_argument("--updown", action="store_true",
                    help="interface up/down cycles only (no scan, no connect)")
    tl.add_argument("--monitor", action="store_true",
                    help="monitor mode on channels 36, 6, 36, 1 (nothing transmitted)")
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
    cc.add_argument("trace", nargs="?")
    sc = sub.add_parser("scancmp",
                        help="compare last `boot --trace --scan N` with Linux's "
                             "`trace-linux --scan`")
    sc.add_argument("--scan", type=int, help="list the differences of one scan")
    nc = sub.add_parser("connectcmp",
                        help="compare last `boot --trace --connect N` with "
                             "Linux's `trace-linux`")
    nc.add_argument("--cycle", type=int, default=1)
    nc.add_argument("--verbose", action="store_true",
                    help="list the differences")
    args = p.parse_args()

    if args.cmd == "make-base":
        install.make_base(echo=args.verbose)
    elif args.cmd == "check":
        return 0 if build.check() else 1
    elif args.cmd == "build":
        build.kernel()
    elif args.cmd == "build-down":
        build.down()
    elif args.cmd == "boot":
        return cmd_boot(args)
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
