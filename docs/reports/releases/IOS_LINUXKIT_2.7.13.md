# ios-linuxkit 2.7.13 — 15 December 2026

## Changes

- Shell process substitution works: `<(command)`, `>(command)`, `diff <(a)
  <(b)`, `mapfile < <(…)`. `/dev/fd`, `/dev/stdin`, `/dev/stdout` and
  `/dev/stderr` exist from the first boot, and opening one of those gives a
  new descriptor for the same file or pipe, as on Linux. Scripts and tools
  that read their input again through `/dev/stdin` (installers run with
  `curl | sh`, `ssh` reading a key from a pipe) work the same way.
- The old filesystem is gone. Since 2.7.11 a filesystem is the Linux tree
  itself; the SQLite-backed filesystem it replaced, and the code that
  converted the old layout, are no longer in the app. Nothing changes for a
  filesystem that 2.7.11 already converted, which is every filesystem that
  has started 2.7.11 once. The app no longer links SQLite and no longer has
  to quiesce a database before iOS suspends it.
- Host folders added under Settings mount as a filesystem over a directory
  of the Linux tree, as before.

## Fixes

- The app crashed the whole Linux system (host `SIGSEGV`) whenever a program
  ran `mkdir -p` on a top-level directory that already exists, `mktemp -d`,
  `install -d`, or any of `mkdir /`, `rmdir /`, `touch /`, `rm -f /`: 2.7.11
  dereferenced a missing parent for the root path. These now return what
  Linux returns (`EEXIST`, `EBUSY`, `EISDIR`), and the root can no longer be
  altered through them.
- On the command line, a filesystem directory carries its Linux ownership
  and modes on Linux hosts too (the attribute lives in the `user.`
  namespace there).

## Compatibility

- The command line has `-r` (a host directory as the guest sees the host)
  and `-h` (a filesystem tree, the app's format); `-f` is gone, and
  `hostfsify`/`unhostfsify` replace `fakefsify`/`unfakefsify` for import and
  export. `ISH_BIND_MOUNTS` makes real mounts; `:ro` is reported, not
  enforced.
- A filesystem still in the layout before 2.7.11 (`data/` and `meta.db`) is
  not read any more: start 2.7.11 once to convert it in place, then update.
- An imported FIFO keeps its mode but, on a Linux host, not an owner other
  than root (the host filesystem cannot hold that attribute on a FIFO).

## Known limitations

- Verified on a fresh install in the iOS simulator (iPhone 18 Pro, iOS 27.0:
  the filesystem imports and boots, the root-path operations and a pipe on
  `/dev/stdin` work, the app keeps running), with bash process substitution
  through the Mac command-line build, and on the Linux command line gates
  (hostfs fixture 131/131; 51 local-copy modes on both filesystems). Not run
  on a physical device before release. On a phone, check: a script that uses
  `mktemp -d` or `<( )` in bash; a package install over 2.7.11; the Files app
  showing the filesystem; a folder mounted from another app; leaving the app
  during a build and coming back.
