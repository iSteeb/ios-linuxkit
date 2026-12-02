# ios-linuxkit 2.7.0 — 2 December 2026

## Changes

- Terminal input now follows the modes the guest program asks for. The
  terminal frontend reads its parser state after every update and uses it to
  encode keys, route touches and wrap pastes, instead of guessing from the
  output stream.
- Bracketed paste: pasted text is wrapped as a paste when the program enables
  it, so shells and editors no longer treat pasted lines as typed keystrokes
  (bash ran them one by one; vim indented each line deeper).
- Hardware keyboards: modified arrow keys, Home, End, Page Up, Page Down,
  F1–F12 and Shift+Tab reach the guest with the standard escape forms.
  Ctrl+Shift+letter no longer arrives as a capital letter, and programs that
  request xterm's modifyOtherKeys receive the modified-key encoding.
- Touch: a tap opens a link under the finger (URLs and OSC 8 hyperlinks), is a
  left click when the program has mouse reporting on (tmux, htop, vim with
  `mouse=a`), and otherwise clears a selection. Double tap, hold-to-paste and
  hold-drag selection are unchanged.
- Drag = scroll in more programs: with mouse reporting the pan becomes wheel
  events through the terminal's own mouse encoder (X10, UTF-8, SGR and pixel
  forms); on the alternate screen without mouse reporting (less, man, htop,
  vim without mouse) it sends cursor keys. The native scroll view is used
  everywhere else.
- Focus events are reported to programs that ask for them (DECSET 1004) when
  the app or terminal gains or loses focus.
- The extra keys bar accepts key names as tokens — F1–F12, Home, End, PgUp,
  PgDn, Ins, Del, Esc, Tab — sent as keys rather than typed text; the Ctrl
  bar applies to them.
- Host tests for the terminal bridge cover the key encoder, paste, taps,
  focus, mode tracking and scroll routing (`tests/host/xterm-*.test.ts`).

## Compatibility

No guest-side changes: the Linux runtime, rootfs and installed packages are
unchanged. The input changes only affect which bytes the app sends for keys,
taps and pastes, following the modes the program already requested.

The Ghostty frontend does not encode keys in the frontend; it keeps the
previous native key encoding and does not support tap routing or bracketed
paste. The default xterm.js frontend does.

## Known limitations

This is a source release, not a prebuilt signed application. The input
changes have host-side unit tests but have not yet been exercised on a
physical iPhone or iPad; verify tmux, vim, less, htop and the ble.sh prompt
on the device before relying on them.

Modified Enter, Tab and Space combinations use the legacy encodings unless the
program enables modifyOtherKeys level 2. Option-key combinations are only
claimed when the Option mapping is set to Escape. Key repeat and the kitty
keyboard protocol are not implemented. Graphics protocols (sixel, kitty
graphics) remain unsupported. The app still suspends in the background like
before; nothing in this release changes background behavior.
