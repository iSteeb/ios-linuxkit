// Bridge-in-a-VM harness shared by the xterm-* host tests.
//
// Loads app/terminal/xterm-term-bridge.js the way WKWebView does (window +
// document + webkit.messageHandlers), but against a stub Terminal that exposes
// the pieces the bridge relies on: term.modes, buffer.active.type, the parser
// registration API, onWriteParsed, the core mouse encoder, link providers and
// paste. Tests drive guest-side mode changes the way xterm.js would after
// parsing output: mutate `terminal.modes` / `buffer.active.type`, then call
// `parsed()` (the onWriteParsed callback).
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { runInNewContext } from 'node:vm';

export const ESC = '\x1b';

export interface MouseEventSpec {
    col: number;
    row: number;
    button: number;
    action: number;
    ctrl: boolean;
    alt: boolean;
    shift: boolean;
}

export interface LinkRange {
    start: {x: number; y: number};
    end: {x: number; y: number};
}

export interface FakeLink {
    text: string;
    range: LinkRange;
}

export interface Harness {
    window: any;
    terminal: any;
    /** The #terminal element stub (clientHeight is mutable for resize tests). */
    element: any;
    messages: { name: string; value: any }[];
    mouseEvents: MouseEventSpec[];
    pastes: string[];
    /** Simulate "xterm finished parsing a write": fires onWriteParsed. */
    parsed(): void;
    /** Registered parser handlers by kind. */
    csiHandlers: { id: any; callback: (params: any) => boolean }[];
    escHandlers: { id: any; callback: () => boolean }[];
    flushed(): void;
    setProviders(providers: { provideLinks(row: number, cb: (links: FakeLink[]) => void): void }[]): void;
    /** Number of FitAddon.fit() calls so far. */
    fits(): number;
    /** Fires the ResizeObserver callback (keyboard show/hide, rotation). */
    resize(): void;
}

export async function loadBridge(): Promise<Harness> {
    const source = readFileSync(resolve(import.meta.dir, '../../app/terminal/xterm-term-bridge.js'), 'utf8');
    const frames: (() => void)[] = [];
    const messages: { name: string; value: any }[] = [];
    const mouseEvents: MouseEventSpec[] = [];
    const pastes: string[] = [];
    const csiHandlers: { id: any; callback: (params: any) => boolean }[] = [];
    const escHandlers: { id: any; callback: () => boolean }[] = [];
    const element: any = {
        clientHeight: 307,
        classList: { toggle() {} },
        addEventListener() {},
        querySelector: () => null,
        querySelectorAll: () => [],
        style: {},
        getBoundingClientRect: () => ({ left: 0, top: 0, width: 480, height: 307 }),
    };

    let providers: { provideLinks(row: number, cb: (links: FakeLink[]) => void): void }[] = [];
    let fits = 0;
    let resizeObserverCallback: () => void = () => {};
    let terminal: any;
    let dataCallback: ((data: string) => void) | undefined;
    let parsedCallback: (() => void) | undefined;

    class Terminal {
        cols = 80;
        rows = 30;
        options: any;
        modes = {
            applicationCursorKeysMode: false,
            mouseTrackingMode: 'none',
            bracketedPasteMode: false,
            sendFocusMode: false,
        };
        buffer = { active: { baseY: 100, viewportY: 100, type: 'normal', length: 130 } };
        onScrollCallback: () => void = () => {};
        parser = {
            registerOscHandler: () => ({ dispose() {} }),
            registerCsiHandler(id: any, callback: (params: any) => boolean) {
                csiHandlers.push({ id, callback });
                return { dispose() {} };
            },
            registerEscHandler(id: any, callback: () => boolean) {
                escHandlers.push({ id, callback });
                return { dispose() {} };
            },
        };
        _linkProviderService = {
            get linkProviders() { return providers; },
        };
        _core = {
            element: { classList: { toggle() {} } },
            _renderService: {
                dimensions: { css: { cell: { width: 6, height: 10 } } },
                handleFocus() {},
                handleBlur() {},
            },
            // xterm.js's own encoder: the bridge hands it {col,row,button,action};
            // it emits SGR here (DECSET 1006 assumed) via onData like the real one.
            coreMouseService: {
                triggerMouseEvent(event: MouseEventSpec) {
                    mouseEvents.push(event);
                    const code = event.button === 4 ? 64 + event.action : event.button;
                    const final = event.button === 4 ? 'M' : (event.action === 0 ? 'm' : 'M');
                    dataCallback?.(`${ESC}[<${code};${event.col + 1};${event.row + 1}${final}`);
                    return true;
                },
            },
        };
        constructor(options: any) { this.options = options; terminal = this; }
        loadAddon() {}
        onData(fn: (data: string) => void) { dataCallback = fn; }
        onWriteParsed(fn: () => void) { parsedCallback = fn; }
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
        getSelection() { return ''; }
        hasSelection() { return false; }
        clearSelection() {}
        selectAll() {}
        // Mirrors xterm.js Terminal.paste(): bracketed paste wraps when the
        // DECSET 2004 mode is on; newlines always become CR.
        paste(text: string) {
            pastes.push(text);
            const body = text.replace(/\r?\n/g, '\r');
            dataCallback?.(this.modes.bracketedPasteMode ? `${ESC}[200~${body}${ESC}[201~` : body);
        }
    }
    class FitAddon { fit() { fits++; } }
    class Addon {}

    const window: any = {
        xtermModules: { Terminal, FitAddon, WebLinksAddon: Addon, LigaturesAddon: Addon },
        CanvasAddon: { CanvasAddon: Addon },
        webkit: { messageHandlers: new Proxy({}, { get: (_, name: string) => ({
            postMessage(value: any) { messages.push({ name, value }); },
        }) }) },
    };
    runInNewContext(source, {
        window, document: { getElementById: () => element, documentElement: { style: { setProperty() {} } } },
        Uint8Array, setTimeout, clearTimeout, URL, performance,
        requestAnimationFrame: (fn: () => void) => { frames.push(fn); return frames.length; },
        ResizeObserver: class { constructor(fn: () => void) { resizeObserverCallback = fn; } observe() {} },
    });
    await Promise.resolve();
    await Promise.resolve();
    function flush() {
        for (let rounds = 0; frames.length && rounds < 10; rounds++) {
            for (const fn of frames.splice(0)) fn();
        }
        if (frames.length)
            throw new Error(`requestAnimationFrame frames never drained (${frames.length} left)`);
    }
    flush();
    messages.length = 0;
    return {
        window, terminal, element, messages, mouseEvents, pastes, csiHandlers, escHandlers,
        fits: () => fits,
        resize: () => resizeObserverCallback(),
        parsed() {
            if (!parsedCallback)
                throw new Error('bridge did not register onWriteParsed');
            parsedCallback();
        },
        flushed: flush,
        setProviders(next) { providers = next; },
    };
}

export function messagesNamed(h: Harness, name: string): any[] {
    return h.messages.filter((m) => m.name === name).map((m) => m.value);
}

export function sentInput(h: Harness): string[] {
    return messagesNamed(h, 'sendInput');
}

export function props(h: Harness): Record<string, any> {
    const out: Record<string, any> = {};
    for (const value of messagesNamed(h, 'propUpdate'))
        out[value[0]] = value[1];
    return out;
}
