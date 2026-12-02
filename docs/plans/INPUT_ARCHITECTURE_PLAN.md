# Plan — Input architecture: native per-surface bridging (A) vs Linux-native translation layer (B)

Status: DECIDED 2026-12-02 — **Option A only** (user decision; B and the X11/VNC track are not pursued). Touch-only interaction model. §4 is the active plan; §5–§6 are kept as the record of the rejected alternative.
Owner: agent + isteeb · Prereq: none
Related: `docs/plans/X11_RFB_DISPLAY_PLAN.md` (on hold), `docs/IOS_APPLICATION.md` §Terminal frontend, `docs/ARCHITECTURE.md`, `CONTINUITY.md`

Legend — Today: ✓ works · ◐ partial / hand-rolled · ✗ missing · ? unverified.
Pri: P0 breaks everyday TUIs · P1 expected by TUI users · P2 platform polish · P3 future.
Size: S <150 LOC + test · M 150–500 · L >500 or cross-layer. "Session" = one agent work session.

## 0. TL;DR

- The app was designed as a **native-touch terminal**: UIKit owns every input, xterm.js (in a WKWebView, `disableStdin: true`) only renders. That gives excellent touch UX (loupe, handles, output pill, pinch, extra-keys bar) but it means **every VT input/output protocol is re-implemented natively, one at a time**. The tmux wheel patch (commit `1e4c000b`) is the first of a *class*, not an exception.
- §3 is the full inventory of that class: ~70 surfaces across keyboard, pointer, touch, clipboard/files, system events and outputs.
- **Decision (2026-12-02):** stay native and patch per surface (Option A). This is a **touch application**: no mouse, trackpad or hover support (§3.4 is out of scope). Gesture model is fixed: tap = tap (a click when the guest has mouse reporting on), double tap = show/hide keyboard, hold = paste, hold-drag = select and copy (unchanged), drag = scroll. Outputs to bridge: bracketed paste (required), tappable OSC 8/URL links, the mode flags that drive input routing (alt-screen, mouse tracking, bracketed paste, application cursor keys, focus). Explicitly not wanted: bell/OSC 9 notifications, title bar (no tabs), dark-mode sync, OSC 133 prompt marks (no spare gesture; low value here).
- **Shipped in 2.7.0 (§4.2 rows 1–3, 6, 9 and the A.0 clean-ups):** xterm.js `term.modes` is the single source of truth (byte scanner removed), wheel/alternate-scroll routing, tap → link/click, bracketed paste, focus events, a mode-aware key encoder (modified arrows, Home/End/PgUp/PgDn, F1–F12, backtab, Ctrl+Shift fix, modifyOtherKeys when the program asks), extra-keys tokens for those keys. Host tests: `tests/host/xterm-input.test.ts`, `tests/host/xterm-wheel.test.ts`.
- The rest of §4.2 (keyboard shortcuts for copy/paste/find, drag & drop, background keep-alive, IME overlay, graphics) is optional follow-up, prioritized as listed.
- §5–§6 (Linux-native translation layer, Xvnc thin client, guest VT daemon) were scoped and compared; the user chose not to pursue them. Kept for the record; do not schedule.

## 1. Problem statement

Full-screen guest programs (tmux with `mouse on`, vim `mouse=a`, less, htop, fzf, neomutt, pi) change the terminal's **modes** (DECSET 1000/1002/1003/1006, 1049 alt-screen, 2004 bracketed paste, 1004 focus, DECCKM/DECKPAM keypad modes) and use **protocols** (SGR mouse, CSI u / modifyOtherKeys / kitty keyboard, synchronized output, OSC side-band). A native-touch app must know all of those modes to route touch and encode keys correctly — and it currently learns them by scanning the pty byte stream with a hand-rolled tracker (`xterm-term-bridge.js:22 createMouseModeTracker`, chunk-split carry, four modes only).

The tmux wheel patch solved one instance (pan → SGR wheel when 1000/1002/1003+1006 are on). The question is whether to keep solving instances (A) or move semantics into the guest (B).

## 2. Current architecture (verified in code)

```
UIKit (TerminalView.m, UITextInput + gestures + UIKeyCommand + pressesBegan)     ← all input decided here
   │ insertText: (\n→\r, Ctrl-bar → C0)   insertControlChar:   arrow: (DECCKM-aware via propUpdate)
   │ wheelPanned: → exports.nativeWheel(dy,x,y) → SGR 64/65 (bridge:94 synthesizeWheelSequence)
   │ paste: → insertText: (raw bytes, NO bracketed-paste wrap)   singleTapped: → clear selection only
   ▼
WKWebView: xterm.js 6 (canvas + ligatures + weblinks), disableStdin:true, allowProposedApi:true
   │ write() also feeds the byte scanner → native.setWheelMode(bool)   registerOscHandler(52) → native.setClipboard
   │ onData → native.sendInput(bytes) ────────────────────────────────────────────────┐
   ▼                                                                                     │
LinuxPTY.c (pty master) ◄───────────────────────────────────────────────────────────────┘
   ▼
guest (Alpine aarch64 under asbestos; userspace kernel: no evdev/uinput, sockets are host-passthrough)
```

Facts that shape both options:

| Fact | Where | Consequence |
|---|---|---|
| Native synthesizes every byte; xterm.js never sees keys | `xterm-term-bridge.js` `disableStdin: true`; `TerminalView.m:479–500`, `Terminal.m:347 arrow:` | Key encoding tables (modes, modifiers, protocols) live in ObjC and need an app build to change |
| VT state is mirrored by scanning output bytes | `createMouseModeTracker` (1000/1002/1003/1006 only) | Fragile (carry logic), partial, duplicates state xterm.js already exposes as `term.modes` |
| Tap never becomes a click, even in mouse mode | `TerminalView.m:686 singleTapped:` | tmux pane switch, htop, scrollbar drags, vim `mouse=a` clicks do not work |
| Paste bypasses bracketed paste | `TerminalView.m:553 paste:` → `insertText:` → `sendInput` | Multi-line paste executes line by line in shells; ble.sh cannot distinguish paste from typing |
| Modified arrows / F-keys / Home-End-PgUp-PgDn not encodable | `keyCommands` registers Ctrl+letters/symbols, bare arrows/Esc/Tab (`TerminalView.m:1044`) | ble.sh/nvim/tmux word-motion, window-resize and help keys unusable from a hardware keyboard |
| `handleKeyCommand:` tests Shift before Control | `TerminalView.m:1005–1035` | Ctrl+Shift+letter sends a capital letter |
| No pointer/trackpad plumbing | no `UIPointerInteraction`, no `allowedScrollTypesMask`, no hover | Trackpad scroll, hover, right/middle click, I-beam cursor all missing on iPad |
| Focus bridge toggles render focus only | `installNativeFocusAdapter`/`setXtermAppActive` | Mode-1004 `CSI I/O` on foreground/background probably never sent (?) |
| Frontend is already swappable | `USE_XTERM_RENDERER`, Ghostty-Web 0.9.3 on the same bridge (`docs/IOS_APPLICATION.md:95–101`) | Rendering engine can change without touching input plumbing — useful for B2-full |
| libvterm already in tree (host harness) | `tools/ish_sdl_vnc.c` (libvterm + libvncserver + SDL, `tools/run-sdl-vnc.sh`) | Precedent for "VT in the guest, pixels/frames to a client" |
| No kernel input subsystem | `docs/ARCHITECTURE.md` ("no device passthrough"); grep: no evdev/uinput | "Linux-native input" must be a socket protocol or a display server (RFB/X11), not uinput |
| Previous interaction model (finalized 2026-11-22) | CONTINUITY OUTCOMES | pan = scroll, pinch = font, double-tap = keyboard, long-press = paste/select, tap = dismiss — any change must be a deliberate decision |

## 3. Inventory — what else may ever need patching

Each row: what it is · status today · under A (native patch, size) · under B (free / still native).

### 3.1 Keyboard — software

| Surface | Today | A | B |
|---|---|---|---|
| Plain text, Return→CR, Backspace→DEL | ✓ | — | free |
| Ctrl bar → C0 controls (`insertControlChar:`) | ✓ | — | free |
| Autocorrect / smart quotes / capitals off | ✓ (UITextInput overrides) | — | still native (text-input config) |
| Extra keys bar (ESC/TAB/CTRL, editable center, ARROWS/PASTE) | ✓ `ExtraKeysBarView` | — | still native (UI) |
| IME marked text (CJK), dictation | ◐ `setMarkedText:` buffers, commits on `unmarkText` | overlay for composing region (M) | TEXT/MARK events (free) |
| Bracketed paste from PASTE key / popup / share | ✗ | wrap when mode 2004 on (S) | free (daemon wraps) |
| Option-as-Meta, Caps-Lock mapping, backtick→Esc, Ctrl+Space | ✓ `UserPreferences` | — | free (modifier table) |
| Key repeat, key-click sound/haptic | ✗ / ✗ | S / S | still native |

### 3.2 Keyboard — hardware (iPad USB/BT, Mac "Designed for iPad")

| Surface | Today | A | B |
|---|---|---|---|
| Letters/digits/punct, Ctrl+letter, Esc, Tab, arrows (bare) | ✓ `keyCommands` | — | free |
| Shift+arrows, Ctrl/Alt+arrows, Home/End/PgUp/PgDn/Ins/Del, F1–F12, Print/ScrLk | ✗ | emit per DECCKM + modifier encoding (M) | free |
| Ctrl+Shift+letter / Ctrl+Alt combos | ✗ (sends capital) | fix branch order (S) | free |
| modifyOtherKeys / CSI u output when the app requests it | ✗ | negotiate + encode (M–L) | free in B1 (xterm/kitty) · daemon add-on in B2 (libvterm is legacy-correct only) |
| Kitty keyboard protocol (nvim/fish/zellij Shift+Enter, Ctrl+Shift+x) | ✗ | (L) | free in B1 · daemon add-on in B2 |
| Key repeat for held keys | ? | timer-based repeat (S) | free |
| AltGr / non-US layouts, dead keys | ◐ via `insertText:` chars; Ctrl path uses `input` (US-centric) | use `UIKey.characters` + keyCode table (M) | free (HID→keysym/VTermKey table, §5.2) |
| Cmd-key app shortcuts (copy/paste/find/new tab/close) | ◐ font ±/0, settings, switch terminal | add Cmd+V/C/F/T/W/K (M) | still native |
| Fn/Globe, media/brightness keys, menu-key (iOS 17) | ✗ | ignore or map (S) | still native |

### 3.3 Pointer — touch (direct)

| Surface | Today | A | B |
|---|---|---|---|
| Tap = focus / dismiss selection | ✓ (by design) | — | still a policy decision |
| Tap = click when mouse tracking is on (tmux pane select, htop, buttons, scrollbar) | ✗ | route tap/drag to mouse protocol per `term.modes.mouseTrackingMode` (M) | free (PTR_ABS → `vterm_mouse_*`) |
| Drag = left-button drag when mouse tracking is on (tmux resize/select, vim visual, less scrollbar) | ✗ | (M, with A above) | free |
| Pan → wheel (1000/1002/1003 + 1006) | ✓ (tmux-wheel patch) | — | free (WHEEL → button 4/5/6/7) |
| Pan in alt-screen **without** mouse mode (less/man/vim-no-mouse/htop) → arrow keys ×3 (DECSET 1007 "alternate scroll") | ✗ | alt-screen flag → send ↑/↓ (S) | free (libvterm ALSCREEN prop) |
| Pan in main screen with mouse mode (btop, `less` with mouse) | ✓ via 1000/1002/1003 | — | free |
| Momentum after finger-up | ✗ (TODO from tmux patch) | `UIPanGestureRecognizer` velocity → decaying ticks (M) | still native (WHEEL phase events) |
| Horizontal pan → wheel 6/7 (tmux, vim `set mouse` hor scroll, less Shift+wheel) | ✗ | (S) | free |
| Pinch = font size | ✓ | — | still native |
| Wheel precision: SGR-Pixels (1016), pixel vs line ticks | ✗ | (S) | free (daemon chooses) |
| Double-tap word select / triple-tap line select passthrough to guest (xterm-style) when mouse on | ✗ | (S) | free |

### 3.4 Pointer — trackpad / mouse (iPadOS 13.4+, indirect)

| Surface | Today | A | B |
|---|---|---|---|
| Trackpad two-finger scroll reaches the wheel recognizer | ✗ (recognizer lacks `allowedScrollTypesMask`) | one line + testing (S) | still native (WHEEL source=trackpad) |
| Pointer position → motion events (mode 1003 all-motion: hover in vim/htop/tmux status) | ✗ no `UIPointerInteraction` | install + route to SGR motion (M) | free (PTR_ABS contact=trackpad) |
| Hover → I-beam / arrow / underline links | ✗ | `UIPointerStyle` per cell/OSC 22 (M) | still native (style from PROPS) |
| Left click / right click (two-finger tap, `buttonMask`) / middle click | ✗ | button mask → SGR 0/1/2 (M) | free |
| Relative mouse (`/dev/input` style, for games/mc) | ✗ | not planned | B1 via X (Xvnc pointer is absolute anyway); not needed for TUIs |
| Natural scrolling direction, pointer acceleration | system | respect `isDirectionalInversionEnabled` (S) | still native |
| Hardware mouse on iPhone (iOS 13+ AssistiveTouch) | ✗ | same path as trackpad (free once above) | same |

### 3.5 Touch gestures vs system

| Surface | Today | A | B |
|---|---|---|---|
| Home-indicator swipe, notification/control center, app switcher, 3-finger undo/redo, Split View/Stage Manager | system-owned | `preferredScreenEdgesDeferringSystemGestures` (optional, S) | same |
| Two-finger tap = right click (touch, no trackpad) | ✗ | custom gesture → button 2 (M) | still native |
| Long-press = paste popup / selection (current model) | ✓ | policy: in mouse mode long-press = right click? (decision) | same |
| Apple Pencil hover / double-tap | ✗ | (M) | hover free, tool switch native |
| Keyboard avoidance (resize vs overlay), split/floating keyboard, hardware-keyboard hides bar | ✓ / ✓ / ✓ (`hideExtraKeysWithExternalKeyboard`) | — | still native |

### 3.6 Clipboard, files, sharing, automation

| Surface | Today | A | B |
|---|---|---|---|
| OSC 52 set → pasteboard (256 KB cap) | ✓ | — | PROPS.clipboard (free) |
| Copy via native selection + auto-copy | ✓ | — | still native (renderer-side) |
| Paste via popup / PASTE key / Cmd+V | ✓ raw (no 2004 wrap) | (S, §3.1) | free |
| iOS 16+ paste banner (`UIPasteControl`, user gesture) | ◐ deferred | (S) | same |
| OSC 52 *query* (`OSC 52 ; ?`) | ? | answer only while active, or refuse (decision) | same |
| Drag & drop text/files into terminal (`UIDropInteraction`) | ✗ | upload to fakefs + insert quoted path (M) | still native (PASTE/PATH event) |
| Share extension / "Open in…" / Files app (`FileProvider` present) | ◐ FileProvider exists; share ext ✗ | (M) | same |
| Shortcuts / App Intents / URL scheme (`ish://run?…`) | ✗ | (M) | same |
| Universal Clipboard / Handoff | system | — | — |

### 3.7 Outputs — side-band and mode flags ("OSC 52 works — anything else?")

| Output | Today | A | B |
|---|---|---|---|
| SGR colors, 256/truecolor, bold/italic/underline/blink/dim/strike, wide/combining chars, ligatures | ✓ xterm.js canvas + LigaturesAddon | — | B2-full needs a native renderer (L) |
| **Mode flags that drive input routing**: alt-screen (1049), mouse tracking (1000/1002/1003), bracketed paste (2004), focus (1004), DECCKM/DECKPAM | ◐ scanner (mouse only) · DECCKM ✓ via propUpdate | read `term.modes` after `onWriteParsed`, delete the scanner (S–M) | free (`settermprop` → PROPS) |
| Bell (`BEL`) → haptic + sound + badge when backgrounded | ✗ | (S) | PROPS.bell (free) |
| OSC 0/1/2 title → window/split-view title, Cmd-Tab label, in-app header | ◐ xterm.js gets it; UI does not show it | (S) | PROPS.title (free) |
| OSC 9 / 777 / 1337 notifications → local notification when backgrounded, toast in-app | ✗ | (S–M) | PROPS.notification (free) |
| OSC 4/10/11/12 set+query → theme sync; `CSI ? 996 n` colorscheme → answer dark/light from `userInterfaceStyle`; palette follow iOS dark mode live | ◐ `setOverrideAppearance` sets theme; queries answered by xterm.js with current theme | verify + wire trait change → `term.options.theme` (S) | same (daemon forwards) |
| OSC 8 hyperlinks → tap to open (SFSafari), hover underline | ◐ WebLinksAddon loaded; taps deferred | tap-owner design (M) | same |
| OSC 133 / 1337 shell marks (ble.sh, fish) → prompt jump by swipe/scrollbar ticks | ✗ | (M, needs shell integration) | PROPS.marks (free) |
| OSC 7 cwd → title / "Open in Files" | ✗ | (S) | free |
| OSC 22 pointer shape (xterm) | ✗ | (S once pointer exists) | free |
| DECSCUSR cursor shape/blink → native cursor | ✓ (`htermCursorShape`) | — | B2-full renderer must keep (L) |
| Synchronized output (mode 2026) → coalesce frames | ? | verify xterm.js; else batch native refresh (S) | free in B1; B2-full renderer batches anyway |
| Scrollback: new-output pill, scroll-to-bottom, VoiceOver announce | ✓ / ✓ / ◐ | — | B2-full: `sb_pushline` (L) |
| Identity/queries: DA1/DA2, XTVERSION, XTGETTCAP (`TN`, `Co`, `RGB`, `Ms`), DECRQM, DECRQSS, CPR | ✓ xterm.js answers | keep `Ms` so tmux `set-clipboard` passthrough works | B1: xterm/kitty answer · B2: libvterm answers (legacy set) |
| Graphics: sixel / kitty / iTerm2 images | ✗ | ImageAddon (L, JSC memory) | B1: xterm sixel, kitty graphics (free) |

### 3.8 Platform / system events

| Surface | Today | A | B |
|---|---|---|---|
| App backgrounding: guest freezes, sshd listener dies on resume (CONTINUITY 2026-11-22) | ✗ no `beginBackgroundTask`, no audio keep-alive | `UIBackgroundTaskIdentifier` + optional silent-audio keep-alive setting (M, policy) | still native |
| Foreground/Background → focus events to guest | ? (§2) | (S) | free (FOCUS event) |
| Rotation / Split View / Stage Manager / external display → resize (`SIGWINCH`, tmux `window-size latest`) | ✓ fit + 150 ms debounce | external display = second scene (M) | RESIZE event (free) |
| Thermal state / Low Power / memory pressure → throttle, drop scrollback | ✗ | (S–M) | still native |
| Network path change → guest link up/down (`NWPathMonitor`) | ✗ (NETLINK_TAILSCALE.md is partial) | (M, kernel) | same |
| Face ID / passcode lock, secure input (no learning typed secrets) | ◐ autocorrect off | (S) | same |
| Notifications/badge/Live Activity/Widget from guest | ✗ | (M–L) | still native |
| VoiceOver over terminal content | ◐ `setEnableVoiceOverAnnounce` | (M) | B2-full: PROPS lines (free-ish) |

**Counts:** ≈72 surfaces · ✓ 24 · ◐ 11 · ✗ 31 · ? 6. P0/P1 gaps: 17 (listed in §4.2).

## 4. Option A — stay native, patch per surface

### 4.1 A.0 — structural clean-ups first (they shrink every later patch)

1. **Mode source of truth = xterm.js.** After `onWriteParsed`, read `term.modes` (`mouseTrackingMode`, `bracketedPasteMode`, `applicationCursorKeysMode`, `applicationKeypadMode`, `sendFocusMode`) and `term.buffer.active.type === 'alternate'`, push one `PROPS` message to native. Delete `createMouseModeTracker` and its carry logic. (S–M)
2. **One `InputEncoder`** (pure function, C or JS, host-tested under bun/CMake): `(HID usage, chars, modifiers, mode flags, negotiated protocol) → bytes`. Replaces ad-hoc `insertControlChar:`/`arrow:`/`handleKeyCommand:` branches; fixes Ctrl+Shift; adds modified arrows/F-keys; emits CSI u / modifyOtherKeys only when the app asked. (M)
3. **One `PointerRouter`** (native): given `PROPS.mouseTrackingMode`/alt-screen and the gesture, decide: native selection · click/drag passthrough · wheel ticks · alternate-scroll arrows · horizontal wheel. Tap, drag, long-press and double/triple-tap all go through it. (M)
4. **One `TerminalProps` bus** (JS → native `PROPS` message): title, bell, notification, cursor shape, colorscheme queries, hyperlink ranges, marks. Native UI subscribes. (S–M)
5. **Live tests for the right layer:** keep `tests/host/*.test.ts` on the pure pieces; retire the stale `xterm-scroll.test.ts` harness (fails on master). (S)

### 4.2 A.1 — patch list, prioritized (after A.0)

Decision 2026-12-02 applies: rows 4 and 8 (trackpad/pointer) are **out of scope** (touch application); rows 10, 11, 12, 17 (bell/notifications, title, dark-mode sync, OSC 133 marks) are **not wanted**. Rows 1, 2, 3, 6, 7, 9, 13 shipped in 2.7.0 (7 as modifyOtherKeys level tracking).

| # | Patch | Pri | Size | Notes |
|---|---|---|---|---|
| 1 | Bracketed paste (PASTE key, popup, Cmd+V) | P0 | S | wrap when `bracketedPasteMode` |
| 2 | Tap/drag passthrough in mouse mode (click, drag, double/triple) | P0 | M | tmux pane select/resize, htop, less |
| 3 | Alternate scroll: pan in alt-screen without mouse → ↑/↓ ×3 | P0 | S | less/man/vim/htop |
| 4 | Trackpad scroll (`allowedScrollTypesMask = continuous\|discrete`) | P0 | S | iPad users |
| 5 | Wheel momentum + horizontal (6/7) | P1 | M | closes tmux-patch TODOs |
| 6 | Hardware keys: modified arrows, F-keys, Home/End/PgUp/PgDn/Ins/Del; Ctrl+Shift fix | P0 | M | via `InputEncoder` |
| 7 | CSI u / modifyOtherKeys emission (pi inside tmux, nvim) | P1 | M–L | negotiate on DA/XTGETTCAP |
| 8 | Pointer: `UIPointerInteraction` + hover motion (1003) + click buttons + I-beam | P1 | M | needs `PointerRouter` |
| 9 | Focus events on active/inactive (mode 1004) | P1 | S | verify first |
| 10 | Bell + OSC 9/777/1337 → haptic/sound/local notification/badge | P1 | S–M | biggest "feels alive" win |
| 11 | Title (OSC 0/2) in UI + Cmd-Tab label | P1 | S | pi/neovim set titles |
| 12 | Dark-mode sync: OSC 10/11/12 + `CSI ? 996 n` + live trait change | P1 | S | nvim/btop/delta auto-theme |
| 13 | Tappable OSC 8 links (tap-owner design) | P1 | M | deferred since 11-21 |
| 14 | Cmd shortcuts: copy/paste/find/new/close | P2 | M | `UIMenuBuilder` discoverability |
| 15 | Drag & drop text/files; share extension; `UIPasteControl` | P2 | M | files → fakefs + path |
| 16 | Background keep-alive (`beginBackgroundTask` + optional audio) | P1 | M | policy decision needed |
| 17 | OSC 133 prompt marks + scrollbar ticks (needs ble.sh integration) | P2 | M | |
| 18 | IME composing-region overlay | P2 | S | |
| 19 | External display scene; thermal/Low-Power throttling; Face-ID lock | P2–3 | M | |
| 20 | Sixel/kitty graphics (ImageAddon) | P3 | L | |

Effort: A.0 ≈ 1.5–2 sessions; P0 rows ≈ 3–4 sessions; P1 rows ≈ 4–5 sessions; P2 ≈ 4 sessions. Every row ships via **app rebuild + devicectl reinstall** (Mac) and benefits from on-device verification through the `delphi→ish` tunnel.

### 4.3 A — costs and risks

- The matrix is **modes × devices × protocols**; each new mode/protocol is a new native patch and a new on-device test. The long tail never closes (kitty protocol, graphics, OSC 133, pointer shapes …).
- Native state mirrors VT state; drift between xterm.js and native = subtle bugs (already seen: `CSI ? 1007` never handled, focus bridge incomplete).
- Fixes are coupled to app releases (RootfsPatch only covers guest files).

## 5. Option B — Linux-native translation layer

### 5.1 Definition

The app stops *encoding* and starts *describing* input. A single, versioned **semantic event stream** goes to the guest; a Linux-native component owns the terminal state machine and produces the correct bytes for whatever is running (tmux, vim, pi, ble.sh), including all modes and protocols it supports. Outputs come back as structured **props**, not bytes to be scraped.

The same stream is the input layer for the X11 plan (B1), for a guest VT daemon (B2), and for anything later (Wayland/virtual display, evdev if the kernel ever grows one). "Native Linux expects" is realized as one of:

| Variant | Guest owns semantics via | Transport | App renders with | Status |
|---|---|---|---|---|
| **B1 — thin client** | a real X terminal (xterm / kitty / foot) on Xvnc | RFB 3.8 (keysym + abs pointer + clipboard + resize) | `DisplayMetalRenderer` from X11 plan (pixels) | planned, Phase 0 gate not run |
| **B2-lite — input encoder daemon** | `ish-inputd` (libvterm instance fed by a **tee of the pty output**, encodes input via `vterm_keyboard_*` / `vterm_mouse_*`, wraps paste, emits focus) | AF_UNIX SOCK_STREAM, host-passthrough (`fs/sock.c`) | **unchanged**: xterm.js keeps rendering | new |
| **B2-full — VT daemon + native renderer** | `ish-termd` (libvterm) emits cell diffs / props; xterm.js + WKWebView retired | same socket + cell protocol | new Metal/CoreText grid renderer | new; the renderer is the big ticket (L) |
| B3 — uinput/evdev | not available (no kernel input subsystem) | — | — | rejected |

B3 is listed only to close the door explicitly: "Linux-native input" here cannot mean evdev.

### 5.2 The translation layer (shared by B1/B2, and by A's `InputEncoder`)

```
ish-input v1  (app → guest, length-prefixed frames over one socket per terminal)
KEY     { hid: UIKeyboardHIDUsage, chars: utf8 (UIKey.characters, layout-correct),
          mods: shift|ctrl|alt|caps|meta|fn, act: press|repeat|release }
TEXT    { utf8 }                       # IME commit, dictation, soft-keyboard typing
MARK    { utf8, caret }                # IME composing (UI overlay; optional inline echo)
PTR_ABS { x, y, buttons: L|R|M|4..7?, contact: finger|trackpad|mouse }
WHEEL   { dx, dy, unit: line|pixel, phase: begin|change|end, momentum: bool }
PASTE   { utf8, source: clipboard|drop|share }
FOCUS   { in|out }
RESIZE  { cols, rows, cellW, cellH, pxW, pxH }
# guest → app
PROPS   { title, icon, bell, notify{severity,text}, cursor{shape,blink,visible},
          mouseTracking: none|x10|vt200|drag|any, altScreen, bracketedPaste, appCursorKeys,
          appKeypad, sendFocus, colors{fg,bg,cursor,palette}, colorscheme: dark|light,
          links[{range,url}], marks[{row,kind}], sync: begin|end, clipboard{bytes} }
```

Mapping tables (host-tested, shared with X11 `RFBKeyEvent`):

- **Key identity:** `UIKey.keyCode` is a HID usage; keep one table HID → {X keysym (B1), `VTermKey` + fallback unicode (B2), evdev code (future)}. Characters come from `UIKey.characters`/`charactersIgnoringModifiers` so non-US layouts, AltGr and dead keys are correct by construction; Ctrl/Alt chords are decided from `modifierFlags`, never from the glyph.
- **Pointer:** touch → `PTR_ABS` in cells/pixels with `contact=finger`; trackpad/mouse → `PTR_ABS` with `contact=trackpad` (iPadOS delivers absolute positions) plus `WHEEL` for scroll gestures; hardware relative mice are accumulated to absolute by the app. Buttons: `UIEvent.buttonMask` → L/R/M. Two-finger tap → R (native policy).
- **Modes are never sent**: the guest component owns them because it parses the same pty output the renderer sees (B2) or is the terminal emulator itself (B1).

### 5.3 B2-lite in detail (recommended first B step)

```
app LinuxPTY (pty master) ──tee──► ish-inputd (guest): libvterm parses output, tracks props
      ▲                                   │ PROPS (title/bell/mouse mode/altScreen/bracketedPaste…)
      │ bytes (correctly encoded)         ▼
ish-inputd ◄── KEY/TEXT/PASTE/PTR/WHEEL/FOCUS ── app InputTransport (native, thin)
```

- Guest work (C, ≈1.5–2 kloc): socket framing, libvterm instance, `settermprop` → PROPS, keyboard (`vterm_keyboard_key/unichar/start_paste/stop_paste`), mouse (`vterm_mouse_button/move` → X10/SGR/UTF-8 per libvterm state), wheel → button 4–7, focus → `CSI I/O` when `sendFocus`, alt-screen alternate-scroll. Ship via RootfsPatch (hot-patchable, no rebuild).
- App work (≈1 kloc): `InputTransport` (connect/reconnect per tty, frame writer), replace `insertText:`/`insertControlChar:`/`arrow:`/`wheelPanned:` byte synthesis with event emission (gesture recognizers stay), `PROPS` → existing UI (`setWheelMode` becomes `PROPS.mouseTracking`), keep xterm.js rendering and selection untouched.
- What it fixes immediately, with **no native protocol code**: 3.2 rows 2–6 (modified keys, Ctrl+Shift, layout/dead keys), 3.3 rows 2–4 (click/drag, alt-scroll), 3.4 rows 2–4 (hover, buttons), 3.1 bracketed paste, focus events; and it deletes the byte scanner.
- Limits: libvterm is **legacy-correct** (C0/SS3/CSI-modified arrows, SGR mouse, bracketed paste, focus) but has no CSI u / kitty protocol / graphics → those remain "B1 or daemon add-on". Rendering quirks (wide chars, ligatures) stay with xterm.js.
- Gate to measure (spike, 2 sessions): interpreted libvterm parse throughput on `yes | head -c 50M`-style output vs xterm.js time-to-paint; keystroke latency added by the socket hop; memory. Accept if parse ≥ 4× realtime output rate and added latency ≤ 5 ms.

### 5.4 B1 — Xvnc thin client (X11 plan, extended to terminals)

- Everything in §3 that is a *terminal* protocol is handled by xterm/kitty inside the guest; the app only maps HID → keysym, pointer → abs + buttons, clipboard ↔ `ClientCutText`/`ServerCutText`, resize via ExtendedDesktopSize, bell via RFB `Bell` message. Fonts, CJK/emoji, sixel/kitty graphics, ligatures (kitty) come from the X stack.
- Costs: X server + terminal under asbestos (Phase 0 gate: ≥5 fps text scroll); RAM (≈ 60–100 MB) on a jetsam-limited device; loses the native touch model unless re-implemented as gestures over RFB (selection, loupe, links → needs a "text scrape" channel, e.g. `xterm -j`/accessibility or a side socket); two UIs (native terminal vs display) unless the display becomes the primary terminal.
- Open question the Phase 0 spike must answer: does a *full-screen tmux inside xterm inside Xvnc* scroll and type at usable speed on iPoke?

### 5.5 B2-full — native renderer fed by libvterm cell events

- Wins: one VT parser (no xterm.js), no WKWebView per terminal (CONTINUITY: 7 WebProcesses seen), scrollback in native memory, VoiceOver from PROPS lines, synchronized frames by construction.
- Cost: the renderer (glyph atlas via CoreText, shaping/ligatures, emoji/CJK fallback, attributes, cursor, selection hit-testing, links) ≈ 3–5 sessions and the highest regression risk against a currently "excellent" touch layer. Do it only after B2-lite proves the daemon.

## 6. Comparison

| Criterion | A (patch per surface) | B1 (Xvnc thin client) | B2-lite (encoder daemon) | B2-full (daemon + renderer) |
|---|---|---|---|---|
| Terminal-protocol coverage | only what we patch | complete (xterm/kitty) | legacy-complete; modern protocols add-on | legacy-complete; add-ons in daemon |
| Native code per new protocol | M–L + rebuild | none | none (guest, hot-patchable) | none (guest) |
| Touch model | excellent (exists) | must be rebuilt over pixels | unchanged (exists) | must be rebuilt over cells |
| Rendering quality (fonts, CJK, ligatures) | xterm.js (good) | X fonts/fontconfig (good) | xterm.js (good) | new CoreText renderer (risk) |
| CPU under emulation | one parser (xterm.js, host-side) | X server + terminal in guest | two parsers (xterm.js host + libvterm guest) | one parser in guest |
| Memory | WKWebView per terminal | Xvnc + terminal + fb | unchanged | drops WKWebView |
| Effort to first value | hours (S patches) | weeks (Phase 0–5) | ≈ 2–3 sessions | ≈ 6–10 sessions |
| Risk | low per patch, drift over time | perf gate, UX parity | low (additive, feature-flagged) | high (renderer) |
| Testability | host tests on pure helpers | X11 plan's RFB tests | C unit tests on daemon + bun tests on transport | + renderer golden tests |
| visionOS / external display story | per-surface again | reuses `DisplaySession` | n/a (terminal-only) | n/a |

## 7. Decision and roadmap

**Decided 2026-12-02: Option A only.** No mouse/trackpad/hover support (touch application); no X11/VNC track (the X11 plan is on hold).

1. **A.0 clean-ups** — done in 2.7.0: `term.modes` as the source of truth (byte scanner removed), key encoder in the frontend (`encodeKey`, host-tested), scroll routing (`scrollRouting`), props bus (`propUpdate` carries mouseTracking/altScreen/bracketedPaste/sendFocus/modifyOtherKeys).
2. **A P0 patches** — done in 2.7.0: bracketed paste, tap → click in mouse mode, alternate scroll, hardware keys (modified arrows, Home/End/PgUp/PgDn, F1–F12, backtab, Ctrl+Shift order fix, modifyOtherKeys when requested), focus events, tappable links.
3. **Remaining rows of §4.2, optional, in order of value:** keyboard shortcuts for copy/paste/find (14), drag & drop + share + `UIPasteControl` (15), background keep-alive (16, policy decision), IME composing overlay (18), key repeat / haptic polish (3.1), graphics (20). Trackpad/pointer rows (§3.4) are **out of scope** by decision.
4. **Device validation** for 2.7.0 (needs the Mac build + iPoke): the fullscreen TUI corpus of §8 — tmux (`mouse on`: tap selects pane, drag scrolls, less/man/htop scroll), vim (paste without re-indent), ble.sh (multi-line paste as one unit, Shift/Ctrl+arrows, F-keys), pi (Ctrl+Shift combos).
5. **Rejected:** B1 (Xvnc thin client), B2 (guest encoder/VT daemon), B3 (hybrid auto-switching). §5–§6 remain as the record.

## 8. Test strategy

- **Host:** bun tests for pure helpers (existing pattern: `tests/host/xterm-wheel.test.ts`); C tests for `ish-inputd` (frame codec, HID→VTermKey table, mode-dependent encodings: app-cursor, keypad, bracketed paste, mouse encodings per tracking mode) driven by a scripted pty stream; table-driven "key × mode → expected bytes" fixtures.
- **Guest (Mac/Linux host `ish` CLI or on-device through `delphi→ish`):** the **fullscreen TUI corpus** as the acceptance set: tmux (`mouse on`, copy-mode, pane resize), nvim (`mouse=a`), less/man, htop/btop, fzf, neomutt, pi TUI, ble.sh (multi-line paste, `C-j`/`C-l`), zellij.
- **Device:** scripted checks over ssh (`ssh ish`), `devicectl launch --console` for logs (remember: the console watcher owns the app's lifetime), screenshot + `describe_image` for rendering.
- **Regression guard:** every patch in §4.2 names its corpus program and the gesture/key it must fix.

## 9. Decisions (answered 2026-12-02)

1. Tap in mouse mode = guest click (done); a tap with a live selection dismisses the selection first. Long-press keeps its paste/selection meaning.
2. Background keep-alive: not decided; optional follow-up (§4.2 row 16).
3. OSC 52 query: unchanged (refused; the bridge only handles set).
4. X11 is not pursued; `X11_RFB_DISPLAY_PLAN.md` is on hold.
5. B2-lite spikes: not run — Option A only.
6. OSC 133 prompt marks: not pursued — no spare gesture and little value in this app's use case.
7. Out of scope by decision: mouse, trackpad, hover, pointer shapes (touch application).
