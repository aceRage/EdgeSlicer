// Gate: the Snapmaker U1's Device page (resources/web/orca/u1.html, u1.js, u1.css).
//
// A plain Node http server serves the real shipped page on 127.0.0.1; a stand-in for the slicer is injected as
// window.wx, which answers u1_call messages through window.__u1Answer as PrinterWebView does (GUI/U1PageBridge.cpp; the
// shapes are U1Page::caps_json / reading_json's). A headless Edge / Chrome is driven over the DevTools protocol. No
// slicer, no printer, no hub, nothing on the desktop.
//
// It checks: what stands in the four panels idle, printing, paused and offline; that every control asks first and
// sends once, with the arguments U1Page::command_of reads; that a question answered with Cancel sends nothing; that
// printer texts are never markup; that nothing is asked while the page is off screen and the camera is stopped then;
// the files with their pictures, the time-lapses, Edit Filament; a printer shown through the Snapmaker account, and the
// page without a printer; the app's language; no overflow from 390 to 1700 px; text contrast.
//
// Run: node tests/phone/u1_page_gate.js        (skips, exit 0, when no Chromium is found)
//      SHOTS=<folder> ...                      also writes a picture of each state there
//      node tests/phone/u1_page_gate.js --serve 8123    serves the page with the stand-in, to look at it:
//                                              /web/orca/u1.html?id=sm:X&theme=light&mock=printing
// Run it through `edgebuild gate-run --` so the headless browser is always stopped.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const http = require('http');
const { spawn } = require('child_process');

const WEB = process.env.WEB_DIR || path.join(__dirname, '..', '..', 'resources', 'web', 'orca');

function findBrowser() {
    const c = [
        process.env.CHROME_BIN,
        'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
        'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
        'C:/Program Files/Google/Chrome/Application/chrome.exe',
        '/usr/bin/google-chrome', '/usr/bin/chromium', '/usr/bin/chromium-browser',
        '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    ].filter(Boolean);
    return c.find(p => fs.existsSync(p));
}

let failures = 0, passed = 0;
function check(label, cond, extra) {
    if (cond) { passed++; console.log('ok   - ' + label); }
    else { failures++; console.error('FAIL - ' + label + (extra !== undefined ? '  (' + extra + ')' : '')); }
}
const sleep = ms => new Promise(r => setTimeout(r, ms));

const ID = 'sm:MOCKU1PAGE0001';
// What the app answers `texts` with (U1Page::texts), read from its source.
const CPP = fs.readFileSync(path.join(__dirname, '..', '..', 'src', 'slic3r', 'GUI', 'U1Page.cpp'), 'utf8');
const WORDS = [...CPP.slice(CPP.indexOf('words[] = {'), CPP.indexOf('};', CPP.indexOf('words[] = {'))).matchAll(/L\("([^"]*)"\)/g)].map(m => m[1]);

// The stand-in for the app. Runs in the page.
function shim() {
    const caps = {
        heaters: [1, 2, 3, 4].map(n => ({ id: n === 1 ? 'extruder' : 'extruder' + (n - 1), label: 'T' + n, max: 300 })).concat({ id: 'heater_bed', label: 'Bed', max: 100 }),
        fans: [{ id: 'fan', label: 'Part' }, { id: 'fan_generic cavity_fan', label: 'Cham' }],
        light: true, speed: { min: 50, max: 150 }, tools: 4, timelapse: true, storage: true,
        filaments: [['Snapmaker', 'PLA', 'Matte', 'Matte PLA'], ['Snapmaker', 'PLA', 'Silk', 'Silk PLA'], ['Generic', 'PETG', '', 'PETG'], ['Generic', 'PLA', '', 'PLA']]
            .map(f => ({ vendor: f[0], type: f[1], sub: f[2], name: f[3] })),
        camera: { kind: 'frames', url: '' }, network: true,
    };
    const q = new URLSearchParams(location.search);
    // What is left through the Snapmaker account (U1Page::Session::caps_of).
    const less = Object.assign({}, caps, { network: false, storage: false, timelapse: false, camera: { kind: '', url: '' } });
    // U1DeviceTab::start_page.
    const starts = {
        out: { text: 'There is no Snapmaker U1 here yet. Log in to the Snapmaker account it is bound to, or add it by its IP address.', buttons: ['login', 'add', 'theirs'] },
        signing: { text: 'Signing in to the Snapmaker account...', buttons: ['add'] },
        ended: { text: 'Login information expired. Please log in again.', buttons: ['login', 'add'] },
        unreachable: { text: "Snapmaker's service could not be reached.", buttons: ['again', 'add'] },
    };
    const PNG = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==';
    const slot = (n, type, color, detail, more) => Object.assign({ name: 'T' + n, type, color, detail, loaded: !!type, active: false, held: false, edit: true }, more);
    const reading = (state, said, more) => Object.assign({
        state, said, file: '', message: '', percent: null, left_text: '', layer: 0, total_layers: 0, speed: 100, light: true,
        heaters: [[25, 0], [25, 0], [26, 0], [25, 0], [27, 0]].map((h, i) => ({ id: caps.heaters[i].id, now: h[0], target: h[1] })),
        fans: [{ id: 'fan', percent: 0 }, { id: 'fan_generic cavity_fan', percent: 0 }],
        slots: [slot(1, 'PLA', '#E72F1D', 'Snapmaker Matte', { held: true }), slot(2, 'PETG', '#F8F81C', 'Generic'), slot(3, 'PLA', '#1E88E5', 'Snapmaker Silk', { edit: false }), slot(4, '', '', '')],
    }, more);
    const job = { file: 'plate <b>one</b> with quite a long name for a file 0.20mm PLA.gcode', percent: 42, left_text: '1h20m', layer: 57, total_layers: 136,
        heaters: [[219.6, 220], [25, 0], [150, 150], [25, 0], [60, 60]].map((h, i) => ({ id: caps.heaters[i].id, now: h[0], target: h[1] })),
        fans: [{ id: 'fan', percent: 80 }, { id: 'fan_generic cavity_fan', percent: 30 }] };
    const states = { idle: reading('idle', 'Idle'), printing: reading('printing', 'Printing', job), paused: reading('paused', 'Paused', job) };
    states.printing.slots[0].active = true;
    const svg = (text, hue) => 'data:image/svg+xml,' + encodeURIComponent(`<svg xmlns="http://www.w3.org/2000/svg" width="640" height="360"><rect width="640" height="360" fill="hsl(${hue},30%,35%)"/><text x="320" y="190" fill="#fff" font-size="40" text-anchor="middle">${text}</text></svg>`);
    const M = window.__mock = { state: new URLSearchParams(location.search).get('mock') || 'idle', calls: [], sent: [], fail: null, words: {}, storage: 0, frames: 0, caps, states,
        way: q.get('way') || 'lan', start: starts[q.get('start')] || null, instead: q.has('instead'), account: [], files: Number(q.get('files')) || 3, thumb: PNG, busy: 0, most: 0 };
    // ?words=1: a language in which every word ends in #.
    const marked = new Proxy({}, { ownKeys: () => WORDS, getOwnPropertyDescriptor: (o, k) => ({ value: k + '#', enumerable: true, configurable: true }), get: (o, k) => (typeof k === 'string' && WORDS.includes(k) ? k + '#' : undefined) });
    if (new URLSearchParams(location.search).has('words')) M.words = Object.assign({}, marked);
    const answers = {
        texts: () => M.words,
        read: () => (M.start ? { online: false, name: '', way: '', said: '', error: '', caps: null, reading: null, start: M.start }
            : M.state === 'offline' ? { online: false, name: 'Workshop U1', way: M.way, said: 'Offline', error: 'Workshop U1 does not answer.\ncurl: timed out', caps: null, reading: null, instead: M.instead && M.way === 'lan' }
            : { online: true, name: 'Workshop U1', way: M.way, said: states[M.state].said, error: '', caps: M.way === 'lan' ? caps : less, reading: states[M.state] }),
        instead: () => { M.way = 'account'; M.state = 'idle'; return {}; },
        account: a => { M.account.push(a.what); return {}; },
        thumb: () => ({ picture: M.thumb }),
        command: a => {
            if (M.fail) throw new Error(M.fail);
            if (!a.confirmed) return { confirm: { title: 'Confirm', lines: ['About to ' + a.action + ' on Workshop U1?', 'Look at the printer first.'], ok: 'Confirm' } };
            M.sent.push(a);
            return { sent: a.action };
        },
        files: () => ({ files: Array.from({ length: M.files }, (o, i) => i + 1).map(n => ({ name: 'folder/file <i>' + n + '</i>.gcode', size: n * 1234567, modified: 1790000000 + n * 86400 })) }),
        plate: () => ({ picture: svg('plate', 20) }),
        films: () => ({ files: [1, 2].map(n => ({ name: 'film ' + n, time: 1790000000, size: 5000000, length: '00:12', picture: svg('film ' + n, 90 * n), url: 'http://127.0.0.1:9/film' + n + '.mp4' })) }),
        camera: a => (a.action === 'start' ? { pace: 100 } : a.action === 'frame' ? { seq: ++M.frames, picture: svg('camera', 200) } : {}),
        shown: () => ({ shown: !new URLSearchParams(location.search).has('behind') }), // ?behind=1: loaded behind another tab
        storage: () => { M.storage++; return {}; },
    };
    window.wx = { postMessage(m) {
        const ask = JSON.parse(m.slice('u1_call:'.length));
        M.calls.push(ask);
        if (ask.call === 'thumb') M.most = Math.max(M.most, ++M.busy);
        setTimeout(() => {
            if (ask.call === 'thumb') M.busy--;
            const out = { n: ask.n, ok: true };
            try { out.result = JSON.parse(JSON.stringify(answers[ask.call](ask.args))); } catch (e) { out.ok = false; out.error = e.message; }
            window.__u1Answer(out);
        }, 20);
    } };
}

const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://x');
    const send = (type, body, code) => { res.writeHead(code || 200, { 'Content-Type': type, 'Cache-Control': 'no-store' }); res.end(body); };
    const m = /^\/web\/orca\/(u1\.(html|js|css))$/.exec(u.pathname);
    if (!m) return send('text/plain', 'not found', 404);
    const body = fs.readFileSync(path.join(WEB, m[1]), 'utf8');
    if (m[2] === 'html') return send('text/html; charset=utf-8', body.replace('<script src="u1.js">', () => '<script>const WORDS = ' + JSON.stringify(WORDS) + ';(' + shim + ')();</script>\n<script src="u1.js">'));
    send(m[2] === 'js' ? 'application/javascript' : 'text/css', body);
});

class Cdp {
    constructor(url) { this.id = 0; this.cb = new Map(); this.events = []; this.ws = new WebSocket(url); }
    open() { return new Promise((ok, bad) => { this.ws.onopen = ok; this.ws.onerror = bad; this.ws.onmessage = m => {
        const d = JSON.parse(m.data);
        if (d.id && this.cb.has(d.id)) { this.cb.get(d.id)(d); this.cb.delete(d.id); }
        else if (d.method) this.events.push(d); }; }); }
    send(method, params, sessionId) {
        return new Promise(ok => { const id = ++this.id; this.cb.set(id, ok); this.ws.send(JSON.stringify({ id, method, params: params || {}, sessionId })); });
    }
}

// In the page: every text whose contrast with what is behind it is under 4.5 (not what is off).
function lowContrast() {
    const rgba = c => { const p = (/^rgba?\(([^)]+)\)/.exec(c) || ['', '0,0,0,0'])[1].split(',').map(Number); return p.length < 4 ? p.concat(1) : p; };
    const lum = c => { const f = v => { v /= 255; return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); }; return 0.2126 * f(c[0]) + 0.7152 * f(c[1]) + 0.0722 * f(c[2]); };
    const behind = n => { const over = []; for (; n; n = n.parentElement) { const c = rgba(getComputedStyle(n).backgroundColor); over.push(c); if (c[3] === 1) break; }
        return over.reverse().reduce((b, c) => [0, 1, 2].map(i => b[i] * (1 - c[3]) + c[i] * c[3]), [0, 0, 0]); };
    const out = [];
    for (const n of document.querySelectorAll('main *')) {
        if (![...n.childNodes].some(c => c.nodeType === 3 && c.data.trim()) || !n.getClientRects().length || n.closest('svg, :disabled, .off, .u1-head-number, .u1-info.none')) continue;
        const a = lum(rgba(getComputedStyle(n).color)), b = lum(behind(n)), ratio = (Math.max(a, b) + 0.05) / (Math.min(a, b) + 0.05);
        if (ratio < 4.5) out.push(n.textContent.trim().slice(0, 20) + ' ' + ratio.toFixed(2));
    }
    return out;
}

async function main() {
    const serve = process.argv.indexOf('--serve');
    if (serve > 0) {
        await new Promise(ok => server.listen(Number(process.argv[serve + 1]) || 8123, '127.0.0.1', ok));
        console.log('http://127.0.0.1:' + server.address().port + '/web/orca/u1.html?embed=1&theme=dark&mock=printing&id=' + encodeURIComponent(ID));
        return new Promise(() => {});
    }
    const exe = findBrowser();
    if (!exe) { console.log('SKIP: no Edge / Chrome found (set CHROME_BIN)'); return 0; }
    await new Promise(ok => server.listen(0, '127.0.0.1', ok));
    const port = server.address().port;
    const dbgPort = 9800 + Math.floor(Math.random() * 90);
    const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'u1page-'));
    const br = spawn(exe, ['--headless=new', '--remote-debugging-port=' + dbgPort, '--user-data-dir=' + profile,
        '--no-first-run', '--no-default-browser-check', '--disable-gpu', '--disable-background-timer-throttling', 'about:blank'], { stdio: 'ignore' });
    try {
        let ver;
        for (let i = 0; i < 50 && !ver; i++) { try { ver = await (await fetch('http://127.0.0.1:' + dbgPort + '/json/version')).json(); } catch (e) { await sleep(200); } }
        const cdp = new Cdp(ver.webSocketDebuggerUrl); await cdp.open();
        const { result: { targetId } } = await cdp.send('Target.createTarget', { url: 'about:blank' });
        const { result: { sessionId } } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
        const S = (m, p) => cdp.send(m, p, sessionId);
        const js = async expr => {
            const r = await S('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
            if (r.result && r.result.exceptionDetails) throw new Error('eval failed: ' + expr + ' ' + JSON.stringify(r.result.exceptionDetails).slice(0, 300));
            return r.result.result.value;
        };
        const text = id => js(`document.getElementById('${id}').textContent`);
        const shown = id => js(`document.getElementById('${id}').getClientRects().length > 0`);
        // Pressed only as a person could: shown and not off.
        const click = async sel => {
            const ok = await js(`(() => { const n = document.querySelector(${JSON.stringify(sel)}); if (!n || n.disabled || !n.getClientRects().length) return false; n.click(); return true; })()`);
            if (!ok) check('can be pressed: ' + sel, false);
            await sleep(80);
        };
        const until = async expr => { for (let i = 0; i < 120 && !await js(expr); i++) await sleep(50); await sleep(60); };
        const sent = () => js('JSON.stringify(window.__mock.sent)').then(JSON.parse);
        const size = (width, height) => S('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
        const shot = async name => {
            if (!process.env.SHOTS) return;
            const r = await S('Page.captureScreenshot', { format: 'png' });
            fs.writeFileSync(path.join(process.env.SHOTS, name + '.png'), Buffer.from(r.result.data, 'base64'));
        };
        await S('Page.enable'); await S('Runtime.enable');
        // A headless page may count as hidden, and this one rests while it is.
        await S('Page.bringToFront'); await S('Emulation.setFocusEmulationEnabled', { enabled: true });
        const open = async (mock, theme) => {
            await S('Page.navigate', { url: `http://127.0.0.1:${port}/web/orca/u1.html?embed=1&theme=${theme || 'dark'}&mock=${mock}&id=${encodeURIComponent(ID)}` });
            await sleep(200);
            await until("typeof page === 'object' && page.asked && page.caps !== undefined");
            await sleep(500);
        };
        // Asked first, nothing sent; Cancel sends nothing; confirmed, it is sent once.
        const asks = async (label, press, want) => {
            await js('window.__mock.sent.length = 0');
            await press();
            await until("document.getElementById('confirm').open");
            check(label + ': asked first', await js("document.getElementById('confirm').open") && (await sent()).length === 0);
            await click('#confirm button[value=cancel]');
            check(label + ': Cancel sends nothing', (await sent()).length === 0);
            await until('!questioning');
            await press();
            await until("document.getElementById('confirm').open");
            await click('#confirm-ok');
            await until('window.__mock.sent.length > 0');
            const got = await sent();
            check(label + ': sent once', JSON.stringify(got) === JSON.stringify([Object.assign({}, want, { confirmed: true })]), JSON.stringify(got));
        };

        // ---- idle ----
        await size(1280, 900);
        await open('idle');
        check('the four panels stand in their places', await js(`(() => { const r = id => document.getElementById(id).getBoundingClientRect(); const a = r('u1-camera'), b = r('u1-control'), c = r('u1-task'), d = r('u1-filament');
            return a.top === b.top && c.top === d.top && a.left === c.left && b.left === d.left && b.left > a.left && c.top > a.top; })()`));
        check('name and state', await text('u1-name') === 'Workshop U1' && await text('u1-state') === 'Idle');
        check('no job: nothing to pause or stop', await js("document.getElementById('u1-pause').disabled && document.getElementById('u1-stop').disabled"));
        check('the heaters are read', await js("document.querySelector('[data-key=extruder]').textContent") === '125 / 0 °C');
        check('the camera shows', await shown('u1-camera-img') && !await shown('u1-camera-note'));
        check('the toolheads', JSON.stringify(await js("[...document.querySelectorAll('.u1-head-type')].map(n => n.textContent)")) === '["PLA","PETG","PLA","Empty"]');
        check('Edit Filament where the printer allows it', JSON.stringify(await js("[...document.querySelectorAll('.u1-head-edit')].map(n => !n.hidden)")) === '[true,true,false,false]');
        check('the toolhead held can be parked', await text('u1-pick') === 'Park Extruder');
        await shot('idle_dark');

        await asks('jog', () => click('#u1-x-left'), { action: 'jog', axis: 'x', mm: -10 });
        await click('#u1-steps button:nth-child(3)');
        await asks('jog, step 0.1, bed up', () => click('#u1-z-up'), { action: 'jog', axis: 'z', mm: -0.1 });
        await asks('home', () => click('#u1-home'), { action: 'home' });
        await asks('home X and Y', () => click('#u1-xy'), { action: 'home', axes: 'xy' });
        await asks('extrude', () => click('#u1-e-down'), { action: 'extrude', mm: 10 });
        await asks('park', () => click('#u1-pick'), { action: 'tool', index: 0, park: true });
        await click('#u1-tools button:nth-child(3)');
        await asks('pick', () => click('#u1-pick'), { action: 'tool', index: 2, park: false });
        const type = (key, value) => async () => {
            if (!await shown('u1-setting')) await click(`[data-key="${key}"]`);
            await js(`(() => { const i = document.querySelector('#u1-setting input, #u1-setting select'); i.value = ${JSON.stringify(value)}; i.dispatchEvent(new Event('change')); })()`);
            await sleep(80);
        };
        await click('[data-key=extruder1]');
        check('a heater opens its setting', await shown('u1-setting'));
        await shot('idle_setting');
        await asks('heater', type('extruder1', '215'), { action: 'temperature', heater: 'extruder1', target: 215 });
        await click('[data-key=extruder1]');
        await asks('fan', type('fans', '50'), { action: 'fan', fan: 'fan', percent: 50 });
        await click('[data-key=fans]');
        await asks('speed', type('speed', '120'), { action: 'speed', value: 120 });
        await js("window.__mock.sent.length = 0; document.getElementById('u1-home').click(); document.getElementById('u1-xy').click()");
        await until("document.getElementById('confirm').open");
        await click('#confirm-ok');
        await until('window.__mock.sent.length > 0 && !questioning');
        check('two pressed at once: one question, one command', JSON.stringify(await sent()) === '[{"action":"home","confirmed":true}]', JSON.stringify(await sent()));
        await js('window.__mock.sent.length = 0');
        await click('#u1-light');
        await until('window.__mock.sent.length > 0');
        check('the lamp is switched at once', JSON.stringify(await sent()) === '[{"action":"light","on":false,"confirmed":true}]');
        await js('window.__mock.sent.length = 0');
        await click('.u1-head:nth-child(2) .u1-head-edit');
        check('Edit Filament opens on what is there', await js("document.getElementById('u1-filament-vendor').value + document.getElementById('u1-filament-type').selectedOptions[0].text") === 'GenericPETG');
        await shot('edit_filament');
        await click('.u1-swatches .swatch:nth-child(4)');
        await click('#u1-filament-dialog .primary');
        await until('window.__mock.sent.length > 0');
        check('Edit Filament is its own question, sent once', JSON.stringify(await sent()) ===
            '[{"action":"filament","index":1,"vendor":"Generic","type":"PETG","sub":"","color":"#000000","confirmed":true}]', JSON.stringify(await sent()));
        await js("window.__mock.fail = 'Another <b>printer</b> answers'; window.__mock.sent.length = 0");
        await click('#u1-home');
        await until("!document.getElementById('status-line').hidden && document.getElementById('status-line').classList.contains('error')");
        check('a refusal is said, as text', await text('status') === 'Another <b>printer</b> answers' && await shown('status-line') && (await sent()).length === 0);

        // ---- files and time-lapses ----
        check('files are asked for only when opened', await js("window.__mock.calls.every(c => c.call !== 'files' && c.call !== 'films')"));
        await click('#u1-tab-files');
        check('the files are listed, names as text', await js("document.querySelectorAll('.u1-file').length") === 3 && await js("document.querySelector('.u1-file-name').textContent") === 'folder/file <i>1</i>.gcode');
        const thumbs = () => js("window.__mock.calls.filter(c => c.call === 'thumb').length");
        const pictured = () => js("document.querySelectorAll('.u1-thumb img').length");
        const again = async () => { await js('files.of = null; watch(true)'); await sleep(500); };
        await until("document.querySelectorAll('.u1-thumb img').length === 3");
        check('each file has the picture of its plate, asked for once and small', await pictured() === 3 && await thumbs() === 3 &&
            await js("window.__mock.calls.filter(c => c.call === 'thumb').every(c => c.args.width >= 40 && c.args.width <= 120 && c.args.file.startsWith('folder/file <i>'))"));
        const box = () => js("JSON.stringify([...document.querySelectorAll('.u1-thumb')].map(n => { const r = n.getBoundingClientRect(); return [Math.round(r.width), Math.round(r.height)]; }))");
        const sized = await box();
        await shot('files');
        await again();
        check('listed again: the pictures are kept', await pictured() === 3 && await thumbs() === 3, await thumbs());
        await js("say(''); thumbs.kept.clear(); window.__mock.thumb = null");
        await again();
        check('a file without a picture: a sign of the same size, nothing said', await pictured() === 0 && await js("document.querySelectorAll('.u1-thumb svg').length") === 3 &&
            await box() === sized && !await shown('status-line') && !await shown('u1-files-note'));
        await shot('files_no_pictures');
        await js("thumbs.kept.clear(); window.__mock.thumb = 'data:image/svg+xml,<svg onload=alert(1)>'");
        await again();
        check('a picture of another kind is not shown', await pictured() === 0 && await thumbs() === 9);
        await click('.u1-file');
        check('a file opens the Storage tab', await js('window.__mock.storage') === 1);
        await click('#u1-tab-lapse');
        check('the camera stops under the time-lapses', await js("window.__mock.calls.some(c => c.call === 'camera' && c.args.action === 'stop')") && await js("document.querySelectorAll('.u1-film').length") === 2);
        await shot('films');
        await click('.u1-film');
        await sleep(400);
        check('a film is played here, or it is said that it cannot be', await shown('u1-film-video') && /film 1|could not be played/.test(await text('u1-film-name')));
        await click('#u1-film-back');
        check('back to the list', !await shown('u1-film'));

        // ---- off screen ----
        await click('#u1-tab-live');
        await sleep(300);
        await js('window.__printersActive(false); window.__mock.calls.length = 0');
        await sleep(3000);
        check('off screen: the camera is stopped and nothing else asked', JSON.stringify(await js("window.__mock.calls.map(c => c.call + (c.args.action || ''))")) === '["camerastop"]' ||
            (await js('window.__mock.calls.length')) === 0, await js('JSON.stringify(window.__mock.calls)'));
        await js('window.__printersActive(true)');
        await sleep(300);
        check('on screen again: read afresh, camera again', await js("window.__mock.calls.some(c => c.call === 'read' && c.args.refresh) && window.__mock.calls.some(c => c.args.action === 'start')"));
        check('it asks only about its own printer', await js(`window.__mock.calls.every(c => c.id === '${ID}')`));

        await js('window.__printersActive(false); window.__mock.calls.length = 0; window.__printersActive(true)');
        await until("window.__mock.calls.some(c => c.args.action === 'start')");
        await js('window.__printersActive(false)');
        await sleep(400);
        check('let go while the camera starts: stopped', await js("window.__mock.calls.filter(c => c.call === 'camera').pop().args.action") === 'stop', await js('JSON.stringify(window.__mock.calls.map(c => c.args))'));
        await S('Page.navigate', { url: `http://127.0.0.1:${port}/web/orca/u1.html?embed=1&theme=dark&mock=idle&behind=1&id=${encodeURIComponent(ID)}` });
        await sleep(3500);
        check('loaded behind another tab: nothing of the printer is asked', JSON.stringify(await js('window.__mock.calls.map(c => c.call)')) === '["texts","shown"]', await js('JSON.stringify(window.__mock.calls.map(c => c.call))'));
        // ---- many files ----
        await open('idle&files=30');
        await click('#u1-tab-files');
        await sleep(900);
        const seen = await thumbs();
        check('a long list: pictures of the rows in sight only, two at a time', seen > 0 && seen < 30 && await js('window.__mock.most') <= 2, seen);
        check('its rows stay low, and scroll in their panel', await js(`(() => { const l = document.getElementById('u1-files'); return l.scrollHeight > l.clientHeight &&
            [...l.children].every(n => n.getBoundingClientRect().height <= 54); })()`), await js("document.querySelector('.u1-file').getBoundingClientRect().height"));
        await shot('files_many');
        await js("document.getElementById('u1-files').scrollTop = 1e6");
        await sleep(700);
        check('scrolled: the others follow', await thumbs() > seen && await js("Boolean(document.querySelector('.u1-file:last-child .u1-thumb img'))"));
        for (const [width, height] of [[390, 900], [750, 900], [1280, 740], [1920, 1040], [3440, 1300]]) {
            await size(width, height);
            await sleep(150);
            const over = await js(`(() => { const p = document.getElementById('u1-task').getBoundingClientRect(), d = document.getElementById('device');
                return { wide: d.scrollWidth > d.clientWidth, tall: innerWidth >= 1100 && d.scrollHeight > d.clientHeight + 1, past: [...document.querySelectorAll('.u1-file, .u1-file span, #u1-files-all')].filter(n => n.getBoundingClientRect().right > p.right + 0.5).length,
                    below: document.getElementById('u1-files-all').getBoundingClientRect().bottom > p.bottom + 0.5 }; })()`);
            check(`the long list fits its panel at ${width} x ${height}`, !over.wide && !over.tall && !over.past && !over.below, JSON.stringify(over));
        }
        await size(1280, 900);
        // ---- through the Snapmaker account ----
        await open('printing&way=account');
        check('through the account: said, and read as ever', await shown('u1-way') && await text('u1-percent') === '42%' && await js("document.querySelector('[data-key=extruder]').textContent") === '1220 / 220 °C');
        check('no camera and no time-lapses there: one line', (await text('u1-camera-note')).trim().startsWith('Needs the printer on your network.') && await shown('u1-camera-note') && !await shown('u1-tab-lapse'));
        await shot('account_dark');
        await asks('pause, through the account', () => click('#u1-pause'), { action: 'pause' });
        await click('#u1-tab-files');
        check('no files there: the same line, and nothing asked', await text('u1-files-note') === 'Needs the printer on your network.' && !await shown('u1-files-all') &&
            await js("window.__mock.calls.every(c => !['files', 'thumb', 'plate', 'films', 'camera'].includes(c.call) || c.args.action === 'stop')"), await js("JSON.stringify(window.__mock.calls.map(c => c.call))"));
        await shot('account_files');
        await js('window.__mock.calls.length = 0');
        await sleep(6000);
        const reads = await js("window.__mock.calls.filter(c => c.call === 'read').length");
        check('read at half the pace', reads >= 1 && reads <= 2, reads);
        for (const width of [390, 750, 1280]) {
            await size(width, 900);
            await sleep(150);
            check(`the account's mark fits at ${width} px`, await js(`(() => { const d = document.getElementById('device'), p = document.getElementById('u1-task').getBoundingClientRect(); return d.scrollWidth <= d.clientWidth && document.getElementById('u1-way').getBoundingClientRect().right <= p.right; })()`));
        }
        await size(1280, 740);
        await open('offline&instead=1', 'light');
        check('silent on the network: try again, or the account', await shown('u1-try') && await shown('u1-instead') && await js("window.__mock.calls.every(c => c.call !== 'instead')"));
        check('and it still fits', await js("(() => { const d = document.getElementById('device'); return d.scrollHeight <= d.clientHeight + 1; })()"));
        await shot('offline_instead');
        await js('window.__mock.calls.length = 0');
        await click('#u1-try');
        await sleep(200);
        check('try again reads the printer where it was', await js("window.__mock.calls.some(c => c.call === 'read' && c.args.refresh) && window.__mock.way") === 'lan');
        await click('#u1-instead');
        await until("page.way === 'account' && page.reading");
        check('the account only after the click', await shown('u1-way') && !await shown('u1-again') && (await text('u1-camera-note')).trim().startsWith('Needs the printer on your network.'));
        await js("window.__mock.way = 'lan'; watch(true)");
        await until("page.way === 'lan'");
        await sleep(300);
        check('back on the network: all of it again', !await shown('u1-way') && await shown('u1-camera-img') && await shown('u1-tab-lapse'));
        await open('offline&way=account');
        check('silent through the account: no other way offered', await shown('u1-try') && !await shown('u1-instead'));
        // ---- no printer ----
        await size(1280, 900);
        for (const [state, first] of [['out', 'login'], ['signing', 'add'], ['ended', 'login'], ['unreachable', 'again']]) {
            await open('idle&start=' + state, state === 'ended' ? 'light' : 'dark');
            check(`no printer, ${state}: why, and what to do`, await shown('u1-start') && !await shown('u1') && (await text('u1-start-said')).length > 10 && await js("window.__mock.calls.every(c => ['texts', 'shown', 'read'].includes(c.call))"),
                await js("JSON.stringify(window.__mock.calls.map(c => c.call))"));
            const low = await js(`(${lowContrast})()`);
            check(`no printer, ${state}: contrast`, low.length === 0, low.join('; '));
            await shot('start_' + state);
            await click('#u1-start-buttons button');
            check(`no printer, ${state}: its button is the app's`, JSON.stringify(await js('window.__mock.account')) === JSON.stringify([first]));
        }
        await size(390, 700);
        await sleep(150);
        check('it fits a narrow window', await js("(() => { const d = document.getElementById('device'); return d.scrollWidth <= d.clientWidth; })()"));
        await size(1280, 900);
        await js('window.__mock.start = null; watch(true)');
        await until("!document.getElementById('u1').hidden && page.reading");
        check('a printer after that: its page', !await shown('u1-start') && await text('u1-state') === 'Idle');

        // ---- printing, paused, offline ----
        await open('printing');
        check('the job', await text('u1-percent') === '42%' && await text('u1-layer') === '57/136' && await text('u1-left') === '-1h20m' && await shown('u1-plate'));
        check('its name is text', (await text('u1-file')).startsWith('plate <b>one</b>'));
        check('moves are off while it prints', await js("document.getElementById('u1-moves').classList.contains('off')"));
        check('no Edit Filament while it prints', await js("[...document.querySelectorAll('.u1-head-edit')].every(n => n.hidden)"));
        check('the toolhead in use is marked', await js("document.querySelectorAll('.u1-head.active').length") === 1);
        await shot('printing_dark');
        await asks('pause', () => click('#u1-pause'), { action: 'pause' });
        await sleep(600);
        await asks('stop', () => click('#u1-stop'), { action: 'stop' });
        await open('paused', 'light');
        check('paused: resume and stop', await js("document.getElementById('u1-pause').title") === 'Resume');
        await shot('paused_light');
        await asks('resume', () => click('#u1-pause'), { action: 'resume' });
        await js("window.__mock.state = 'offline'");
        await sleep(3000);
        check('offline: said', await text('u1-message') === 'Workshop U1 does not answer.', await text('u1-state') + ' ' + await text('u1-message'));
        check('offline: every control off', await text('u1-state') === 'Offline' &&
            await js("[...document.querySelectorAll('.dv-control, #u1-pause, #u1-stop')].every(n => n.disabled)"));
        check('offline: the camera is off', !await shown('u1-camera-img'));
        check('offline: try again, and no account it is not in', await shown('u1-try') && !await shown('u1-instead'));
        await shot('offline_light');
        await open('offline');
        check('never there: its places stand, off', await js("document.querySelectorAll('.u1-reading').length") === 8 && await js("[...document.querySelectorAll('.dv-control')].every(n => n.disabled)"));
        await shot('offline_dark');

        // ---- look ----
        for (const theme of ['dark', 'light']) {
            await open('printing', theme);
            const low = await js(`(${lowContrast})()`);
            check('contrast 4.5:1, ' + theme, low.length === 0, low.join('; '));
        }
        await shot('printing_light');
        for (const width of [390, 560, 750, 820, 960, 1280, 1700]) {
            await size(width, 900);
            await sleep(150);
            const over = await js(`(() => { const d = document.getElementById('device'); const out = [];
                if (d.scrollWidth > d.clientWidth) out.push('page ' + d.scrollWidth);
                for (const p of document.querySelectorAll('.u1-panel')) { const edge = p.getBoundingClientRect().right + 0.5;
                    for (const n of p.querySelectorAll('button, span, figure, p')) { const r = n.getBoundingClientRect(); if (r.width && r.right > edge) out.push((n.id || n.className) + ' ' + Math.round(r.right - edge)); } }
                return out; })()`);
            check('nothing past its panel at ' + width + ' px', over.length === 0, over.slice(0, 5).join('; '));
            await shot('printing_light_' + width);
        }
        // ---- it fills the window ----
        for (const [width, height] of [[1280, 740], [1600, 900], [1920, 1040], [2280, 1410], [2560, 1000], [3440, 1300], [1100, 1400]]) {
            await size(width, height);
            await sleep(150);
            const at = await js(`(() => { const d = document.getElementById('device'), zoom = Number(document.body.style.zoom);
                const r = n => document.querySelector(n).getBoundingClientRect(), all = [...document.querySelectorAll('.u1-panel')].map(p => p.getBoundingClientRect());
                return { zoom, scrolls: d.scrollHeight > d.clientHeight + 1 || d.scrollWidth > d.clientWidth, edge: 26 * zoom,
                         right: innerWidth - Math.max(...all.map(p => p.right)), bottom: innerHeight - Math.max(...all.map(p => p.bottom)),
                         number: r('.u1-head-number').width / 32, cut: r('.u1-picture').bottom > r('#u1-camera').bottom + 1 || r('.u1-picture').width < r('#u1-camera').width - 3 * zoom }; })()`);
            const want = Math.max(1, Math.min(width / 1280, height / 740));
            check(`fills ${width} x ${height}, drawn ${want.toFixed(2)} times as large`, !at.scrolls && !at.cut && at.right >= 0 && at.right <= at.edge &&
                at.bottom >= 0 && at.bottom <= at.edge && Math.abs(at.zoom - want) < 0.01 && Math.abs(at.number - want) < 0.05, JSON.stringify(at));
            await shot(`fill_${width}x${height}`);
        }
        // ---- the app's words ----
        await size(1280, 900);
        await open('idle&words=1');
        await js("drawStart({ text: '#', buttons: ['login', 'add', 'again', 'theirs'] })");
        await js("document.getElementById('u1-filament-dialog').showModal()");
        const english = await js(`(() => { const out = []; const own = /^(XY|T[1-4]|T[1-4]:? .*|Bed: .*|[1-4]|[0-9.]+ ?mm|[0-9].*|×|PLA|PETG|PLA Matte|Snapmaker.*|Generic|Workshop U1|Part|Cham|Idle|)$/;
            for (const n of document.querySelectorAll('main *, dialog *')) {
                for (const a of ['title', 'aria-label']) if (n.hasAttribute(a) && !/#/.test(n.getAttribute(a)) && !own.test(n.getAttribute(a)) && !/^(.* )?[XYZ] [+-]/.test(n.getAttribute(a))) out.push(a + '=' + n.getAttribute(a));
                if (!n.closest('option')) for (const c of n.childNodes) if (c.nodeType === 3 && !own.test(c.data.trim()) && !/#/.test(c.data)) out.push(c.data.trim());
            } return out; })()`);
        check("every text is in the app's language", english.length === 0, english.join('; '));
        await open('printing', 'light');
        await size(1280, 900);
        await js("window.__edgeTheme('dark')");
        check('the theme switches in place', await js("document.documentElement.getAttribute('data-theme') + new URL(location.href).searchParams.get('theme')") === 'darkdark');

        const thrown = cdp.events.filter(e => e.method === 'Runtime.exceptionThrown');
        check('no uncaught exception', thrown.length === 0, JSON.stringify(thrown.map(e => e.params.exceptionDetails.exception && e.params.exceptionDetails.exception.description)).slice(0, 400));
    } finally {
        try { br.kill(); } catch (e) {}
        server.close();
        await sleep(300);
        try { fs.rmSync(profile, { recursive: true, force: true }); } catch (e) {}
    }
    console.log(`\n== U1 page gate: ${passed} passed, ${failures} failed ==`);
    return failures ? 1 : 0;
}

main().then(code => process.exit(code), e => { console.error(e); process.exit(2); });
