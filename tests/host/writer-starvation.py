#!/usr/bin/env python3
"""Address-space write-lock starvation inside the guest (CLI).

The kernel holds the address-space lock for reading while a thread executes
guest code and re-takes it at every quantum boundary. A writer (mmap, munmap,
mprotect, brk, a copy-on-write fault) must get the lock while other threads of
the same process keep running, not after they finish. The fixture runs one
such thread and times a 1 MiB map/touch/unmap and a second pthread_create
against it; both must stay under LIMIT_US while the first thread still runs.

Runs the fixture natively first for the reference order of magnitude, then in
the guest. Needs the built CLI and the static-musl fixture:
  zig cc -target aarch64-linux-musl -static -O2 -pthread \\
      -o build-arm64-linux/writer-starvation tests/host/writer-starvation.c
  ISH_BIN=build-arm64-linux/ish FIXTURE_BIN=build-arm64-linux/writer-starvation \\
      python3 tests/host/writer-starvation.py
"""
import os
import re
import subprocess
import sys

ISH_BIN = os.environ.get("ISH_BIN", "build-arm64-linux/ish")
FIXTURE_BIN = os.environ.get("FIXTURE_BIN", "build-arm64-linux/writer-starvation")
LIMIT_US = os.environ.get("LIMIT_US", "50000")
TIMEOUT_S = float(os.environ.get("TIMEOUT_S", "60"))
RESULT = re.compile(r"STARVATION mmap_us=(\d+) create_us=(\d+) spinner_running=(\d) limit_us=(\d+)")


def run(command):
    try:
        proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=TIMEOUT_S, universal_newlines=True)
    except subprocess.TimeoutExpired:
        return -1, f"timed out after {TIMEOUT_S:.0f} s"
    return proc.returncode, proc.stdout


def check(label, rc, out):
    match = RESULT.search(out)
    if rc == 0 and match and "RESULT PASS" in out:
        print(f"PASS {label}: {match.group(0)}")
        return 0
    detail = match.group(0) if match else out.strip()[-300:]
    print(f"FAIL {label} (exit {rc}): {detail}")
    return 1


def main():
    for path in (ISH_BIN, FIXTURE_BIN):
        if not os.path.exists(path):
            sys.exit(f"missing {path} (build the CLI and the fixture)")
    failures = 0
    failures += check("native", *run([FIXTURE_BIN, LIMIT_US]))
    failures += check("guest", *run([ISH_BIN, "-r", "/", FIXTURE_BIN, LIMIT_US]))
    if failures:
        sys.exit(1)
    print("writer-starvation: PASS")


if __name__ == "__main__":
    main()
