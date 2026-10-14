# Design notes

## Goals and non-goals

Goals: a correct, readable server that shows how a Linux network service is built:
non-blocking I/O with epoll, multithreading, a hash table, bounded memory, clean
shutdown, and tests that run under the sanitizers.

Non-goals: persistence, replication, authentication, TLS, a binary protocol, beating
Redis.

## Threading model

There is one acceptor thread (the main thread) and N worker threads. The acceptor only
calls `accept4()`, checks the connection limit, sets `TCP_NODELAY` and hands the socket
to a worker, round-robin. The hand-over is a mutex-protected vector plus a write to the
worker's `eventfd`, which wakes the worker's `epoll_wait`.

Each worker has its own epoll instance and owns its connections for their whole life.
Because a connection never moves between threads, its buffers need no locking. The only
shared mutable state is the hash table and a few atomic counters.

Alternative that was considered: one epoll thread that parses requests and a pool of
threads that execute them. That needs a hand-off for every request and extra work to keep
the replies of one connection in order. With one epoll loop per worker the order is free.

## Connection handling

epoll is level-triggered. A connection is in one of two states:

- **Reading** (`EPOLLIN`): wait for requests.
- **Writing** (`EPOLLOUT`): replies are queued and the socket is full; do not read.

For every `recv` the worker appends the bytes to the connection's input buffer, runs
every complete line through the protocol, appends the replies to the output buffer and
tries to `send` them at once. If the socket cannot take everything, the connection
switches to the Writing state until the socket is writable again.

## Memory is bounded per connection

- Input: at most one partial line (66 KiB) plus one read chunk (16 KiB).
- Output: the server stops executing requests while 256 KiB of replies are unsent, and
  stops reading while the socket is full. So a client that pipelines `GET` for a 60 KB
  value thousands of times and never reads cannot make the server buffer more than about
  320 KiB for that connection. When the client reads again, the remaining requests are
  executed.
- `tests/test_server.py` checks this: a client sends 4000 such requests and the server's
  resident memory may grow by less than 32 MiB (it would grow by about 240 MB otherwise).
- The input buffer remembers how far it has already searched for a newline, so a client
  that trickles one byte at a time cannot make the server rescan the same bytes again and
  again.

## Protocol

Line-based text. Exactly one reply line per request line, which makes pipelining and
testing simple. Limits (key 256 B, value 64 KiB, line 66 KiB) are enforced before any
large allocation. A line longer than the limit gets an error and the connection is
closed, because there is no way to find the next request boundary reliably.

## The hash table

- `Store` splits the keys over 64 shards (configurable). Each shard has its own
  `std::shared_mutex`, so readers of a shard run in parallel and threads working on
  different shards never wait for each other.
- Each shard is a chained hash table: an array of buckets, each a singly linked list. It
  doubles the bucket array when the load reaches 75% and relinks the existing nodes
  instead of copying them.
- Hash: 64-bit FNV-1a with a random per-process seed, so an attacker cannot prepare keys
  that all collide. The shard is chosen from the high bits of the hash, the bucket from
  the low bits.
- Shards are aligned to 64 bytes so that neighbouring locks do not share a cache line.
- Lists are freed in a loop, not by recursive destructors.
- `GET` copies the value into the reply buffer while holding the shard lock, once.

## Shutdown

`SIGINT` or `SIGTERM` makes the signal handler write to an `eventfd` (the only
async-signal-safe thing it does). The acceptor wakes up, sets a stop flag, wakes every
worker, and joins them. Workers close their connections on the way out. The process
exits with status 0, which the tests check; under the sanitizers that also means no
leaks were found.

## Testing

- Unit tests (C++): hash vectors, hash table against `std::unordered_map` under 200,000
  random operations, growth, concurrency, and every protocol rule including a fuzz-style
  check that each input line yields exactly one reply line.
- Integration tests (Python): the real binary on a free port: partial commands, pipelining
  with 2000 requests, the size limits, concurrent clients, clients that do not read or
  disconnect abruptly, the connection limit, `SIGTERM`, bad options.
- `tools/fuzz.py` sends random and hostile input for as long as you like.
- The same suites run under AddressSanitizer + UndefinedBehaviorSanitizer and under
  ThreadSanitizer (`make asan-test`, `make tsan-test`).
- The tests themselves were checked by breaking the server and the hash table on purpose
  in twelve different ways; each breakage made a test fail.

## Known limitations and ideas

- No persistence or eviction; no memory limit.
- One lock per shard: a very hot key still serializes writers of its shard.
- `STATS` walks all shards to count keys.
- Possible next steps: TTLs, an LRU eviction policy, `epoll` edge-triggered mode with
  `EPOLLEXCLUSIVE` accept, a binary protocol, a benchmark against Redis.
