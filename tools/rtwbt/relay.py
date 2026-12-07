"""stdin/stdout <-> TCP relay, used as a QEMU slirp `guestfwd=...-cmd:`.

QEMU runs this once per guest connection with the connection on fd 0/1.
(busybox nc does not handle half-close correctly, hence this.)
"""

import os
import select
import socket
import sys


def main():
    s = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
    sfd = s.fileno()
    watch = [0, sfd]
    while watch:
        for fd in select.select(watch, [], [])[0]:
            data = os.read(fd, 65536)
            if fd == 0:
                if data:
                    s.sendall(data)
                else:
                    watch.remove(0)
                    s.shutdown(socket.SHUT_WR)
            else:
                if not data:
                    return
                while data:
                    data = data[os.write(1, data):]


if __name__ == "__main__":
    main()
