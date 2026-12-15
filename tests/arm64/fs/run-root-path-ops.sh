#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/alpine-arm64-hostfs}"
TIMEOUT_S="${TIMEOUT_S:-120}"
GUEST_WORK="/tmp/arm64-root-path-ops"
HOST_TMP="$(mktemp -d)"
TEST_BIN="$HOST_TMP/root-path-ops"

cleanup() {
    rm -rf "$HOST_TMP"
}
trap cleanup EXIT

test "$(uname -m)" = aarch64 || {
    echo "native ARM64 host required for the root path oracle" >&2
    exit 1
}
command -v "$CC" >/dev/null || { echo "missing C compiler: $CC" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

# One static fixture, identical bytes natively (the oracle) and under iSH.
"$CC" -O2 -static -Wall -Wextra -Werror "$SCRIPT_DIR/root-path-ops.c" -o "$TEST_BIN"
timeout "$TIMEOUT_S" "$TEST_BIN" | grep -qx 'root-path-ops-ok'

guest() {
    timeout "$TIMEOUT_S" "$ISH_BIN" -h "$ROOTFS" /bin/sh -c "$1"
}

tar -C "$HOST_TMP" -cf - root-path-ops |
    guest "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"

timeout "$TIMEOUT_S" "$ISH_BIN" -h "$ROOTFS" "$GUEST_WORK/root-path-ops" |
    grep -qx 'root-path-ops-ok'

# The busybox paths that took the kernel down on 2.7.11: each of these used to
# end in a host SIGSEGV.
guest "mkdir -p /tmp && mkdir -p /tmp/root-exists && test -d /tmp/root-exists &&
      d=\$(mktemp -d /tmp/root-XXXXXX) && test -d \"\$d\" &&
      install -d /tmp && mkdir -p /etc && mkdir -p /usr/bin && echo busybox-root-paths-ok" |
    grep -qx 'busybox-root-paths-ok'

echo 'root-path-ops-gate-ok'
