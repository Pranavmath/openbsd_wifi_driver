#!/usr/bin/env python3
"""rtwb test platform. Run `./t -h` for commands."""

import argparse
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools"))

from rtwbt import build, card, config, install, linuxref, testvm  # noqa: E402
from rtwbt.vm import Qemu  # noqa: E402


def cmd_boot(args):
    """Boot the test VM, run `pcidump`/dmesg checks, then shut it down."""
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
        if args.shell:
            os.system(f"ssh -i {config.SSH_KEY} -p {config.TEST_SSH_PORT} "
                      "-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "
                      "-o LogLevel=ERROR root@127.0.0.1")
    return 0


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
    print("== monitor: up on channel 1")
    t.sh("ifconfig rtwb0 mediaopt monitor chan 1 up && sleep 2", timeout=60)
    log.append(_capture(t, 1))
    for c in MONITOR_CHANNELS:
        print(f"== monitor: channel {c}")
        t.sh(f"ifconfig rtwb0 chan {c} && ifconfig rtwb0 | grep -E 'media|chan'",
             timeout=60)
        log.append(_capture(t, c))
    t.sh("ifconfig rtwb0 down && sleep 1", timeout=60)
    print("== monitor: up directly on channel 36")
    t.sh("ifconfig rtwb0 mediaopt monitor chan 36 up && sleep 2", timeout=60)
    log.append(_capture(t, 36))
    t.sh("ifconfig rtwb0 down -mediaopt monitor", timeout=60)
    with open(os.path.join(config.RUN, "test", "monitor.log"), "w") as f:
        f.write("\n".join(log))
    t.sh("dmesg | diff /tmp/dmesg.boot - | sed -n 's/^> //p'")


def cmd_trace_linux(args):
    """Run stock Linux rtw89 against the card, recording all MMIO."""
    if args.probe_only:
        script = ""
    elif args.updown:
        script = linuxref.UPDOWN_SCRIPT
    elif args.monitor:
        script = linuxref.MONITOR_SCRIPT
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
                      "linux-connect-2.log", "linux-updown.log")]
    allowed = set()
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
    tl = sub.add_parser("trace-linux", help="record Linux rtw89 reference trace")
    tl.add_argument("--no-trace", action="store_true")
    tl.add_argument("--probe-only", action="store_true",
                    help="only load the driver (attach path), no interface bring-up")
    tl.add_argument("--updown", action="store_true",
                    help="interface up/down cycles only (no scan, no connect)")
    tl.add_argument("--monitor", action="store_true",
                    help="monitor mode on channels 36, 6, 36, 1 (nothing transmitted)")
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
    elif args.cmd == "host-restore":
        card.to_host()
        print(f"card bound to {card.driver()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
