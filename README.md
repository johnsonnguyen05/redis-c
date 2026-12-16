# redis-c

A Redis-compatible in-memory data store written from scratch in C++17. It uses
a **single-threaded, non-blocking event loop** (kqueue on macOS, epoll on
Linux), an **incremental RESP parser**, key expiry, and **append-only-file
persistence with fork()-based background compaction**. It works with the
stock `redis-cli` and `redis-benchmark`.

```
$ make && ./redis-c
* Ready to accept connections on 127.0.0.1:6379 (kqueue)

$ redis-cli set greeting hello EX 60
OK
$ redis-cli ttl greeting
(integer) 60
$ redis-cli lpush greeting x
(error) WRONGTYPE Operation against a key holding the wrong kind of value
```

## Architecture

```
            ┌──────────────────────── one thread ────────────────────────┐
 clients    │                                                            │
 ──TCP──▶   │  EventLoop (kqueue / epoll, level-triggered)                │
            │     │ readable                          ▲ writable         │
            │     ▼                                   │                  │
            │  Client.inbuf ──▶ RequestParser ──▶ execute() ──▶ Client.outbuf
            │                   (incremental)          │                 │
            │                                          ├──▶ Db (keyspace + expiry)
            │                                          └──▶ Aof buffer   │
            │                                                            │
            │  before_sleep(): write AOF buffer ─▶ then flush replies     │
            │  cron() every 100 ms: active expiry, fsync, rewrite check  │
            └──────────────────────────────┬─────────────────────────────┘
                                           │ fork()
                                  ┌────────▼────────┐
                                  │ rewrite child:  │  copy-on-write snapshot
                                  │ snapshot ─▶ tmp │  ─▶ rename() over the AOF
                                  └─────────────────┘
```

| File | What it does |
|---|---|
| `src/event_loop.*` | Wrapper over kqueue / epoll: `set_interest(fd, READ\|WRITE)`, `poll(timeout)` |
| `src/server.*` | Accepts clients, reads into per-client buffers, runs pipelined commands, handles partial writes |
| `src/resp.*` | Incremental RESP request parser, reply encoders, strict number parsing |
| `src/db.*` | One keyspace of `std::variant<string, list, set, hash, zset>`, lazy + active expiry |
| `src/commands.*` | Command table (name, arity, flags) and the command implementations |
| `src/aof.*` | Append-only log, fsync policies, crash-truncation repair, background rewrite |
| `src/main.cpp` | Flags, signal handling, file descriptor limits |
| `tests/test_server.py` | 51 integration tests, standard library only |

## Design notes

**Why one thread.** Every command runs to completion before the next one
starts, so commands are atomic without any locks, and there are no data races
by construction. The work per command is tiny (a hash lookup, a few hundred
nanoseconds), so the bottleneck is syscalls and the network, not the CPU.
That is the same trade-off Redis makes. A thread-per-connection design needs a
stack per client and contended locks, and stops scaling once there are many
more clients than cores (see the 1000-client benchmark below).

**Non-blocking I/O and backpressure.** All sockets are `O_NONBLOCK`. Each
readable client gets one bounded `recv()` per loop iteration, so a single
busy client can't starve the others. Replies are written straight away. If the
kernel's send buffer fills up (`EAGAIN`), the remaining bytes stay in the
client's `outbuf` and the socket is registered for writability until it
drains. A client that never reads is disconnected once it has 512 MB queued.
Unparsed input is capped at 1 GB.

**Pipelining.** After each read the server parses and runs *every* complete
command in the buffer, then sends all of the replies with one `send()`. With
`-P 16`, one read and one write now serve 16 commands instead of 1. That is
where the throughput jump in the benchmarks comes from.

**Incremental parser.** TCP is a byte stream: a command can arrive split across
any number of reads, or many commands can arrive in one read. `RequestParser`
keeps its position across calls (how many arguments are left and the length of
the bulk string in progress), so it never re-scans bytes it has already
consumed. It also rejects hostile input before allocating anything: negative
lengths, bulk strings over 512 MB, more than 1M arguments, and headers with no
CRLF within 64 KB. Plain-text inline commands also work, so you can use
`nc localhost 6379`.

**Expiry.** Deadlines are stored as absolute wall-clock milliseconds, in a
separate map. There are two mechanisms:
- *Lazy:* any access to a key past its deadline deletes it.
- *Active:* every 100 ms the server samples 20 random keys that have a TTL and
  deletes the expired ones. It repeats while more than 25% of a sample was
  expired, within a 25 ms budget.

Random sampling picks random hash buckets of the `unordered_map`, which is O(1)
expected, the same idea Redis uses. That way memory is reclaimed for keys that
are never read again, without scanning the whole keyspace.

**Persistence.** Every write command that actually changed something is
appended to the AOF in RESP. Failed and no-op writes are not logged. Commands
with relative or random effects are rewritten into deterministic ones before
logging:
- `EXPIRE k 10` → `PEXPIREAT k <absolute ms>`
- `SET k v EX 10` → `SET k v PXAT <absolute ms>`
- `SPOP s` → `SREM s <the member actually popped>`

The AOF buffer is written to the file *before* any replies go out in that loop
iteration, so a client is never told OK for a write the OS doesn't have. Even
`kill -9` loses nothing; only an OS crash can lose up to 1 s of writes under
`everysec`. While the AOF is being replayed, keys don't expire on access,
because otherwise replay could diverge from the original history. If the server
crashed mid-write, the half-written command at the end of the log is detected
and truncated at startup. Corruption anywhere else stops the server from
starting.

**Background rewrite (`BGREWRITEAOF`, or automatically when the log doubles in
size).** The server calls `fork()`. The child gets a copy-on-write snapshot of
the whole keyspace for free and writes the minimal set of commands that
rebuilds it to a temp file. Meanwhile the parent keeps serving clients and
copies new writes into a rewrite buffer. When the child exits, the parent
appends that buffer to the temp file, runs `fsync()`, and `rename()`s it over
the old log. The rename is atomic, so at every moment there is one complete
valid AOF on disk.

## Commands

| Group | Commands |
|---|---|
| Strings | `SET` (`EX` `PX` `EXAT` `PXAT` `NX` `XX` `KEEPTTL` `GET`), `GET`, `MSET`, `MGET`, `INCR`, `DECR`, `INCRBY`, `DECRBY` |
| Keys | `DEL`, `EXISTS`, `TYPE`, `KEYS` (glob), `EXPIRE`, `PEXPIRE`, `EXPIREAT`, `PEXPIREAT`, `TTL`, `PTTL`, `PERSIST` |
| Hashes | `HSET`, `HGET`, `HDEL`, `HGETALL`, `HLEN`, `HEXISTS` |
| Lists | `LPUSH`, `RPUSH`, `LPOP`/`RPOP` (`count`), `LLEN`, `LRANGE` |
| Sets | `SADD`, `SREM`, `SMEMBERS`, `SISMEMBER`, `SCARD`, `SPOP` (`count`) |
| Sorted sets | `ZADD` (`NX` `XX` `GT` `LT` `CH`), `ZREM`, `ZSCORE`, `ZCARD`, `ZRANGE` (`WITHSCORES`), `ZPOPMIN` (`count`) |
| Server | `PING`, `ECHO`, `QUIT`, `SELECT 0`, `DBSIZE`, `FLUSHALL`, `INFO`, `BGREWRITEAOF`, `CONFIG GET`, `COMMAND` |

Error behaviour follows Redis: `WRONGTYPE` across types, arity checks,
overflow-checked integer arithmetic, and empty collections are deleted
automatically.

Sorted sets pair a hash map (member → score) with a `std::set` of
`(score, member)`. `ZSCORE` is O(1), insert/remove/pop-min are O(log n), and
ties are ordered by member, as in Redis.

## Build, run, test

Requirements: a C++17 compiler, `make`, and Python 3 for the tests.

```bash
make                 # release build: ./redis-c
./redis-c --help
make test            # 51 integration tests against ./redis-c
make test-debug      # the same tests under AddressSanitizer + UBSan
make test-debug SANITIZERS=undefined   # UBSan only (if ASan misbehaves locally)
make bench           # redis-benchmark run (needs `brew install redis`)
```

| Flag | Default | |
|---|---|---|
| `--port N` | `6379` | `0` = let the OS pick (the tests use this) |
| `--bind ADDR` | `127.0.0.1` | There is no auth, so the server is local-only unless you choose otherwise |
| `--dir PATH` | cwd | Where the AOF lives |
| `--appendonly yes\|no` | `yes` | |
| `--appendfilename NAME` | `appendonly.aof` | |
| `--appendfsync always\|everysec\|no` | `everysec` | `always` uses `F_FULLFSYNC` on macOS |
| `--aof-rewrite-min-size SIZE` | `64mb` | Auto-rewrite once the log is this big *and* has doubled |
| `--maxclients N` | `10000` | Raises `RLIMIT_NOFILE` to fit, or lowers itself to what the OS allows |

The tests start real server processes on random ports and talk raw RESP. They
cover:
- every command and its error paths
- pipelining 1000 commands in one write
- a command fed one byte at a time
- malformed and oversized frames (error reply, connection closed, server unaffected)
- clients that reset mid-reply, and slow readers of a 16 MB reply
- 300 concurrent clients and `maxclients` rejection
- restart after `SIGTERM` and after `kill -9` (with TTLs)
- repair of a truncated AOF, refusal to start on a corrupt one
- `BGREWRITEAOF` with concurrent writes, and automatic rewrite

CI runs everything on Linux (epoll, ASan + UBSan) and macOS (kqueue, UBSan).

## Benchmarks

`redis-benchmark -q -t set,get,incr,lpush -n 100000`, on an Apple M5
laptop, all servers with AOF enabled. "v1" is the earlier version of this
project (one thread per client, mutex per data type). Numbers are requests
per second, rounded.

| | v1 (threads) | **redis-c (event loop)** | real Redis 8.6 |
|---|---|---|---|
| SET, 50 clients | 198K | 136K | 140K |
| GET, 50 clients | 214K | 132K | 129K |
| SET, 50 clients, pipeline 16 | 546K | **1.52M** | 1.09M |
| GET, 50 clients, pipeline 16 | 633K | **2.04M** | 1.67M |
| SET, 1000 clients | 127K | **157K** | — |
| GET, 1000 clients | 137K | **154K** | — |

How to read this:
- Without pipelining and with a few dozen clients, a multi-threaded server can
  spread syscalls across cores, so v1 wins on raw throughput. The
  single-threaded server matches real Redis, which has the same design.
- With pipelining, the cost per command collapses to parsing plus a hash
  lookup, and the event loop is about 3× faster than v1.
- With 1000 clients, thread-per-connection starts losing to context switching.

Stress run: 200 clients at pipeline depth 32, 6.5M mixed commands, with
background rewrites running. No errors.

## What changed from v1

v1 was a thread-per-connection server. Rewriting it fixed these bugs, among
others:
- writing to a disconnected client raised `SIGPIPE` and killed the server
- `$-1` / `$2147483647` bulk lengths caused out-of-range allocations
- only `SET`/`HSET` were persisted, so lists, sets, `INCR` etc. were lost on restart
- failed commands were logged to the AOF
- the "fsync" thread called `flush()`, never `fsync()`
- each type lived in its own namespace, so there was no `WRONGTYPE`
- `ZPOPMIN` truncated scores to integers
- `INCR` overflowed a 32-bit `int`
- malformed requests got no reply and left the client hanging
