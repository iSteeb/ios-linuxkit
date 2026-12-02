# Plan — Selection precision: anchor-centric loupe, tap-to-extend, relative drag, scroll-and-stitch

Status: DECIDED and IMPLEMENTED 2026-12-02 (user decisions below) · Owner: agent + isteeb
Related: `IOS_APPLICATION.md` §Terminal frontend, `CONTINUITY.md`

## Problem

Long-press-drag selection with two direct-drag handles was hard to place
precisely: the finger covered the knob, the 44 pt hit box was half off-screen
at the edges, the loupe magnified the area around the *finger* and its frame
was clamped under the hand at the top of the screen, and in fullscreen guest
programs (tmux, pi) dragging past an edge could not scroll the window, so a
selection could never span more than one screen.

## Decisions (user, 2026-12-02)

- Relative drag gain 1.5× in cell units; armed endpoint drawn in the system
  accent blue with a thicker knob.
- Relative drags auto-scroll the view to follow the endpoint.
- Phases A (loupe), B (direct-drag polish) and C (tap-to-extend + relative
  drag) all implemented.
- In selection mode a single tap *extends* (the nearest endpoint jumps to the
  tapped cell). Exit: a tap inside the selection clears it; a tap on a handle
  arms or disarms it; double tap still toggles the keyboard.
- Fullscreen programs: dragging a selection to the top or bottom edge scrolls
  the window with acceleration while the original selection point is kept, so
  everything in between is copied.

## What shipped (2.7.6)

- **Anchor-centric loupe** (`updateLoupe(anchor, finger)`): magnifies the
  endpoint being moved, marks its cell with a footprint and crosshair, and the
  frame goes wherever there is room (`loupeFrame`): above, below, or beside
  the anchor, never under the finger.
- **Handles** (`TerminalSelectionHandle`): the 44 pt box stays fully on screen
  at the edges while the grabber stays on the anchor; armed = accent blue,
  thicker knob; idle = lighter, thinner. Direct drags keep the finger-to-anchor
  offset instead of snapping the anchor under the finger.
- **Tap-to-extend**: `extendSelectionToCell` moves the nearest visual endpoint
  to the tapped cell and makes it active; `inside` clears the selection.
- **Relative drag**: with an endpoint armed, a one-finger drag anywhere moves
  it (`nudgeSelection` with incremental deltas, 1.5× gain, sub-cell remainders,
  a selection-changed haptic per cell). In the normal buffer the view follows
  the endpoint into history; scrolling gestures are off while armed.
- **Scroll-and-stitch capture** for guest-owned screens (mouse reporting or
  the alternate screen): `selectionEdgeScroll` snapshots the screen, sends
  wheel events (tmux, pi) or cursor keys (less, htop) through the existing
  routing, and after the redraw `reconcileScroll` detects how far the window
  scrolled, moves the fixed endpoint with its text, and captures the selected
  lines that left the screen (partial anchor line included, wrapped rows
  joined). Scrolling back trims them again. `copy()` composes visible text
  with the captured lines. Native's edge auto-scroll (56 pt zone, ramp to
  2400 px/s) drives it during direct drags.
- Tests: `tests/host/xterm-selection.test.ts` (tap-to-extend, 1.5× nudge,
  scrollback follow, capture with a 25-line scroll and scroll-back, no-scroll
  redraw, pure helpers); the shared harness now has a buffer with line text.

## Alternatives considered

- Letting tmux do the selection (route hold-drags as mouse drags, copy via
  OSC 52): robust, but gives up the native loupe and handles; not chosen.
- Pinch-to-zoom around the anchor in selection mode: conflicts with pinch =
  font size; deferred.
- Arrow-key nudging of the armed endpoint from the extra-keys bar: cheap and
  exact; optional follow-up.

## Known limitations

- Capture relies on matching row text across the redraw; programs that repaint
  unrelated parts of the screen while scrolling (htop, pi) may lose a line at
  the boundary. Wheel ticks map to however many lines the program chooses.
- While an endpoint is armed, one-finger drags move it rather than scrolling;
  disarm by tapping the handle again or clear by tapping inside the
  selection.
- Links open on tap only when no selection is live.
