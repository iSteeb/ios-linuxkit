#!/usr/bin/env python3
"""Host terminal resize -> guest SIGWINCH (CLI).

The CLI guest console is the host terminal, so a SIGWINCH on the emulator
process must become a window-size update on the guest console tty, which the
kernel turns into SIGWINCH for the guest's foreground process group.

Runs the built CLI on a fresh pty against the host root (`-r /`, needs a host
/bin/bash), installs a WINCH trap in the guest shell, resizes the pty master
from this process and asserts the trap fires and `stty size` follows.

Usage: ISH_BIN=build-arm64-linux/ish python3 tests/host/console-resize-sigwinch.py
"""
import fcntl
import os
import pty
import select
import signal
import struct
import sys
import termios
import time

ISH_BIN = os.environ.get("ISH_BIN", "build-arm64-linux/ish")


def read_all(master, timeout):
    out = b""
    end = time.time() + timeout
    while time.time() < end:
        ready, _, _ = select.select([master], [], [], 0.2)
        if ready:
            try:
                chunk = os.read(master, 65536)
            except OSError:
                break
            if not chunk:
                break
            out += chunk
    return out.decode(errors="replace")


def main():
    if not os.path.exists(ISH_BIN):
        sys.exit(f"ish binary not found: {ISH_BIN} (run make build-arm64-linux)")
    pid, master = pty.fork()
    if pid == 0:
        os.execv(os.path.abspath(ISH_BIN), [ISH_BIN, "-r", "/", "/bin/bash", "--norc", "--noprofile", "-i"])
    try:
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        read_all(master, 4)
        os.write(master, b"stty size; trap 'echo WINCH-CAUGHT size=$(stty size)' WINCH\r")
        before = read_all(master, 2)
        assert "24 80" in before, f"initial size not 24x80:\n{before}"
        # The size ioctl at fork above may leave one SIGWINCH pending for the
        # watcher until the guest is up; that is harmless. What matters is the
        # trap firing with the *new* size after the resize below.

        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
        after = read_all(master, 3)
        assert "WINCH-CAUGHT size=40 120" in after, f"guest did not get SIGWINCH with the new size:\n{after}"

        os.write(master, b"stty size\r")
        check = read_all(master, 2)
        assert "40 120" in check, f"guest winsize not updated:\n{check}"
        print("console-resize-sigwinch: PASS (24x80 -> 40x120, trap fired, stty size followed)")
    finally:
        os.kill(pid, signal.SIGKILL)
        os.close(master)


if __name__ == "__main__":
    main()
