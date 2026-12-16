#!/usr/bin/env python3
"""Integration tests for redis-c.

Standard library only: talks RESP over raw sockets to a freshly started
server binary. Run with:

    python3 tests/test_server.py --binary ./redis-c
"""

import argparse
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

BINARY = "./redis-c"


# ---------------------------------------------------------------------------
# Tiny RESP client


class ReplyError(Exception):
    """An error reply (-ERR ...). Returned, not raised, by Client.call."""

    def __eq__(self, other):
        return isinstance(other, ReplyError) and str(self) == str(other)

    def __hash__(self):
        return hash(str(self))


def encode(*args):
    out = [b"*%d\r\n" % len(args)]
    for a in args:
        if not isinstance(a, bytes):
            a = str(a).encode()
        out.append(b"$%d\r\n%s\r\n" % (len(a), a))
    return b"".join(out)


class Client:
    def __init__(self, port, timeout=10):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.buf = b""

    def close(self):
        self.sock.close()

    def send_raw(self, data):
        self.sock.sendall(data)

    def call(self, *args):
        self.send_raw(encode(*args))
        return self.read_reply()

    def _fill(self):
        chunk = self.sock.recv(1 << 16)
        if not chunk:
            raise ConnectionError("connection closed by server")
        self.buf += chunk

    def _line(self):
        while b"\r\n" not in self.buf:
            self._fill()
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def read_reply(self):
        line = self._line()
        kind, rest = line[:1], line[1:]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            return ReplyError(rest.decode())
        if kind == b":":
            return int(rest)
        if kind == b"$":
            n = int(rest)
            if n < 0:
                return None
            while len(self.buf) < n + 2:
                self._fill()
            data, self.buf = self.buf[:n], self.buf[n + 2 :]
            return data.decode("utf-8", "surrogateescape")
        if kind == b"*":
            n = int(rest)
            if n < 0:
                return None
            return [self.read_reply() for _ in range(n)]
        raise AssertionError("bad reply line: %r" % line)

    def is_closed(self, wait=2.0):
        """True if the server closed the connection (after draining replies)."""
        self.sock.settimeout(wait)
        try:
            while True:
                chunk = self.sock.recv(1 << 16)
                if not chunk:
                    return True
        except (ConnectionResetError, BrokenPipeError):
            return True
        except socket.timeout:
            return False


# ---------------------------------------------------------------------------
# Server process management


class ServerProcess:
    def __init__(self, workdir, *extra_args):
        self.workdir = workdir
        self.args = [BINARY, "--port", "0", "--dir", workdir, *extra_args]
        self.proc = None
        self.port = None
        self.output = []

    def start(self, expect_failure=False):
        self.output = []
        self.proc = subprocess.Popen(
            self.args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        )
        ready = threading.Event()

        def drain():
            for line in self.proc.stdout:
                self.output.append(line)
                m = re.search(r"Ready to accept connections on .*:(\d+) ", line)
                if m:
                    self.port = int(m.group(1))
                    ready.set()
            ready.set()

        self.reader = threading.Thread(target=drain, daemon=True)
        self.reader.start()
        ready.wait(15)
        if expect_failure:
            self.proc.wait(10)
            self._reap()
            return self.proc.returncode
        if self.port is None:
            raise RuntimeError("server failed to start:\n" + "".join(self.output))
        return 0

    def client(self):
        return Client(self.port)

    def stop(self, sig=signal.SIGTERM):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(sig)
            self.proc.wait(15)
        self._reap()
        return self.proc.returncode

    def _reap(self):
        self.reader.join(5)
        self.proc.stdout.close()

    def alive(self):
        return self.proc.poll() is None

    def log(self):
        return "".join(self.output)


class ServerTestCase(unittest.TestCase):
    """Starts one server per test class; FLUSHALL before every test."""

    server_args = ()

    @classmethod
    def setUpClass(cls):
        cls.workdir = tempfile.mkdtemp(prefix="redis-c-test-")
        cls.server = ServerProcess(cls.workdir, *cls.server_args)
        cls.server.start()

    @classmethod
    def tearDownClass(cls):
        code = cls.server.stop()
        shutil.rmtree(cls.workdir, ignore_errors=True)
        if code != 0:
            raise AssertionError("server exited with %s:\n%s" % (code, cls.server.log()))

    def setUp(self):
        self.r = self.server.client()
        self.assertEqual(self.r.call("FLUSHALL"), "OK")

    def tearDown(self):
        self.r.close()
        self.assertTrue(self.server.alive(), "server died:\n" + self.server.log())

    def assertError(self, reply, prefix):
        self.assertIsInstance(reply, ReplyError, reply)
        self.assertTrue(str(reply).startswith(prefix), str(reply))


# ---------------------------------------------------------------------------
# Commands


class StringTests(ServerTestCase):
    def test_ping_echo(self):
        self.assertEqual(self.r.call("PING"), "PONG")
        self.assertEqual(self.r.call("ping", "hi"), "hi")
        self.assertEqual(self.r.call("ECHO", "hello world"), "hello world")

    def test_set_get(self):
        self.assertIsNone(self.r.call("GET", "k"))
        self.assertEqual(self.r.call("SET", "k", "v"), "OK")
        self.assertEqual(self.r.call("GET", "k"), "v")
        self.assertEqual(self.r.call("SET", "k", ""), "OK")
        self.assertEqual(self.r.call("GET", "k"), "")
        binary = b"\x00\r\n\xff"
        self.assertEqual(self.r.call("SET", "b", binary), "OK")
        self.assertEqual(self.r.call("GET", "b").encode("utf-8", "surrogateescape"), binary)

    def test_set_options(self):
        self.assertEqual(self.r.call("SET", "k", "1", "NX"), "OK")
        self.assertIsNone(self.r.call("SET", "k", "2", "NX"))
        self.assertEqual(self.r.call("GET", "k"), "1")
        self.assertIsNone(self.r.call("SET", "missing", "x", "XX"))
        self.assertEqual(self.r.call("EXISTS", "missing"), 0)
        self.assertEqual(self.r.call("SET", "k", "3", "XX", "GET"), "1")
        self.assertEqual(self.r.call("SET", "k", "4", "EX", "100"), "OK")
        self.assertTrue(95 <= self.r.call("TTL", "k") <= 100)
        self.assertEqual(self.r.call("SET", "k", "5", "KEEPTTL"), "OK")
        self.assertTrue(self.r.call("TTL", "k") > 0)
        self.assertEqual(self.r.call("SET", "k", "6"), "OK")
        self.assertEqual(self.r.call("TTL", "k"), -1)
        self.assertError(self.r.call("SET", "k", "v", "EX", "0"), "ERR invalid expire time")
        self.assertError(self.r.call("SET", "k", "v", "EX", "abc"), "ERR value is not an integer")
        self.assertError(self.r.call("SET", "k", "v", "NX", "XX"), "ERR syntax error")
        self.assertError(self.r.call("SET", "k", "v", "EX", "10", "PX", "10"), "ERR syntax error")

    def test_incr_family(self):
        self.assertEqual(self.r.call("INCR", "n"), 1)
        self.assertEqual(self.r.call("INCRBY", "n", "41"), 42)
        self.assertEqual(self.r.call("DECR", "n"), 41)
        self.assertEqual(self.r.call("DECRBY", "n", "50"), -9)
        self.r.call("SET", "n", str(2**63 - 1))
        self.assertError(self.r.call("INCR", "n"), "ERR increment or decrement would overflow")
        self.r.call("SET", "s", "abc")
        self.assertError(self.r.call("INCR", "s"), "ERR value is not an integer")
        self.r.call("SET", "s", " 1")
        self.assertError(self.r.call("INCR", "s"), "ERR value is not an integer")

    def test_incr_keeps_ttl(self):
        self.r.call("SET", "n", "1", "EX", "100")
        self.r.call("INCR", "n")
        self.assertTrue(self.r.call("TTL", "n") > 0)

    def test_mset_mget(self):
        self.assertEqual(self.r.call("MSET", "a", "1", "b", "2"), "OK")
        self.r.call("LPUSH", "l", "x")
        self.assertEqual(self.r.call("MGET", "a", "b", "nope", "l"), ["1", "2", None, None])
        self.assertError(self.r.call("MSET", "a", "1", "b"), "ERR wrong number of arguments")


class KeyTests(ServerTestCase):
    def test_del_exists_type(self):
        self.r.call("SET", "s", "v")
        self.r.call("RPUSH", "l", "a")
        self.r.call("SADD", "st", "a")
        self.r.call("HSET", "h", "f", "v")
        self.r.call("ZADD", "z", "1", "a")
        types = {k: self.r.call("TYPE", k) for k in ["s", "l", "st", "h", "z", "none"]}
        self.assertEqual(
            types, {"s": "string", "l": "list", "st": "set", "h": "hash", "z": "zset", "none": "none"}
        )
        self.assertEqual(self.r.call("EXISTS", "s", "s", "none"), 2)
        self.assertEqual(self.r.call("DEL", "s", "l", "none"), 2)
        self.assertEqual(self.r.call("DBSIZE"), 3)

    def test_keys_glob(self):
        self.r.call("MSET", "hello", "1", "hallo", "1", "hxllo", "1", "hllo", "1", "heeeello", "1")
        keys = lambda p: sorted(self.r.call("KEYS", p))
        self.assertEqual(keys("h?llo"), ["hallo", "hello", "hxllo"])
        self.assertEqual(keys("h*llo"), ["hallo", "heeeello", "hello", "hllo", "hxllo"])
        self.assertEqual(keys("h[ae]llo"), ["hallo", "hello"])
        self.assertEqual(keys("h[^e]llo"), ["hallo", "hxllo"])
        self.assertEqual(keys("h[a-b]llo"), ["hallo"])
        self.assertEqual(len(keys("*")), 5)
        # Pathological pattern must not hang (linear-time matcher).
        self.r.call("SET", "a" * 100, "1")
        self.assertEqual(self.r.call("KEYS", "a*" * 50 + "b"), [])

    def test_expire_ttl_persist(self):
        self.assertEqual(self.r.call("EXPIRE", "missing", "10"), 0)
        self.assertEqual(self.r.call("TTL", "missing"), -2)
        self.r.call("SET", "k", "v")
        self.assertEqual(self.r.call("TTL", "k"), -1)
        self.assertEqual(self.r.call("EXPIRE", "k", "100"), 1)
        self.assertTrue(99 <= self.r.call("TTL", "k") <= 100)
        self.assertTrue(98000 <= self.r.call("PTTL", "k") <= 100000)
        self.assertEqual(self.r.call("PERSIST", "k"), 1)
        self.assertEqual(self.r.call("PERSIST", "k"), 0)
        self.assertEqual(self.r.call("TTL", "k"), -1)
        self.assertEqual(self.r.call("PEXPIREAT", "k", str(int(time.time() * 1000) + 50000)), 1)
        self.assertTrue(self.r.call("TTL", "k") > 40)
        self.assertEqual(self.r.call("EXPIRE", "k", "-1"), 1)  # past deadline deletes
        self.assertEqual(self.r.call("EXISTS", "k"), 0)

    def test_lazy_expiry(self):
        self.r.call("SET", "k", "v", "PX", "50")
        self.r.call("RPUSH", "l", "a")
        self.r.call("PEXPIRE", "l", "50")
        time.sleep(0.15)
        self.assertIsNone(self.r.call("GET", "k"))
        self.assertEqual(self.r.call("TTL", "k"), -2)
        # An expired key of another type must not cause WRONGTYPE.
        self.assertEqual(self.r.call("SET", "l", "now a string"), "OK")

    def test_active_expiry(self):
        for i in range(500):
            self.r.call("SET", "tmp:%d" % i, "v", "PX", "50")
        self.r.call("SET", "keep", "v")
        # DBSIZE does not trigger lazy expiry: only the background cycle can
        # bring it down.
        deadline = time.time() + 5
        while time.time() < deadline and self.r.call("DBSIZE") > 1:
            time.sleep(0.1)
        self.assertEqual(self.r.call("DBSIZE"), 1)


class CollectionTests(ServerTestCase):
    def test_hashes(self):
        self.assertEqual(self.r.call("HSET", "h", "a", "1", "b", "2"), 2)
        self.assertEqual(self.r.call("HSET", "h", "a", "10", "c", "3"), 1)
        self.assertEqual(self.r.call("HGET", "h", "a"), "10")
        self.assertIsNone(self.r.call("HGET", "h", "zz"))
        self.assertEqual(self.r.call("HLEN", "h"), 3)
        self.assertEqual(self.r.call("HEXISTS", "h", "b"), 1)
        all_ = self.r.call("HGETALL", "h")
        self.assertEqual(dict(zip(all_[::2], all_[1::2])), {"a": "10", "b": "2", "c": "3"})
        self.assertEqual(self.r.call("HDEL", "h", "a", "b", "c", "nope"), 3)
        self.assertEqual(self.r.call("EXISTS", "h"), 0)
        self.assertEqual(self.r.call("HGETALL", "h"), [])
        self.assertError(self.r.call("HSET", "h", "a"), "ERR wrong number of arguments")
        self.assertError(self.r.call("HSET", "h", "a", "1", "b"), "ERR wrong number of arguments")

    def test_lists(self):
        self.assertEqual(self.r.call("RPUSH", "l", "a", "b", "c"), 3)
        self.assertEqual(self.r.call("LPUSH", "l", "z", "y"), 5)
        self.assertEqual(self.r.call("LRANGE", "l", "0", "-1"), ["y", "z", "a", "b", "c"])
        self.assertEqual(self.r.call("LRANGE", "l", "-2", "-1"), ["b", "c"])
        self.assertEqual(self.r.call("LRANGE", "l", "1", "100"), ["z", "a", "b", "c"])
        self.assertEqual(self.r.call("LRANGE", "l", "-100", "0"), ["y"])
        self.assertEqual(self.r.call("LRANGE", "l", "3", "1"), [])
        self.assertEqual(self.r.call("LRANGE", "l", "10", "20"), [])
        self.assertEqual(self.r.call("LLEN", "l"), 5)
        self.assertEqual(self.r.call("LPOP", "l"), "y")
        self.assertEqual(self.r.call("RPOP", "l"), "c")
        self.assertEqual(self.r.call("LPOP", "l", "2"), ["z", "a"])
        self.assertEqual(self.r.call("RPOP", "l", "10"), ["b"])
        self.assertEqual(self.r.call("EXISTS", "l"), 0)
        self.assertIsNone(self.r.call("LPOP", "l"))
        self.assertIsNone(self.r.call("LPOP", "l", "1"))
        self.assertError(self.r.call("LPOP", "l", "-1"), "ERR value is out of range")

    def test_sets(self):
        self.assertEqual(self.r.call("SADD", "s", "a", "b", "c", "a"), 3)
        self.assertEqual(self.r.call("SADD", "s", "a"), 0)
        self.assertEqual(self.r.call("SCARD", "s"), 3)
        self.assertEqual(self.r.call("SISMEMBER", "s", "b"), 1)
        self.assertEqual(self.r.call("SISMEMBER", "s", "x"), 0)
        self.assertEqual(sorted(self.r.call("SMEMBERS", "s")), ["a", "b", "c"])
        self.assertEqual(self.r.call("SREM", "s", "a", "x"), 1)
        popped = self.r.call("SPOP", "s")
        self.assertIn(popped, ["b", "c"])
        self.assertEqual(len(self.r.call("SPOP", "s", "5")), 1)
        self.assertEqual(self.r.call("EXISTS", "s"), 0)
        self.assertIsNone(self.r.call("SPOP", "s"))
        self.assertEqual(self.r.call("SPOP", "s", "3"), [])

    def test_spop_is_random_and_complete(self):
        members = [str(i) for i in range(200)]
        self.r.call("SADD", "s", *members)
        popped = [self.r.call("SPOP", "s") for _ in range(200)]
        self.assertEqual(sorted(popped), sorted(members))

    def test_sorted_sets(self):
        self.assertEqual(self.r.call("ZADD", "z", "1", "a", "2", "b", "1.5", "c"), 3)
        self.assertEqual(self.r.call("ZADD", "z", "3", "a"), 0)  # update
        self.assertEqual(self.r.call("ZRANGE", "z", "0", "-1"), ["c", "b", "a"])
        self.assertEqual(
            self.r.call("ZRANGE", "z", "0", "-1", "WITHSCORES"), ["c", "1.5", "b", "2", "a", "3"]
        )
        self.assertEqual(self.r.call("ZSCORE", "z", "c"), "1.5")
        self.assertIsNone(self.r.call("ZSCORE", "z", "nope"))
        self.assertEqual(self.r.call("ZCARD", "z"), 3)
        # Ties are ordered by member.
        self.r.call("ZADD", "t", "1", "b", "1", "a", "1", "c")
        self.assertEqual(self.r.call("ZRANGE", "t", "0", "-1"), ["a", "b", "c"])

    def test_zadd_flags(self):
        self.r.call("ZADD", "z", "10", "a")
        self.assertEqual(self.r.call("ZADD", "z", "NX", "20", "a", "5", "b"), 1)
        self.assertEqual(self.r.call("ZSCORE", "z", "a"), "10")
        self.assertEqual(self.r.call("ZADD", "z", "XX", "20", "a", "5", "new"), 0)
        self.assertEqual(self.r.call("ZSCORE", "z", "a"), "20")
        self.assertIsNone(self.r.call("ZSCORE", "z", "new"))
        self.assertEqual(self.r.call("ZADD", "z", "GT", "CH", "15", "a", "30", "b"), 1)
        self.assertEqual(self.r.call("ZSCORE", "z", "a"), "20")
        self.assertEqual(self.r.call("ZSCORE", "z", "b"), "30")
        self.assertEqual(self.r.call("ZADD", "z", "LT", "CH", "1", "a"), 1)
        self.assertEqual(self.r.call("ZADD", "nokey", "XX", "1", "a"), 0)
        self.assertEqual(self.r.call("EXISTS", "nokey"), 0)
        self.assertError(self.r.call("ZADD", "z", "NX", "XX", "1", "a"), "ERR XX and NX")
        self.assertError(self.r.call("ZADD", "z", "GT", "LT", "1", "a"), "ERR GT, LT")
        self.assertError(self.r.call("ZADD", "z", "1", "a", "nan", "b"), "ERR value is not a valid float")
        self.assertError(self.r.call("ZADD", "z", "1"), "ERR wrong number of arguments")

    def test_zadd_is_atomic_on_bad_score(self):
        self.assertError(self.r.call("ZADD", "z", "1", "a", "x", "b"), "ERR value is not a valid float")
        self.assertEqual(self.r.call("EXISTS", "z"), 0)

    def test_zpopmin(self):
        self.r.call("ZADD", "z", "3", "c", "1", "a", "2", "b", "-inf", "low", "0.1", "x")
        self.assertEqual(self.r.call("ZPOPMIN", "z"), ["low", "-inf"])
        self.assertEqual(self.r.call("ZPOPMIN", "z", "2"), ["x", "0.1", "a", "1"])
        self.assertEqual(self.r.call("ZPOPMIN", "z", "10"), ["b", "2", "c", "3"])
        self.assertEqual(self.r.call("EXISTS", "z"), 0)
        self.assertEqual(self.r.call("ZPOPMIN", "z"), [])

    def test_score_formatting(self):
        self.r.call("ZADD", "z", "1.1", "a", "0.30000000000000004", "b", "1e100", "c", "+inf", "d")
        self.assertEqual(self.r.call("ZSCORE", "z", "a"), "1.1")
        self.assertEqual(self.r.call("ZSCORE", "z", "b"), "0.30000000000000004")
        self.assertEqual(float(self.r.call("ZSCORE", "z", "c")), 1e100)
        self.assertEqual(self.r.call("ZSCORE", "z", "d"), "inf")


class ErrorTests(ServerTestCase):
    def test_wrongtype(self):
        self.r.call("SET", "s", "v")
        self.r.call("RPUSH", "l", "x")
        wt = "WRONGTYPE"
        for args in [
            ("LPUSH", "s", "x"), ("RPOP", "s"), ("LRANGE", "s", "0", "1"), ("SADD", "s", "x"),
            ("SMEMBERS", "s"), ("HSET", "s", "f", "v"), ("HGET", "s", "f"), ("ZADD", "s", "1", "a"),
            ("ZPOPMIN", "s"), ("GET", "l"), ("INCR", "l"), ("SET", "l", "v", "GET"),
        ]:
            self.assertError(self.r.call(*args), wt)
        self.assertEqual(self.r.call("GET", "s"), "v")  # unchanged
        self.assertEqual(self.r.call("SET", "l", "plain"), "OK")  # SET overwrites any type

    def test_unknown_and_arity(self):
        self.assertError(self.r.call("NOPE"), "ERR unknown command 'NOPE'")
        self.assertError(self.r.call("GET"), "ERR wrong number of arguments for 'get' command")
        self.assertError(self.r.call("GET", "a", "b"), "ERR wrong number of arguments")
        self.assertError(self.r.call("PING", "a", "b"), "ERR wrong number of arguments")
        self.assertEqual(self.r.call("get", "a"), None)  # case-insensitive

    def test_config_and_info(self):
        self.assertEqual(self.r.call("CONFIG", "GET", "appendonly"), ["appendonly", "yes"])
        self.assertEqual(self.r.call("CONFIG", "GET", "nope"), [])
        info = self.r.call("INFO")
        self.assertIn("multiplexing_api:", info)
        self.assertIn("connected_clients:", info)


# ---------------------------------------------------------------------------
# Protocol / networking


class ProtocolTests(ServerTestCase):
    def test_pipelining(self):
        n = 1000
        payload = b"".join(encode("INCR", "counter") for _ in range(n))
        payload += encode("GET", "counter")
        self.r.send_raw(payload)
        replies = [self.r.read_reply() for _ in range(n + 1)]
        self.assertEqual(replies[:n], list(range(1, n + 1)))
        self.assertEqual(replies[n], str(n))

    def test_byte_by_byte(self):
        frame = encode("SET", "key", "a value split into single bytes") + encode("GET", "key")
        for i in range(len(frame)):
            self.r.send_raw(frame[i : i + 1])
            if i % 7 == 0:
                time.sleep(0.001)
        self.assertEqual(self.r.read_reply(), "OK")
        self.assertEqual(self.r.read_reply(), "a value split into single bytes")

    def test_inline_commands(self):
        self.r.send_raw(b"PING\r\n")
        self.assertEqual(self.r.read_reply(), "PONG")
        self.r.send_raw(b"SET  inline   value\n")
        self.assertEqual(self.r.read_reply(), "OK")
        self.r.send_raw(b"\r\nGET inline\r\n")  # blank lines are ignored
        self.assertEqual(self.r.read_reply(), "value")

    def test_large_value(self):
        big = os.urandom(8 * 1024 * 1024)
        self.assertEqual(self.r.call("SET", "big", big), "OK")
        self.assertEqual(self.r.call("GET", "big").encode("utf-8", "surrogateescape"), big)

    def test_empty_multibulk_is_noop(self):
        self.r.send_raw(b"*0\r\n*-1\r\n" + encode("PING"))
        self.assertEqual(self.r.read_reply(), "PONG")

    def assertProtocolError(self, raw, fragment):
        c = self.server.client()
        try:
            c.send_raw(raw)
            reply = c.read_reply()
            self.assertError(reply, "ERR Protocol error")
            self.assertIn(fragment, str(reply))
            self.assertTrue(c.is_closed(), "server should close after a protocol error")
        finally:
            c.close()
        self.assertEqual(self.r.call("PING"), "PONG")  # server unaffected

    def test_negative_bulk_length(self):
        self.assertProtocolError(b"*1\r\n$-5\r\n", "invalid bulk length")

    def test_huge_bulk_length(self):
        self.assertProtocolError(b"*1\r\n$99999999999\r\n", "invalid bulk length")

    def test_huge_multibulk_length(self):
        self.assertProtocolError(b"*99999999\r\n", "invalid multibulk length")

    def test_garbage_lengths(self):
        self.assertProtocolError(b"*abc\r\n", "invalid multibulk length")
        self.assertProtocolError(b"*1\r\n$3x\r\nfoo\r\n", "invalid bulk length")

    def test_expected_dollar(self):
        self.assertProtocolError(b"*1\r\n:5\r\n", "expected '$'")

    def test_bad_bulk_terminator(self):
        self.assertProtocolError(b"*1\r\n$3\r\nfooXX", "invalid bulk terminator")

    def test_oversized_inline(self):
        self.assertProtocolError(b"A" * (70 * 1024), "too big inline request")

    def test_quit(self):
        c = self.server.client()
        c.send_raw(encode("QUIT") + encode("PING"))
        self.assertEqual(c.read_reply(), "OK")
        self.assertTrue(c.is_closed())
        c.close()

    def test_disconnect_mid_reply(self):
        # Build a ~20 MB reply, ask for it, and hang up without reading.
        value = "x" * 200
        for _ in range(10):
            self.r.call("RPUSH", "biglist", *([value] * 10000))
        for _ in range(3):
            c = self.server.client()
            c.send_raw(encode("LRANGE", "biglist", "0", "-1"))
            time.sleep(0.05)
            c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            c.close()  # RST: the server's next send() gets EPIPE / ECONNRESET
        time.sleep(0.2)
        self.assertTrue(self.server.alive(), "server crashed (SIGPIPE?)")
        self.assertEqual(self.r.call("LLEN", "biglist"), 100000)

    def test_slow_reader_gets_full_reply(self):
        # The reply is far bigger than the socket buffer, so the server has to
        # park it and resume on writability while still serving others.
        self.r.call("SET", "big", "y" * (16 * 1024 * 1024))
        slow = self.server.client()
        slow.send_raw(encode("GET", "big"))
        time.sleep(0.2)
        self.assertEqual(self.r.call("PING"), "PONG")  # not blocked by the slow reader
        self.assertEqual(len(slow.read_reply()), 16 * 1024 * 1024)
        slow.close()

    def test_many_concurrent_clients(self):
        clients = [self.server.client() for _ in range(300)]
        for i, c in enumerate(clients):
            c.send_raw(encode("SET", "c%d" % i, str(i)))
        for c in clients:
            self.assertEqual(c.read_reply(), "OK")
        for i, c in enumerate(clients):
            self.assertEqual(c.call("GET", "c%d" % i), str(i))
            c.close()
        self.assertEqual(self.r.call("DBSIZE"), 300)


class MaxClientsTests(ServerTestCase):
    server_args = ("--maxclients", "3")

    def test_rejects_over_limit(self):
        extra = [self.server.client() for _ in range(2)]  # + self.r = 3
        for c in extra:
            self.assertEqual(c.call("PING"), "PONG")
        over = self.server.client()
        self.assertError(over.read_reply(), "ERR max number of clients reached")
        over.close()
        for c in extra:
            c.close()


# ---------------------------------------------------------------------------
# Persistence


class PersistenceTests(unittest.TestCase):
    def setUp(self):
        self.workdir = tempfile.mkdtemp(prefix="redis-c-aof-")
        self.aof = os.path.join(self.workdir, "appendonly.aof")

    def tearDown(self):
        shutil.rmtree(self.workdir, ignore_errors=True)

    def start(self, *args):
        s = ServerProcess(self.workdir, *args)
        s.start()
        return s

    def populate(self, r):
        r.call("SET", "str", "hello")
        r.call("MSET", "m1", "a", "m2", "b")
        for _ in range(5):
            r.call("INCR", "counter")
        r.call("RPUSH", "list", "a", "b", "c")
        r.call("LPOP", "list")
        r.call("SADD", "set", "x", "y", "z")
        r.call("HSET", "hash", "f1", "v1", "f2", "v2")
        r.call("HDEL", "hash", "f2")
        r.call("ZADD", "zset", "1.5", "a", "2.25", "b", "-3", "c")
        r.call("ZPOPMIN", "zset")
        r.call("SET", "ttl", "v", "EX", "1000")
        r.call("PEXPIRE", "hash", "500000")
        r.call("SET", "gone", "v", "PX", "1")
        r.call("SET", "deleted", "v")
        r.call("DEL", "deleted")

    def snapshot(self, r):
        all_ = r.call("HGETALL", "hash")
        return {
            "str": r.call("GET", "str"),
            "m": r.call("MGET", "m1", "m2"),
            "counter": r.call("GET", "counter"),
            "list": r.call("LRANGE", "list", "0", "-1"),
            "set": sorted(r.call("SMEMBERS", "set")),
            "hash": dict(zip(all_[::2], all_[1::2])),
            "zset": r.call("ZRANGE", "zset", "0", "-1", "WITHSCORES"),
            "ttl_set": r.call("TTL", "ttl") > 900,
            "hash_ttl": r.call("TTL", "hash") > 400,
            "gone": r.call("EXISTS", "gone"),
            "deleted": r.call("EXISTS", "deleted"),
        }

    def assertRestartPreserves(self, stop_signal, *args):
        s = self.start(*args)
        r = s.client()
        self.populate(r)
        time.sleep(0.01)
        before = self.snapshot(r)
        r.close()
        s.stop(stop_signal)

        s2 = self.start(*args)
        r2 = s2.client()
        after = self.snapshot(r2)
        r2.close()
        self.assertEqual(s2.stop(), 0)
        self.assertEqual(before, after)
        self.assertEqual(after["gone"], 0)
        self.assertEqual(after["counter"], "5")
        self.assertEqual(after["zset"], ["a", "1.5", "b", "2.25"])

    def test_restart_after_clean_shutdown(self):
        self.assertRestartPreserves(signal.SIGTERM)

    def test_restart_after_kill9(self):
        # Writes reach the kernel before the reply is sent, so even SIGKILL
        # (without an OS crash) loses nothing.
        self.assertRestartPreserves(signal.SIGKILL)

    def test_restart_with_fsync_always(self):
        self.assertRestartPreserves(signal.SIGKILL, "--appendfsync", "always")

    def test_spop_replays_deterministically(self):
        s = self.start()
        r = s.client()
        r.call("SADD", "s", *[str(i) for i in range(100)])
        for _ in range(30):
            r.call("SPOP", "s")
        r.call("SPOP", "s", "10")
        before = sorted(r.call("SMEMBERS", "s"))
        r.close()
        s.stop()
        s2 = self.start()
        r2 = s2.client()
        self.assertEqual(sorted(r2.call("SMEMBERS", "s")), before)
        r2.close()
        s2.stop()

    def test_failed_commands_not_logged(self):
        s = self.start()
        r = s.client()
        r.call("SET", "s", "v")
        r.call("LPUSH", "s", "x")  # WRONGTYPE
        r.call("INCR", "s")  # not an integer
        r.call("DEL", "missing")  # no-op
        r.call("GET", "s")  # read
        r.close()
        s.stop()
        with open(self.aof, "rb") as f:
            self.assertEqual(f.read(), encode("SET", "s", "v"))

    def test_truncated_tail_is_repaired(self):
        s = self.start()
        r = s.client()
        r.call("SET", "a", "1")
        r.close()
        s.stop()
        with open(self.aof, "ab") as f:
            f.write(b"*3\r\n$3\r\nSET\r\n$1\r\nb")  # crash mid-write
        s2 = self.start()
        self.assertIn("truncated", s2.log())
        r2 = s2.client()
        self.assertEqual(r2.call("GET", "a"), "1")
        self.assertIsNone(r2.call("GET", "b"))
        r2.call("SET", "c", "3")  # must not land after the garbage
        r2.close()
        s2.stop()
        s3 = self.start()
        r3 = s3.client()
        self.assertEqual(r3.call("MGET", "a", "b", "c"), ["1", None, "3"])
        r3.close()
        s3.stop()

    def test_corrupt_aof_refuses_to_start(self):
        with open(self.aof, "wb") as f:
            f.write(encode("SET", "a", "1") + b"garbage\r\n" + encode("SET", "b", "2"))
        s = ServerProcess(self.workdir)
        self.assertNotEqual(s.start(expect_failure=True), 0)
        self.assertIn("bad file format", s.log())

    def test_appendonly_no(self):
        s = self.start("--appendonly", "no")
        r = s.client()
        r.call("SET", "a", "1")
        self.assertError_(r.call("BGREWRITEAOF"), "ERR AOF is disabled")
        r.close()
        s.stop()
        self.assertFalse(os.path.exists(self.aof))

    def assertError_(self, reply, prefix):
        self.assertIsInstance(reply, ReplyError)
        self.assertTrue(str(reply).startswith(prefix), str(reply))

    def wait_rewrite_done(self, r, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if "aof_rewrite_in_progress:0" in r.call("INFO"):
                return
            time.sleep(0.05)
        self.fail("rewrite did not finish")

    def test_bgrewriteaof(self):
        s = self.start()
        r = s.client()
        for i in range(2000):
            r.call("SET", "k%d" % (i % 10), "value-%d" % i)
            r.call("INCR", "counter")
        r.call("RPUSH", "list", *[str(i) for i in range(500)])
        r.call("ZADD", "z", "0.1", "a", "1e-7", "b")
        r.call("EXPIRE", "list", "1000")
        size_before = os.path.getsize(self.aof)

        self.assertEqual(r.call("BGREWRITEAOF"), "Background append only file rewriting started")
        # Writes made while the child runs must survive the swap.
        for i in range(50):
            r.call("RPUSH", "during", str(i))
        self.wait_rewrite_done(r)
        r.call("SET", "after", "yes")
        expected = {
            "k": r.call("MGET", *["k%d" % i for i in range(10)]),
            "counter": r.call("GET", "counter"),
            "list": r.call("LLEN", "list"),
            "during": r.call("LRANGE", "during", "0", "-1"),
            "z": r.call("ZRANGE", "z", "0", "-1", "WITHSCORES"),
            "after": r.call("GET", "after"),
        }
        r.close()
        s.stop()

        size_after = os.path.getsize(self.aof)
        self.assertLess(size_after, size_before / 3)
        leftovers = [f for f in os.listdir(self.workdir) if f.startswith("temp-")]
        self.assertEqual(leftovers, [])

        s2 = self.start()
        r2 = s2.client()
        got = {
            "k": r2.call("MGET", *["k%d" % i for i in range(10)]),
            "counter": r2.call("GET", "counter"),
            "list": r2.call("LLEN", "list"),
            "during": r2.call("LRANGE", "during", "0", "-1"),
            "z": r2.call("ZRANGE", "z", "0", "-1", "WITHSCORES"),
            "after": r2.call("GET", "after"),
        }
        self.assertTrue(r2.call("TTL", "list") > 900)
        r2.close()
        s2.stop()
        self.assertEqual(got, expected)
        self.assertEqual(got["counter"], "2000")
        self.assertEqual(got["z"], ["b", "1e-07", "a", "0.1"])

    def test_auto_rewrite(self):
        s = self.start("--aof-rewrite-min-size", "64kb")
        r = s.client()
        payload = b"".join(encode("SET", "same-key", "v" * 100) for _ in range(2000))
        r.send_raw(payload)
        for _ in range(2000):
            r.read_reply()
        deadline = time.time() + 10
        while time.time() < deadline and os.path.getsize(self.aof) > 64 * 1024:
            time.sleep(0.1)
        self.assertLess(os.path.getsize(self.aof), 64 * 1024)
        self.assertIn("automatic rewrite", s.log())
        self.assertEqual(r.call("GET", "same-key"), "v" * 100)
        r.close()
        s.stop()


class ShutdownTests(unittest.TestCase):
    def test_sigterm_and_sigint_exit_cleanly(self):
        for sig in (signal.SIGTERM, signal.SIGINT):
            d = tempfile.mkdtemp()
            try:
                s = ServerProcess(d)
                s.start()
                r = s.client()
                r.call("SET", "k", "v")
                r.close()
                self.assertEqual(s.stop(sig), 0)
                self.assertIn("Bye", s.log())
            finally:
                shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default="./redis-c")
    args, rest = parser.parse_known_args()
    BINARY = os.path.abspath(args.binary)
    if not os.path.exists(BINARY):
        sys.exit("binary not found: %s (run make first)" % BINARY)
    unittest.main(argv=[sys.argv[0]] + rest, verbosity=2)
