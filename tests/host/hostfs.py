#!/usr/bin/env python3
"""Linux filesystem semantics of a hostfs root, checked from inside the guest.

Builds tests/host/hostfs-fixture.c as a static musl aarch64 binary, puts it on
an empty directory, mounts that directory as the root with the CLI's -h, and
runs it. Every FAIL line the fixture prints is a failure.

  ISH_BIN=build/mac-release/ish python3 tests/host/hostfs.py
  ZIG="zig" ...                       (default: zig on PATH, else the mise-managed one)
"""
import os
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def ish_bin():
    if os.environ.get("ISH_BIN"):
        return os.environ["ISH_BIN"]
    for candidate in ("build-arm64-linux/ish", "build/mac-release/ish"):
        if os.path.exists(os.path.join(ROOT, candidate)):
            return candidate
    sys.exit("no CLI built; set ISH_BIN")


def build_fixture(zig, out):
    subprocess.run(zig + ["cc", "-target", "aarch64-linux-musl", "-static", "-O1", "-Wall", "-Wextra",
                          "-Wno-unused-parameter", "-o", out, os.path.join(HERE, "hostfs-fixture.c")],
                   check=True)


def main():
    # The fallback is the mise-managed zig, as the Makefile's ZIGCC does.
    have_zig = subprocess.run(["zig", "version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    zig = shlex.split(os.environ.get("ZIG", "zig" if have_zig else "mise x zig@0.14.1 -- zig"))
    work = tempfile.mkdtemp(prefix="hostfs-test-")
    try:
        root = os.path.join(work, "root")
        os.mkdir(root)
        fixture = os.path.join(root, "fixture")
        build_fixture(zig, fixture)
        os.chmod(fixture, 0o755)
        # A file made outside the guest has no Linux metadata and gets the defaults.
        with open(os.path.join(root, "hostfile"), "w") as f:
            f.write("from the host")
        os.chmod(os.path.join(root, "hostfile"), 0o640)

        run = subprocess.run([ish_bin(), "-h", root, "/fixture"], cwd=ROOT,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=600)
        failures = [line for line in run.stdout.splitlines() if line.startswith("FAIL")]
        oks = sum(1 for line in run.stdout.splitlines() if line.startswith("ok "))
        for line in run.stdout.splitlines():
            if line.startswith("FAIL") or line.startswith("  ("):
                print(line)
        print("hostfs: %d ok, %d failed, exit %d" % (oks, len(failures), run.returncode))
        if run.returncode != len(failures) and run.returncode != 100:
            print("hostfs: the fixture did not run to the end; stderr:")
            print(run.stderr[-2000:])
            return 1
        return 1 if failures else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
