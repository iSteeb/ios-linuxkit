import { expect, test } from 'bun:test';
import { ESC, loadBridge, sentInput, type Harness } from './xterm-harness';

const helpers: any = require('../../app/terminal/xterm-term-bridge.js');

// Cell geometry of the harness: 6x10 cells, screen at (0,0), 80x30.
const CW = 6, CH = 10;
const point = (col: number, row: number) => ({x: col * CW + 3, y: (row % 30) * CH + 5});
const at = (col: number, row: number) => `exports.extendSelectionToCell(${point(col, row).x},${point(col, row).y})`;

// A buffer at the top of the scrollback with one word per row: "L<row> tail".
async function selectionHarness(lines = 130, type = 'normal') {
    const h = await loadBridge();
    h.terminal.buffer.active.baseY = 0;
    h.terminal.buffer.active.viewportY = 0;
    h.terminal.buffer.active.type = type;
    h.terminal.setLines(Array.from({length: lines}, (_, row) => `L${row} tail`));
    return h;
}

function mouseOn(h: Harness) {
    h.terminal.modes.mouseTrackingMode = 'drag';
    h.encoding.protocol = 'DRAG';
    h.encoding.encoding = 'SGR';
    h.parsed();
}

test('tap-to-extend: inside clears, outside moves the nearest endpoint', async () => {
    const h = await selectionHarness();
    h.window.exports.beginSelection(point(1, 10).x, point(1, 10).y);   // selects the word L10
    h.window.exports.extendSelection(point(1, 12).x, point(1, 12).y); // L10 .. L12
    expect(h.window.exports.copy()).toBe('L10 tail\nL11 tail\nL1');
    expect(h.window.exports.extendSelectionToCell(point(0, 11).x, point(0, 11).y)).toBe('inside');
    expect(h.window.exports.extendSelectionToCell(point(0, 4).x, point(0, 4).y)).toBe('start');
    expect(h.window.exports.copy().split('\n')[0]).toBe('L4 tail');
    expect(h.window.exports.activeEndpoint()).toBe('start');
    expect(h.window.exports.extendSelectionToCell(point(0, 14).x, point(0, 14).y)).toBe('end');
    expect(h.window.exports.copy().split('\n')).toHaveLength(11);
});

test('relative drag moves the armed endpoint by 1.5x in cell units, accumulating sub-cell motion', async () => {
    const h = await selectionHarness();
    h.window.exports.beginSelection(point(1, 10).x, point(1, 10).y);
    h.window.exports.setActiveEndpoint('end');
    h.window.exports.beginNudge('end');
    // 8px right = 2 columns (8 * 1.5 / 6); 6px down = 0.9 rows -> not yet a row.
    h.window.exports.nudgeSelection('end', 8, 6);
    expect(h.window.exports.copy()).toBe('L10 t'); // end at column 4 of row 10
    h.window.exports.nudgeSelection('end', 0, 1); // +0.15 rows -> 1.05 rows -> row 11
    expect(h.window.exports.copy()).toBe('L10 tail\nL11 t');
    h.window.exports.nudgeSelection('end', -16, 0); // 4 columns left -> column 0
    expect(h.window.exports.copy()).toBe('L10 tail\nL');
    h.window.exports.endNudge();
    expect(messagesNamedSafe(h, 'selectionTick').length).toBeGreaterThan(0);
});

function messagesNamedSafe(h: Harness, name: string): any[] {
    return h.messages.filter((m) => m.name === name);
}

test('relative drag follows the endpoint into our own scrollback', async () => {
    const h = await selectionHarness();
    h.terminal.buffer.active.baseY = 100;
    h.terminal.buffer.active.viewportY = 50; // reading history: rows 50..79 visible
    h.window.exports.beginSelection(point(1, 60).x, point(3, 60 - 50).y);
    h.window.exports.setActiveEndpoint('end');
    h.window.exports.beginNudge('end');
    // 30px down = 4.5 rows -> end moves from row 60 to 64 (visible), no scroll.
    h.window.exports.nudgeSelection('end', 0, 30);
    expect(h.terminal.buffer.active.viewportY).toBe(50);
    // Another 20 rows down: the endpoint leaves the viewport, which follows it.
    h.window.exports.nudgeSelection('end', 0, 20 * CH / 1.5);
    expect(h.terminal.buffer.active.viewportY).toBeGreaterThan(50);
    const end = h.window.exports.endpointPoint('end');
    expect(end.y).toBeGreaterThan(0);
    expect(end.y).toBeLessThan(300);
});

test('guest-owned screen: dragging past the edge scrolls the window and the copy keeps everything', async () => {
    const h = await selectionHarness(30, 'alternate');
    mouseOn(h);
    h.messages.length = 0;
    // tmux-like: the finger drags from L20 up to the top edge.
    h.window.exports.beginSelection(point(0, 20).x, point(0, 20).y);
    h.window.exports.extendSelection(point(0, 0).x, point(0, 0).y);
    expect(h.window.exports.copy().split('\n')).toHaveLength(21);

    // Held at the top edge: native asks for an upward scroll (older text).
    const ticks = h.window.exports.selectionEdgeScroll('up', 40, point(0, 0).x, point(0, 0).y, 'finger');
    expect(ticks).toBe(2); // 40px at 20px per tick
    expect(sentInput(h)).toEqual([`${ESC}[<64;1;1M`, `${ESC}[<64;1;1M`]);
    // tmux scrolls its pane by 25 lines: content moves down.
    const before = h.lines.slice();
    h.terminal.setLines([...Array.from({length: 25}, (_, i) => `older${24 - i} tail`), ...before.slice(0, 5)]);
    h.parsed();
    // The fixed endpoint (L20) is now off-screen below; its line was captured
    // first, then the rows above it as they left: L5..L19 then the L20 tail.
    expect(h.window.exports.copy().split('\n')).toEqual([
        ...Array.from({length: 25}, (_, i) => `older${24 - i} tail`),
        'L0 tail', 'L1 tail', 'L2 tail', 'L3 tail', 'L4 tail',
        ...Array.from({length: 15}, (_, i) => `L${5 + i} tail`),
        'L20 tail',
    ]);
    // Scrolling back down three lines brings L18..L20 back on screen; nothing is duplicated.
    h.window.exports.selectionEdgeScroll('down', 60, point(0, 29).x, point(0, 29).y, 'finger');
    const now = h.lines.slice();
    h.terminal.setLines([...now.slice(3), 'newer0 tail', 'newer1 tail', 'newer2 tail']);
    h.parsed();
    const text = h.window.exports.copy();
    expect(text.split('\n').filter((l) => l === 'L18 tail')).toHaveLength(1);
    expect(text.split('\n').filter((l) => l === 'L20 tail')).toHaveLength(1);
    expect(text.split('\n').filter((l) => l === 'L10 tail')).toHaveLength(1);
});

test('guest-owned screen: no scroll, no capture; scrolling past the anchor into view clears the capture', async () => {
    const h = await selectionHarness(30, 'alternate');
    mouseOn(h);
    h.window.exports.beginSelection(point(0, 5).x, point(0, 5).y);
    h.window.exports.extendSelection(point(0, 0).x, point(0, 0).y);
    h.window.exports.selectionEdgeScroll('up', 40, point(0, 0).x, point(0, 0).y, 'finger');
    // The program redraws a status line but does not scroll.
    const lines = h.lines.slice();
    lines[29] = 'status tail';
    h.terminal.setLines(lines);
    h.parsed();
    expect(h.window.exports.copy().split('\n')).toHaveLength(6);
    // It scrolls by 2: the anchor (L5) stays visible (now row 7): still no capture.
    h.window.exports.selectionEdgeScroll('up', 40, point(0, 0).x, point(0, 0).y, 'finger');
    h.terminal.setLines(['older1 tail', 'older0 tail', ...lines.slice(0, 28)]);
    h.parsed();
    expect(h.window.exports.copy().split('\n')).toEqual(['older1 tail', 'older0 tail', 'L0 tail', 'L1 tail', 'L2 tail', 'L3 tail', 'L4 tail', 'L']);
});

// ── Pure helpers ────────────────────────────────────────────────────────────

test('loupeFrame keeps the loupe off the finger and on screen', () => {
    const viewport = {width: 390, height: 844};
    const f = (anchor: any, finger: any) => helpers.loupeFrame(anchor, finger, viewport, 120, 46);
    // Mid-screen anchor: above it.
    expect(f({x: 200, y: 600}, {x: 200, y: 610})).toEqual({left: 140, top: 434});
    // Top edge: above does not fit, below does.
    expect(f({x: 200, y: 20}, {x: 200, y: 30}).top).toBe(66);
    // Left edge: the frame is pushed to the margin but stays on screen.
    const left = f({x: 5, y: 400}, {x: 5, y: 410});
    expect(left.left).toBeGreaterThanOrEqual(4);
    expect(left.left + 120).toBeLessThanOrEqual(386);
    // Finger sitting where "above" would go: the frame goes below instead.
    const below = f({x: 200, y: 400}, {x: 200, y: 290});
    expect(below.top).toBe(446);
});

test('nudgeTarget applies the gain, clamps to the grid and reports overflow', () => {
    const cell = {width: 8, height: 16};
    expect(helpers.nudgeTarget({row: 10, col: 5}, {x: 16, y: -32}, cell, 1.5, 80, 0, 29)).toEqual({col: 8, row: 7, overflowRows: 0});
    expect(helpers.nudgeTarget({row: 28, col: 5}, {x: 0, y: 64}, cell, 1.5, 80, 0, 29)).toEqual({col: 5, row: 29, overflowRows: 5});
    expect(helpers.nudgeTarget({row: 1, col: 5}, {x: -400, y: -64}, cell, 1.5, 80, 0, 29)).toEqual({col: 0, row: 0, overflowRows: -5});
});

test('detectScroll and applyScrollToCapture: order, reverse trimming, partial anchor line', () => {
    expect(helpers.detectScroll(['a', 'b', 'c', 'd', 'e'], ['x', 'y', 'a', 'b', 'c'], 0, 2)).toBe(2);
    expect(helpers.detectScroll(['a', 'b', 'c'], ['b', 'c', 'z'], 0, 1)).toBe(-1);
    expect(helpers.detectScroll(['a', 'b'], ['a', 'b'], 0, 0)).toBe(0);
    let capture = helpers.applyScrollToCapture(null, 'up', ['c', 'd'], 'e-partial', 0);
    expect(capture).toEqual({direction: 'up', lines: ['c', 'd', 'e-partial']});
    capture = helpers.applyScrollToCapture(capture, 'up', ['b'], null, 0);
    expect(capture.lines).toEqual(['b', 'c', 'd', 'e-partial']);
    capture = helpers.applyScrollToCapture(capture, 'up', [], null, 2);
    expect(capture.lines).toEqual(['b', 'c']);
    capture = helpers.applyScrollToCapture(capture, 'up', [], null, 2);
    expect(capture).toBeNull();
    capture = helpers.applyScrollToCapture(null, 'down', ['b', 'c'], 'a-partial', 0);
    expect(capture.lines).toEqual(['a-partial', 'b', 'c']);
    capture = helpers.applyScrollToCapture(capture, 'down', [], null, 1);
    expect(capture.lines).toEqual(['b', 'c']);
    expect(helpers.composeSelectionText({direction: 'down', lines: ['a', 'b']}, 'c\nd')).toBe('a\nb\nc\nd');
});
