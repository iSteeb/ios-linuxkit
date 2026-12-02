# ios-linuxkit 2.7.1 — 2 December 2026

## Changes

- Build fix: the terminal input release (2.7.0) failed to compile because a
  frontend capability flag was declared privately; it is now part of the
  terminal's public interface. No behaviour differs from 2.7.0.
- Everything in 2.7.0 applies: bracketed paste, mode-aware key encoding for
  hardware keyboards (modified arrows, Home/End/PgUp/PgDn, F1–F12,
  Shift+Tab, Ctrl+Shift fix, modifyOtherKeys on request), tap to open links
  or click in programs with mouse reporting, drag scrolling on the alternate
  screen, focus events, and key-name tokens for the extra keys bar. See the
  [2.7.0 release notes](IOS_LINUXKIT_2.7.0.md).

## Compatibility

Same as 2.7.0: no guest-side changes; only the bytes the app sends for keys,
taps and pastes change, following the modes each program already requested.

## Known limitations

Same as 2.7.0: the input changes have host-side unit tests but have not been
exercised on a physical device before this build. Touch-only: no mouse,
trackpad or hover support. The Ghostty frontend keeps legacy key handling
without tap routing or bracketed paste.
