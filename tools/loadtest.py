#!/usr/bin/env python3
"""Load generator for kvserver.

Every client is a separate process with one TCP connection. It sends batches of
pipelined SET/GET commands, waits for all the replies of a batch, and repeats until the
time is up. The report gives throughput and the latency of whole batches (so with
--pipeline 16, one latency sample covers 16 commands).

This is a Python client, so on a fast machine the client may be the bottleneck; use
more --clients or a bigger --pipeline to push the server harder.

Example:  python3 tools/loadtest.py --port 7878 --clients 4 --duration 5 --pipeline 16
"""

import argparse
import multiprocessing
import random
import socket
import sys
import time


def read_lines(sock, buffer, count):
    """Reads from `sock` until `count` complete lines are in `buffer`; returns them."""
    while buffer.count(b"\n") < count:
        chunk = sock.recv(1 << 16)
        if not chunk:
            raise ConnectionError("server closed the connection")
        buffer += chunk
    lines = buffer.split(b"\n")
    # The server sends exactly one line per request, so nothing should be left over.
    del buffer[:]
    return lines[:count]


def connect(host, port):
    sock = socket.create_connection((host, port), timeout=30)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return sock


def prefill(host, port, keys, value):
    """Stores every key once, so that GETs hit."""
    sock = connect(host, port)
    buffer = bytearray()
    batch = 500
    for start in range(0, keys, batch):
        count = min(batch, keys - start)
        payload = "".join("SET key:%d %s\n" % (i, value) for i in range(start, start + count))
        sock.sendall(payload.encode())
        read_lines(sock, buffer, count)
    sock.close()


def client(host, port, duration, pipeline, keys, value, get_ratio, seed, results):
    rng = random.Random(seed)
    sock = connect(host, port)
    buffer = bytearray()
    operations = 0
    errors = 0
    latencies = []
    deadline = time.perf_counter() + duration
    while time.perf_counter() < deadline:
        parts = []
        for _ in range(pipeline):
            key = "key:%d" % rng.randrange(keys)
            if rng.random() < get_ratio:
                parts.append("GET %s\n" % key)
            else:
                parts.append("SET %s %s\n" % (key, value))
        payload = "".join(parts).encode()
        started = time.perf_counter()
        sock.sendall(payload)
        replies = read_lines(sock, buffer, pipeline)
        latencies.append(time.perf_counter() - started)
        operations += pipeline
        errors += sum(1 for reply in replies if reply.startswith(b"ERR"))
    sock.close()
    results.put((operations, errors, latencies))


def percentile(sorted_values, fraction):
    index = min(len(sorted_values) - 1, int(fraction * len(sorted_values)))
    return sorted_values[index]


def main(argv=None):
    parser = argparse.ArgumentParser(description="Load generator for kvserver")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=7878)
    parser.add_argument("--clients", type=int, default=4, help="client processes (default 4)")
    parser.add_argument("--duration", type=float, default=5.0, help="seconds (default 5)")
    parser.add_argument("--pipeline", type=int, default=16, help="commands per batch (default 16)")
    parser.add_argument("--keys", type=int, default=10000, help="distinct keys (default 10000)")
    parser.add_argument("--value-size", type=int, default=64, help="bytes per value (default 64)")
    parser.add_argument("--get-ratio", type=float, default=0.9, help="fraction of GETs (0.9)")
    args = parser.parse_args(argv)
    if args.clients < 1 or args.pipeline < 1 or args.keys < 1 or args.value_size < 1:
        parser.error("--clients, --pipeline, --keys and --value-size must be at least 1")
    if not 0.0 <= args.get_ratio <= 1.0:
        parser.error("--get-ratio must be between 0 and 1")

    value = "v" * args.value_size
    prefill(args.host, args.port, args.keys, value)

    results = multiprocessing.Queue()
    processes = [
        multiprocessing.Process(
            target=client,
            args=(args.host, args.port, args.duration, args.pipeline, args.keys, value,
                  args.get_ratio, index, results),
        )
        for index in range(args.clients)
    ]
    started = time.perf_counter()
    for process in processes:
        process.start()
    collected = [results.get() for _ in processes]
    for process in processes:
        process.join()
    elapsed = time.perf_counter() - started

    operations = sum(item[0] for item in collected)
    errors = sum(item[1] for item in collected)
    latencies = sorted(sample for item in collected for sample in item[2])
    if operations == 0 or not latencies:
        print("no operations completed", file=sys.stderr)
        return 1

    print("clients=%d pipeline=%d value_size=%d get_ratio=%.2f duration=%.1fs"
          % (args.clients, args.pipeline, args.value_size, args.get_ratio, elapsed))
    print("operations: %d" % operations)
    print("errors: %d" % errors)
    print("throughput: %.0f ops/s" % (operations / elapsed))
    print("batch latency ms: p50=%.2f p95=%.2f p99=%.2f max=%.2f" % (
        percentile(latencies, 0.50) * 1000, percentile(latencies, 0.95) * 1000,
        percentile(latencies, 0.99) * 1000, latencies[-1] * 1000))
    return 0 if errors == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
