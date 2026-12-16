#!/usr/bin/env bash
# Benchmark a redis-c binary with redis-benchmark.
#   usage: scripts/bench.sh [./redis-c] [port]
set -euo pipefail

BIN=${1:-./redis-c}
PORT=${2:-6399}
TESTS=set,get,incr,lpush
N=${N:-100000}

command -v redis-benchmark >/dev/null || { echo "redis-benchmark not found (brew install redis)"; exit 1; }

DIR=$(mktemp -d)
"$BIN" --port "$PORT" --dir "$DIR" >"$DIR/server.log" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null; wait $PID 2>/dev/null; rm -rf "$DIR"' EXIT
sleep 0.5

run() {
    echo "== $*"
    redis-benchmark -p "$PORT" -q -t "$TESTS" -n "$N" "$@" | tr '\r' '\n' | grep 'requests per second'
}

run -c 50
run -c 50 -P 16
