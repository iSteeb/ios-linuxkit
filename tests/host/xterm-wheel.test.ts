import { expect, test } from 'bun:test';
import { ESC, loadBridge, messagesNamed, sentInput } from './xterm-harness';

// Finger pans reach the guest while a program owns scrolling. The bridge no
// longer scans the output stream: xterm.js parses the DECSETs, the bridge
// reads term.modes / buffer type after every write and routes pans either to
// xterm's own mouse encoder (mouse reporting) or to cursor keys (alternate
// screen without mouse reporting). Native is told via setWheelMode when pans
// must stop scrolling the native scrollview.

// What xterm.js parses from tmux's `\x1b[?1000h\x1b[?1006h`: VT200 tracking, SGR encoding.
function mouseOn(h: any, protocol = 'VT200', encoding = 'SGR') {
    h.terminal.modes.mouseTrackingMode = protocol === 'X10' ? 'x10' : protocol === 'ANY' ? 'any' : protocol === 'DRAG' ? 'drag' : 'vt200';
    h.encoding.protocol = protocol;
    h.encoding.encoding = encoding;
    h.parsed();
}

test('mouse reporting switches pan routing on and off via term.modes', async () => {
    const h = await loadBridge();
    h.window.exports.write(`${ESC}[?1000h`);
    mouseOn(h);
    expect(messagesNamed(h, 'setWheelMode')).toEqual([true]);
    expect(sentInput(h)).toEqual([]);

    h.messages.length = 0;
    h.window.exports.write(`${ESC}[?1000l`);
    h.terminal.modes.mouseTrackingMode = 'none';
    h.encoding.protocol = 'NONE';
    h.parsed();
    expect(messagesNamed(h, 'setWheelMode')).toEqual([false]);
});

test('alternate screen without mouse reporting also takes pans (alternate scroll)', async () => {
    const h = await loadBridge();
    h.window.exports.write(`${ESC}[?1049h`);
    h.terminal.buffer.active.type = 'alternate';
    h.parsed();
    expect(messagesNamed(h, 'setWheelMode')).toEqual([true]);

    h.messages.length = 0;
    h.window.exports.write(`${ESC}[?1049l`);
    h.terminal.buffer.active.type = 'normal';
    h.parsed();
    expect(messagesNamed(h, 'setWheelMode')).toEqual([false]);
});

test('unrelated mode changes do not touch pan routing', async () => {
    const h = await loadBridge();
    h.terminal.modes.bracketedPasteMode = true;
    h.terminal.modes.sendFocusMode = true;
    h.parsed();
    expect(messagesNamed(h, 'setWheelMode')).toEqual([]);
    // ...but exactly the changed flags are mirrored to native (syncProp dedupes
    // against the initial sync: mouseTracking/altScreen are unchanged here).
    expect(messagesNamed(h, 'propUpdate')).toEqual([['bracketedPaste', true], ['sendFocus', true]]);
});

test('nativeWheel in mouse mode goes through xterm\'s mouse encoder under the touch point', async () => {
    const h = await loadBridge();
    // Inert while native owns scrolling.
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h)).toEqual([]);

    mouseOn(h, 'DRAG');
    h.messages.length = 0;

    // Natural touch direction: swipe UP (negative dy) scrolls DOWN = wheel
    // down (SGR 65). Cell 6x10, tick = 20px. (100, 200) -> col 16, row 20 ->
    // SGR coords 17;21.
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h)).toEqual([`${ESC}[<65;17;21M`]);

    // Swipe DOWN (positive dy) scrolls back = wheel up (64); sub-tick deltas
    // accumulate.
    h.messages.length = 0;
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 20 — one tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    expect(sentInput(h)).toEqual([`${ESC}[<64;1;1M`]);
});

test('legacy mouse encodings: X10 protocol drops wheel, UTF-8 mode sends UTF-8 bytes', async () => {
    const h = await loadBridge();
    // DECSET 1000 without 1006 -> VT200 tracking in the default byte format: no wheel.
    mouseOn(h, 'VT200', 'DEFAULT');
    h.messages.length = 0;
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h)).toEqual([]);
    // DECSET 1005 (UTF-8) cannot carry wheel either.
    h.encoding.encoding = 'UTF8';
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h)).toEqual([]);
});

test('nativeWheel clamps coordinates into the grid', async () => {
    const h = await loadBridge();
    mouseOn(h, 'ANY');
    h.messages.length = 0;
    // Far outside the grid clamps to the last cell (80x30 -> 79;29, 1-based 80;30).
    h.window.exports.nativeWheel(-25, 100000, 100000);
    expect(sentInput(h)).toEqual([`${ESC}[<65;80;30M`]);
});

test('nativeWheel on the alternate screen sends cursor keys, three lines per tick, natural direction', async () => {
    const h = await loadBridge();
    h.terminal.buffer.active.type = 'alternate';
    h.parsed();
    // One tick (20px) of a swipe up = 3 cursor downs (show what is below).
    h.window.exports.nativeWheel(-20, 100, 200);
    expect(sentInput(h)).toEqual([`${ESC}[B`.repeat(3)]);
    // Two ticks of a swipe down = 6 cursor ups; application cursor mode uses SS3.
    h.terminal.modes.applicationCursorKeysMode = true;
    h.parsed();
    h.messages.length = 0;
    h.window.exports.nativeWheel(45, 100, 200);
    expect(sentInput(h)).toEqual([`${ESC}OA`.repeat(6)]);
});

test('nativeWheel stays inert once the program releases the screen', async () => {
    const h = await loadBridge();
    h.terminal.buffer.active.type = 'alternate';
    h.parsed();
    h.terminal.buffer.active.type = 'normal';
    h.parsed();
    h.messages.length = 0;
    h.window.exports.nativeWheel(-40, 100, 200);
    expect(sentInput(h)).toEqual([]);
});
