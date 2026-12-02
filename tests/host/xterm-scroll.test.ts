import { expect, test } from 'bun:test';
import { loadBridge } from './xterm-harness';

// Scrollback/scroll sync between the native UIScrollView and xterm.js. Same
// assertions as the original (hand-rolled) harness, now on the shared
// xterm-harness.ts stub so the whole bridge boots (modes, parser hooks).

test('native range includes the partial row and reaches the exact buffer bottom', async () => {
    const h = await loadBridge();
    h.terminal.buffer.active.baseY++;
    h.window.exports.write('output'); h.flushed();
    const height = h.messages.find((m) => m.name === 'newScrollHeight')?.value;
    expect(height - h.element.clientHeight).toBe(1010);
});

test('fractional UIKit scrolling is acknowledged without snapping its offset', async () => {
    const h = await loadBridge();
    h.window.exports.newScrollTop(123.7); h.flushed();
    expect(h.terminal.buffer.active.viewportY).toBe(12);
    expect(h.messages.filter((m) => m.name === 'newScrollTop')).toHaveLength(0);
    h.window.exports.write('more output'); h.flushed();
    expect(h.messages.filter((m) => m.name === 'newScrollTop')).toHaveLength(0);
});

test('output grows scrollback without moving a reader away from history', async () => {
    const h = await loadBridge();
    h.window.exports.newScrollTop(200); h.flushed();
    h.terminal.buffer.active.baseY += 10;
    h.window.exports.write('output'); h.flushed();
    expect(h.terminal.buffer.active.viewportY).toBe(20);
    expect(h.messages.filter((m) => m.name === 'newScrollTop')).toHaveLength(0);
    expect(h.messages.find((m) => m.name === 'newScrollHeight')?.value).toBe(1407);
});

test('trimmed history sends a corrected offset rather than acknowledging a stale request', async () => {
    const h = await loadBridge();
    h.window.exports.newScrollTop(200);
    h.terminal.buffer.active.viewportY = 17;
    h.window.exports.write('trimmed output'); h.flushed();
    expect(h.messages.find((m) => m.name === 'newScrollTop')?.value).toBe(170);
});

test('scroll requests clamp to bounds and reject nonfinite offsets or absent metrics', async () => {
    const h = await loadBridge();
    h.window.exports.newScrollTop(-500); h.flushed();
    expect(h.terminal.buffer.active.viewportY).toBe(0);
    h.window.exports.newScrollTop(50000); h.flushed();
    expect(h.terminal.buffer.active.viewportY).toBe(100);
    h.window.exports.newScrollTop(Infinity);
    h.window.exports.newScrollTop(NaN);
    h.terminal._core._renderService.dimensions.css.cell.height = 0;
    h.window.exports.newScrollTop(10); h.flushed();
    expect(h.terminal.buffer.active.viewportY).toBe(100);
});

test('keyboard resizing coalesces into one fit on the next frame', async () => {
    const h = await loadBridge();
    const before = h.fits();
    h.element.clientHeight = 203;
    h.resize(); h.resize(); h.resize(); h.flushed();
    expect(h.fits() - before).toBe(1);
    expect(h.messages.find((m) => m.name === 'newScrollHeight')?.value).toBe(1203);
});
