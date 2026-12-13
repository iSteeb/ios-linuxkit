# ios-linuxkit 2.7.11 — 13 December 2026

## Changes

- Filesystems are files. A Linux filesystem used to be a directory of file
  contents next to a SQLite database holding every path, owner and mode, and
  every lookup opened a database transaction. It is now the Linux tree
  itself. The few things the host cannot hold (an owner other than root,
  set-id bits, device nodes) sit in an extended attribute on the files that
  have them. Measured on the Mac command line against 2.7.10's filesystem:
  listing a directory is 1.6 times faster, walking a 5,000-entry tree 2.1
  times, starting a shell 1.7 times. Creating a file went from 105 µs to
  47 µs and removing one from 85 µs to 29 µs. With four programs walking the
  tree at once, the old filesystem took five times as long as one program;
  this one takes 1.3 times, the same as plain files. Starting `node` or
  `python` does not change: that is the instruction interpreter's time.
- The Files app shows the filesystems: On My iPhone, termulator,
  Filesystems. Copy files in and out, edit a configuration, browse.
- An existing filesystem converts the first time the app launches, in
  place. Nothing is copied unless the storage refuses a rename. An
  interrupted conversion resumes at the next launch, and one that fails
  leaves the filesystem exactly as it was, readable as before.
- A fresh install imports the default filesystem straight into place; in
  the simulator it is ready 6 s after the first launch (2.7.10: about 8 s).
- Crashes fixed, from 10 crash reports taken off an iPhone running 2.7.7 to
  2.7.10:
  - Three were a segfault at `0x478`: a network change while no Linux
    system was running. The network-reachability callback rewrote
    `/etc/resolv.conf` without checking that init existed, which it has not
    since 2.7.7 made the boot wait for the foreground.
  - Seven were the system killing the app at suspension (`0xdead10cc`: iOS
    terminates an app that holds a SQLite lock when it suspends it). Seven
    filesystems no longer contain SQLite. One that stays on the old format
    now finishes and holds its transactions before the app is suspended.
  - `flock()` stays in the kernel instead of becoming a lock on the host,
    which iOS would also count at suspension.
  - `utimensat` with `UTIME_OMIT` or `UTIME_NOW` stored absurd timestamps
    on Apple hosts, which `git checkout` and `cp -p` use.
  - Directory write permission was never checked: any user could create in,
  or empty, any directory.
  - A directory name typed with the wrong case resolved to the real one.

## Compatibility

- A filesystem's directory layout changed from `data/` and `meta.db` to the
  tree itself. Exporting a filesystem to a tarball works for both layouts
  and gives the same archive. The command line keeps `-f` for a fakefs
  directory and adds `-h` for a plain one.
- `fakefsify`, and fakefs roots of the command line, work as before.
- Files made from outside, through the Files app, belong to root with the
  mode the Files app gave them.
- Mounting a folder from another app is now a real mount over a directory of
  the filesystem, on `/mnt/<name>` as before.

## Known limitations

- Verified in the iOS simulator (iPhone 18 Pro, iOS 27.0) and on the Mac
  command line, not on a physical device. On a phone, check: an upgraded
  filesystem converts and boots; a long build or package install; leaving
  the app during a build and coming back; the Files app showing the
  filesystem; a folder mounted from another app.
- The Files app can change or delete anything, including the files the
  system needs to start. Keep an export.
- A symlink's own owner and mode are not stored; they show as root and
  `0777`.
- A file that the Files app saves over may lose its extended attribute: an
  owner other than root, or set-id bits. Permission bits stay.
- From 2.7.10: a compiler run is still about 25 times slower than native,
  and App Review can object to background location in an app whose main
  purpose is something else, so Location Diary is optional and off.
