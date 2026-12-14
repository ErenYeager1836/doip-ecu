#!/usr/bin/env bash
# Collect the complete QNX 8.0 evidence set from a running QEMU guest.
#
# Prerequisites:
#   - QNX SDP 8.0 installed at $QNX_SDP (default ~/qnx800)
#   - QEMU guest running: ./scripts/qemu_run.sh start
#   - Optional: UDSCAN_PY=/path/to/venv/bin/python with doipclient+udsoncan
#     installed to run the independent-client interoperability test.
#
# Environment:
#   SSH_KEY (default $QNX_RUNTIME/ssh/id_ed25519), SSH_PORT (2222), DOIP_PORT (13400)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
QNX_RUNTIME="${QNX_RUNTIME:-$HOME/qnx-runtime}"
SSH_KEY="${SSH_KEY:-$QNX_RUNTIME/ssh/id_ed25519}"
SSH_PORT="${SSH_PORT:-2222}"
DOIP_PORT="${DOIP_PORT:-13400}"
UDSCAN_PY="${UDSCAN_PY:-}"
OUT="$ROOT/evidence"
mkdir -p "$OUT"

SSH_OPTS=(-i "$SSH_KEY" -p "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8)
SCP_OPTS=(-i "$SSH_KEY" -P "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8)
REMOTE="root@127.0.0.1"
qnx() { ssh "${SSH_OPTS[@]}" "$REMOTE" "$1"; }

echo "== 1. qcc build =="
OUT="$OUT" QNX_SDP="$QNX_SDP" "$ROOT/scripts/build_qnx.sh" >/dev/null
tail -6 "$OUT/qnx-build.txt"

echo "== 2. deploy + fresh conformance suite =="
SSH_KEY="$SSH_KEY" SSH_PORT="$SSH_PORT" "$ROOT/scripts/deploy_qnx.sh" | tee "$OUT/qnx-processes.txt"
python3 "$ROOT/tools/doip_ecu_test.py" --host 127.0.0.1 --port "$DOIP_PORT" \
    --json "$OUT/qnx-conformance.json" | tee "$OUT/qnx-conformance.txt" | tail -3

echo "== 3. fresh deployment for independent client interop =="
SSH_KEY="$SSH_KEY" SSH_PORT="$SSH_PORT" "$ROOT/scripts/deploy_qnx.sh" >/dev/null
if [ -n "$UDSCAN_PY" ] && [ -x "$UDSCAN_PY" ]; then
    PYTHONPATH="$ROOT/tools" "$UDSCAN_PY" "$ROOT/tools/udsoncan_interop.py" \
        --host 127.0.0.1 --port "$DOIP_PORT" --json "$OUT/qnx-udsoncan-interop.json" \
        | tee "$OUT/qnx-udsoncan-interop.txt" | tail -3
else
    echo "UDSCAN_PY not set or not executable; skipping third-party interop" >&2
fi

echo "== 4. microkernel isolation + local QNX IPC (diagctl) =="
SSH_KEY="$SSH_KEY" SSH_PORT="$SSH_PORT" "$ROOT/scripts/deploy_qnx.sh" >/dev/null
python3 "$ROOT/tools/isolation_test.py" --host 127.0.0.1 --port "$DOIP_PORT" \
    --ssh-key "$SSH_KEY" --ssh-port "$SSH_PORT" --json "$OUT/qnx-isolation.json" \
    | tee "$OUT/qnx-isolation.txt" | tail -3

echo "== 5. alive check =="
SSH_KEY="$SSH_KEY" SSH_PORT="$SSH_PORT" DOIP_ALIVE_INTERVAL_MS=400 DOIP_ALIVE_TIMEOUT_MS=800 \
    "$ROOT/scripts/deploy_qnx.sh" >/dev/null
python3 "$ROOT/tools/doip_ecu_test.py" --host 127.0.0.1 --port "$DOIP_PORT" \
    --alive-only --alive-interval-ms 400 | tee "$OUT/qnx-alive.txt" | tail -3

echo "== 6. P2 latency under CPU load (4 normal-priority spinners on 2 vCPUs) =="
SSH_KEY="$SSH_KEY" SSH_PORT="$SSH_PORT" "$ROOT/scripts/deploy_qnx.sh" >/dev/null
# Build cpuhog with qcc from the SDP.
HOG="$ROOT/target/build/cpuhog"
(
    # shellcheck disable=SC1091
    source "$QNX_SDP/qnxsdp-env.sh" >/dev/null 2>&1
    qcc -Vgcc_ntox86_64 -O2 "$ROOT/tools/cpuhog.c" -o "$HOG"
)
scp "${SCP_OPTS[@]}" "$HOG" "$REMOTE:/tmp/cpuhog" >/dev/null
qnx 'for i in 1 2 3 4; do (on -p 10 /tmp/cpuhog >/dev/null 2>&1 &); done; sleep 0.5' >/dev/null
unset PYTHONPATH
python3 "$ROOT/tools/latency_probe.py" --host 127.0.0.1 --port "$DOIP_PORT" \
    --count 300 --selftest 3 --json "$OUT/qnx-latency-load.json" \
    | tee "$OUT/qnx-latency-load.txt"
{
    echo "\$ uname -a"
    qnx 'uname -a'
    echo "\$ pidin -F '%N %p' | grep -E 'cpuhog|uds_core|doipd'"
    qnx "pidin -F '%N %p' | grep -E 'cpuhog|uds_core|doipd'"
} | tee "$OUT/qnx-runtime-load.txt"
qnx 'slay -f cpuhog' >/dev/null || true

echo "== 7. runtime snapshot =="
{
    echo "\$ uname -a"
    qnx 'uname -a'
    echo "\$ pidin -F '%N %p %S' | grep -E 'uds_core|doipd'"
    qnx "pidin -F '%N %p %S' | grep -E 'uds_core|doipd'"
    echo "\$ /tmp/diagctl status"
    qnx '/tmp/diagctl status'
    echo "\$ tail -n 12 /tmp/uds_core.log"
    qnx 'tail -n 12 /tmp/uds_core.log'
    echo "\$ tail -n 12 /tmp/doipd.log"
    qnx 'tail -n 12 /tmp/doipd.log'
} | tee "$OUT/qnx-runtime.txt"

echo "== done =="
