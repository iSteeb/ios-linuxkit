/**
 * xterm-term-bridge.js — xterm.js terminal bridge for ios-linuxkit.
 *
 * Drop-in alternative to term.js (Ghostty). Uses the same native bridge API
 * (window.exports / webkit.messageHandlers) so the Obj-C host code doesn't
 * need changes — only the HTML entry point differs (xterm-term.html vs term.html).
 *
 * Build switch: in Terminal.m, load xterm-term.html instead of term.html to use
 * the xterm.js renderer instead of Ghostty WebGL/Canvas2D.
 */

// ── Pure helpers (testable under bun, no DOM/xterm needed) ────────────────
// The app owns every touch: native pan scrolls the normal-buffer scrollback,
// native text input feeds the pty. But the *bytes* a key press, a tap or a
// pan must produce depend on terminal modes the guest program controls
// (application cursor keys, mouse reporting, alternate screen, bracketed
// paste, focus reporting, modifyOtherKeys). xterm.js parses the pty output
// and therefore owns that state: the bridge reads `term.modes` after every
// parsed write and (1) mirrors the flags to native, (2) encodes input with
// them. No byte scanning of the output stream — one source of truth.

/** Mirrors the xterm.js state that input encoding and routing depend on. */
function modesToProps(modes, bufferType, modifyOtherKeys) {
    return {
        applicationCursor: !!(modes && modes.applicationCursorKeysMode),
        mouseTracking: (modes && modes.mouseTrackingMode) || 'none', // none|x10|vt200|drag|any
        altScreen: bufferType === 'alternate',
        bracketedPaste: !!(modes && modes.bracketedPasteMode),
        sendFocus: !!(modes && modes.sendFocusMode),
        modifyOtherKeys: modifyOtherKeys | 0,
    };
}

/**
 * Where a finger pan goes. Mouse reporting (tmux `mouse on`, vim mouse=a,
 * htop, less with mouse) takes wheel events; the alternate screen without
 * mouse reporting (less, man, vim without mouse, htop) has no scrollback to
 * pan, so terminals send cursor keys instead ("alternate scroll"). Otherwise
 * the native scrollview owns the pan (scrollback).
 */
function scrollRouting(props) {
    if (props.mouseTracking && props.mouseTracking !== 'none')
        return 'mouse';
    if (props.altScreen)
        return 'alt-scroll';
    return 'native';
}

const MOD_SHIFT = 1, MOD_ALT = 2, MOD_CTRL = 4, MOD_META = 8;

/** CSI modifier parameter: 1 = none, +1 shift, +2 alt, +4 ctrl, +8 meta. */
function modifierParam(mods) {
    return 1 + (mods.shift ? 1 : 0) + (mods.alt ? 2 : 0) + (mods.ctrl ? 4 : 0) + (mods.meta ? 8 : 0);
}

/** Legacy C0 byte for Ctrl + printable, as xterm sends it. Null if undefined. */
function legacyControlByte(ch) {
    if (ch === ' ' || ch === '2' || ch === '@')
        return '\x00';
    if (ch === '[' || ch === '3')
        return '\x1b';
    if (ch === '\\' || ch === '4')
        return '\x1c';
    if (ch === ']' || ch === '5')
        return '\x1d';
    if (ch === '^' || ch === '6')
        return '\x1e';
    if (ch === '-' || ch === '_' || ch === '7')
        return '\x1f';
    if (ch === '?' || ch === '/' || ch === '8')
        return '\x7f';
    const code = ch.toUpperCase().charCodeAt(0);
    if (code >= 0x41 && code <= 0x5a)
        return String.fromCharCode(code ^ 0x40);
    return null;
}

// Cursor keys: unmodified = CSI (SS3 in application-cursor mode), modified = CSI 1;m<final>.
const CURSOR_KEYS = {Up: 'A', Down: 'B', Right: 'C', Left: 'D', Home: 'H', End: 'F'};
// Tilde keys: CSI n~ unmodified, CSI n;m~ modified.
const TILDE_KEYS = {PageUp: 5, PageDown: 6, Insert: 2, Delete: 3,
    F5: 15, F6: 17, F7: 18, F8: 19, F9: 20, F10: 21, F11: 23, F12: 24};
// F1–F4: SS3 unmodified (xterm), CSI 1;m<final> modified.
const SS3_KEYS = {F1: 'P', F2: 'Q', F3: 'R', F4: 'S'};
const NAMED_KEYS = ['Up', 'Down', 'Right', 'Left', 'Home', 'End', 'PageUp', 'PageDown', 'Insert', 'Delete',
    'F1', 'F2', 'F3', 'F4', 'F5', 'F6', 'F7', 'F8', 'F9', 'F10', 'F11', 'F12',
    'Tab', 'Enter', 'Backspace', 'Escape', 'Space'];

/**
 * Encodes one key press as the bytes a terminal sends. `spec` = {key, shift,
 * ctrl, alt, meta}; `key` is a single character or one of NAMED_KEYS. `props`
 * is the mode state from modesToProps. Returns '' when nothing should be sent.
 *
 * Legacy encodings are used wherever they are universal (C0 for Ctrl+letter,
 * ESC prefix for Alt, CSI 1;m for modified cursor keys). Only combinations
 * without a legacy form (Ctrl+Shift+letter, modified Enter/Tab/Space/
 * Backspace) use the xterm modifyOtherKeys form, and only when the program
 * requested it with CSI > 4;n m.
 */
function encodeKey(spec, props) {
    const key = String(spec.key ?? '');
    const mods = {shift: !!spec.shift, ctrl: !!spec.ctrl, alt: !!spec.alt, meta: !!spec.meta};
    const m = modifierParam(mods);
    const modified = m > 1;
    const mok = (props && props.modifyOtherKeys) | 0;
    const appCursor = !!(props && props.applicationCursor);
    const csi27 = (code) => `\x1b[27;${m};${code}~`;

    if (CURSOR_KEYS[key]) {
        const final = CURSOR_KEYS[key];
        if (modified)
            return `\x1b[1;${m}${final}`;
        return (appCursor ? '\x1bO' : '\x1b[') + final;
    }
    if (TILDE_KEYS[key])
        return `\x1b[${TILDE_KEYS[key]}${modified ? `;${m}` : ''}~`;
    if (SS3_KEYS[key]) {
        const final = SS3_KEYS[key];
        return modified ? `\x1b[1;${m}${final}` : `\x1bO${final}`;
    }
    if (key === 'Escape')
        return '\x1b';
    if (key === 'Tab') {
        if (mods.shift)
            return '\x1b[Z';
        return modified && mok >= 2 ? csi27(9) : '\t';
    }
    if (key === 'Enter')
        return modified && mok >= 2 ? csi27(13) : '\r';
    if (key === 'Backspace')
        return modified && mok >= 2 ? csi27(127) : '\x7f';
    if (key === 'Space') {
        if (mods.ctrl && !mods.alt && !mods.shift)
            return '\x00';
        return modified && mok >= 2 ? csi27(32) : ' ';
    }
    if (key.length !== 1)
        return '';
    const upper = key.toUpperCase();
    if (mods.ctrl && (mods.shift || mods.alt)) {
        if (mok >= 2)
            return csi27(upper.charCodeAt(0));
        const c0 = legacyControlByte(key);
        return c0 ? (mods.alt ? '\x1b' : '') + c0 : '';
    }
    if (mods.ctrl) {
        const c0 = legacyControlByte(key);
        return c0 || '';
    }
    if (mods.alt)
        return '\x1b' + (mods.shift ? upper : key);
    if (mods.shift)
        return upper;
    return key;
}

/** Extra-keys bar tokens (used as button labels) that name keys instead of text. */
const EXTRA_KEY_TOKENS = {
    F1: 'F1', F2: 'F2', F3: 'F3', F4: 'F4', F5: 'F5', F6: 'F6', F7: 'F7', F8: 'F8',
    F9: 'F9', F10: 'F10', F11: 'F11', F12: 'F12',
    Home: 'Home', End: 'End', PgUp: 'PageUp', PgDn: 'PageDown', Ins: 'Insert', Del: 'Delete',
    Esc: 'Escape', Tab: 'Tab',
};

/**
 * Finds the link a cell belongs to the way xterm.js hover does: ask every
 * registered link provider for the row, then inclusive-test the linearized
 * cell index against each link range. Providers take and report 1-based rows
 * and columns (verified against the vendored xterm.js 6 and its addons);
 * callers pass `col`/`row` in that convention plus the buffer's scroll offset
 * `ydisp`. Calls `done(link | null)` once all replied.
 */
function linkAtPosition(providers, cols, ydisp, col, row, done) {
    const target = row + ydisp;
    const position = target * cols + col;
    let pending = providers.length;
    let found = null;
    if (pending === 0) {
        done(null);
        return;
    }
    for (const provider of providers) {
        provider.provideLinks(target, (links) => {
            for (const link of links || []) {
                const range = link.range;
                const start = range.start.y * cols + range.start.x;
                const end = range.end.y * cols + range.end.x;
                if (start <= position && position <= end)
                    found = link;
            }
            if (--pending === 0)
                done(found);
        });
    }
}

/** True for URLs the app may open from a tap (http/https only). */
function isOpenableUrl(text) {
    try {
        const url = new URL(text);
        return url.protocol === 'http:' || url.protocol === 'https:';
    } catch {
        return false;
    }
}

// ── Mouse and paste encoders ──────────────────────────────────────────────
// xterm.js runs with disableStdin (native owns the keyboard), and its
// coreService.triggerDataEvent is a no-op in that mode — so xterm's own mouse
// encoder (triggerMouseEvent) and term.paste() never deliver bytes. The bridge
// therefore takes only the *protocol state* from xterm.js (which DECSETs the
// program enabled) and encodes here, delivering through native.sendInput.

/** Modifier bits for mouse button codes (xterm): shift +4, alt +8, ctrl +16. */
function mouseModifierBits(mods) {
    return (mods && mods.shift ? 4 : 0) | (mods && mods.alt ? 8 : 0) | (mods && mods.ctrl ? 16 : 0);
}

/**
 * Encodes one mouse event as a "byte string" (char codes are bytes).
 * `event` = {button: 'left'|'middle'|'right'|'wheelUp'|'wheelDown', action:
 * 'press'|'release', col, row (0-based cells), x, y (pixels, optional), shift,
 * alt, ctrl}. `encoding` is xterm.js's active one: 'SGR', 'SGR_PIXELS' (ASCII
 * text), 'UTF8' (UTF-8 bytes of the legacy values) or 'DEFAULT' (X10 byte
 * format). Returns '' when the encoding cannot express the event (the legacy
 * formats carry no wheel buttons).
 */
function encodeMouseSequence(event, encoding) {
    const base = {left: 0, middle: 1, right: 2, wheelUp: 64, wheelDown: 65}[event.button];
    if (base === undefined)
        return '';
    const wheel = event.button === 'wheelUp' || event.button === 'wheelDown';
    const code = base + mouseModifierBits(event);
    if (encoding === 'SGR' || encoding === 'SGR_PIXELS') {
        const col = encoding === 'SGR_PIXELS' ? Math.max(0, Math.round(event.x ?? 0)) : event.col + 1;
        const row = encoding === 'SGR_PIXELS' ? Math.max(0, Math.round(event.y ?? 0)) : event.row + 1;
        // SGR: 'M' press/wheel, 'm' release (releases carry the released button).
        const final = !wheel && event.action === 'release' ? 'm' : 'M';
        return `\x1b[<${code};${col};${row}${final}`;
    }
    if (wheel)
        return '';
    // DEFAULT / UTF8: ESC [ M then three values offset by 32; a release is
    // reported with button 3 ("no button") in the legacy formats.
    const button = event.action === 'release' ? 3 : code;
    const values = [button + 32, event.col + 1 + 32, event.row + 1 + 32];
    if (values.some((v) => v > 255))
        return '';
    const text = String.fromCodePoint(...values);
    if (encoding === 'UTF8') {
        const utf8 = new TextEncoder().encode(text);
        return `\x1b[M${String.fromCharCode(...utf8)}`;
    }
    return `\x1b[M${text}`;
}

/** Paste bytes: newlines become CR (terminal convention); wrapped as a paste when DECSET 2004 is on. */
function encodePaste(text, bracketed) {
    const body = text.replace(/\r?\n/g, '\r');
    return bracketed ? `\x1b[200~${body}\x1b[201~` : body;
}

// ── Selection helpers (pure) ──────────────────────────────────────────────
// The native layer owns the gestures; these helpers decide what a gesture
// means in cell space so the rules can be tested without a terminal.

const ORDER_SCALE = 1000000; // row-major order key, cols < 1e6
const cellKey = (c) => c.row * ORDER_SCALE + c.col;

/** Visual endpoints in document order: [start, end] regardless of roles. */
function visualEndpoints(anchor, end) {
    return cellKey(anchor) <= cellKey(end) ? [anchor, end] : [end, anchor];
}

/** 'start' or 'end': the visual endpoint closest (in document order) to a cell. */
function nearestVisualEndpoint(anchor, end, cell) {
    const [start, visualEnd] = visualEndpoints(anchor, end);
    return Math.abs(cellKey(start) - cellKey(cell)) <= Math.abs(cellKey(visualEnd) - cellKey(cell)) ? 'start' : 'end';
}

/**
 * Relative drag ("nudge"): where an endpoint lands when the finger moves by
 * `translation` px with `gain`, starting from `base`. Rows are clamped to
 * [minRow, maxRow] (buffer bounds); `overflowRows` reports how far the
 * unclamped target lay beyond the clamp so the caller can scroll the window.
 */
function nudgeTarget(base, translation, cell, gain, cols, minRow, maxRow) {
    const dcol = Math.round((translation.x * gain) / cell.width);
    const drow = Math.round((translation.y * gain) / cell.height);
    const row = base.row + drow;
    return {
        col: Math.max(0, Math.min(cols - 1, base.col + dcol)),
        row: Math.max(minRow, Math.min(maxRow, row)),
        overflowRows: row < minRow ? row - minRow : row > maxRow ? row - maxRow : 0,
    };
}

/**
 * Where to put the loupe frame so it never sits under the finger. The loupe
 * shows the ANCHOR (the endpoint being moved), so its frame can go anywhere:
 * above the anchor if there is room (and it misses the finger), else below,
 * else beside it on whichever side has room, finally clamped on screen.
 * Coordinates are viewport CSS pixels; `gap` keeps the frame off the anchor.
 */
function loupeFrame(anchor, finger, viewport, diameter, gap) {
    const half = diameter / 2;
    const margin = 4;
    const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
    const overlapsFinger = (left, top) => finger &&
        finger.x >= left - 24 && finger.x <= left + diameter + 24 && finger.y >= top - 24 && finger.y <= top + diameter + 24;
    const candidates = [
        {left: anchor.x - half, top: anchor.y - diameter - gap},                 // above
        {left: anchor.x - half, top: anchor.y + gap},                           // below
        {left: anchor.x + gap + half, top: anchor.y - half},                    // right
        {left: anchor.x - gap - half - diameter, top: anchor.y - half},         // left
    ];
    let best = null;
    for (const c of candidates) {
        const left = clamp(c.left, margin, viewport.width - diameter - margin);
        const top = clamp(c.top, margin, viewport.height - diameter - margin);
        const onScreen = c.left >= margin - 0.5 && c.left <= viewport.width - diameter - margin + 0.5 &&
            c.top >= margin - 0.5 && c.top <= viewport.height - diameter - margin + 0.5;
        if (onScreen && !overlapsFinger(left, top))
            return {left, top};
        if (!onScreen && best === null)
            best = {left, top};
    }
    return best || {left: clamp(anchor.x - half, margin, viewport.width - diameter - margin),
        top: clamp(anchor.y - diameter - gap, margin, viewport.height - diameter - margin)};
}

// ── Scroll-and-stitch capture ─────────────────────────────────────────────
// On a screen the guest program owns (tmux, pi, less: no scrollback of our
// own), extending a selection past the top or bottom edge scrolls the window
// with wheel events / cursor keys. The window content then moves under the
// selection, so the fixed endpoint's row must follow its text and the lines
// that leave the screen must be captured, or the copy would lose them.

/** Index of the row of `screen` that `line` matches, searching near `from` first. */
function findLine(screen, line, from) {
    for (let d = 0; d < screen.length; d++) {
        for (const i of d === 0 ? [from] : [from - d, from + d]) {
            if (i >= 0 && i < screen.length && screen[i] === line)
                return i;
        }
    }
    return -1;
}

/**
 * How many rows the window content moved between two snapshots of the
 * selected screen rows: positive = content moved down (older text appeared
 * at the top: "scroll up"), negative = content moved up ("scroll down"),
 * 0 = no detected movement. `fixedBefore`/`fixedAfter` are the fixed
 * endpoint's rows in the two snapshots (they move with the content).
 */
function detectScroll(before, after, fixedBefore, fixedAfter) {
    if (before.length === 0 || after.length === 0)
        return 0;
    // The fixed endpoint's line is the most distinctive anchor: find where it went.
    const anchorLine = before[fixedBefore];
    if (anchorLine !== undefined) {
        const at = findLine(after, anchorLine, fixedAfter);
        if (at >= 0)
            return at - fixedBefore;
    }
    // Otherwise count row matches for each candidate shift and take the best.
    let best = 0, bestScore = 0;
    for (let shift = -(before.length - 1); shift < before.length; shift++) {
        let score = 0, overlap = 0;
        for (let i = 0; i < before.length; i++) {
            const j = i + shift;
            if (j >= 0 && j < after.length && before[i] !== '') {
                overlap++; // blank rows carry no evidence either way
                if (before[i] === after[j])
                    score++;
            }
        }
        // A shift explains the scroll when most of the rows that stayed on
        // screen match; ties go to the smaller shift.
        if (score >= 2 && score >= Math.ceil(overlap / 2) &&
            (score > bestScore || (score === bestScore && Math.abs(shift) < Math.abs(best)))) {
            bestScore = score;
            best = shift;
        }
    }
    return best;
}

/**
 * Applies a detected scroll to the capture state. `capture` (or null) holds
 * the lines that have left the screen, in document order, and the direction
 * the selection is being extended ('up' = finger at the top edge, fixed
 * endpoint leaving at the bottom; 'down' = the mirror). `leaving` are the
 * full row texts of the rows that leave the screen with this scroll (bottom
 * rows for 'up', top rows for 'down', in screen order), `fixedLine` is the
 * fixed endpoint's own (possibly partial) line when it leaves with them,
 * `reappearing` is how many rows came back on screen with a reverse scroll.
 * Returns the new capture (null once nothing is off-screen).
 */
function applyScrollToCapture(capture, direction, leaving, fixedLine, reappearing) {
    if (reappearing > 0 && capture) {
        // Scrolling back brings the newest captured rows back at the bottom in
        // 'up' mode, the oldest back at the top in 'down' mode.
        const kept = capture.direction === 'up'
            ? capture.lines.slice(0, Math.max(0, capture.lines.length - reappearing))
            : capture.lines.slice(reappearing);
        return kept.length ? {direction: capture.direction, lines: kept} : null;
    }
    let lines = capture ? capture.lines.slice() : [];
    if (direction === 'up') {
        // Content moved down: the bottom rows left. The fixed endpoint's line
        // leaves first and is the newest captured line; rows leaving later are
        // older and go in front of everything captured so far.
        if (fixedLine !== null && !capture)
            lines.push(fixedLine);
        lines = leaving.concat(lines);
    } else {
        // Content moved up: the top rows left. The fixed endpoint's line leaves
        // first and is the oldest captured line; rows leaving later are newer.
        if (fixedLine !== null && !capture)
            lines.push(fixedLine);
        lines = lines.concat(leaving);
    }
    return lines.length ? {direction, lines} : null;
}

/** Joins captured lines (document order) with the visible selection text. */
function composeSelectionText(capture, visibleText) {
    if (!capture || capture.lines.length === 0)
        return visibleText;
    const captured = capture.lines.join('\n');
    return capture.direction === 'up' ? joinLines(visibleText, captured) : joinLines(captured, visibleText);
}

function joinLines(a, b) {
    if (!a)
        return b;
    if (!b)
        return a;
    return a + '\n' + b;
}

if (typeof module !== 'undefined' && module.exports)
if (typeof module !== 'undefined' && module.exports)
    module.exports = {modesToProps, scrollRouting, modifierParam, legacyControlByte, encodeKey, NAMED_KEYS,
        EXTRA_KEY_TOKENS, linkAtPosition, isOpenableUrl, encodeMouseSequence, encodePaste,
        visualEndpoints, nearestVisualEndpoint, nudgeTarget, loupeFrame, detectScroll, applyScrollToCapture, composeSelectionText};

const __bootXtermBridge = async () => {
    'use strict';

    window.exports = {
        write() {},
        getSize: () => [0, 0],
        copy: () => false,
        setFocused() {},
        scrollToBottom() {},
        newScrollTop() {},
        nativeWheel() {},
        tapAt() {},
        paste() {},
        nativeKey() {},
        updateStyle() {},
        getCharacterSize: () => [0, 0],
        clearScrollback() {},
        setUserGesture() {},
        setAccessibilityEnabled() {},
    };

    const terminalElement = document.getElementById('terminal');
    const { Terminal, FitAddon, WebLinksAddon, LigaturesAddon } = window.xtermModules || {};
    const { CanvasAddon } = window.CanvasAddon || {};
    if (!Terminal || !FitAddon || !WebLinksAddon || !LigaturesAddon) {
        window.__terminalBootstrapLog?.('terminal xterm modules were not loaded');
        return;
    }
    if (!CanvasAddon) {
        window.__terminalBootstrapLog?.('terminal xterm canvas addon was not loaded');
        return;
    }

    const ansiColorNames = [
        'black',
        'red',
        'green',
        'yellow',
        'blue',
        'magenta',
        'cyan',
        'white',
        'brightBlack',
        'brightRed',
        'brightGreen',
        'brightYellow',
        'brightBlue',
        'brightMagenta',
        'brightCyan',
        'brightWhite',
    ];

    // ── Native bridge (same as term.js) ──────────────────────────────────────
    const native = new Proxy({}, {
        get(_, prop) {
            return (...args) => {
                if (!window.webkit?.messageHandlers?.[prop])
                    return;
                let body = null;
                if (args.length == 1)
                    body = args[0];
                else if (args.length > 1)
                    body = args;
                window.webkit.messageHandlers[prop].postMessage(body);
            };
        }
    });

    // ── Style state ──────────────────────────────────────────────────────────
    let styleState = {
        foregroundColor: '#d4d4d4',
        backgroundColor: '#1e1e1e',
        cursorColor: undefined,
        fontSize: 12,
        fontFamily: '"JetBrainsMono Nerd Font Mono", "FiraCode Nerd Font Mono", ui-monospace, "SFMono-Regular", Menlo, Monaco, monospace',
        colorPaletteOverrides: undefined,
        blinkCursor: false,
        cursorShape: 'BLOCK',
    };
    styleState = {...styleState, ...normalizeStyleUpdate(window.__terminalInitialStyle)};
    applyDocumentStyle(styleState);
    await loadConfiguredFont(styleState);

    let resizeFrame = null;
    let pendingScrollSync = false;
    let lastNativeScrollHeight;
    let lastNativeScrollTop;
    let nativeScrollRequest = null;
    let oldProps = {};
    let xtermAppActive = null;
    let selectionAnchor = null;
    let selectionEnd = null;
    // ── Selection precision state (native gestures drive these) ──────────
    let activeEndpoint = null;   // 'start' | 'end': armed for taps and relative drags
    let nudge = null;            // {which, rem}: relative drag in progress, sub-cell remainders
    let capture = null;          // lines that left the screen while a guest-owned window scrolled
    let pendingScroll = null;    // {before, fixedRole, fixedIndex, direction, attempts}: awaiting the redraw
    const NUDGE_GAIN = 1.5;
    function resetSelectionState() {
        activeEndpoint = null;
        nudge = null;
        capture = null;
        pendingScroll = null;
    }

    // Sets the VISUAL start or end endpoint; handles may cross, which swaps
    // the roles (native iOS behavior).
    function setVisualEndpoint(which, cell) {
        if (!selectionAnchor || !selectionEnd)
            return;
        const anchorIsVisualStart = cellLess(selectionAnchor, selectionEnd);
        if (which === 'start') {
            if (anchorIsVisualStart)
                selectionAnchor = cell;
            else
                selectionEnd = cell;
        } else {
            if (anchorIsVisualStart)
                selectionEnd = cell;
            else
                selectionAnchor = cell;
        }
    }
    function screenRowRange() {
        const buffer = term.buffer.active;
        return {min: buffer.viewportY, max: buffer.viewportY + term.rows - 1};
    }
    function clampToScreen(cell) {
        if (!cell)
            return cell;
        const range = screenRowRange();
        return {col: cell.col, row: Math.max(range.min, Math.min(range.max, cell.row))};
    }
    function endpointCell(which) {
        const [start, end] = visualEndpoints(selectionAnchor, selectionEnd);
        return which === 'start' ? start : end;
    }
    // Pixel centre of an endpoint's (screen-clamped) cell, in webView coordinates.
    function endpointPoint(which) {
        const screen = terminalElement.querySelector('.xterm-screen');
        const cell = getCellSize();
        if (!screen || !cell.width || !cell.height || !selectionAnchor || !selectionEnd)
            return null;
        const rect = screen.getBoundingClientRect();
        const c = clampToScreen(endpointCell(which));
        return {x: rect.left + (c.col + 0.5) * cell.width, y: rect.top + (c.row - term.buffer.active.viewportY + 0.5) * cell.height};
    }
    // Highlight the selection. While lines are captured off-screen, the
    // off-screen endpoint is clamped to the screen edge so the highlight
    // covers everything visible between the finger and that edge.
    // An endpoint that is off-screen while lines are captured is shown at the
    // screen edge on that side, spanning the edge row (bottom-right corner
    // when it left below, top-left when it left above).
    function clampForHighlight(cell) {
        const range = screenRowRange();
        if (cell.row > range.max)
            return {col: term.cols - 1, row: range.max};
        if (cell.row < range.min)
            return {col: 0, row: range.min};
        return cell;
    }
    function highlightSelection() {
        if (!selectionAnchor || !selectionEnd)
            return;
        if (capture)
            selectRange(clampForHighlight(selectionAnchor), clampForHighlight(selectionEnd));
        else
            selectRange(selectionAnchor, selectionEnd);
        reportSelectionGeometry();
    }
    // Text of a row as it is copied: trailing whitespace trimmed.
    function rowText(row) {
        const line = term.buffer.active.getLine(row);
        return line ? line.translateToString(true) : '';
    }
    // Snapshot of the selected rows and of the whole screen: texts and wrapped
    // flags are read once, because a guest window redraws under the selection.
    function snapshotRows(rows) {
        return {
            rows,
            texts: rows.map(rowText),
            wrapped: rows.map((row) => {
                const line = term.buffer.active.getLine(row);
                return line ? !!line.isWrapped : false;
            }),
        };
    }
    // Lines from a snapshot's rows (by row number); a wrapped row continues
    // the previous line. `extra` holds full (untrimmed) texts for continuations.
    function linesFromSnapshot(snapshot, rows) {
        const lines = [];
        for (const row of rows) {
            const i = snapshot.rows.indexOf(row);
            if (i < 0)
                continue;
            const line = term.buffer.active.getLine(row);
            if (snapshot.wrapped[i] && lines.length)
                lines[lines.length - 1] += line ? line.translateToString(false) : snapshot.texts[i];
            else
                lines.push(snapshot.texts[i]);
        }
        return lines;
    }
    // The whole screen (to detect how far a guest window scrolled) plus the
    // visible rows of the selection within it.
    function selectionRowSnapshot() {
        const [start, end] = visualEndpoints(selectionAnchor, selectionEnd);
        const range = screenRowRange();
        const from = Math.max(range.min, start.row);
        const to = Math.min(range.max, end.row);
        const rows = [];
        for (let row = from; row <= to; row++)
            rows.push(row);
        const screenRows = [];
        for (let row = range.min; row <= range.max; row++)
            screenRows.push(row);
        const selection = snapshotRows(rows);
        const screen = snapshotRows(screenRows);
        return {
            rows: selection.rows, texts: selection.texts, wrapped: selection.wrapped, selectionRows: rows,
            from, range,
            screenRows: screen.rows, screenTexts: screen.texts, screenWrapped: screen.wrapped,
        };
    }
    // The role that stays put while the other endpoint moves.
    function fixedRoleFor(moving) {
        if (moving === 'finger')
            return 'anchor';
        const anchorIsVisualStart = cellLess(selectionAnchor, selectionEnd);
        if (moving === 'start')
            return anchorIsVisualStart ? 'end' : 'anchor';
        return anchorIsVisualStart ? 'anchor' : 'end';
    }
    // Scrolls a guest-owned window (no scrollback of our own: tmux, pi, less)
    // to extend a selection past an edge, snapshotting the screen first so
    // the lines that leave it can be captured after the redraw. 'up' shows
    // older text (content moves down).
    function edgeScroll(direction, px, x, y, moving) {
        if (pendingScroll || px <= 0)
            return 0;
        const before = selectionRowSnapshot();
        const fixedRole = fixedRoleFor(moving);
        const fixedCell = fixedRole === 'anchor' ? selectionAnchor : selectionEnd;
        const fixedIndex = before.screenRows.indexOf(fixedCell.row);
        const ticks = feedWheel(direction === 'up' ? px : -px, x, y);
        if (ticks > 0)
            pendingScroll = {before, fixedRole, fixedIndex, direction, attempts: 0};
        return ticks;
    }
    function reconcileScroll() {
        if (!pendingScroll)
            return;
        const pending = pendingScroll;
        const after = selectionRowSnapshot();
        if (pending.attempts++ > 3) {
            pendingScroll = null; // the program did not scroll; nothing to capture
            return;
        }
        const shift = detectScroll(pending.before.screenTexts, after.screenTexts, pending.fixedIndex, pending.fixedIndex);
        const changed = pending.before.screenTexts.some((text, i) => text !== after.screenTexts[i]);
        if (shift === 0 && !changed)
            return; // wait for the redraw
        pendingScroll = null;
        if (shift === 0)
            return; // the program redrew without scrolling its text
        // The fixed endpoint moves with its text.
        const fixedCell = pending.fixedRole === 'anchor' ? selectionAnchor : selectionEnd;
        const fixedRowBefore = fixedCell.row;
        fixedCell.row += shift;
        const range = pending.before.range;
        const n = Math.min(Math.abs(shift), term.rows);
        let leavingRows = [];
        let fixedLine = null;
        let reappearing = 0;
        // Capture only while the fixed endpoint is off-screen on the side
        // opposite the finger: extending upward (finger at the top) pushes it
        // below the screen, extending downward pushes it above.
        if (pending.direction === 'up') {
            if (shift > 0 && fixedCell.row > range.max) {
                leavingRows = pending.before.selectionRows.filter((row) => row > range.max - n && row !== fixedRowBefore);
                if (fixedRowBefore <= range.max)
                    fixedLine = pending.before.texts[pending.before.selectionRows.indexOf(fixedRowBefore)].slice(fixedCell.col).trimEnd();
            } else if (shift < 0) {
                reappearing = n;
            }
        } else {
            if (shift < 0 && fixedCell.row < range.min) {
                leavingRows = pending.before.selectionRows.filter((row) => row < range.min + n && row !== fixedRowBefore);
                if (fixedRowBefore >= range.min)
                    fixedLine = pending.before.texts[pending.before.selectionRows.indexOf(fixedRowBefore)].slice(0, fixedCell.col + 1).trimEnd();
            } else if (shift > 0) {
                reappearing = n;
            }
        }
        const leaving = linesFromSnapshot(pending.before, leavingRows);
        capture = applyScrollToCapture(capture, pending.direction, leaving, fixedLine, reappearing);
        highlightSelection();
    }
    let lastNewOutputReport = 0;

    // ── Terminal setup ────────────────────────────────────────────────────────
    const term = new Terminal({
        cols: 80,
        rows: 24,
        fontSize: styleState.fontSize,
        fontFamily: styleState.fontFamily,
        theme: {
            foreground: styleState.foregroundColor,
            background: styleState.backgroundColor,
            cursor: styleState.cursorColor || styleState.foregroundColor,
            cursorAccent: styleState.backgroundColor,
        },
        cursorBlink: styleState.blinkCursor,
        cursorStyle: cursorStyleForXterm(styleState.cursorShape),
        allowTransparency: true,
        scrollback: 10000,
        // Guest tools occasionally die leaving the tty at -opost (bare-LF output);
        // convertEol makes the terminal CR-on-LF so output degrades gracefully
        // instead of staircase-rendering. Verified harmless for proper \r\n output.
        convertEol: true,
        disableStdin: true,  // iOS handles text input natively
        allowProposedApi: true,
        overviewRuler: {width: 0},
        smoothScrollDuration: 0,
        windowsMode: false,
    });

    const fitAddon = new FitAddon();
    term.loadAddon(new CanvasAddon());
    term.loadAddon(fitAddon);
    term.loadAddon(new WebLinksAddon());

    term.onData((data) => {
        native.sendInput(data);
    });
    // After every parsed write, mirror the modes the guest program changed
    // (DECSET-driven) to native and into the input encoder: one source of
    // truth (xterm.js), no scanning of the output stream.
    term.onWriteParsed(() => {
        syncModes();
        reconcileScroll();
    });
    term.onResize(() => {
        native.resize();
        scheduleScrollSync();
    });
    term.onScroll(() => {
        scheduleScrollSync();
        reportSelectionGeometry();
    });
    term.onSelectionChange(() => {
        reportSelectionGeometry();
    });
    // xterm.js does not track xterm's modifyOtherKeys (CSI > 4;n m): remember
    // the level the program asked for so the key encoder can use it. RIS (ESC c)
    // resets it, as in xterm. DECSTR (CSI ! p) cannot be hooked: xterm.js only
    // accepts the prefixes < = > ? for custom CSI handlers and throws on
    // anything else, which would abort the boot. Programs that set the level
    // reset it when they exit (vim, tmux, pi all do).
    term.parser.registerCsiHandler({prefix: '>', final: 'm'}, (params) => {
        if (Array.isArray(params) && Number(params[0]) === 4)
            modifyOtherKeys = Math.max(0, Number(params[1]) || 0);
        return false;
    });
    term.parser.registerEscHandler({final: 'c'}, () => {
        modifyOtherKeys = 0;
        return false;
    });

    // OSC 52: programs (local or over SSH, e.g. vim/tmux) yank to the clipboard
    // with ESC ] 52 ; c ; <base64> ST. Decode and forward to the system clipboard.
    const OSC52_MAX_BASE64 = 262144;
    try {
        term.parser.registerOscHandler(52, (data) => {
            try {
                // xterm delivers "c;<base64>" (strips the empty selection param);
                // be liberal and also accept ";c;<base64>".
                const parts = data.split(';');
                const clipboard = parts[0] === '' ? parts[1] : parts[0];
                const encoded = parts.slice(parts[0] === '' ? 2 : 1).join(';');
                if (clipboard !== 'c' || !encoded || encoded === '?')
                    return true;
                if (encoded.length > OSC52_MAX_BASE64)
                    return true;
                const binary = atob(encoded);
                const bytes = new Uint8Array(binary.length);
                for (let i = 0; i < binary.length; i++)
                    bytes[i] = binary.charCodeAt(i);
                native.setClipboard(new TextDecoder().decode(bytes));
            } catch (error) {
                native.log(`osc52 failed: ${error?.stack || error}`);
            }
            return true;
        });
    } catch (error) {
        native.log(`osc52 registration failed: ${error?.stack || error}`);
    }

    term.open(terminalElement);
    installNativeFocusAdapter();
    installLigatures();
    disableWebTextInput();
    installFocusBridge();
    fitAddon.fit();
    scheduleScrollSync();

    // ── Resize handling ──────────────────────────────────────────────────────
    let resizeDebounce = null;

    function fitTerminal() {
        if (resizeFrame !== null)
            return;
        resizeFrame = requestAnimationFrame(() => {
            resizeFrame = null;
            const buffer = term.buffer.active;
            // Preserve what the user is looking at across reflows (keyboard
            // show/hide, font size changes, rotation): follow the newest line
            // if we were at the bottom, otherwise keep the same top line.
            const wasFollowing = buffer.viewportY >= buffer.baseY;
            const previousTopLine = buffer.viewportY;
            fitAddon.fit();
            const newBuffer = term.buffer.active;
            if (wasFollowing) {
                term.scrollToBottom();
            } else if (previousTopLine > 0) {
                term.scrollToLine(Math.min(previousTopLine, newBuffer.baseY));
            }
            // Keyboard animations refit every frame; notify the guest of its
            // new window size only once things settle (one SIGWINCH, not 60).
            if (resizeDebounce !== null)
                clearTimeout(resizeDebounce);
            resizeDebounce = setTimeout(() => {
                resizeDebounce = null;
                native.resize();
            }, 150);
            scheduleScrollSync();
        });
    }

    const ro = new ResizeObserver(() => fitTerminal());
    ro.observe(terminalElement);

    // ── Exports (native → JS) ────────────────────────────────────────────────
    function latin1StringToBytes(str) {
        const bytes = new Uint8Array(str.length);
        for (let i = 0; i < str.length; i++) {
            bytes[i] = str.charCodeAt(i) & 0xff;
        }
        return bytes;
    }

    // ── Mode flags (xterm.js is the source of truth) ─────────────────────
    // syncModes() runs after every parsed write: it mirrors the state that
    // input routing/encoding depends on to native (propUpdate, plus
    // setWheelMode = "finger pans must reach the guest") and keeps modeProps
    // for the key encoder, alternate scroll, paste wrapping and focus events.
    let modifyOtherKeys = 0;
    let modeProps = modesToProps(null, 'normal', 0);
    let panFeedsGuest = false;
    const ALT_SCROLL_LINES = 3;
    let wheelRemainder = 0;

    function syncModes() {
        modeProps = modesToProps(term.modes, term.buffer.active.type, modifyOtherKeys);
        for (const name of Object.keys(modeProps))
            syncProp(name, modeProps[name]);
        // Native pan must become guest input while a program owns scrolling
        // (mouse reporting, or the alternate screen without scrollback).
        const feedsGuest = scrollRouting(modeProps) !== 'native';
        if (feedsGuest !== panFeedsGuest) {
            panFeedsGuest = feedsGuest;
            native.setWheelMode(feedsGuest);
        }
    }

    // Finger pan or edge-scroll delta into guest input (wheel events with mouse
    // reporting, cursor keys on the alternate screen). Returns the ticks sent.
    function feedWheel(deltaY, x, y) {
        if (!Number.isFinite(deltaY) || deltaY === 0)
            return 0;
        const routing = scrollRouting(modeProps);
        if (routing === 'native')
            return 0;
        const cell = getCellSize();
        if (!cell.width || !cell.height)
            return 0;
        // One wheel tick per two cell heights of pan travel; the remainder
        // carries sub-tick deltas so slow pans accumulate instead of rounding away.
        const tickPx = Math.max(8, cell.height * 2);
        wheelRemainder += deltaY;
        let ticks = Math.trunc(wheelRemainder / tickPx);
        if (ticks === 0)
            return 0;
        wheelRemainder -= ticks * tickPx;
        if (wheelRemainder > tickPx)
            wheelRemainder = tickPx;
        else if (wheelRemainder < -tickPx)
            wheelRemainder = -tickPx;
        // Cell under the touch point — multi-pane tmux layouts route the
        // wheel to the pane the finger is over.
        const here = cellAt(x, y);
        if (!here)
            return 0;
        const {col, row} = here;
        const scrollDown = deltaY < 0; // swipe up = scroll down (natural)
        const count = Math.abs(ticks);
        if (routing === 'mouse') {
            for (let i = 0; i < count; i++)
                sendMouseEvent(scrollDown ? 'wheelDown' : 'wheelUp', 'press', col, row, x, y);
        } else {
            const seq = encodeKey({key: scrollDown ? 'Down' : 'Up'}, modeProps);
            native.sendInput(seq.repeat(count * ALT_SCROLL_LINES));
        }
        return count;
    }

    // One mouse event, encoded here (see encodeMouseSequence) with the
    // encoding xterm.js selected from the program's DECSETs (1005/1006/1016),
    // delivered directly to native — xterm's own path is gated by disableStdin.
    function sendMouseEvent(button, action, col, row, x, y) {
        const service = term._core?.coreMouseService;
        if (!service) {
            native.log('xterm coreMouseService unavailable; mouse event dropped');
            return false;
        }
        if (service.activeProtocol === 'NONE' || service.activeProtocol === undefined)
            return false;
        const bytes = encodeMouseSequence({button, action, col, row, x, y}, service.activeEncoding);
        if (!bytes)
            return false;
        // ASCII (SGR forms) goes as text; the legacy byte formats carry bytes
        // >= 0x80 and must not be UTF-8 encoded on the way to the pty.
        let raw = false;
        for (let i = 0; i < bytes.length; i++)
            raw ||= bytes.charCodeAt(i) > 127;
        native.sendInput(raw ? Array.from(bytes, (ch) => ch.charCodeAt(0)) : bytes);
        return true;
    }

    window.exports = {
        write(data) {
            const bytes = typeof data === 'string' ? latin1StringToBytes(data) : new Uint8Array(data);
            term.write(bytes, scheduleScrollSync);
            maybeReportNewOutput();
        },
        getSize() {
            return [term.cols, term.rows];
        },
        copy() {
            // Visible selection plus any lines captured while a guest-owned
            // window scrolled under the selection (they are no longer on screen).
            return composeSelectionText(capture, term.getSelection());
        },
        beginSelection(x, y) {
            resetSelectionState();
            selectionAnchor = selectionCell(x, y);
            if (!selectionAnchor)
                return;
            // Long-press selects the word under the finger, like iOS text fields.
            const word = wordRangeAt(selectionAnchor);
            if (word) {
                selectionAnchor = word.start;
                selectionEnd = word.end;
                selectRange(selectionAnchor, selectionEnd);
            } else {
                // Blank area: keep the anchor for drag-extend, but never create
                // an empty selection (a zero-length selection is sticky and
                // used to wedge the tap-to-focus handler).
                selectionEnd = selectionAnchor;
            }
            activeEndpoint = 'end';
        },
        extendSelection(x, y) {
            const end = selectionCell(x, y);
            if (!selectionAnchor || !end)
                return;
            selectionEnd = end;
            highlightSelection();
        },
        moveSelectionEndpoint(which, x, y) {
            // Move the VISUAL start or end endpoint, whichever side the anchor
            // currently is. Handles may cross: dragging the start handle past
            // the end naturally swaps their roles (native iOS behavior).
            const cell = selectionCell(x, y);
            if (!cell || !selectionAnchor || !selectionEnd)
                return;
            setVisualEndpoint(which, cell);
            activeEndpoint = which;
            highlightSelection();
        },
        // Tap-to-extend: the visual endpoint nearest to the tapped cell jumps
        // there and becomes the active one. 'inside' when the tap landed on
        // the selection itself (native clears it then).
        extendSelectionToCell(x, y) {
            const cell = selectionCell(x, y);
            if (!cell || !selectionAnchor || !selectionEnd)
                return null;
            const [start, end] = visualEndpoints(selectionAnchor, selectionEnd);
            if (cellKey(start) <= cellKey(cell) && cellKey(cell) <= cellKey(end))
                return 'inside';
            const which = nearestVisualEndpoint(selectionAnchor, selectionEnd, cell);
            setVisualEndpoint(which, cell);
            activeEndpoint = which;
            highlightSelection();
            return which;
        },
        setActiveEndpoint(which) {
            if ((which === 'start' || which === 'end') && selectionAnchor && selectionEnd)
                activeEndpoint = which;
            return activeEndpoint;
        },
        activeEndpoint() {
            return activeEndpoint;
        },
        endpointPoint(which) {
            return endpointPoint(which);
        },
        // Relative drag: the armed endpoint follows finger motion anywhere on
        // the screen with gain 1.5 in cell units, so the finger never covers
        // it and edges are easy. Deltas are incremental pixels.
        beginNudge(which) {
            if (!selectionAnchor || !selectionEnd)
                return;
            activeEndpoint = which;
            nudge = {which, rem: {col: 0, row: 0}};
        },
        nudgeSelection(which, dx, dy) {
            if (!nudge || nudge.which !== which || !selectionAnchor || !selectionEnd)
                return null;
            const cell = getCellSize();
            if (!cell.width || !cell.height)
                return null;
            nudge.rem.col += (dx * NUDGE_GAIN) / cell.width;
            nudge.rem.row += (dy * NUDGE_GAIN) / cell.height;
            const steps = {col: Math.trunc(nudge.rem.col), row: Math.trunc(nudge.rem.row)};
            nudge.rem.col -= steps.col;
            nudge.rem.row -= steps.row;
            if (steps.col === 0 && steps.row === 0)
                return clampToScreen(endpointCell(which));
            const current = clampToScreen(endpointCell(which));
            const range = screenRowRange();
            const buffer = term.buffer.active;
            let target = {col: current.col + steps.col, row: current.row + steps.row};
            let overflow = 0;
            if (target.row < range.min)
                overflow = target.row - range.min;
            else if (target.row > range.max)
                overflow = target.row - range.max;
            target = {col: Math.max(0, Math.min(term.cols - 1, target.col)), row: Math.max(range.min, Math.min(range.max, target.row))};
            setVisualEndpoint(which, target);
            if (overflow !== 0) {
                if (buffer.type === 'normal') {
                    // Our own scrollback: follow the endpoint into history.
                    const loose = {col: target.col, row: target.row + overflow};
                    setVisualEndpoint(which, {col: loose.col, row: Math.max(0, Math.min(buffer.length - 1, loose.row))});
                    const moved = endpointCell(which);
                    const keep = moved.row < buffer.viewportY ? moved.row
                        : moved.row > buffer.viewportY + term.rows - 1 ? moved.row - term.rows + 1 : buffer.viewportY;
                    if (keep !== buffer.viewportY) {
                        term.scrollToLine(keep);
                        scheduleScrollSync();
                    }
                } else {
                    // Guest-owned screen: scroll the window with wheel/cursor
                    // input; the lines that leave the screen are captured.
                    const point = endpointPoint(which) || {x: 0, y: 0};
                    edgeScroll(overflow > 0 ? 'down' : 'up', Math.abs(overflow) * cell.height * 2, point.x, point.y, which);
                }
            }
            highlightSelection();
            native.selectionTick();
            return clampToScreen(endpointCell(which));
        },
        endNudge() {
            nudge = null;
        },
        // Loupe on an endpoint (relative drags); direct drags pass the anchor
        // point explicitly (finger + grab offset).
        loupeForEndpoint(which) {
            const point = endpointPoint(which);
            if (point)
                updateLoupe(point.x, point.y, null);
        },
        selectAll() {
            selectionAnchor = {row: 0, col: 0};
            selectionEnd = {row: term.buffer.active.length - 1, col: term.cols - 1};
            term.selectAll();
        },
        clearSelection() {
            resetSelectionState();
            term.clearSelection();
        },
        setFocused(focused) {
            terminalElement.classList.toggle('terminal-focused', !!focused);
            setXtermAppActive(!!focused);
        },
        scrollToBottom() {
            term.scrollToBottom();
            scheduleScrollSync();
        },
        newScrollTop(top) {
            if (!Number.isFinite(top))
                return;
            const cellHeight = getCellSize().height;
            if (!cellHeight)
                return;
            const buffer = term.buffer.active;
            const line = Math.max(0, Math.min(buffer.baseY, Math.round(top / cellHeight)));
            // UIKit owns fractional offsets and momentum. Do not snap its
            // offset back to the rounded row when acknowledging this request.
            nativeScrollRequest = {buffer, line, cellHeight};
            term.scrollToLine(line);
            scheduleScrollSync();
        },
        // Native pan while a guest program owns scrolling. Mouse reporting
        // (tmux `mouse on`, vim mouse=a, htop, less with mouse) gets wheel
        // events in the program's encoding (X10/UTF-8/SGR/SGR-pixels,
        // whichever it enabled). The alternate screen without mouse reporting
        // (less, man, htop, vim without mouse) has no scrollback, so pans
        // become cursor keys — "alternate scroll", three lines per tick.
        // Direction is natural touch scrolling, like the native scrollview:
        // the content follows the finger. UIKit's dy is positive when the
        // finger moves DOWN, so a swipe UP (negative dy) reveals what is
        // below = scroll DOWN; a swipe DOWN scrolls back. (A mouse wheel is
        // the other way around; this is a touch app.)
        nativeWheel(deltaY, x, y) {
            feedWheel(deltaY, x, y);
        },
        // Selection edge scrolling driven by native (a direct drag held at the
        // top/bottom edge while a guest program owns the screen). Returns how
        // many wheel ticks went out; the bridge captures the lines that leave.
        selectionEdgeScroll(direction, px, x, y, moving) {
            return edgeScroll(direction, px, x, y, moving || 'finger');
        },
        // Single tap (native defers it until double-tap is ruled out).
        // 1. A link under the finger (OSC 8 hyperlink or URL text) opens in
        //    the browser — same hit test xterm.js uses for hover underlines.
        // 2. With mouse reporting on (tmux `mouse on`, htop, vim mouse=a), the
        //    tap is a left click where the finger landed.
        // 3. Otherwise a deliberate tap just clears a live selection.
        tapAt(x, y) {
            const cell = cellAt(x, y);
            if (!cell)
                return;
            const {col, row} = cell;
            // xterm.js keeps the registry of link providers (OSC 8 hyperlinks,
            // the URL addon) on its core; ask each for the row under the finger.
            const providers = (term._core?._linkProviderService || term._linkProviderService)?.linkProviders;
            if (!providers)
                native.log('xterm link provider service unavailable; taps cannot open links');
            // Providers use 1-based rows/columns (see linkAtPosition).
            linkAtPosition(providers || [], term.cols, term.buffer.active.baseY, col + 1, row + 1, (link) => {
                const url = link && typeof link.text === 'string' ? link.text : '';
                if (isOpenableUrl(url)) {
                    native.openLink(url);
                    return;
                }
                if (modeProps.mouseTracking !== 'none') {
                    sendMouseEvent('left', 'press', col, row, x, y);
                    sendMouseEvent('left', 'release', col, row, x, y);
                    return;
                }
                window.exports.clearSelection();
            });
        },
        // Paste as a terminal does it: newlines become CR, and DECSET 2004
        // (bracketed paste) wraps the text so shells and editors treat it as a
        // paste instead of typed keystrokes (bash runs pasted lines one by one;
        // vim re-indents each line deeper). Encoded here: xterm's term.paste
        // is gated by disableStdin.
        paste(text) {
            if (typeof text !== 'string' || text.length === 0)
                return;
            native.sendInput(encodePaste(text, modeProps.bracketedPaste));
        },
        // Hardware/software key with modifiers: `bits` = 1 shift, 2 alt,
        // 4 ctrl, 8 meta. Encoded against the current terminal modes.
        nativeKey(key, bits) {
            const data = encodeKey({
                key,
                shift: !!(bits & MOD_SHIFT),
                alt: !!(bits & MOD_ALT),
                ctrl: !!(bits & MOD_CTRL),
                meta: !!(bits & MOD_META),
            }, modeProps);
            if (data)
                native.sendInput(data);
        },
        async updateStyle(newStyle) {
            styleState = {...styleState, ...normalizeStyleUpdate(newStyle)};
            applyDocumentStyle(styleState);
            await loadConfiguredFont(styleState);

            if (term.options.fontSize !== styleState.fontSize)
                term.options.fontSize = styleState.fontSize;
            if (term.options.fontFamily !== styleState.fontFamily)
                term.options.fontFamily = styleState.fontFamily;
            term.options.cursorBlink = !!styleState.blinkCursor;
            term.options.cursorStyle = cursorStyleForXterm(styleState.cursorShape);
            term.options.theme = themeForXterm(styleState);

            fitTerminal();
            term.refresh(0, term.rows - 1);
            scheduleScrollSync();
        },
        getCharacterSize() {
            const size = getCellSize();
            return [size.width || 0, size.height || 0];
        },
        clearScrollback() {
            term.clear();
            term.scrollToBottom();
            scheduleScrollSync();
        },
        setUserGesture() {},
        setAccessibilityEnabled() {},
        updateLoupe(x, y) {
            updateLoupe(x, y);
        },
        hideLoupe() {
            hideLoupe();
        },
    };

    // ── Signal ready ─────────────────────────────────────────────────────────
    setXtermAppActive(true);
    fitTerminal();
    native.load();
    native.syncFocus();
    // Capability flag: native sends keys through exports.nativeKey only when
    // the loaded frontend encodes them (the Ghostty frontend does not).
    syncProp('keyEncoder', true);
    // Initial mirror of the (default) modes; every later change arrives via
    // onWriteParsed. Must run after the mode declarations above.
    syncModes();

    function disableWebTextInput() {
        if (!term.textarea)
            return;
        term.textarea.readOnly = true;
        term.textarea.tabIndex = -1;
        term.textarea.autocapitalize = 'off';
        term.textarea.autocomplete = 'off';
        term.textarea.autocorrect = 'off';
        term.textarea.spellcheck = false;
        // Never let taps reach the hidden textarea: it used to steal first
        // responder from the native terminal view, closing the keyboard on a
        // single tap and breaking the double-tap toggle.
        term.textarea.style.pointerEvents = 'none';
        term.textarea.setAttribute('aria-hidden', 'true');
    }

    function selectionCell(x, y) {
        const screen = terminalElement.querySelector('.xterm-screen');
        const cell = getCellSize();
        if (!screen || !cell.width || !cell.height || !Number.isFinite(x) || !Number.isFinite(y))
            return null;
        const rect = screen.getBoundingClientRect();
        return {
            col: Math.max(0, Math.min(term.cols - 1, Math.floor((x - rect.left) / cell.width))),
            row: term.buffer.active.viewportY + Math.max(0, Math.min(term.rows - 1, Math.floor((y - rect.top) / cell.height))),
        };
    }

    function cellLess(a, b) {
        return a.row * term.cols + a.col < b.row * term.cols + b.col;
    }

    function selectRange(a, b) {
        const start = cellLess(a, b) ? a : b;
        const end = cellLess(a, b) ? b : a;
        const distance = (end.row * term.cols + end.col) - (start.row * term.cols + start.col);
        term.select(start.col, start.row, distance + 1);
    }

    function wordRangeAt(cell) {
        const buffer = term.buffer.active;
        const row = Math.max(0, Math.min(cell.row, buffer.length - 1));
        const line = buffer.getLine(row);
        if (!line)
            return null;
        const text = line.translateToString(false);
        const isWord = (ch) => ch !== undefined && /\S/.test(ch);
        if (!isWord(text[cell.col]))
            return null;
        let startCol = cell.col;
        let endCol = cell.col;
        while (startCol > 0 && isWord(text[startCol - 1]))
            startCol--;
        while (isWord(text[endCol + 1]))
            endCol++;
        return {start: {row: cell.row, col: startCol}, end: {row: cell.row, col: endCol}};
    }

    function reportSelectionGeometry() {
        if (!selectionAnchor || !selectionEnd || !term.hasSelection()) {
            native.selectionRect(null);
            return;
        }
        const screen = terminalElement.querySelector('.xterm-screen');
        const cell = getCellSize();
        if (!screen || !cell.width || !cell.height)
            return;
        const rect = screen.getBoundingClientRect();
        const viewportY = term.buffer.active.viewportY;
        const pointFor = (c) => ({
            x: rect.left + c.col * cell.width,
            y: rect.top + (c.row - viewportY) * cell.height,
        });
        const start = cellLess(selectionAnchor, selectionEnd) ? selectionAnchor : selectionEnd;
        const end = cellLess(selectionAnchor, selectionEnd) ? selectionEnd : selectionAnchor;
        const startPoint = pointFor(start);
        const endPoint = pointFor(end);
        native.selectionRect({
            sx: startPoint.x,
            sy: startPoint.y,
            ex: endPoint.x + cell.width,
            ey: endPoint.y,
            cellHeight: cell.height,
        });
    }

    function maybeReportNewOutput() {
        const buffer = term.buffer.active;
        if (buffer.viewportY >= buffer.baseY)
            return; // following the latest line: nothing to surface
        const now = performance.now();
        if (now - lastNewOutputReport < 250)
            return;
        lastNewOutputReport = now;
        native.newOutput(true);
    }

    // ── In-page selection loupe ─────────────────────────────────────────────
    // Anchor-centric: it magnifies the endpoint being moved (never the finger
    // that covers it), marks that cell with a footprint and a crosshair, and
    // the frame goes wherever there is room — above, below or beside the
    // anchor — so screen edges no longer push it under the hand. Magnifies the
    // terminal's own canvases synchronously (canvas-to-canvas); native
    // snapshot APIs deliver too late during gesture tracking.
    let loupeRoot = null;
    let loupeCanvas = null;
    const LOUPE_DIAMETER = 120;
    const LOUPE_MAGNIFICATION = 2;
    const LOUPE_GAP = 46;
    function updateLoupe(ax, ay, finger) {
        if (!loupeRoot) {
            loupeRoot = document.createElement('div');
            const d = LOUPE_DIAMETER;
            loupeRoot.style.cssText = `position:fixed;left:0;top:0;width:${d}px;height:${d}px;` +
                'border-radius:60px;border:3px solid rgba(25,25,25,0.8);box-shadow:0 4px 12px rgba(0,0,0,0.35);' +
                'overflow:hidden;pointer-events:none;z-index:9999;display:none;';
            const dpr = window.devicePixelRatio || 1;
            loupeCanvas = document.createElement('canvas');
            loupeCanvas.width = d * dpr;
            loupeCanvas.height = d * dpr;
            loupeCanvas.style.cssText = `width:${d}px;height:${d}px;display:block;`;
            loupeRoot.appendChild(loupeCanvas);
            document.body.appendChild(loupeRoot);
        }
        const dpr = window.devicePixelRatio || 1;
        const diameter = LOUPE_DIAMETER;
        const magnification = LOUPE_MAGNIFICATION;
        const region = diameter / magnification; // CSS px of terminal shown
        const sourceX = Math.max(0, Math.min(window.innerWidth - region, ax - region / 2));
        const sourceY = Math.max(0, Math.min(window.innerHeight - region, ay - region / 2));
        const context = loupeCanvas.getContext('2d');
        context.setTransform(dpr, 0, 0, dpr, 0, 0);
        context.clearRect(0, 0, diameter, diameter);
        const canvases = terminalElement.querySelectorAll('canvas');
        for (const canvas of canvases) {
            const rect = canvas.getBoundingClientRect();
            if (rect.width === 0 || rect.height === 0)
                continue;
            // Source rect in the canvas's internal pixel space.
            const kx = canvas.width / rect.width;
            const ky = canvas.height / rect.height;
            const sx = (sourceX - rect.left) * kx;
            const sy = (sourceY - rect.top) * ky;
            try {
                context.drawImage(canvas, sx, sy, region * kx, region * ky, 0, 0, diameter, diameter);
            } catch (error) {
                // tainted or missing layer; skip
            }
        }
        // The anchor cell's footprint and a crosshair through its centre.
        const screen = terminalElement.querySelector('.xterm-screen');
        const cell = getCellSize();
        if (screen && cell.width && cell.height) {
            const screenRect = screen.getBoundingClientRect();
            const col = Math.floor((ax - screenRect.left) / cell.width);
            const row = Math.floor((ay - screenRect.top) / cell.height);
            const left = (screenRect.left + col * cell.width - sourceX) * magnification;
            const top = (screenRect.top + row * cell.height - sourceY) * magnification;
            const cx = (ax - sourceX) * magnification;
            const cy = (ay - sourceY) * magnification;
            context.save();
            context.beginPath();
            context.arc(diameter / 2, diameter / 2, diameter / 2, 0, Math.PI * 2);
            context.clip();
            context.fillStyle = 'rgba(10, 132, 255, 0.25)';
            context.fillRect(left, top, cell.width * magnification, cell.height * magnification);
            context.strokeStyle = 'rgba(255, 59, 48, 0.95)';
            context.lineWidth = 1;
            context.beginPath();
            context.moveTo(cx, 0);
            context.lineTo(cx, diameter);
            context.moveTo(0, cy);
            context.lineTo(diameter, cy);
            context.stroke();
            context.restore();
        }
        loupeRoot.style.display = 'block';
        const frame = loupeFrame({x: ax, y: ay}, finger && Number.isFinite(finger.x) ? finger : null,
            {width: window.innerWidth, height: window.innerHeight}, diameter, LOUPE_GAP);
        loupeRoot.style.left = `${frame.left}px`;
        loupeRoot.style.top = `${frame.top}px`;
    }
    function hideLoupe() {
        if (loupeRoot)
            loupeRoot.style.display = 'none';
    }

    function installFocusBridge() {
        // Native owns every touch: pan scrolls, double tap toggles the
        // keyboard, long-press selects or pastes. The page opts out of web
        // touch handling entirely: `touch-action: none` stops default web
        // scrolling, and a capture-phase stopPropagation keeps xterm's own
        // viewport touch handlers from seeing drags. Nothing here ever calls
        // preventDefault (that kills native ancestor recognizers) or focuses.
        terminalElement.style.touchAction = 'none';
        terminalElement.addEventListener('touchmove', (event) => {
            event.stopPropagation();
        }, {capture: true});
        terminalElement.addEventListener('focus', () => native.syncFocus());
        terminalElement.addEventListener('blur', () => native.syncFocus());
    }

    function installLigatures() {
        try {
            term.loadAddon(new LigaturesAddon());
        } catch (error) {
            native.log(`terminal ligatures addon failed: ${error?.stack || error}`);
        }
    }

    function installNativeFocusAdapter() {
        const browserService = term._core?._coreBrowserService;
        if (!browserService)
            return;
        try {
            Object.defineProperty(browserService, 'isFocused', {
                configurable: true,
                get: () => !!xtermAppActive,
            });
        } catch (error) {
            native.log(`terminal focus adapter failed: ${error?.stack || error}`);
        }
    }

    function setXtermAppActive(active) {
        if (xtermAppActive === active) {
            if (active)
                ensureCursorVisible();
            return;
        }
        xtermAppActive = active;
        // Focus reporting (DECSET 1004): vim, tmux and friends track whether
        // the user is still looking at them (autosave, status). Tell them when
        // the app or terminal gains/loses focus — only if they asked for it.
        if (modeProps.sendFocus)
            native.sendInput(active ? '\x1b[I' : '\x1b[O');

        const core = term._core;
        try {
            if (core?.element)
                core.element.classList.toggle('focus', active);
            if (active) {
                core?._renderService?.handleFocus?.();
                ensureCursorVisible();
            } else {
                core?._renderService?.handleBlur?.();
            }
        } catch (error) {
            native.log(`terminal focus sync failed: ${error?.stack || error}`);
        }
    }

    function ensureCursorVisible() {
        const coreService = term._core?.coreService;
        if (coreService)
            coreService.isCursorInitialized = true;
        term.refresh(term.buffer.active.cursorY, term.buffer.active.cursorY);
    }

    function scheduleScrollSync() {
        if (pendingScrollSync)
            return;
        pendingScrollSync = true;
        requestAnimationFrame(() => {
            pendingScrollSync = false;
            syncScroll();
        });
    }

    function syncScroll() {
        const cellHeight = getCellSize().height;
        if (!cellHeight)
            return;
        const buffer = term.buffer.active;
        // Fit rounds rows down; the unused fraction still belongs to UIKit's
        // viewport. Its maximum offset must equal baseY * cellHeight exactly.
        const scrollHeight = buffer.baseY * cellHeight + terminalElement.clientHeight;
        const scrollTop = buffer.viewportY * cellHeight;

        if (scrollHeight !== lastNativeScrollHeight) {
            native.newScrollHeight(scrollHeight);
            lastNativeScrollHeight = scrollHeight;
        }
        const acknowledgesNativeScroll = nativeScrollRequest?.buffer === buffer &&
            nativeScrollRequest.line === buffer.viewportY &&
            nativeScrollRequest.cellHeight === cellHeight;
        nativeScrollRequest = null;
        if (!acknowledgesNativeScroll && scrollTop !== lastNativeScrollTop) {
            native.newScrollTop(scrollTop);
        }
        lastNativeScrollTop = scrollTop;
    }

    function syncProp(name, value) {
        if (oldProps[name] !== value)
            native.propUpdate(name, value);
        oldProps[name] = value;
    }

    function getCellSize() {
        const dims = term._core?._renderService?.dimensions;
        return {
            width: dims?.css?.cell?.width || 0,
            height: dims?.css?.cell?.height || 0,
        };
    }

    // Viewport cell under a point in webView coordinates (clamped to the
    // grid); null before the renderer has measured a cell.
    function cellAt(x, y) {
        const cell = getCellSize();
        if (!cell.width || !cell.height)
            return null;
        const rect = terminalElement.getBoundingClientRect();
        return {
            col: Math.max(0, Math.min(term.cols - 1, Math.floor((x - rect.left) / cell.width))),
            row: Math.max(0, Math.min(term.rows - 1, Math.floor((y - rect.top) / cell.height))),
        };
    }

    function normalizeStyleUpdate(nextStyle) {
        const style = {...(nextStyle || {})};
        if (!Array.isArray(style.colorPaletteOverrides))
            style.colorPaletteOverrides = undefined;
        return style;
    }

    function applyDocumentStyle(style) {
        if (style.backgroundColor)
            document.documentElement.style.setProperty('--terminal-background', style.backgroundColor);
        if (style.foregroundColor)
            document.documentElement.style.setProperty('--terminal-foreground', style.foregroundColor);
    }

    async function loadConfiguredFont(style) {
        if (!document.fonts?.load)
            return;
        const family = firstFontFamily(style.fontFamily);
        if (!family)
            return;
        try {
            await Promise.all([
                document.fonts.load(`${style.fontSize}px ${quoteCssFontFamily(family)}`),
                document.fonts.load(`700 ${style.fontSize}px ${quoteCssFontFamily(family)}`),
            ]);
            await document.fonts.ready;
        } catch (error) {
            native.log(`terminal font load failed: ${error}`);
        }
    }

    function firstFontFamily(familyList) {
        const trimmed = String(familyList || '').trim();
        if (!trimmed)
            return '';
        const match = trimmed.match(/^(['"])(.*?)\1/);
        if (match)
            return match[2];
        return trimmed.split(',')[0].trim();
    }

    function quoteCssFontFamily(family) {
        const trimmed = String(family || '').trim();
        if (!trimmed || trimmed.startsWith('"') || trimmed.startsWith("'"))
            return trimmed;
        if (/^[a-zA-Z_-][a-zA-Z0-9_-]*$/.test(trimmed))
            return trimmed;
        return `"${trimmed.replace(/\\/g, '\\\\').replace(/"/g, '\\"')}"`;
    }

    function cursorStyleForXterm(cursorShape) {
        switch (cursorShape) {
            case 'BEAM':
            case 'bar':
                return 'bar';
            case 'UNDERLINE':
            case 'underline':
                return 'underline';
            case 'BLOCK':
            case 'block':
            default:
                return 'block';
        }
    }

    function themeForXterm(style) {
        const theme = {
            foreground: style.foregroundColor,
            background: style.backgroundColor,
            cursor: style.cursorColor || style.foregroundColor,
            cursorAccent: style.backgroundColor,
            // Translucent tint keeps the underlying text visible while selected.
            selectionBackground: 'rgba(120, 170, 255, 0.35)',
        };
        if (Array.isArray(style.colorPaletteOverrides)) {
            for (let i = 0; i < Math.min(ansiColorNames.length, style.colorPaletteOverrides.length); i++)
                theme[ansiColorNames[i]] = style.colorPaletteOverrides[i];
        }
        return theme;
    }

};
if (typeof window !== 'undefined' && typeof document !== 'undefined')
    __bootXtermBridge();
