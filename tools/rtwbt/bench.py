"""TCP throughput benchmark, driven and measured on the host.

The guest under test, OpenBSD with rtwb or Linux with rtw89, only runs
`nc -l' listeners on its WiFi address. The host connects to them from
its wired port, so the traffic crosses the air, the access point and the
campus network. (The host must initiate: the campus network drops TCP
connections from WiFi clients to wired hosts, but passes the reverse.)

For a download the host sends zeros and the guest's `nc' discards them;
for an upload the guest's `nc' sends /dev/zero and the host discards it.
The host owns the timing, so both guests are measured the same way: it
ends each connection after DURATION seconds and counts bytes in 100 ms
bins. A phase's throughput is taken over its steady part, skipping the
first WARMUP seconds (TCP slow start, rate adaptation settling).
"""

import socket
import struct
import threading
import time

DURATION = 10
WARMUP = 2.0
BIN = 0.1
CHUNK = 65536
BASE_PORT = 5300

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


class Phase:
    def __init__(self, direction, conns):
        self.direction = direction
        self.conns = conns
        self.ok = 0                     # connections established
        self.bins = {}                  # bin index -> bytes
        self.lock = threading.Lock()
        self.t0 = None
        self.tcp = []                   # host-side TCP_INFO per connection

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


def run(ip):
    """Run every phase against the guest's listeners at IP; returns the
    Phase results in order."""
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
        start.set()
        for th in threads:
            th.join()
        results.append(ph)
        time.sleep(2)
    return results
