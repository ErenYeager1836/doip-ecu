#!/usr/bin/env bash
# Build a QNX 8.0 QEMU runtime image with mkqnximage and start/stop it with
# user-mode networking and host port forwards:
#   tcp 127.0.0.1:2222  -> guest :22    (sshd)
#   tcp/udp 127.0.0.1:13400 -> guest :13400 (DoIP)
#
# Usage:
#   ./scripts/qemu_run.sh build-image   # one-time: mkqnximage --type=qemu --arch=x86_64
#   ./scripts/qemu_run.sh start         # boot headless; waits for "Startup complete"
#   ./scripts/qemu_run.sh status
#   ./scripts/qemu_run.sh stop
#
# Environment:
#   QNX_SDP      (default ~/qnx800)
#   QNX_RUNTIME  (default ~/qnx-runtime)
#   SSH_KEY      (default $QNX_RUNTIME/ssh/id_ed25519)
#   SSH_PORT     (default 2222)
#   DOIP_PORT    (default 13400)
set -euo pipefail

QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
QNX_RUNTIME="${QNX_RUNTIME:-$HOME/qnx-runtime}"
SSH_KEY="${SSH_KEY:-$QNX_RUNTIME/ssh/id_ed25519}"
SSH_PORT="${SSH_PORT:-2222}"
DOIP_PORT="${DOIP_PORT:-13400}"
ARCH="${ARCH:-x86_64}"

need_sdp() {
    if [ ! -f "$QNX_SDP/qnxsdp-env.sh" ]; then
        echo "QNX SDP not found at $QNX_SDP (set QNX_SDP)" >&2
        exit 1
    fi
    # shellcheck disable=SC1091
    source "$QNX_SDP/qnxsdp-env.sh" >/dev/null 2>&1
}

ensure_key() {
    if [ ! -f "$SSH_KEY" ]; then
        mkdir -p "$(dirname "$SSH_KEY")"
        ssh-keygen -t ed25519 -N "" -f "$SSH_KEY" -q
    fi
}

build_image() {
    need_sdp
    ensure_key
    mkdir -p "$QNX_RUNTIME"
    cd "$QNX_RUNTIME"
    # shellcheck disable=SC2086
    mkqnximage --type=qemu --arch="$ARCH" --hostname=doip-ecu \
        --clean --build --noprompt --graphics=no \
        --ssh-ident="$SSH_KEY.pub"
    echo "Image built in $QNX_RUNTIME/output"
}

mac_from_options() {
    local mac
    mac="$(grep -E "^OPT_MACADDR=" "$QNX_RUNTIME/output/options" 2>/dev/null | head -1 | cut -d= -f2 | tr -d "'\"")"
    if [ -z "$mac" ] || [ "$mac" = "generate" ]; then
        mac="52:54:00:73:9d:95"
    fi
    echo "$mac"
}

start_vm() {
    cd "$QNX_RUNTIME"
    if [ ! -f output/ifs.bin ] || [ ! -f output/disk-qemu.vmdk ]; then
        echo "No image yet; run: $0 build-image" >&2
        exit 1
    fi
    if [ -f output/qemu.pid ] && kill -0 "$(cat output/qemu.pid)" 2>/dev/null; then
        echo "QEMU already running (pid $(cat output/qemu.pid))"
        return 0
    fi
    ensure_key
    local mac accel
    mac="$(mac_from_options)"
    if [ -w /dev/kvm ]; then
        accel="-enable-kvm -cpu host"
    else
        accel="-cpu max"
    fi
    rm -f output/qemu.out output/qemu.pid
    # shellcheck disable=SC2086
    qemu-system-x86_64 -smp 2 $accel -m 1G \
        -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22,hostfwd=tcp:127.0.0.1:${DOIP_PORT}-:13400,hostfwd=udp:127.0.0.1:${DOIP_PORT}-:13400" \
        -device "virtio-net-pci,netdev=net0,mac=${mac}" \
        -pidfile output/qemu.pid -daemonize \
        -display none -serial file:output/qemu.out -monitor none \
        -kernel output/ifs.bin \
        -object rng-random,filename=/dev/urandom,id=rng0 \
        -device virtio-rng-pci,rng=rng0
    echo -n "Waiting for QNX SDP 8.0 to finish booting"
    for _ in $(seq 1 90); do
        if grep -q "Startup complete" output/qemu.out 2>/dev/null; then
            echo
            tail -3 output/qemu.out
            echo "QEMU pid $(cat output/qemu.pid); ssh -i $SSH_KEY -p $SSH_PORT root@127.0.0.1"
            return 0
        fi
        if ! kill -0 "$(cat output/qemu.pid 2>/dev/null)" 2>/dev/null; then
            echo; echo "QEMU exited during boot; see $QNX_RUNTIME/output/qemu.out" >&2
            exit 1
        fi
        echo -n "."
        sleep 1
    done
    echo; echo "Timed out waiting for boot; see $QNX_RUNTIME/output/qemu.out" >&2
    exit 1
}

stop_vm() {
    if [ -f "$QNX_RUNTIME/output/qemu.pid" ]; then
        local pid
        pid="$(cat "$QNX_RUNTIME/output/qemu.pid")"
        if kill -0 "$pid" 2>/dev/null; then
            kill "$pid"
            for _ in $(seq 1 20); do
                kill -0 "$pid" 2>/dev/null || break
                sleep 0.2
            done
            kill -9 "$pid" 2>/dev/null || true
        fi
        rm -f "$QNX_RUNTIME/output/qemu.pid"
        echo "QEMU stopped"
    else
        echo "QEMU not running"
    fi
}

case "${1:-}" in
    build-image) build_image ;;
    start) start_vm ;;
    stop) stop_vm ;;
    status)
        if [ -f "$QNX_RUNTIME/output/qemu.pid" ] && kill -0 "$(cat "$QNX_RUNTIME/output/qemu.pid")" 2>/dev/null; then
            echo "QEMU running (pid $(cat "$QNX_RUNTIME/output/qemu.pid"))"
            tail -5 "$QNX_RUNTIME/output/qemu.out" 2>/dev/null || true
        else
            echo "QEMU not running"
            exit 1
        fi
        ;;
    *)
        echo "usage: $0 {build-image|start|stop|status}" >&2
        exit 2
        ;;
esac
