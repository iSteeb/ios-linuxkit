import { expect, test } from 'bun:test';
import { ESC, loadBridge, messagesNamed, sentInput } from './xterm-harness';

// Finger pans reach the guest while a program owns scrolling. The bridge no
// longer scans the output stream: xterm.js parses the DECSETs, the bridge
// reads term.modes / buffer type after every write and routes pans either to
// xterm's own mouse encoder (mouse reporting) or to cursor keys (alternate
// screen without mouse reporting). Native is told via setWheelMode when pans
// must stop scrolling the native scrollview.

test('mouse reporting switches pan routing on and off via term.modes', async () => {
    const h = await loadBridge();
    h.window.exports.write(`${ESC}[?1000h`);
    h.terminal.modes.mouseTrackingMode = 'vt200'; // what xterm.js parses from DECSET 1000
    h.parsed();
    expect(messagesNamed(h, 'setWheelMode')).toEqual([true]);
    expect(sentInput(h)).toEqual([]);

    h.messages.length = 0;
    h.window.exports.write(`${ESC}[?1000l`);
    h.terminal.modes.mouseTrackingMode = 'none';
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
    expect(h.mouseEvents).toEqual([]);

    h.terminal.modes.mouseTrackingMode = 'drag';
    h.parsed();
    h.messages.length = 0;

    // Finger up (negative dy) = wheel up = button 4, action 0. Cell 6x10,
    // tick = 20px. (100, 200) -> col 16, row 20 -> SGR coords 17;21.
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(h.mouseEvents).toEqual([{ col: 16, row: 20, button: 4, action: 0, ctrl: false, alt: false, shift: false }]);
    expect(sentInput(h)).toEqual([`${ESC}[<64;17;21M`]);

    // Finger down (positive dy) = wheel down; sub-tick deltas accumulate.
    h.messages.length = 0;
    h.mouseEvents.length = 0;
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 20 — one tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    expect(h.mouseEvents.map((e) => e.action)).toEqual([1]);
    expect(sentInput(h)).toEqual([`${ESC}[<65;1;1M`]);
});

test('nativeWheel clamps coordinates into the grid', async () => {
    const h = await loadBridge();
    h.terminal.modes.mouseTrackingMode = 'any';
    h.parsed();
    h.messages.length = 0;
    // Far outside the grid clamps to the last cell (80x30 -> 79;29, 1-based 80;30).
    h.window.exports.nativeWheel(-25, 100000, 100000);
    expect(sentInput(h)).toEqual([`${ESC}[<64;80;30M`]);
});

test('nativeWheel on the alternate screen sends cursor keys, three lines per tick', async () => {
    const h = await loadBridge();
    h.terminal.buffer.active.type = 'alternate';
    h.parsed();
    // One tick (20px) = 3 cursor ups.
    h.window.exports.nativeWheel(-20, 100, 200);
    expect(sentInput(h)).toEqual([`${ESC}[A`.repeat(3)]);
    // Two ticks down = 6 cursor downs; application cursor mode uses SS3.
    h.terminal.modes.applicationCursorKeysMode = true;
    h.parsed();
    h.messages.length = 0;
    h.window.exports.nativeWheel(45, 100, 200);
    expect(sentInput(h)).toEqual([`${ESC}OB`.repeat(6)]);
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
    expect(h.mouseEvents).toEqual([]);
});
