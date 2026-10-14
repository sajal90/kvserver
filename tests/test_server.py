"""Integration tests: start the real kvserver binary and talk to it over TCP.

Run from the repository root:  make integration     (or: make test)
Point KV_SERVER at another binary to test it instead (the Makefile does this for the
sanitizer builds and sets KV_SANITIZED=1).
"""

import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = os.environ.get("KV_SERVER", str(ROOT / "build" / "kvserver"))
SANITIZED = bool(os.environ.get("KV_SANITIZED"))
TIMEOUT = float(os.environ.get("KV_TIMEOUT", "30"))  # seconds, for every socket operation


class Client:
    """A blocking client with a line reader."""

    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=TIMEOUT)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buffer = b""

    def send(self, data):
        self.sock.sendall(data if isinstance(data, bytes) else data.encode("latin-1"))

    def readline(self):
        """Returns the next line without its newline, or None if the server closed."""
        while b"\n" not in self.buffer:
            try:
                chunk = self.sock.recv(1 << 16)
            except ConnectionResetError:
                return None
            if not chunk:
                return None
            self.buffer += chunk
        line, self.buffer = self.buffer.split(b"\n", 1)
        return line.decode("latin-1")

    def ask(self, line):
        self.send(line + "\n")
        return self.readline()

    def read_lines(self, count):
        return [self.readline() for _ in range(count)]

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class ServerProcess:
    """Runs kvserver on a free port and reads the port from its first output line."""

    def __init__(self, *args):
        if not os.path.exists(SERVER):
            raise RuntimeError("server binary %s not found; run `make` first" % SERVER)
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([SERVER, "--port", "0", *args], stdout=subprocess.PIPE,
                                     stderr=self.log, bufsize=0)
        first = self._first_line(timeout=20)
        match = re.search(r"listening on ([\d.]+):(\d+)", first)
        if not match:
            self.proc.kill()
            self.proc.wait()
            raise RuntimeError("unexpected first line %r; stderr: %s" % (first, self.stderr()))
        self.host = match.group(1)
        self.port = int(match.group(2))

    def _first_line(self, timeout):
        fd = self.proc.stdout.fileno()
        data = b""
        deadline = time.monotonic() + timeout
        while b"\n" not in data:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
                break
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            data += chunk
        return data.decode(errors="replace").strip()

    def connect(self):
        return Client(self.host, self.port)

    def stderr(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def rss_kib(self):
        with open("/proc/%d/status" % self.proc.pid) as status:
            return int(re.search(r"VmRSS:\s+(\d+) kB", status.read()).group(1))

    def close(self):
        """Releases the files this object holds. Call after stop()."""
        self.log.close()

    def stop(self, sig=signal.SIGTERM, timeout=20):
        """Signals the server, waits for it and returns its exit status."""
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        try:
            code = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("the server did not stop within %s seconds" % timeout) from None
        finally:
            self.proc.stdout.close()
        return code


def wait_until(condition, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if condition():
            return True
        time.sleep(0.02)
    return condition()


class SharedServerTest(unittest.TestCase):
    """Tests that can share one server (each uses its own keys)."""

    @classmethod
    def setUpClass(cls):
        cls.server = ServerProcess("--threads", "4")

    @classmethod
    def tearDownClass(cls):
        code = cls.server.stop()
        try:
            if code != 0:  # a sanitizer report or a crash ends up here
                raise AssertionError(
                    "server exited with status %s\n%s" % (code, cls.server.stderr()))
        finally:
            cls.server.close()

    def client(self):
        client = self.server.connect()
        self.addCleanup(client.close)
        return client

    # ------------------------------------------------------------ basic behaviour

    def test_basic_commands(self):
        c = self.client()
        self.assertEqual(c.ask("PING"), "PONG")
        self.assertEqual(c.ask("SET basic:name Sajal"), "OK")
        self.assertEqual(c.ask("GET basic:name"), "VALUE Sajal")
        self.assertEqual(c.ask("get basic:name"), "VALUE Sajal")
        self.assertEqual(c.ask("GET basic:missing"), "NOT_FOUND")
        self.assertEqual(c.ask("DEL basic:name"), "DELETED")
        self.assertEqual(c.ask("DEL basic:name"), "NOT_FOUND")

    def test_values_with_spaces_and_crlf_line_endings(self):
        c = self.client()
        self.assertEqual(c.ask("SET spaces:k hello  brave new world"), "OK")
        self.assertEqual(c.ask("GET spaces:k"), "VALUE hello  brave new world")
        c.send("SET crlf:k with crlf\r\nGET crlf:k\r\n")
        self.assertEqual(c.read_lines(2), ["OK", "VALUE with crlf"])

    def test_errors_do_not_close_the_connection(self):
        c = self.client()
        self.assertEqual(c.ask("FLY"), "ERR unknown command")
        self.assertEqual(c.ask("GET"), "ERR wrong number of arguments")
        self.assertEqual(c.ask("SET onlykey"), "ERR wrong number of arguments")
        self.assertEqual(c.ask(""), "ERR empty command")
        self.assertEqual(c.ask("GET " + "k" * 257), "ERR key too long")
        self.assertEqual(c.ask("PING"), "PONG")

    def test_quit_says_bye_and_closes(self):
        c = self.client()
        self.assertEqual(c.ask("QUIT"), "BYE")
        self.assertIsNone(c.readline())

    # ------------------------------------------------------------ framing

    def test_command_split_across_tcp_segments(self):
        c = self.client()
        for piece in ("SE", "T split:k ", "va", "lue", "\nGE", "T split:k\n"):
            c.send(piece)
            time.sleep(0.03)
        self.assertEqual(c.read_lines(2), ["OK", "VALUE value"])

    def test_pipelined_commands_are_answered_in_order(self):
        c = self.client()
        batch = []
        expected = []
        for i in range(1000):
            batch.append("SET pipe:%d val%d\n" % (i, i))
            batch.append("GET pipe:%d\n" % i)
            expected += ["OK", "VALUE val%d" % i]
        c.send("".join(batch))
        self.assertEqual(c.read_lines(len(expected)), expected)

    def test_largest_value_round_trips_and_larger_is_refused(self):
        c = self.client()
        biggest = "x" * (64 * 1024)
        self.assertEqual(c.ask("SET big:k " + biggest), "OK")
        self.assertEqual(c.ask("GET big:k"), "VALUE " + biggest)
        self.assertEqual(c.ask("SET big:k " + biggest + "y"), "ERR value too large")
        self.assertEqual(c.ask("GET big:k"), "VALUE " + biggest)
        self.assertEqual(c.ask("PING"), "PONG")

    def test_overlong_line_gets_an_error_and_the_connection_is_closed(self):
        c = self.client()
        try:
            c.send(b"A" * 100000)
        except OSError:
            pass  # the server may close before we finished sending
        self.assertEqual(c.readline(), "ERR line too long")
        self.assertIsNone(c.readline())

    # ------------------------------------------------------------ concurrency

    def test_many_concurrent_clients(self):
        failures = []

        def work(number):
            try:
                c = self.client()
                for i in range(150):
                    key = "conc:%d:%d" % (number, i)
                    if c.ask("SET %s v%d" % (key, i)) != "OK":
                        failures.append(("set", key))
                    if c.ask("GET " + key) != "VALUE v%d" % i:
                        failures.append(("get", key))
                    if i % 3 == 0 and c.ask("DEL " + key) != "DELETED":
                        failures.append(("del", key))
            except Exception as error:  # noqa: BLE001 - report any failure from the thread
                failures.append(repr(error))

        threads = [threading.Thread(target=work, args=(n,)) for n in range(24)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=120)
        self.assertEqual(failures, [])

    def test_contended_key_always_holds_one_of_the_written_values(self):
        written = [set() for _ in range(8)]

        def write(number):
            c = self.client()
            for i in range(200):
                value = "w%d-%d" % (number, i)
                written[number].add(value)
                self.assertEqual(c.ask("SET contended:k " + value), "OK")

        threads = [threading.Thread(target=write, args=(n,)) for n in range(8)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=120)
        final = self.client().ask("GET contended:k")
        self.assertTrue(final.startswith("VALUE "), final)
        self.assertIn(final[len("VALUE "):], set().union(*written))

    # ------------------------------------------------------------ slow and broken clients

    def test_client_that_does_not_read_gets_every_reply_in_order_later(self):
        c = self.client()
        big = "b" * 60000
        self.assertEqual(c.ask("SET slow:k " + big), "OK")
        flood = self.client()
        count = 1000  # about 60 MB of replies, far more than the socket buffers hold
        flood.send("GET slow:k\n" * count)
        time.sleep(0.5)
        self.assertEqual(c.ask("PING"), "PONG")  # other clients are not held up meanwhile
        for _ in range(count):
            self.assertEqual(flood.readline(), "VALUE " + big)
        self.assertEqual(flood.ask("PING"), "PONG")

    @unittest.skipIf(SANITIZED, "sanitizers change the memory footprint")
    def test_server_memory_stays_bounded_when_a_client_never_reads(self):
        c = self.client()
        self.assertEqual(c.ask("SET mem:k " + "m" * 60000), "OK")
        before = self.server.rss_kib()
        flood = self.client()
        flood.send("GET mem:k\n" * 4000)  # 240 MB of replies if they were all buffered
        time.sleep(1.0)
        growth_mib = (self.server.rss_kib() - before) / 1024
        self.assertLess(growth_mib, 32, "server buffered %.0f MiB for a client that reads nothing"
                        % growth_mib)
        self.assertEqual(c.ask("PING"), "PONG")

    def test_client_that_disconnects_with_replies_pending(self):
        c = self.client()
        self.assertEqual(c.ask("SET gone:k " + "g" * 60000), "OK")
        before = self.stat(c, "total_connections")
        rude = self.client()
        rude.send("GET gone:k\n" * 2000)
        time.sleep(0.2)
        # RST instead of a polite close
        rude.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        rude.close()
        self.assertEqual(c.ask("PING"), "PONG")
        self.assertGreater(self.stat(c, "total_connections"), before)
        # the dropped connection is cleaned up: only `c` is left
        self.assertTrue(wait_until(lambda: self.stat(c, "connections") == 1), "connection leaked")

    @staticmethod
    def stat(client, name):
        reply = client.ask("STATS")
        return int(re.search(r"\b%s=(\d+)" % name, reply).group(1))

    # ------------------------------------------------------------ tools

    def test_smoke_script(self):
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "smoke.py"), "--host", self.server.host,
             "--port", str(self.server.port)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("smoke test passed", result.stdout)

    def test_command_line_client(self):
        base = [sys.executable, str(ROOT / "tools" / "kvcli.py"), "--host", self.server.host,
                "--port", str(self.server.port)]
        piped = subprocess.run(base, input="SET cli:k two words\nGET cli:k\nQUIT\n",
                               capture_output=True, text=True, timeout=60)
        self.assertEqual(piped.returncode, 0, piped.stderr)
        self.assertEqual(piped.stdout, "OK\nVALUE two words\nBYE\n")
        single = subprocess.run(base + ["GET", "cli:k"], capture_output=True, text=True, timeout=60)
        self.assertEqual(single.stdout, "VALUE two words\n")

    def test_random_garbage_does_not_hurt_the_server(self):
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "fuzz.py"), "--host", self.server.host,
             "--port", str(self.server.port), "--seconds", "3", "--seed", "7"],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIsNone(self.server.proc.poll(), "the server died")
        c = self.client()
        self.assertEqual(c.ask("PING"), "PONG")

    def test_load_generator_runs_without_errors(self):
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "loadtest.py"), "--port", str(self.server.port),
             "--clients", "2", "--duration", "1", "--pipeline", "8", "--keys", "500"],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("errors: 0", result.stdout)
        self.assertIn("ops/s", result.stdout)


class DedicatedServerTest(unittest.TestCase):
    """Tests that need their own server process (options, exact counters, shutdown)."""

    def start(self, *args):
        server = ServerProcess(*args)

        def cleanup():
            if server.proc.poll() is None:
                server.stop()
            server.close()

        self.addCleanup(cleanup)
        return server

    def test_stats_counters(self):
        server = self.start("--threads", "2")
        c = server.connect()
        self.addCleanup(c.close)
        for i in range(3):
            self.assertEqual(c.ask("SET stats:%d v" % i), "OK")
        self.assertEqual(
            c.ask("STATS"), "STATS keys=3 connections=1 total_connections=1 commands=4 threads=2")

    def test_a_single_worker_thread_serves_many_clients(self):
        server = self.start("--threads", "1")
        clients = [server.connect() for _ in range(10)]
        for c in clients:
            self.addCleanup(c.close)
        for round_number in range(20):
            for number, c in enumerate(clients):
                key = "single:%d" % number
                self.assertEqual(c.ask("SET %s %d" % (key, round_number)), "OK")
                self.assertEqual(c.ask("GET " + key), "VALUE %d" % round_number)

    def test_connection_limit(self):
        server = self.start("--threads", "1", "--max-connections", "2")
        first, second = server.connect(), server.connect()
        for c in (first, second):
            self.addCleanup(c.close)
            self.assertEqual(c.ask("PING"), "PONG")
        third = server.connect()
        self.addCleanup(third.close)
        self.assertEqual(third.readline(), "ERR too many connections")
        self.assertIsNone(third.readline())
        first.close()

        def can_connect_again():
            c = server.connect()
            try:
                return c.ask("PING") == "PONG"
            finally:
                c.close()

        self.assertTrue(wait_until(can_connect_again), "a freed slot was never reused")

    def test_sigterm_stops_the_server_cleanly_and_closes_connections(self):
        server = self.start("--threads", "2")
        idle = server.connect()
        half_sent = server.connect()
        self.addCleanup(idle.close)
        self.addCleanup(half_sent.close)
        half_sent.send("SET unfinished no-newline-yet")
        self.assertEqual(idle.ask("PING"), "PONG")
        started = time.monotonic()
        self.assertEqual(server.stop(signal.SIGTERM), 0, server.stderr())
        self.assertLess(time.monotonic() - started, 10)
        self.assertIsNone(idle.readline())
        self.assertIsNone(half_sent.readline())
        self.assertIn("stopped", server.stderr())

    def test_sigint_also_stops_the_server(self):
        server = self.start()
        self.assertEqual(server.stop(signal.SIGINT), 0, server.stderr())

    def test_command_line_errors(self):
        def run(*args):
            return subprocess.run([SERVER, *args], capture_output=True, text=True, timeout=30)

        result = run("--help")
        self.assertEqual(result.returncode, 0)
        self.assertIn("Usage", result.stdout)
        for bad in (["--port", "99999"], ["--port", "-1"], ["--threads", "0"], ["--shards", "x"],
                    ["--max-connections", "0"], ["--nonsense"], ["stray-argument"]):
            result = run(*bad)
            self.assertEqual(result.returncode, 2, (bad, result.stderr))
        result = run("--bind", "999.1.1.1", "--port", "0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("invalid IPv4 address", result.stderr)

    def test_port_already_in_use(self):
        first = self.start()
        result = subprocess.run([SERVER, "--port", str(first.port)], capture_output=True,
                                text=True, timeout=30)
        self.assertEqual(result.returncode, 1)
        self.assertIn("bind", result.stderr)


if __name__ == "__main__":
    unittest.main()
