#!/usr/bin/env python3
"""Process-group signal delivery inside the guest (CLI).

For each fixture mode, a session leader forks a child that catches SIGWINCH;
the runner sends SIGWINCH to the whole process group from a guest shell and
expects the child to report it. Covers plain fork, vfork (busybox login's
child), vfork+exec, and a child that leaves and rejoins the leader's group
with setpgid — the case that used to attach the task to the wrong list and
silently drop every group signal (terminal resizes never reached tmux).

Needs the built CLI, a host /bin/bash and the compiled fixture:
  cc -o build-arm64-linux/process-group-signals tests/host/process-group-signals.c
  ISH_BIN=build-arm64-linux/ish FIXTURE_BIN=build-arm64-linux/process-group-signals \\
      python3 tests/host/process-group-signals.py
"""
import os
import pty
import re
import select
import signal
import sys
import time

ISH_BIN = os.environ.get("ISH_BIN", "build-arm64-linux/ish")
FIXTURE_BIN = os.environ.get("FIXTURE_BIN", "build-arm64-linux/process-group-signals")
MODES = os.environ.get("MODES", "f v e j").split()


class Guest:
    def __init__(self):
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            os.execv(os.path.abspath(ISH_BIN), [ISH_BIN, "-r", "/", "/bin/bash", "--norc", "--noprofile", "-i"])
        self.buf = b""
        self.read_until(r"\$ |# ", 6)

    def read_until(self, pattern, timeout):
        # Test what is already buffered before waiting for more: the guest can
        # answer within the same read as the command's echo, and no further
        # output follows a reply that ends the wait.
        end = time.time() + timeout
        while True:
            if re.search(pattern, self.text()):
                return True
            remaining = end - time.time()
            if remaining <= 0:
                return False
            ready, _, _ = select.select([self.master], [], [], min(0.2, remaining))
            if not ready:
                continue
            try:
                chunk = os.read(self.master, 65536)
            except OSError:
                return False
            if not chunk:
                return False
            self.buf += chunk

    def text(self):
        return self.buf.decode(errors="replace")

    def send(self, line, wait=0.4):
        os.write(self.master, line.encode() + b"\r")
        self.read_until(r"\n", wait)

    def close(self):
        try:
            os.kill(self.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        os.close(self.master)


def run_mode(mode):
    g = Guest()
    try:
        g.buf = b""
        g.send(f"{os.path.abspath(FIXTURE_BIN)} {mode} &")
        if not g.read_until(r"CHILD-READY pid=\d+ pgid=\d+", 20):
            return False, f"mode {mode}: child never became ready:\n{g.text()[-300:]}"
        leader = re.search(r"LEADER=(\d+)", g.text()).group(1)
        child = re.search(r"CHILD-READY pid=(\d+) pgid=(\d+)", g.text())
        if child.group(2) != leader:
            return False, f"mode {mode}: child pgid {child.group(2)} != leader {leader}"
        g.buf = b""
        g.send(f"kill -WINCH -{leader}; echo GROUP-KILL-SENT", wait=1.5)
        group = g.read_until(r"CHILD-WINCH", 1.5)
        g.buf = b""
        g.send(f"kill -WINCH {child.group(1)}; echo DIRECT-KILL-SENT", wait=1.5)
        direct = g.read_until(r"CHILD-WINCH", 1.5)
        if not (group and direct):
            return False, (f"mode {mode}: child {child.group(1)} in group {leader}: "
                           f"group kill {'ok' if group else 'LOST'}, direct kill {'ok' if direct else 'LOST'}")
        return True, f"mode {mode}: child {child.group(1)} in group {leader} received group and direct SIGWINCH"
    finally:
        g.close()


def main():
    for path in (ISH_BIN, FIXTURE_BIN):
        if not os.path.exists(path):
            sys.exit(f"missing {path} (build the CLI and compile the fixture)")
    failures = 0
    for mode in MODES:
        ok, message = run_mode(mode)
        print(("PASS " if ok else "FAIL ") + message)
        failures += 0 if ok else 1
    if failures:
        sys.exit(1)
    print("process-group-signals: PASS")


if __name__ == "__main__":
    main()
