#!/usr/bin/env bash
# Host-only CI: builds the simulator, runs the UDS unit tests, and runs the
# full DoIP/UDS conformance suite + alive-check suite against the Linux host
# simulator. Requires only a C compiler and Python 3 (no QNX SDP).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PORT="${PORT:-13490}"
ALIVE_PORT=$((PORT + 1))
OUT="${OUT:-$ROOT/evidence}"
mkdir -p "$OUT"

echo "== host build =="
make -C "$ROOT/target" host

echo
echo "== UDS engine unit tests =="
"$ROOT/target/build/host/test_uds_engine" | tee "$OUT/host-unit-tests.txt"

echo
echo "== conformance suite against host simulator (port $PORT) =="
"$ROOT/target/build/host/doipd_host" --port "$PORT" > "$OUT/host-simulator.log" 2>&1 &
SIM_PID=$!
ALIVE_PID=""
cleanup() {
    kill "$SIM_PID" 2>/dev/null || true
    if [ -n "$ALIVE_PID" ]; then kill "$ALIVE_PID" 2>/dev/null || true; fi
    wait 2>/dev/null || true
}
trap cleanup EXIT
sleep 0.5
python3 "$ROOT/tools/doip_ecu_test.py" --host 127.0.0.1 --port "$PORT" \
    --json "$OUT/host-conformance.json" | tee "$OUT/host-conformance.txt"
kill "$SIM_PID" 2>/dev/null || true
wait "$SIM_PID" 2>/dev/null || true
SIM_PID=""

echo
echo "== alive-check suite against host simulator (port $ALIVE_PORT) =="
"$ROOT/target/build/host/doipd_host" --port "$ALIVE_PORT" \
    --alive-interval-ms 400 --alive-timeout-ms 800 > "$OUT/host-alive.log" 2>&1 &
ALIVE_PID=$!
sleep 0.5
python3 "$ROOT/tools/doip_ecu_test.py" --host 127.0.0.1 --port "$ALIVE_PORT" \
    --alive-only --alive-interval-ms 400 --json "$OUT/host-alive.json" | tee "$OUT/host-alive.txt"
echo
echo "All host checks passed."
