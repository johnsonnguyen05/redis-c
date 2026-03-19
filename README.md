# Redis Tutorial Server (C++)

A lightweight Redis-like server implemented in C++17.

## What It Supports

- RESP parsing and encoding
- TCP server on port `6379`
- Multiple client connections (thread per connection)
- In-memory commands:
  - `PING`
  - Strings: `SET`, `GET`, `MSET`, `INCR`
  - Hashes: `HSET`, `HGET`, `HGETALL`
  - Lists: `LPUSH`, `LPOP`, `RPUSH`, `RPOP`, `LRANGE`
  - Sets: `SADD`, `SPOP`
  - Sorted sets: `ZADD`, `ZPOPMIN`
  - Basic compatibility: `CONFIG`, `COMMAND`
- AOF persistence (`database.aof`) with replay on startup

## Project Layout

- `src/main.cpp` - server bootstrap, accept loop, client handling
- `src/resp.*` - RESP protocol reader/writer
- `src/handler.*` - command implementations and registry
- `src/aof.*` - append-only file persistence
- `src/database.aof` - persisted command log

## Build

```bash
cd src
g++ -std=c++17 -O3 -DNDEBUG -o server main.cpp handler.cpp resp.cpp aof.cpp -pthread
```

## Run

```bash
cd src
./server
```

Expected startup logs:

- `Listening on port: 6379`
- `AOF loaded.`

## Quick Test

In another terminal:

```bash
redis-cli -p 6379 ping
redis-cli -p 6379 set hello world
redis-cli -p 6379 get hello
```

## Benchmark

```bash
redis-benchmark -p 6379 -c 1 -n 10000 -q -t set,get,ping
```

## Notes

- Port is currently fixed to `6379` in code.
- `database.aof` is append-only and replayed on startup.
