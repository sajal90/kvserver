# kvserver

A small in-memory key-value server for Linux, written in C++17. Clients talk to it over
TCP with a plain-text protocol (`SET`, `GET`, `DEL`, ...). It serves many connections with
non-blocking sockets and one `epoll` loop per worker thread, and stores the data in a
sharded hash table written from scratch.

## Features

- One acceptor thread and N worker threads. Each worker runs its own `epoll` loop and
  owns its connections, so connection state needs no locks.
- Hash table written from scratch: 64 shards by default, each with its own
  readers-writer lock, separate chaining, growth at 75% load, and a random hash seed per
  process.
- Pipelining and partial reads: requests may arrive in any number of pieces, and many
  requests may arrive at once. Replies come back in request order.
- Backpressure: a client that never reads its replies cannot make the server buffer
  without limit.
- Limits: keys up to 256 bytes, values up to 64 KiB, a cap on simultaneous connections.
- Graceful shutdown on `SIGINT` and `SIGTERM`.
- Tests: 19 C++ unit tests and 24 integration tests over real sockets, a fuzzer and a
  load generator. All run under AddressSanitizer, UndefinedBehaviorSanitizer and
  ThreadSanitizer. CI builds with g++ 13, g++ 14 and clang 18 with `-Werror`.

## Quick start

You need `g++` (or `clang++`) with C++17, `make` and `python3`.

```sh
make                          # builds build/kvserver
./build/kvserver              # listens on 127.0.0.1:7878
```

In another terminal:

```sh
python3 tools/kvcli.py SET greeting hello world
python3 tools/kvcli.py GET greeting
python3 tools/kvcli.py STATS
python3 tools/kvcli.py                 # no arguments: type commands, one per line
python3 tools/smoke.py                 # quick health check
```

## Protocol

One request per line, one reply line per request.

| Request | Reply |
|---------|-------|
| `PING` | `PONG` |
| `SET key value` | `OK` |
| `GET key` | `VALUE value`, or `NOT_FOUND` |
| `DEL key` | `DELETED`, or `NOT_FOUND` |
| `STATS` | `STATS keys=N connections=N total_connections=N commands=N threads=N` |
| `QUIT` | `BYE`, then the server closes the connection |

Rules:

- A request ends with `\n`; a `\r` right before it is ignored. Command names are
  case-insensitive.
- A key is 1 to 256 bytes and has no spaces. A value is 1 to 65536 bytes: everything
  after the first space that follows the key, spaces included. Values cannot contain
  a newline.
- Errors are `ERR <reason>`: `unknown command`, `wrong number of arguments`,
  `key too long`, `value too large`, `empty command`. The connection stays open.
- A line longer than 66 KiB gets `ERR line too long` and the connection is closed. A
  connection over the limit gets `ERR too many connections` and is closed.

## Options

```
kvserver [--bind ADDRESS] [--port PORT] [--threads N] [--shards N] [--max-connections N]
```

| Option | Default | Meaning |
|--------|---------|---------|
| `-b, --bind` | `127.0.0.1` | IPv4 address to listen on |
| `-p, --port` | `7878` | TCP port; `0` picks a free one (the chosen port is printed) |
| `-t, --threads` | CPU threads | worker threads |
| `-s, --shards` | `64` | hash table shards |
| `-c, --max-connections` | `4096` | simultaneous connections |

There is no authentication. Leave it on `127.0.0.1` unless the network is trusted.

## How it works

```
                 +---------------------------+
   clients ----> | acceptor thread           |  accept4(), connection limit,
                 +-------------+-------------+  round-robin hand-over
                               | queue + eventfd wake-up
                 +-------------+-------------+
                 v                           v
         +---------------+           +---------------+
         | worker 0      |    ...    | worker N-1    |   one epoll loop each;
         | epoll + conns |           | epoll + conns |   a connection lives and
         +-------+-------+           +-------+-------+   dies in one worker
                 |                           |
                 +------------+--------------+
                              v
                 +---------------------------+
                 | Store: 64 shards          |   each shard: shared_mutex +
                 | (hash table from scratch) |   chained hash table
                 +---------------------------+
```

More detail, including the trade-offs, is in [docs/DESIGN.md](docs/DESIGN.md).

## Tests

```sh
make test         # unit tests + integration tests (real server, real sockets)
make asan-test    # the same under AddressSanitizer + UndefinedBehaviorSanitizer
make tsan-test    # the same under ThreadSanitizer
make lint         # ruff on the Python files
```

On Fedora the sanitizer runtimes are separate packages:
`sudo dnf install libasan libubsan libtsan`.

Tools (all talk to a running server):

```sh
python3 tools/fuzz.py --port 7878 --seconds 20        # random and hostile input
python3 tools/loadtest.py --port 7878 --clients 4 --duration 5 --pipeline 16
```

`tools/loadtest.py` prints throughput and batch latency. It is a Python client, so on a
fast machine the client can be the bottleneck. The numbers depend on your hardware; run
it yourself.

## Docker

```sh
docker build -t kvserver .
docker run --rm -p 7878:7878 kvserver
python3 tools/smoke.py
```

The image runs the server as an unprivileged user and listens on all interfaces inside
the container. CI builds the image and runs the smoke test against it.

## Layout

| Path | Contents |
|------|----------|
| `src/store.*` | the sharded hash table |
| `src/protocol.*` | request parsing and execution |
| `src/server.*` | acceptor, workers, epoll loops, connection handling |
| `src/main.cpp` | command line and signals |
| `tests/` | `unit_tests.cpp` (C++), `test_server.py` (integration) |
| `tools/` | `kvcli.py`, `smoke.py`, `loadtest.py`, `fuzz.py` |

## Limitations

- Linux only (`epoll`, `eventfd`) and IPv4 only.
- No persistence, authentication or TLS. No eviction and no memory limit: memory grows
  with the data.
- The protocol is line-based text, so values are single-line byte strings.
- A final request without a newline is ignored when the client disconnects.
