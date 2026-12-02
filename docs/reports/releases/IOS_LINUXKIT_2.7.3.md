# ios-linuxkit 2.7.3 — 2 December 2026

## Changes

- Fixes the blank terminal on startup introduced in 2.7.0 and 2.7.1. The
  terminal frontend registered a sequence handler xterm.js rejects, which
  aborted the frontend before it could show any output. (2.7.2 contained the
  fix but failed to build.)
- Mouse and paste input are now encoded by the frontend itself, following the
  reporting modes the program enabled. xterm.js's own path for these is
  disabled in this app (the app owns the keyboard), so 2.7.0 and 2.7.1 would
  not have delivered wheel events, clicks or pastes even with a terminal
  visible.
- Taps on links use the same row and column convention as the terminal's link
  providers, so a tap on a URL or OSC 8 hyperlink opens it.
- Everything in 2.7.0 applies: bracketed paste, mode-aware key encoding for
  hardware keyboards (modified arrows, Home/End/PgUp/PgDn, F1–F12, Shift+Tab,
  Ctrl+Shift fix, modifyOtherKeys on request), tap to open links or click in
  programs with mouse reporting, drag scrolling on the alternate screen, focus
  events, and key-name tokens for the extra keys bar. See the
  [2.7.0 release notes](IOS_LINUXKIT_2.7.0.md).

## Compatibility

Same as 2.7.0: no guest-side changes; only the bytes the app sends for keys,
taps, wheel events and pastes change, following the modes each program already
requested.

## Known limitations

The input changes have host-side unit tests and were exercised against the
vendored terminal frontend in a headless browser, but not yet on a physical
device before this build. Touch-only: no mouse, trackpad or hover support. The
Ghostty frontend keeps legacy key handling without tap routing, wheel events or
bracketed paste.
