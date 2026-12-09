#!/usr/bin/env python3
"""xtcpproxy.py PORT UNIX-SOCKET: bridge a localhost TCP X11 port to a Unix X socket."""
import os
import socket
import sys
import threading


def pump(a, b):
    try:
        while True:
            d = a.recv(65536)
            if not d:
                break
            b.sendall(d)
    except OSError:
        pass
    for s, how in ((a, socket.SHUT_RD), (b, socket.SHUT_WR)):
        try:
            s.shutdown(how)
        except OSError:
            pass


def main():
    port = int(sys.argv[1])
    path = sys.argv[2]
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(('127.0.0.1', port))
    ls.listen(16)
    while True:
        c, _ = ls.accept()
        try:
            u = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            u.connect(path)
        except OSError:
            c.close()
            continue
        threading.Thread(target=pump, args=(c, u), daemon=True).start()
        threading.Thread(target=pump, args=(u, c), daemon=True).start()


if __name__ == '__main__':
    main()
