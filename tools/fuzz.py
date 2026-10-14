#!/usr/bin/env python3
"""Throws random and hostile input at a running kvserver, then checks it is still healthy.

It opens many short connections and sends valid commands, random bytes (including NUL,
CR and LF), nearly-too-long lines, pipelined bursts, and writes everything in random
fragments. Connections are closed politely or abruptly (RST). Afterwards the server must
still answer PING and must not have crashed. Run it against a sanitizer build
(make asan / make tsan) to catch memory errors and data races.

Example:  python3 tools/fuzz.py --port 7878 --seconds 20 --seed 1
"""

import argparse
import random
import socket
import struct
import sys
import time

TEMPLATES = [
    "PING", "STATS", "GET {k}", "DEL {k}", "SET {k} {v}", "set {k} {v}", "Get {k}", "QUIT",
    "SET {k}", "SET", "GET", "GET {k} extra", "", " ", "FLY {k}", "SET {k} " + "v" * 70000,
    "SET " + "k" * 300 + " x", "GET " + "k" * 300,
]


def random_command(rng):
    template = rng.choice(TEMPLATES)
    key = "fuzz:%d" % rng.randrange(50)
    value = "".join(rng.choice("abc xyz\t") for _ in range(rng.randrange(1, 200)))
    return template.format(k=key, v=value)


def random_payload(rng):
    kind = rng.random()
    if kind < 0.35:
        return (random_command(rng) + rng.choice(["\n", "\r\n", "\n", ""])).encode()
    if kind < 0.60:
        return bytes(rng.randrange(256) for _ in range(rng.randrange(0, 2000)))
    if kind < 0.70:
        return b"A" * rng.randrange(60000, 80000)
    return "".join(random_command(rng) + "\n" for _ in range(rng.randrange(1, 60))).encode()


def drain(sock):
    """Reads whatever has arrived, so the server's replies never pile up unread."""
    sock.setblocking(False)
    try:
        while sock.recv(1 << 16):
            pass
    except (BlockingIOError, ConnectionError):
        pass
    sock.setblocking(True)


def one_connection(host, port, rng):
    sock = socket.create_connection((host, port), timeout=5)
    try:
        for _ in range(rng.randrange(1, 30)):
            payload = random_payload(rng)
            position = 0
            while position < len(payload):
                step = rng.choice([1, 7, 100, 4096, 1 << 20])
                sock.sendall(payload[position:position + step])
                position += step
                if rng.random() < 0.02:
                    time.sleep(0.001)
            if rng.random() < 0.5:
                drain(sock)
    except (ConnectionError, socket.timeout):
        pass  # the server is allowed to hang up on a hostile client
    finally:
        if rng.random() < 0.5:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        sock.close()


def healthy(host, port):
    try:
        with socket.create_connection((host, port), timeout=10) as sock:
            sock.sendall(b"PING\n")
            return sock.makefile("rb").readline() == b"PONG\n"
    except OSError:
        return False


def main(argv=None):
    parser = argparse.ArgumentParser(description="Random-input robustness test for kvserver")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=7878)
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args(argv)

    rng = random.Random(args.seed)
    deadline = time.monotonic() + args.seconds
    connections = 0
    while time.monotonic() < deadline:
        one_connection(args.host, args.port, rng)
        connections += 1
    if not healthy(args.host, args.port):
        print("FAILED: the server no longer answers PING after %d connections" % connections,
              file=sys.stderr)
        return 1
    print("fuzz passed: %d connections, server still healthy" % connections)
    return 0


if __name__ == "__main__":
    sys.exit(main())
