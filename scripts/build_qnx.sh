#!/usr/bin/env bash
# Cross-build the QNX 8.0 target binaries with qcc.
#   QNX_SDP=${QNX_SDP:-$HOME/qnx800}
#   ./scripts/build_qnx.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
ARCH="${ARCH:-x86_64}"
OUT="${OUT:-$ROOT/evidence}"

if [ ! -f "$QNX_SDP/qnxsdp-env.sh" ]; then
    echo "QNX SDP not found at $QNX_SDP (set QNX_SDP to your ~/qnx800)" >&2
    exit 1
fi
# shellcheck disable=SC1091
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null 2>&1

mkdir -p "$OUT"
{
    echo "\$ uname -a"
    uname -a
    echo "\$ qcc -V"
    qcc -V 2>&1 | head -8
    echo "\$ make -C target clean qnx ARCH=$ARCH"
    make -C "$ROOT/target" clean
    make -C "$ROOT/target" qnx ARCH="$ARCH"
    echo
    echo "\$ file target/build/qnx/*"
    file "$ROOT"/target/build/qnx/*
    echo
    echo "\$ sha256sum target/build/qnx/*"
    sha256sum "$ROOT"/target/build/qnx/*
} 2>&1 | tee "$OUT/qnx-build.txt"
