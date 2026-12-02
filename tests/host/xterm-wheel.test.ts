import { expect, test } from 'bun:test';
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { runInNewContext } from 'node:vm';

const source = readFileSync(resolve(import.meta.dir, '../../app/terminal/xterm-term-bridge.js'), 'utf8');

// Same bridge-in-a-VM harness as xterm-scroll.test.ts, plus the bits the
// wheel path needs: getBoundingClientRect on the element and write capture.
async function harness() {
    const frames: (() => void)[] = [];
    const messages: { name: string; value: any }[] = [];
    const element: any = {
        clientHeight: 307,
        classList: { toggle() {} },
        addEventListener() {},
        querySelector: () => null,
        querySelectorAll: () => [],
        style: {},
        getBoundingClientRect: () => ({ left: 0, top: 0, width: 480, height: 307 }),
    };
    let terminal: any;
    class Terminal {
        cols = 80;
        rows = 30;
        options: any;
        buffer = { active: { baseY: 100, viewportY: 100 } };
        _core = { _renderService: { dimensions: { css: { cell: { width: 6, height: 10 } } } } };
        onScrollCallback = () => {};
        constructor(options: any) { this.options = options; terminal = this; }
        loadAddon() {}
        onData() {}
        onResize() {}
        onCursorMove() {}
        onSelectionChange() {}
        onScroll(fn: () => void) { this.onScrollCallback = fn; }
        open() {}
        refresh() {}
        write(_data: Uint8Array, done: () => void) { done(); }
        scrollToLine(line: number) { this.buffer.active.viewportY = line; this.onScrollCallback(); }
        scrollToBottom() { this.scrollToLine(this.buffer.active.baseY); }
        clear() { this.buffer.active.baseY = this.buffer.active.viewportY = 0; }
    }
    class FitAddon { fit() {} }
    class Addon {}
    let resize: () => void = () => {};
    const window: any = {
        xtermModules: { Terminal, FitAddon, WebLinksAddon: Addon, LigaturesAddon: Addon },
        CanvasAddon: { CanvasAddon: Addon },
        webkit: { messageHandlers: new Proxy({}, { get: (_, name: string) => ({
            postMessage(value: any) { messages.push({ name, value }); },
        }) }) },
    };
    runInNewContext(source, {
        window, document: { getElementById: () => element, documentElement: { style: { setProperty() {} } } },
        Uint8Array, setTimeout, clearTimeout,
        requestAnimationFrame: (fn: () => void) => { frames.push(fn); return frames.length; },
        ResizeObserver: class { constructor(fn: () => void) { resize = fn; } observe() {} },
    });
    await Promise.resolve();
    await Promise.resolve();
    function flush() {
        for (let rounds = 0; frames.length && rounds < 10; rounds++) {
            for (const fn of frames.splice(0)) fn();
        }
        expect(frames).toHaveLength(0);
    }
    flush();
    messages.length = 0;
    return { window, terminal, messages, flush, resize };
}

function wheelModeMessages(messages: { name: string; value: any }[]) {
    return messages.filter((m) => m.name === 'setWheelMode').map((m) => m.value);
}

function sentInput(messages: { name: string; value: any }[]) {
    return messages.filter((m) => m.name === 'sendInput').map((m) => m.value);
}

test('tmux mouse DECSETs switch the bridge into wheel mode', async () => {
    const h = await harness();
    // Tracking without SGR cannot encode wheel; no mode switch yet.
    h.window.exports.write('\x1b[?1000h');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([]);

    // SGR lands -> wheel mode on.
    h.window.exports.write('\x1b[?1006h');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([true]);

    // tmux detach resets both -> wheel mode off.
    h.messages.length = 0;
    h.window.exports.write('\x1b[?1000l\x1b[?1006l');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([false]);
});

test('combined and split DECSET sequences are tracked', async () => {
    const h = await harness();
    // tmux 3.8 sends combined params sometimes; both modes in one CSI.
    h.window.exports.write('\x1b[?1000;1006h');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([true]);

    // Split across write() chunks (pty boundaries), including between ESC and '['.
    h.messages.length = 0;
    h.window.exports.write('\x1b[?1006l\x1b');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([false]);
    h.messages.length = 0;
    h.window.exports.write('[?1002h\x1b[?10');
    h.flush();
    // 1002h re-enables tracking, SGR still off -> no wheel mode yet.
    expect(wheelModeMessages(h.messages)).toEqual([]);
    h.window.exports.write('06h');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([true]);
});

test('unrelated DECSETs are ignored', async () => {
    const h = await harness();
    h.window.exports.write('\x1b[?2004h\x1b[?1h\x1b[?25l\x1b[?1049h');
    h.flush();
    expect(wheelModeMessages(h.messages)).toEqual([]);
});

test('nativeWheel synthesizes SGR wheel sequences under the touch point', async () => {
    const h = await harness();
    // Wheel synthesis is inert before a guest owns the screen.
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h.messages)).toEqual([]);

    h.window.exports.write('\x1b[?1000h\x1b[?1006h');
    h.flush();
    h.messages.length = 0;

    // Finger up (negative dy) = wheel up (button 64). Cell 6x10, tick = 20px.
    // (100, 200) -> col 16, row 20 -> SGR coords 17;21.
    h.window.exports.nativeWheel(-25, 100, 200);
    expect(sentInput(h.messages)).toEqual(['\x1b[<64;17;21M']);

    // Finger down (positive dy) = wheel down (button 65); sub-tick deltas accumulate.
    h.messages.length = 0;
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 20 — one tick
    h.window.exports.nativeWheel(10, 0, 0);   // remainder 10 — no tick
    expect(sentInput(h.messages)).toEqual(['\x1b[<65;1;1M']);
});

test('nativeWheel clamps coordinates into the grid', async () => {
    const h = await harness();
    h.window.exports.write('\x1b[?1000h\x1b[?1006h');
    h.flush();
    h.messages.length = 0;
    // Far outside the grid clamps to the last cell (80x30 -> 79;29, 1-based 80;30).
    h.window.exports.nativeWheel(-25, 100000, 100000);
    expect(sentInput(h.messages)).toEqual(['\x1b[<64;80;30M']);
});

// Pure-helper unit tests (the module loads without window/document and
// exports createMouseModeTracker + synthesizeWheelSequence for this).
const helpers: any = require('../../app/terminal/xterm-term-bridge.js');

test('tracker survives ESC split at exact chunk end', () => {
    const changes: [boolean, boolean][] = [];
    const tracker = helpers.createMouseModeTracker((t: boolean, s: boolean) => changes.push([t, s]));
    tracker.scan(new Uint8Array([0x61, 0x62, 0x1b]));             // "ab" + lone ESC
    expect(changes).toEqual([]);
    tracker.scan(new Uint8Array([0x5b, 0x3f, 0x31, 0x30, 0x30, 0x36, 0x68])); // "[?1006h"
    expect(changes).toEqual([[false, true]]);
});

test('synthesizeWheelSequence encodes button, count and 1-based coords', () => {
    expect(helpers.synthesizeWheelSequence(64, 1, 5, 10)).toBe('\x1b[<64;6;11M');
    expect(helpers.synthesizeWheelSequence(65, 3, 0, 0)).toBe('\x1b[<65;1;1M\x1b[<65;1;1M\x1b[<65;1;1M');
});
