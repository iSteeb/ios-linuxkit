# ios-linuxkit 2.7.4 — 2 December 2026

## Changes

- Drag direction follows natural touch scrolling on screens a guest program
  owns (less, man, htop, tmux with mouse reporting, vim with `mouse=a`): a
  swipe up scrolls down, a swipe down scrolls back, exactly like scrolling
  the terminal's own scrollback. 2.7.3 used the mouse-wheel direction here.
- Everything in 2.7.3 applies: the startup fix, wheel events, taps and pastes
  reaching programs, tappable links, bracketed paste, mode-aware hardware key
  encoding, drag scrolling on the alternate screen, focus events and
  key-name tokens for the extra keys bar. See the
  [2.7.0 release notes](IOS_LINUXKIT_2.7.0.md).

## Compatibility

Same as 2.7.0: no guest-side changes; only the bytes the app sends for keys,
taps, wheel events and pastes change, following the modes each program already
requested.

## Known limitations

Same as 2.7.3. Touch-only: no mouse, trackpad or hover support. The Ghostty
frontend keeps legacy key handling without tap routing, wheel events or
bracketed paste.
