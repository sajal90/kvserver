#!/usr/bin/env python3
"""A minimal command-line client for kvserver.

  python3 tools/kvcli.py PING                   # one command given as arguments
  python3 tools/kvcli.py SET greeting hello     # (quote anything the shell would split)
  python3 tools/kvcli.py                        # no arguments: read commands from stdin
  printf 'SET a 1\\nGET a\\n' | python3 tools/kvcli.py

Every request line gets exactly one reply line, which is printed.
"""

import argparse
import socket
import sys


def main(argv=None):
    parser = argparse.ArgumentParser(description="Minimal kvserver client")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=7878)
    parser.add_argument("command", nargs="*", help="a single command; omit to read stdin")
    args = parser.parse_args(argv)

    try:
        sock = socket.create_connection((args.host, args.port), timeout=10)
    except OSError as error:
        print("kvcli: cannot connect to %s:%d: %s" % (args.host, args.port, error), file=sys.stderr)
        return 1
    stream = sock.makefile("rwb", buffering=0)

    if args.command:
        lines = [" ".join(args.command)]
    else:
        lines = (line.rstrip("\r\n") for line in sys.stdin)
    for line in lines:
        sock.sendall(line.encode() + b"\n")
        reply = stream.readline()
        if not reply:
            print("kvcli: the server closed the connection", file=sys.stderr)
            return 0 if line.strip().upper() == "QUIT" else 1
        sys.stdout.write(reply.decode(errors="replace"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
