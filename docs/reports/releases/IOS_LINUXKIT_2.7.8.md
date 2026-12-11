# ios-linuxkit 2.7.8 — 11 December 2026

## Changes

- Threads of one Linux program now run at the same time. Before, a program
  with several threads (Go programs with more than one worker, Node.js, Rust
  and Java programs) ran them one after another as soon as one thread was
  busy computing: creating the next thread waited for the previous one to
  finish.
- System calls from several threads of one program no longer queue behind
  each other, so a thread that makes many of them (servers, timers, input and
  output) no longer slows the other threads down.
- Large programs no longer translate their code over and over. Before, an
  ordinary write to memory could discard the translated code of unrelated
  parts of the program: one run of the Go compiler translated about a
  hundred times more code than it contains. On a 4-core ARM64 host, `go build`
  of a small module went from 11 minutes to 5½, and a single compiler
  invocation from 56 s to 25 s.
- Everything in 2.7.7 applies: no more spurious "termulator has crashed"
  notifications. The app no longer wakes up in the background, and the Linux
  system starts when you open the app.

## Compatibility

No guest-side changes: Linux programs behave as before, and the Go toolchain's
settings (`GOMAXPROCS=2`, `asyncpreemptoff=1`) are unchanged in this build.

## Known limitations

Validated on ARM64 Linux only before this build (automated gates and
benchmarks), not yet on a physical device. Memory management is still
serialised per program, so a thread that constantly maps and unmaps memory
(heavy allocation, garbage collection) can still slow the other threads of
its program. The gains above were measured on a 4-core Linux host; the
device numbers may differ.
