"""TCP throughput benchmark, driven and measured on the host.

The guest under test, OpenBSD with rtwb or Linux with rtw89, only runs
`nc -l' listeners on its WiFi address. The host connects to them from
its wired port, so the traffic crosses the air, the access point and the
LAN. (The host must initiate: the campus network drops TCP connections
from WiFi clients to wired hosts, but passes the reverse.)

For a download the host sends zeros and the guest's `nc' discards them;
for an upload the guest's `nc' sends /dev/zero and the host discards it.
The host owns the timing, so both guests are measured the same way: it
ends each connection after DURATION seconds and counts bytes in 100 ms
bins. A phase's throughput is taken over its steady part, skipping the
first WARMUP seconds (TCP slow start, rate adaptation settling).

Latency is measured from the host too, with ping (5 per second, 84-byte
packets: negligible traffic): first on the idle link (latency, jitter,
loss), then during each phase's steady part (latency under load, i.e.
how much the transfer queues up in front of other traffic).

The link itself (signal, PHY rates) comes from each driver: see Link.
"""

import re
import socket
import statistics
import struct
import subprocess
import threading
import time

DURATION = 10
WARMUP = 2.0
BIN = 0.1
CHUNK = 65536
BASE_PORT = 5300

IDLE_PING = 10          # seconds of pings on the idle link
PING_INTERVAL = 0.2

# The benchmark phases, in order: (direction as the guest sees it,
# parallel connections). The campus network is shared, so the default
# is light (one stream each way, ~300 MB per run at full speed); FULL
# adds parallel streams, for when a decision depends on them.
LIGHT = [("down", 1), ("up", 1)]
FULL = [("down", 1), ("down", 4), ("up", 1), ("up", 4)]
PHASES = LIGHT


def _ports(i):
    """Guest ports of phase I, one per connection."""
    return [BASE_PORT + 10 * i + j for j in range(PHASES[i][1])]


UDP_PORT = 5390         # the host's port for udp_upload
UDP_LEN = 1452          # UDP payload: one 1500-byte IP packet

# Guest side of udp_upload: datagrams to the host as fast as Perl can send
# them for DURATION seconds; send errors (a full send queue) are ignored.
UDP_SENDER = """use IO::Socket::INET;
my $s = IO::Socket::INET->new(PeerAddr => '%s:%d', Proto => 'udp') or die $!;
my $d = 'x' x %d;
my $e = time + %d;
while (time < $e) { $s->send($d) for 1 .. 1000 }
"""


def udp_upload(sh, guest_ip):
    """Guest-to-host UDP at full speed: the driver's TX capacity without
    TCP's congestion control in the way. SH runs a guest shell command
    (testvm.TestVM.sh). Returns the Mbps the host received, per second."""
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.connect((guest_ip, 9))
    host_ip = probe.getsockname()[0]
    probe.close()
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    rx.bind((host_ip, UDP_PORT))
    rx.settimeout(0.2)
    stop, per_sec = threading.Event(), []

    def receive():
        n, t0 = 0, time.monotonic()
        while not stop.is_set():
            try:
                n += len(rx.recv(65536))
            except socket.timeout:
                pass
            now = time.monotonic()
            if now - t0 >= 1:
                per_sec.append(n * 8 / (now - t0) / 1e6)
                n, t0 = 0, now

    th = threading.Thread(target=receive)
    th.start()
    sh("cat > /tmp/udp.pl",
       input=(UDP_SENDER % (host_ip, UDP_PORT, UDP_LEN, DURATION)).encode())
    sh("route -T 1 exec perl /tmp/udp.pl", check=False,
       timeout=DURATION + 30)
    time.sleep(1)
    stop.set()
    th.join()
    rx.close()
    # The first and last seconds are partial.
    return per_sec[1:-1]


def listen_script(listen_down, listen_up):
    """Guest shell starting one single-connection listener per port of
    every phase, in the background. LISTEN_DOWN/LISTEN_UP are command
    templates with {port} that set up stdin: </dev/null to receive (the
    data is discarded) / </dev/zero to send. Output goes to /dev/null, so
    no listener holds on to the shell's (e.g. ssh's) descriptors. Each
    listener is bounded by `timeout' in case the host never connects."""
    cmds = []
    for i, (direction, _) in enumerate(PHASES):
        tmpl = listen_down if direction == "down" else listen_up
        for p in _ports(i):
            cmds.append(f"timeout 600 {tmpl.format(port=p)} >/dev/null 2>&1 &")
    return "\n".join(cmds) + "\n"


class Ping:
    """Round-trip times of one ping run (ms), in order, and the number of
    requests sent."""

    def __init__(self, rtts, sent):
        self.rtts = rtts
        self.sent = sent

    def loss(self):
        return 100.0 * (self.sent - len(self.rtts)) / self.sent if self.sent else 100.0

    def pct(self, q):
        v = sorted(self.rtts)
        return v[min(len(v) - 1, int(q * len(v)))] if v else float("nan")

    def jitter(self):
        """Mean difference between consecutive round trips (RFC 3550's
        interarrival jitter, unsmoothed)."""
        d = [abs(a - b) for a, b in zip(self.rtts, self.rtts[1:])]
        return statistics.mean(d) if d else float("nan")

    def summary(self):
        return (f"rtt median {self.pct(0.5):.1f} p90 {self.pct(0.9):.1f} "
                f"max {max(self.rtts, default=float('nan')):.1f} ms, "
                f"jitter {self.jitter():.1f} ms, loss {self.loss():.0f}% "
                f"of {self.sent}")


def ping(ip, secs):
    """Ping IP from the host for SECS seconds."""
    out = subprocess.run(["ping", "-i", str(PING_INTERVAL), "-w", str(secs), ip],
                         capture_output=True, text=True).stdout
    rtts = [float(t) for t in re.findall(r"seq=\d+ .*time=([\d.]+) ms", out)]
    m = re.search(r"(\d+) packets transmitted", out)
    return Ping(rtts, int(m[1]) if m else 0)


# Mbit/s per spatial stream at long GI, by MCS (VHT; HT uses MCS % 8),
# for 20/40/80 MHz; short GI is 10/9 of it. Legacy rates by hw index.
_MBPS = {20: [6.5, 13, 19.5, 26, 39, 52, 58.5, 65, 78, 86.7],
         40: [13.5, 27, 40.5, 54, 81, 108, 121.5, 135, 162, 180],
         80: [29.3, 58.5, 87.8, 117, 175.5, 234, 263.3, 292.5, 351, 390]}
# HE, per spatial stream at 0.8 us GI (13.6 us symbols), MCS 0-11.
_HE_MBPS = {20: [8.6, 17.2, 25.8, 34.4, 51.6, 68.8, 77.4, 86.0, 103.2, 114.7,
                 129.0, 143.4],
            40: [17.2, 34.4, 51.6, 68.8, 103.2, 137.6, 154.9, 172.1, 206.5,
                 229.4, 258.1, 286.8],
            80: [36.0, 72.1, 108.1, 144.1, 216.2, 288.2, 324.3, 360.3, 432.4,
                 480.4, 540.4, 600.5]}
_LEGACY = [1, 2, 5.5, 11, 6, 9, 12, 18, 24, 36, 48, 54]


def phy_rate(mode, mcs, nss, sgi, mhz, he_gi=0.8):
    """(Mbit/s, description) of a PHY rate; mode legacy/ht/vht/he. SGI is
    HT/VHT's short GI, HE_GI HE's guard interval in us."""
    if mode == "legacy":
        return (_LEGACY[mcs] if mcs < len(_LEGACY) else 0), f"legacy {mcs}"
    if mode == "he":
        table = _HE_MBPS.get(mhz, _HE_MBPS[20])
        r = table[min(mcs, 11)] * nss * 13.6 / (12.8 + he_gi)
        return r, f"HE MCS{mcs} {nss}SS GI {he_gi} {mhz}MHz"
    if mode == "ht":
        nss, mcs = mcs // 8 + 1, mcs % 8
    r = _MBPS.get(mhz, _MBPS[20])[mcs] * nss * (10 / 9 if sgi else 1)
    return r, f"{mode.upper()} MCS{mcs} {nss}SS{' SGI' if sgi else ''} {mhz}MHz"


class Link:
    """What a driver reports about the link at the end of a run: average
    signal of frames from the AP (dBm, as mac80211 averages it for `iw'),
    SNR (rtw89's average; Linux's rtw89 is built without the debugfs that
    shows it, so ours only), and the last TX rate (rate adaptation's
    report) and the RX rate (Linux: last frame; rtwb: most common)."""

    def __init__(self):
        self.signal = None
        self.snr = None
        self.tx = None          # (Mbit/s, description)
        self.rx = None

    def summary(self):
        f = lambda r: f"{r[0]:.1f} Mbit/s ({r[1]})" if r else "?"
        sig = f"{self.signal} dBm" if self.signal is not None else "?"
        snr = f", SNR {self.snr}" if self.snr is not None else ""
        return f"signal avg {sig}{snr}; tx {f(self.tx)}; rx {f(self.rx)}"


class Result:
    """One benchmark run: idle ping, the phases, and the driver's Link."""

    def __init__(self, idle, phases):
        self.idle = idle
        self.phases = phases
        self.link = Link()


class Phase:
    def __init__(self, direction, conns):
        self.direction = direction
        self.conns = conns
        self.ok = 0                     # connections established
        self.bins = {}                  # bin index -> bytes
        self.lock = threading.Lock()
        self.t0 = None
        self.tcp = []                   # host-side TCP_INFO per connection
        self.ping = None                # Ping during the steady part

    def add(self, now, n):
        i = int((now - self.t0) / BIN)
        with self.lock:
            self.bins[i] = self.bins.get(i, 0) + n

    def bytes(self):
        return sum(self.bins.values())

    def mbps(self):
        """Throughput over the steady part of the phase."""
        lo, hi = int(WARMUP / BIN), int(DURATION / BIN)
        steady = sum(v for i, v in self.bins.items() if lo <= i < hi)
        return steady * 8 / ((hi - lo) * BIN) / 1e6

    def per_second(self):
        """Mbps in each second of the phase (shows stalls)."""
        secs = [0] * DURATION
        for i, v in self.bins.items():
            if i * BIN < DURATION:
                secs[int(i * BIN)] += v
        return [s * 8 / 1e6 for s in secs]

    def summary(self):
        bad = "" if self.ok == self.conns else f" ({self.ok} connected)"
        line = (f"{self.direction:>4} x{self.conns}: {self.mbps():6.1f} Mbps  "
                f"[{' '.join(f'{s:.0f}' for s in self.per_second())}]{bad}")
        if self.tcp and self.direction == "down":
            # The host is the sender: its view of the path.
            n = len(self.tcp)
            line += (f"\n{'':12}host TCP: retrans {sum(t['retrans'] for t in self.tcp)}"
                     f", rtt {sum(t['rtt'] for t in self.tcp) / n / 1000:.1f} ms"
                     f", cwnd {sum(t['cwnd'] for t in self.tcp) / n:.0f} pkts"
                     f", mss {self.tcp[0]['mss']}")
        if self.ping:
            line += f"\n{'':12}ping under load: {self.ping.summary()}"
        return line


def _tcp_info(conn):
    """Linux struct tcp_info: retransmissions, smoothed RTT, cwnd."""
    try:
        b = conn.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 104)
    except OSError:
        return None
    u32 = struct.unpack_from("<24I", b, 8)
    return {"mss": u32[2], "rtt": u32[15], "cwnd": u32[18],
            "retrans": u32[23]}


def _connect(ip, port, secs=30):
    """Connect, retrying for a while: right after a guest associates, the
    campus network sometimes takes several seconds to route to it (seen
    when the other guest held the same address just before)."""
    end = time.monotonic() + secs
    while True:
        try:
            return socket.create_connection((ip, port), timeout=5)
        except OSError:
            if time.monotonic() >= end:
                return None
            time.sleep(1)


def _stream(ph, ip, port, start, deadline):
    conn = _connect(ip, port)
    if conn is None:
        return
    with ph.lock:
        ph.ok += 1
    buf = bytes(CHUNK)
    start.wait()
    conn.settimeout(1.0)
    try:
        while time.monotonic() < deadline[0]:
            try:
                if ph.direction == "up":
                    n = len(conn.recv(CHUNK))
                    if not n:
                        break
                else:
                    n = conn.send(buf)
            except socket.timeout:
                continue
            ph.add(time.monotonic(), n)
    except OSError:
        pass
    finally:
        info = _tcp_info(conn)
        if info:
            with ph.lock:
                ph.tcp.append(info)
        try:
            conn.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        conn.close()


def _ping_loaded(ph):
    time.sleep(WARMUP)
    ph.ping = ping(ph.ip, int(DURATION - WARMUP))


def run(ip):
    """Ping the idle link, then run every phase against the guest's
    listeners at IP; returns a Result."""
    # The first replies can take a while: the campus network may not
    # route to a freshly associated client yet (see _connect).
    end = time.monotonic() + 30
    while ping(ip, 1).rtts == [] and time.monotonic() < end:
        pass
    idle = ping(ip, IDLE_PING)
    results = []
    for i, (direction, n) in enumerate(PHASES):
        ph = Phase(direction, n)
        start = threading.Event()
        deadline = [float("inf")]
        threads = [threading.Thread(target=_stream,
                                    args=(ph, ip, p, start, deadline))
                   for p in _ports(i)]
        t_conn = time.monotonic()
        for th in threads:
            th.start()
        # Let the connections establish (normally well under a second).
        while ph.ok < n and any(th.is_alive() for th in threads) and \
                time.monotonic() - t_conn < 35:
            time.sleep(0.1)
        ph.t0 = time.monotonic()
        deadline[0] = ph.t0 + DURATION
        ph.ip = ip
        pinger = threading.Thread(target=_ping_loaded, args=(ph,))
        start.set()
        pinger.start()
        for th in threads:
            th.join()
        pinger.join()
        results.append(ph)
        time.sleep(2)
    return Result(idle, results)


# The phone hotspot: the host can't reach a guest behind it, so the guest
# makes the connections, to a public speed test server over HTTPS (with
# `openssl s_client', in both guests' base systems or initramfs). The
# traffic crosses the air and then the phone's cellular link, which is
# likely the slower one: this checks for gross problems and gives HE
# traffic, it is not a fine WiFi A/B. The amounts are small, since the
# traffic is on the user's data plan; an empty download first measures
# connection setup, which is subtracted.
HOTSPOT_SERVER = "speed.cloudflare.com"
HOTSPOT_DOWN = 20_000_000
HOTSPOT_UP = 10_000_000
HOTSPOT_TIMEOUT = 100     # seconds per transfer


def hotspot_script(ip):
    """POSIX sh (OpenBSD ksh, busybox ash) that writes the three requests
    to /tmp, then for each prints `RTWB-XFER <name>', the `time' output,
    the bytes received and the server's count of bytes uploaded (all on
    stdout). IP is the server's address, resolved on the host."""
    h = HOTSPOT_SERVER
    hdr = f"Host: {h}\\r\\nConnection: close\\r\\n"
    lines = [
        f"printf 'GET /__down?bytes=0 HTTP/1.1\\r\\n{hdr}\\r\\n' > /tmp/req.setup",
        f"printf 'GET /__down?bytes={HOTSPOT_DOWN} HTTP/1.1\\r\\n{hdr}\\r\\n' "
        "> /tmp/req.down",
        f"printf 'POST /__up HTTP/1.1\\r\\n{hdr}Content-Type: "
        f"application/octet-stream\\r\\nContent-Length: {HOTSPOT_UP}"
        "\\r\\n\\r\\n' > /tmp/req.up",
        f"dd if=/dev/zero bs=10000 count={HOTSPOT_UP // 10000} 2>/dev/null "
        ">> /tmp/req.up",
        "for n in setup down up; do",
        "\techo RTWB-XFER $n",
        f"\ttime sh -c \"timeout {HOTSPOT_TIMEOUT} openssl s_client -quiet "
        f"-connect {ip}:443 -servername {h} < /tmp/req.$n > /tmp/resp "
        "2>/dev/null\"",
        "\twc -c < /tmp/resp",
        "\tgrep -ai '^cf-meta-upload-bytes:' /tmp/resp",
        "done 2>&1",
        "rm -f /tmp/req.setup /tmp/req.down /tmp/req.up /tmp/resp",
    ]
    return "\n".join(lines) + "\n"


def hotspot_parse(out):
    """{name: (bytes received, bytes the server says it received,
    seconds)} from hotspot_script's output."""
    res = {}
    name = None
    for line in out.splitlines():
        m = re.search(r"RTWB-XFER (\w+)", line)
        if m:
            name = m[1]
            res[name] = [0, 0, None]
            continue
        if name is None:
            continue
        if re.fullmatch(r"\s*\d+\s*", line):
            res[name][0] = int(line)
            continue
        m = re.match(r"cf-meta-upload-bytes:\s*(\d+)", line, re.I)
        if m:
            res[name][1] = int(m[1])
            continue
        # ksh: "    0m01.23s real ..."; busybox: "real\t0m 1.23s"
        m = (re.search(r"(?:(\d+)m\s*)?([\d.]+)s real", line) or
             re.search(r"real\s+(?:(\d+)m\s*)?([\d.]+)s", line))
        if m:
            res[name][2] = float(m[1] or 0) * 60 + float(m[2])
    return {k: tuple(v) for k, v in res.items() if v[2] is not None}


def hotspot_summary(res):
    """Lines of Mbps for the download and upload, setup subtracted."""
    setup = res.get("setup", (0, 0, 0.0))[2]
    lines = [f"connection setup {setup:.2f} s"]
    for name, size in (("down", HOTSPOT_DOWN), ("up", HOTSPOT_UP)):
        if name not in res:
            lines.append(f"{name}: no result")
            continue
        got, sent, secs = res[name]
        n = got if name == "down" else sent
        ok = "" if n >= size else f" (INCOMPLETE: {n} of {size} bytes)"
        lines.append(f"{name}: {size / 1e6:.0f} MB in {secs:.2f} s, "
                     f"{min(n, size) * 8 / max(secs - setup, 0.01) / 1e6:.1f} Mbps{ok}")
    return lines


def hotspot_mbps(res, name):
    """The Mbps hotspot_summary shows, or None."""
    if name not in res or "setup" not in res:
        return None
    got, sent, secs = res[name]
    size = HOTSPOT_DOWN if name == "down" else HOTSPOT_UP
    n = got if name == "down" else sent
    return min(n, size) * 8 / max(secs - res["setup"][2], 0.01) / 1e6
