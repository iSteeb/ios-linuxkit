# ios-linuxkit 2.7.10 — 11 December 2026

## Changes

- Memory instructions cost the interpreter one dispatch less. A load or store
  used to be preceded by a separate step that saved the program counter for a
  precise fault; the instruction now carries that counter itself. One Go
  compiler invocation went from 24.6 s to 23.4 s on a 4-core ARM64 host
  (native 0.93 s), about 5 %.
- Everything in 2.7.8 and 2.7.9 applies: Location Diary, threads of one
  program running at the same time, system calls from several threads no
  longer queueing, and large programs no longer translating their code over
  and over.

## Compatibility

No guest-side changes. A fault on a load or store still reports the exact
instruction, retries it alone and runs it once; a new fixture checks this for
every affected load and store form.

## Known limitations

- A compiler run is still about 25 times slower than native: the interpreter
  spends about 26 host instructions per Linux instruction, and the rest of
  the distance is a long series of small cuts like this one.
- There is no Live Activity for Location Diary yet, and App Review can object
  to background location in an app whose main purpose is something else; the
  feature is optional and off by default.
- Validated on ARM64 Linux by automated gates and benchmarks, not on a
  physical device. Please check a long build with and without Location Diary,
  and a program that makes heavy use of memory (a large `go test`, `cargo
  build`).
