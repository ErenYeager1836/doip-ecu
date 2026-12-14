#!/usr/bin/env bash
# Copy the QNX binaries to a running QNX 8.0 guest and (re)start uds_core + doipd.
#
# Usage:
#   SSH_KEY=/path/to/id_ed25519 ./scripts/deploy_qnx.sh
#   SSH_KEY=... DOIP_ALIVE_INTERVAL_MS=400 DOIP_ALIVE_TIMEOUT_MS=800 ./scripts/deploy_qnx.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QNX_RUNTIME="${QNX_RUNTIME:-$HOME/qnx-runtime}"
SSH_KEY="${SSH_KEY:-$QNX_RUNTIME/ssh/id_ed25519}"
SSH_PORT="${SSH_PORT:-2222}"
DOIP_ALIVE_INTERVAL_MS="${DOIP_ALIVE_INTERVAL_MS:-0}"
DOIP_ALIVE_TIMEOUT_MS="${DOIP_ALIVE_TIMEOUT_MS:-2000}"
SSH_OPTS=(-i "$SSH_KEY" -p "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8)
SCP_OPTS=(-i "$SSH_KEY" -P "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8)
REMOTE="root@127.0.0.1"
BIN="$ROOT/target/build/qnx"

for f in uds_core doipd diagctl; do
    if [ ! -x "$BIN/$f" ]; then
        echo "Missing $BIN/$f - run ./scripts/build_qnx.sh first" >&2
        exit 1
    fi
done

ssh "${SSH_OPTS[@]}" "$REMOTE" 'slay -f doipd 2>/dev/null; slay -f uds_core 2>/dev/null; sleep 0.5; rm -f /tmp/uds_core /tmp/doipd /tmp/diagctl'
scp "${SCP_OPTS[@]}" "$BIN/uds_core" "$BIN/doipd" "$BIN/diagctl" "$REMOTE:/tmp/" >/dev/null
ssh "${SSH_OPTS[@]}" "$REMOTE" "cd /tmp && rm -f uds_core.log doipd.log && (./uds_core >/tmp/uds_core.log 2>&1 &) && sleep 0.5 && (./doipd --alive-interval-ms ${DOIP_ALIVE_INTERVAL_MS} --alive-timeout-ms ${DOIP_ALIVE_TIMEOUT_MS} >/tmp/doipd.log 2>&1 &) && sleep 1 && pidin -F '%N %p %S' | grep -E 'uds_core|doipd'"
