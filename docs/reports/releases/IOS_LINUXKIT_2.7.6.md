# ios-linuxkit 2.7.6 — 2 December 2026

## Changes

- Text selection is easier to place precisely. The loupe now magnifies the
  selection endpoint being moved (with its cell marked) instead of the area
  under the finger, and it moves out of the way at the screen edges. The
  handles stay fully reachable at the edges and keep their distance from the
  finger when dragged.
- Tap to adjust: with a selection, a tap outside it moves the nearest end to
  the tapped cell; a tap inside the selection clears it; a tap on a handle
  arms it (accent blue). An armed end then follows a drag anywhere on the
  screen at 1.5× in cell units, with the view following it and a light tick
  per cell.
- Fullscreen programs (tmux, pi, less, htop): dragging a selection to the top
  or bottom edge scrolls the window with acceleration while the start of the
  selection stays put, and the copy includes everything in between, across as
  many screens as you scroll.
- Everything in 2.7.5 applies: terminal resizes reach tmux and other programs,
  natural drag direction, the startup fix, wheel events, taps and pastes
  reaching programs, tappable links, bracketed paste, mode-aware hardware key
  encoding, focus events and key-name tokens for the extra keys bar.

## Compatibility

No guest-side changes. Selection is app-side; on screens a guest program
owns, the window is scrolled with the wheel events or cursor keys the program
already accepts.

## Known limitations

The scroll-and-stitch copy relies on matching row text across the program's
redraw; programs that repaint unrelated parts of the screen while scrolling
may lose a line at the boundary. While an end is armed, one-finger drags move
it instead of scrolling: tap the handle again to disarm, or tap inside the
selection to clear it. Links open on tap only when no selection is live.
Touch-only: no mouse, trackpad or hover support.
