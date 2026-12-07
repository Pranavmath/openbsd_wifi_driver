"""Expect-style automation of a VM serial console over a UNIX socket."""

import re
import socket
import sys
import threading
import time


class Timeout(Exception):
    pass


class Console:
    """Connects to a QEMU `-chardev socket,server=on` serial port.

    A background thread reads continuously, so the guest never blocks on
    console output even when nobody is calling expect(). Everything received
    is appended to `logpath` and optionally echoed to stdout.
    """

    def __init__(self, sockpath, logpath, echo=False, connect_timeout=10):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        deadline = time.monotonic() + connect_timeout
        while True:
            try:
                self.sock.connect(sockpath)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        self.log = open(logpath, "ab", buffering=0)
        self.echo = echo
        self.buf = b""
        self.closed = False
        self.cv = threading.Condition()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        while True:
            try:
                data = self.sock.recv(65536)
            except OSError:
                data = b""
            if data:
                self.log.write(data)
                if self.echo:
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
            with self.cv:
                if data:
                    self.buf += data
                else:
                    self.closed = True
                self.cv.notify_all()
            if not data:
                return

    def expect(self, patterns, timeout):
        """Wait for any of `patterns` (str regexes). Returns (index, match).

        The earliest match wins; input is consumed up to the end of it.
        """
        if isinstance(patterns, str):
            patterns = [patterns]
        regs = [re.compile(p.encode()) for p in patterns]
        deadline = time.monotonic() + timeout
        with self.cv:
            while True:
                best = None
                for i, r in enumerate(regs):
                    m = r.search(self.buf)
                    if m and (best is None or m.start() < best[1].start()):
                        best = (i, m)
                if best:
                    self.buf = self.buf[best[1].end():]
                    return best
                left = deadline - time.monotonic()
                if left <= 0 or self.closed:
                    tail = self.buf[-600:].decode(errors="replace")
                    why = "console closed" if self.closed else "timeout"
                    raise Timeout(f"{why} waiting for {patterns!r}; "
                                  f"last output:\n{tail}")
                self.cv.wait(left)

    def send(self, text):
        self.sock.sendall(text.encode())

    def sendline(self, text=""):
        self.send(text + "\r")

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()
        self.reader.join(2)
        self.log.close()
