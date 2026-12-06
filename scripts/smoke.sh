#!/usr/bin/env bash
# Build, boot on a throwaway port, exercise the endpoints and report RSS.
set -euo pipefail

cd "$(dirname "$0")/.."

PORT="${PORT:-18080}"
CONFIG="$(mktemp)"
LOG="$(mktemp)"

cat >"$CONFIG" <<EOF
[server]
bind = "127.0.0.1:${PORT}"
worker_threads = 2

[search]
deadline_ms = 2000
max_hits_per_engine = 20

[engines.mock]
enabled = true
kind = "mock"
EOF

cargo build --quiet
./target/debug/lethe "$CONFIG" >"$LOG" 2>&1 &
PID=$!
cleanup() {
    kill "$PID" 2>/dev/null || true
    rm -f "$CONFIG" "$LOG"
}
trap cleanup EXIT

for _ in $(seq 1 60); do
    if curl -sf "http://127.0.0.1:${PORT}/healthz" >/dev/null 2>&1; then
        break
    fi
    sleep 0.25
done

echo "health:        $(curl -s "http://127.0.0.1:${PORT}/healthz")"
echo "ssr results:   $(curl -s "http://127.0.0.1:${PORT}/search?q=smoke" | grep -o '<li class="result">' | wc -l | tr -d ' ')"
echo "sse events:    $(curl -s -N --max-time 3 "http://127.0.0.1:${PORT}/api/search/stream?q=smoke" | grep -c '^event:')"

RSS_KB="$(ps -o rss= -p "$PID" | tr -d ' ')"
echo "rss:           ${RSS_KB} KB"

kill "$PID" 2>/dev/null || true
wait "$PID" 2>/dev/null || true
