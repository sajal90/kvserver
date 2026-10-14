#!/usr/bin/env python3
"""Checks that a running kvserver answers correctly. Exit status 0 means healthy.

Example:  python3 tools/smoke.py --host 127.0.0.1 --port 7878
"""

import argparse
import socket
import sys
import time


def connect(host, port, wait):
    deadline = time.monotonic() + wait
    while True:
        try:
            return socket.create_connection((host, port), timeout=5)
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.2)


def main(argv=None):
    parser = argparse.ArgumentParser(description="kvserver smoke test")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=7878)
    parser.add_argument("--wait", type=float, default=10.0, help="seconds to wait for the server")
    args = parser.parse_args(argv)

    try:
        sock = connect(args.host, args.port, args.wait)
    except OSError as error:
        print("smoke test FAILED: cannot connect: %s" % error, file=sys.stderr)
        return 1
    stream = sock.makefile("rwb", buffering=0)

    def ask(line):
        sock.sendall(line.encode() + b"\n")
        return stream.readline().decode().rstrip("\n")

    steps = [
        ("PING", "PONG"),
        ("SET smoke it works", "OK"),
        ("GET smoke", "VALUE it works"),
        ("DEL smoke", "DELETED"),
        ("GET smoke", "NOT_FOUND"),
    ]
    for request, expected in steps:
        reply = ask(request)
        if reply != expected:
            print("smoke test FAILED: %r gave %r, expected %r" % (request, reply, expected),
                  file=sys.stderr)
            return 1
    print("smoke test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
