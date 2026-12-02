import { expect, test } from 'bun:test';
import { ESC, loadBridge, messagesNamed, sentInput, type FakeLink } from './xterm-harness';

const helpers: any = require('../../app/terminal/xterm-term-bridge.js');

const plain = helpers.modesToProps({}, 'normal', 0);
const appCursor = {...plain, applicationCursor: true};
const mok2 = {...plain, modifyOtherKeys: 2};

// ── Key encoder: the bytes a terminal sends, per xterm conventions ────────

test('cursor keys honor application cursor mode and modifiers', () => {
    const k = (key: string, mods: any = {}, props: any = plain) => JSON.stringify(helpers.encodeKey({key, ...mods}, props));
    expect(k('Up')).toBe(JSON.stringify(`${ESC}[A`));
    expect(k('Down')).toBe(JSON.stringify(`${ESC}[B`));
    expect(k('Right')).toBe(JSON.stringify(`${ESC}[C`));
    expect(k('Left')).toBe(JSON.stringify(`${ESC}[D`));
    expect(k('Up', {}, appCursor)).toBe(JSON.stringify(`${ESC}OA`));
    expect(k('Home', {}, appCursor)).toBe(JSON.stringify(`${ESC}OH`));
    expect(k('End')).toBe(JSON.stringify(`${ESC}[F`));
    // Modified cursor keys always use CSI 1;m<final>, also in application mode.
    expect(k('Up', {shift: true})).toBe(JSON.stringify(`${ESC}[1;2A`));
    expect(k('Left', {ctrl: true})).toBe(JSON.stringify(`${ESC}[1;5D`));
    expect(k('Right', {alt: true})).toBe(JSON.stringify(`${ESC}[1;3C`));
    expect(k('Down', {ctrl: true, shift: true}, appCursor)).toBe(JSON.stringify(`${ESC}[1;6B`));
    expect(k('Home', {ctrl: true})).toBe(JSON.stringify(`${ESC}[1;5H`));
    expect(k('End', {shift: true})).toBe(JSON.stringify(`${ESC}[1;2F`));
});

test('tilde keys and function keys: bare and modified', () => {
    const k = (key: string, mods: any = {}) => helpers.encodeKey({key, ...mods}, plain);
    expect(k('PageUp')).toBe(`${ESC}[5~`);
    expect(k('PageDown')).toBe(`${ESC}[6~`);
    expect(k('Insert')).toBe(`${ESC}[2~`);
    expect(k('Delete')).toBe(`${ESC}[3~`);
    expect(k('PageUp', {shift: true})).toBe(`${ESC}[5;2~`);
    expect(k('Delete', {ctrl: true, shift: true})).toBe(`${ESC}[3;6~`);
    // F1–F4 are SS3 (xterm); F5–F12 are CSI n~.
    expect(k('F1')).toBe(`${ESC}OP`);
    expect(k('F4')).toBe(`${ESC}OS`);
    expect(k('F1', {shift: true})).toBe(`${ESC}[1;2P`);
    expect(k('F5')).toBe(`${ESC}[15~`);
    expect(k('F12')).toBe(`${ESC}[24~`);
    expect(k('F10', {alt: true})).toBe(`${ESC}[21;3~`);
    expect(k('F11', {ctrl: true})).toBe(`${ESC}[23;5~`);
});

test('Tab, Enter, Backspace, Space, Escape: legacy first, modifyOtherKeys when asked', () => {
    const k = (key: string, mods: any = {}, props: any = plain) => helpers.encodeKey({key, ...mods}, props);
    expect(k('Tab')).toBe('\t');
    expect(k('Tab', {shift: true})).toBe(`${ESC}[Z`);
    expect(k('Tab', {shift: true}, mok2)).toBe(`${ESC}[Z`); // backtab is universal
    expect(k('Tab', {ctrl: true})).toBe('\t');
    expect(k('Tab', {ctrl: true}, mok2)).toBe(`${ESC}[27;5;9~`);
    expect(k('Enter')).toBe('\r');
    expect(k('Enter', {shift: true})).toBe('\r');
    expect(k('Enter', {shift: true}, mok2)).toBe(`${ESC}[27;2;13~`);
    expect(k('Enter', {ctrl: true}, mok2)).toBe(`${ESC}[27;5;13~`);
    expect(k('Backspace')).toBe('\x7f');
    expect(k('Backspace', {ctrl: true})).toBe('\x7f');
    expect(k('Backspace', {ctrl: true}, mok2)).toBe(`${ESC}[27;5;127~`);
    expect(k('Space')).toBe(' ');
    expect(k('Space', {ctrl: true})).toBe('\x00');
    expect(k('Space', {ctrl: true}, mok2)).toBe('\x00');
    expect(k('Space', {alt: true}, mok2)).toBe(`${ESC}[27;3;32~`);
    expect(k('Escape')).toBe(`${ESC}`);
});

test('printable keys: Ctrl is C0, Alt is ESC-prefix, Ctrl+Shift needs modifyOtherKeys', () => {
    const k = (key: string, mods: any = {}, props: any = plain) => helpers.encodeKey({key, ...mods}, props);
    expect(k('a')).toBe('a');
    expect(k('/')).toBe('/');
    expect(k('a', {ctrl: true})).toBe('\x01');
    expect(k('z', {ctrl: true})).toBe('\x1a');
    expect(k('[', {ctrl: true})).toBe(`${ESC}`);
    expect(k('-', {ctrl: true})).toBe('\x1f'); // C-_ as xterm
    expect(k('/', {ctrl: true})).toBe('\x7f');
    expect(k(' ', {ctrl: true})).toBe('\x00');
    expect(k('a', {alt: true})).toBe(`${ESC}a`);
    expect(k('a', {alt: true, shift: true})).toBe(`${ESC}A`); // Shift must not swallow Alt
    // No legacy form: Ctrl+Shift falls back to C0 unless the program asked for more.
    expect(k('x', {ctrl: true, shift: true})).toBe('\x18');
    expect(k('x', {ctrl: true, shift: true}, {...plain, modifyOtherKeys: 1})).toBe('\x18');
    expect(k('x', {ctrl: true, shift: true}, mok2)).toBe(`${ESC}[27;6;88~`);
    expect(k('x', {ctrl: true, alt: true}, mok2)).toBe(`${ESC}[27;7;88~`);
    expect(k('x', {ctrl: true, alt: true})).toBe(`${ESC}\x18`);
    expect(k('A', {shift: true})).toBe('A');
    expect(helpers.encodeKey({key: 'Bogus'}, plain)).toBe('');
});

test('modifier parameter and extra-keys tokens', () => {
    expect(helpers.modifierParam({})).toBe(1);
    expect(helpers.modifierParam({shift: true})).toBe(2);
    expect(helpers.modifierParam({alt: true})).toBe(3);
    expect(helpers.modifierParam({ctrl: true})).toBe(5);
    expect(helpers.modifierParam({ctrl: true, shift: true, alt: true, meta: true})).toBe(16);
    expect(helpers.EXTRA_KEY_TOKENS.PgDn).toBe('PageDown');
    expect(helpers.EXTRA_KEY_TOKENS.F12).toBe('F12');
    expect(helpers.EXTRA_KEY_TOKENS.Esc).toBe('Escape');
    for (const name of Object.values(helpers.EXTRA_KEY_TOKENS))
        expect(helpers.NAMED_KEYS).toContain(name);
});

// ── Bridge integration: keys, paste, taps, focus, modifyOtherKeys ─────────

test('nativeKey encodes against live modes', async () => {
    const h = await loadBridge();
    h.window.exports.nativeKey('Up', 0);
    h.window.exports.nativeKey('x', 4 | 1);
    h.window.exports.nativeKey('F5', 0);
    expect(sentInput(h)).toEqual([`${ESC}[A`, '\x18', `${ESC}[15~`]);

    h.terminal.modes.applicationCursorKeysMode = true;
    h.parsed();
    h.messages.length = 0;
    h.window.exports.nativeKey('Left', 0);
    expect(sentInput(h)).toEqual([`${ESC}OD`]);
});

test('modifyOtherKeys level is tracked from the output stream and reset by RIS', async () => {
    const h = await loadBridge();
    const csi = h.csiHandlers.find((x) => x.id.prefix === '>' && x.id.final === 'm');
    const ris = h.escHandlers.find((x) => x.id.final === 'c');
    expect(csi).toBeDefined();
    expect(ris).toBeDefined();

    // vim/nvim/pi: CSI > 4;2m — now Ctrl+Shift+x has the xterm form.
    expect(csi!.callback([4, 2])).toBe(false); // false = let xterm continue
    h.parsed();
    expect(messagesNamed(h, 'propUpdate')).toEqual([['modifyOtherKeys', 2]]);
    h.window.exports.nativeKey('x', 4 | 1);
    expect(sentInput(h)).toEqual([`${ESC}[27;6;88~`]);

    // ESC c (RIS) resets it.
    h.messages.length = 0;
    ris!.callback();
    h.parsed();
    expect(messagesNamed(h, 'propUpdate')).toEqual([['modifyOtherKeys', 0]]);
    h.window.exports.nativeKey('x', 4 | 1);
    expect(sentInput(h)).toEqual(['\x18']);
});

test('paste is bracketed only when the program enabled DECSET 2004', async () => {
    const h = await loadBridge();
    h.window.exports.paste('ls\r\npwd\n');
    expect(sentInput(h)).toEqual(['ls\rpwd\r']); // newlines normalized, no wrap

    h.terminal.modes.bracketedPasteMode = true;
    h.parsed();
    h.messages.length = 0;
    h.window.exports.paste('echo a\necho b\n');
    expect(sentInput(h)).toEqual([`${ESC}[200~echo a\recho b\r${ESC}[201~`]);

    h.window.exports.paste('');
    expect(sentInput(h)).toHaveLength(1);
});

test('encodeMouseSequence: SGR, SGR pixels, legacy byte formats, modifiers, releases', () => {
    const e = (event: any, encoding: string) => helpers.encodeMouseSequence(event, encoding);
    expect(e({button: 'left', action: 'press', col: 4, row: 6}, 'SGR')).toBe(`${ESC}[<0;5;7M`);
    expect(e({button: 'left', action: 'release', col: 4, row: 6}, 'SGR')).toBe(`${ESC}[<0;5;7m`);
    expect(e({button: 'wheelUp', action: 'press', col: 16, row: 20}, 'SGR')).toBe(`${ESC}[<64;17;21M`);
    expect(e({button: 'wheelDown', action: 'press', col: 16, row: 20}, 'SGR')).toBe(`${ESC}[<65;17;21M`);
    expect(e({button: 'right', action: 'press', col: 0, row: 0, shift: true, ctrl: true}, 'SGR')).toBe(`${ESC}[<22;1;1M`);
    // SGR pixels uses pixel coordinates.
    expect(e({button: 'left', action: 'press', col: 4, row: 6, x: 120.4, y: 99.6}, 'SGR_PIXELS')).toBe(`${ESC}[<0;120;100M`);
    // Legacy default byte format: three values offset by 32; release = button 3.
    expect(e({button: 'left', action: 'press', col: 4, row: 6}, 'DEFAULT')).toBe(`${ESC}[M ${String.fromCharCode(37)}${String.fromCharCode(39)}`);
    expect(e({button: 'left', action: 'release', col: 4, row: 6}, 'DEFAULT')).toBe(`${ESC}[M#${String.fromCharCode(37)}${String.fromCharCode(39)}`);
    // UTF-8 mode: the values as UTF-8 bytes (133 -> 0xC2 0x85).
    const utf8 = e({button: 'left', action: 'press', col: 100, row: 0}, 'UTF8');
    expect(Array.from(utf8, (c) => c.charCodeAt(0))).toEqual([0x1b, 0x5b, 0x4d, 32, 0xc2, 0x85, 33]);
    // No wheel in the legacy formats; unknown button -> nothing.
    expect(e({button: 'wheelUp', action: 'press', col: 1, row: 1}, 'DEFAULT')).toBe('');
    expect(e({button: 'wheelUp', action: 'press', col: 1, row: 1}, 'UTF8')).toBe('');
    expect(e({button: 'thumb', action: 'press', col: 1, row: 1}, 'SGR')).toBe('');
});

test('encodePaste normalizes newlines and wraps on request', () => {
    expect(helpers.encodePaste('a\r\nb\nc\rd', false)).toBe('a\rb\rc\rd');
    expect(helpers.encodePaste('x\ny', true)).toBe(`${ESC}[200~x\ry${ESC}[201~`);
});

test('tap opens links first, then clicks in mouse mode, else clears the selection', async () => {
    const h = await loadBridge();
    // Providers are asked for 1-based rows: baseY 100 + viewport row 20 + 1.
    h.setProviders([{
        provideLinks(row, done) {
            done(row === 121 ? [{text: 'https://example.com/docs', range: {start: {x: 10, y: 121}, end: {x: 32, y: 121}}}] : []);
        },
    }]);
    // (100, 200) -> col 16, row 20 -> asked as (17, 121). Inside the link -> opened, nothing sent.
    h.window.exports.tapAt(100, 200);
    await Promise.resolve();
    expect(messagesNamed(h, 'openLink')).toEqual(['https://example.com/docs']);
    expect(sentInput(h)).toEqual([]);

    // Outside the link, no mouse reporting: selection cleared, nothing sent.
    h.window.exports.tapAt(400, 200);
    await Promise.resolve();
    expect(messagesNamed(h, 'openLink')).toEqual(['https://example.com/docs']);
    expect(sentInput(h)).toEqual([]);

    // Mouse reporting on (tmux: VT200 + SGR): a tap is a left click (press +
    // release) there.
    h.terminal.modes.mouseTrackingMode = 'vt200';
    h.encoding.protocol = 'VT200';
    h.encoding.encoding = 'SGR';
    h.parsed();
    h.window.exports.tapAt(400, 200);
    await Promise.resolve();
    expect(sentInput(h)).toEqual([`${ESC}[<0;67;21M`, `${ESC}[<0;67;21m`]);
});

test('taps in the legacy mouse format deliver raw bytes, not UTF-8', async () => {
    const h = await loadBridge();
    h.terminal.modes.mouseTrackingMode = 'vt200';
    h.encoding.protocol = 'VT200';
    h.encoding.encoding = 'DEFAULT';
    h.parsed();
    // col 66, row 20 -> values 0+32, 67+32, 21+32 (all < 128): plain text is fine.
    h.window.exports.tapAt(400, 200);
    await Promise.resolve();
    expect(sentInput(h)).toEqual([`${ESC}[M ${String.fromCharCode(99)}${String.fromCharCode(53)}`, `${ESC}[M#${String.fromCharCode(99)}${String.fromCharCode(53)}`]);
    h.messages.length = 0;
    // col 100 on a wide grid (x = 603): 101+32 = 133 >= 0x80 -> must travel as
    // byte values, never UTF-8 encoded.
    h.terminal.cols = 200;
    h.window.exports.tapAt(603, 200);
    await Promise.resolve();
    const press = sentInput(h)[0] as number[];
    expect(Array.isArray(press)).toBe(true);
    expect(press).toEqual([0x1b, 0x5b, 0x4d, 32, 133, 53]);
});

test('non-http links are never opened', async () => {
    const h = await loadBridge();
    h.setProviders([{
        provideLinks(row, done) {
            done([{text: 'file:///etc/passwd', range: {start: {x: 0, y: row}, end: {x: 79, y: row}}}]);
        },
    }]);
    h.window.exports.tapAt(100, 200);
    await Promise.resolve();
    expect(messagesNamed(h, 'openLink')).toEqual([]);
});

test('focus changes are reported only when the program asked (DECSET 1004)', async () => {
    const h = await loadBridge();
    h.window.exports.setFocused(false);
    h.window.exports.setFocused(true);
    expect(sentInput(h)).toEqual([]);

    h.terminal.modes.sendFocusMode = true;
    h.parsed();
    h.window.exports.setFocused(false);
    h.window.exports.setFocused(true);
    expect(sentInput(h)).toEqual([`${ESC}[O`, `${ESC}[I`]);
});

// ── Pure helpers ────────────────────────────────────────────────────────────

test('modesToProps mirrors exactly the state input depends on', () => {
    expect(helpers.modesToProps(undefined, 'alternate', 1)).toEqual({
        applicationCursor: false, mouseTracking: 'none', altScreen: true,
        bracketedPaste: false, sendFocus: false, modifyOtherKeys: 1,
    });
    expect(helpers.modesToProps({applicationCursorKeysMode: true, mouseTrackingMode: 'any',
        bracketedPasteMode: true, sendFocusMode: true}, 'normal', 0)).toEqual({
        applicationCursor: true, mouseTracking: 'any', altScreen: false,
        bracketedPaste: true, sendFocus: true, modifyOtherKeys: 0,
    });
});

test('scrollRouting: mouse wins, then alternate scroll, then native', () => {
    expect(helpers.scrollRouting({mouseTracking: 'none', altScreen: false})).toBe('native');
    expect(helpers.scrollRouting({mouseTracking: 'none', altScreen: true})).toBe('alt-scroll');
    expect(helpers.scrollRouting({mouseTracking: 'x10', altScreen: true})).toBe('mouse');
    expect(helpers.scrollRouting({mouseTracking: 'drag', altScreen: false})).toBe('mouse');
});

test('linkAtPosition uses the inclusive linearized range xterm.js hover uses', async () => {
    const links: FakeLink[] = [
        {text: 'https://a.example', range: {start: {x: 5, y: 7}, end: {x: 12, y: 7}}},
        // A link wrapping onto the next row is reported on both rows by
        // providers (each with its own range on that row).
        {text: 'https://b.example', range: {start: {x: 70, y: 7}, end: {x: 79, y: 7}}},
    ];
    const nextRow: FakeLink[] = [{text: 'https://b.example', range: {start: {x: 0, y: 8}, end: {x: 3, y: 8}}}];
    const providers = [{ provideLinks(row: number, done: (l: FakeLink[]) => void) { done(row === 7 ? links : row === 8 ? nextRow : []); } }];
    const hit = (col: number, row: number) => new Promise<string | null>((resolve) => {
        helpers.linkAtPosition(providers, 80, 0, col, row, (link: any) => resolve(link ? link.text : null));
    });
    expect(await hit(5, 7)).toBe('https://a.example');
    expect(await hit(12, 7)).toBe('https://a.example');
    expect(await hit(4, 7)).toBeNull();
    expect(await hit(13, 7)).toBeNull();
    expect(await hit(79, 7)).toBe('https://b.example');
    expect(await hit(0, 8)).toBe('https://b.example');
    expect(await hit(4, 8)).toBeNull();
    // Providers are asked with the absolute row (viewport row + ydisp).
    let asked: number[] = [];
    helpers.linkAtPosition([{ provideLinks(row: number, done: (l: FakeLink[]) => void) { asked.push(row); done([]); } }],
        80, 100, 0, 20, () => {});
    expect(asked).toEqual([120]);
    // No providers: resolves immediately.
    expect(await new Promise((resolve) => helpers.linkAtPosition([], 80, 0, 1, 1, resolve))).toBeNull();
});

test('isOpenableUrl accepts http(s) only', () => {
    expect(helpers.isOpenableUrl('https://example.com')).toBe(true);
    expect(helpers.isOpenableUrl('http://example.com/a?b=1')).toBe(true);
    expect(helpers.isOpenableUrl('file:///tmp')).toBe(false);
    expect(helpers.isOpenableUrl('ssh://host')).toBe(false);
    expect(helpers.isOpenableUrl('not a url')).toBe(false);
});
