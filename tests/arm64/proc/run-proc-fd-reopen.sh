#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/alpine-arm64-hostfs}"
TIMEOUT_S="${TIMEOUT_S:-120}"
GUEST_WORK="/tmp/arm64-proc-fd-reopen"
HOST_TMP="$(mktemp -d)"
TEST_BIN="$HOST_TMP/proc-fd-reopen"

cleanup() {
    rm -rf "$HOST_TMP"
}
trap cleanup EXIT

test "$(uname -m)" = aarch64 || {
    echo "native ARM64 host required for the proc fd reopen oracle" >&2
    exit 1
}
command -v "$CC" >/dev/null || { echo "missing C compiler: $CC" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

# One static fixture, identical bytes natively (the oracle) and under iSH.
"$CC" -O2 -static -Wall -Wextra -Werror "$SCRIPT_DIR/proc-fd-reopen.c" -o "$TEST_BIN"
echo "piped-to-stdin" | timeout "$TIMEOUT_S" "$TEST_BIN" | grep -qx 'proc-fd-reopen-ok'

guest() {
    timeout "$TIMEOUT_S" "$ISH_BIN" -h "$ROOTFS" /bin/sh -c "$1"
}

tar -C "$HOST_TMP" -cf - proc-fd-reopen |
    guest "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"

# stdin is a pipe here, so /dev/stdin is only readable through a magic link
guest "echo piped-to-stdin | '$GUEST_WORK/proc-fd-reopen'" | grep -qx 'proc-fd-reopen-ok'

# The symptom that started this: bash process substitution holds pipe ends at
# /dev/fd/63 and opens them again for the command's redirections.
guest "command -v bash >/dev/null 2>&1" || {
    echo "proc-fd-reopen: bash missing from $ROOTFS (apk add bash inside the guest)" >&2
    exit 1
}
guest "bash -c '
    set -e
    test \"\$(cat <(echo in-sub-ok))\" = in-sub-ok
    exec 7< <(echo exec-sub-ok); test \"\$(cat /dev/fd/7)\" = exec-sub-ok; exec 7<&-
    exec 7> >(cat > $GUEST_WORK/out); echo out-sub-ok >&7; exec 7>&-; wait
    test \"\$(cat $GUEST_WORK/out)\" = out-sub-ok
    mapfile -t lines < <(printf \"a\\\\nb\\\\n\"); test \"\${lines[1]}\" = b
    echo bash-procsub-ok'" | grep -qx 'bash-procsub-ok'

echo 'proc-fd-reopen-gate-ok'
