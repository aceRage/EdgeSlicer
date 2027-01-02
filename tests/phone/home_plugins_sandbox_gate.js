// Gate: "Run without the sandbox" on the plugin pages (tests/design_plugins_unsandboxed_mode.md, UM-2):
// Home > Plugins (resources/web/home) and the plugin inspector (resources/web/dialog/PluginsInspector).
//
// Same set-up as home_contrast_gate.js: a loopback Node server with the shipped pages, a headless Edge /
// Chrome over the DevTools protocol, a stand-in for the slicer that only records what the page sends. No
// slicer, no network beyond loopback, nothing touches the desktop.
//
// Checked, light and dark: the switch is in the menu only when the host offers it; the "No sandbox" badge
// needs the host's word about the running helper, not the stored choice; the line above the cards counts
// and Review filters; the page only ever posts a request (EdgeSlicer's own dialog decides); a plugin's own
// name is shown as text; a capability's settings page inside the inspector cannot reach the request token.
//
// Run: node tests/phone/home_plugins_sandbox_gate.js   (skips, exit 0, when no Chromium is found)
// SHOT_DIR=<dir> saves screenshots there.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const http = require('http');
const { spawn } = require('child_process');

const WEB = path.join(__dirname, '..', '..', 'resources', 'web');

function findBrowser() {
    return [
        process.env.CHROME_BIN,
        'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
        'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
        'C:/Program Files/Google/Chrome/Application/chrome.exe',
        '/usr/bin/google-chrome', '/usr/bin/chromium', '/usr/bin/chromium-browser',
        '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    ].filter(Boolean).find(p => fs.existsSync(p));
}

let failures = 0, passed = 0;
function check(label, cond, extra) {
    if (cond) { passed++; console.log('ok   - ' + label); }
    else { failures++; console.error('FAIL - ' + label + (extra !== undefined ? '  (' + JSON.stringify(extra) + ')' : '')); }
}
const sleep = ms => new Promise(r => setTimeout(r, ms));

// Only the top document gets the slicer's channel here; the frame test looks for a way around that.
const SHIM = `(function(){ if (window !== window.top) return; window.__sent = [];
    window.wx = { postMessage: function(m) { window.__sent.push(JSON.parse(m)); } }; })();`;

const TYPES = { '.html': 'text/html; charset=utf-8', '.js': 'application/javascript', '.css': 'text/css' };
const server = http.createServer((req, res) => {
    const file = path.normalize(path.join(WEB, decodeURIComponent(new URL(req.url, 'http://x').pathname)));
    if (!file.startsWith(path.normalize(WEB + path.sep)) || !fs.existsSync(file) || !fs.statSync(file).isFile()) { res.writeHead(404); return res.end(); }
    res.writeHead(200, { 'Content-Type': TYPES[path.extname(file)] || 'application/octet-stream', 'Cache-Control': 'no-store' });
    res.end(fs.readFileSync(file));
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

const HOSTILE = '<img src=x onerror="window.__pwned=1">';
function plugin(key, name, extra) {
    return Object.assign({
        plugin_key: key, name, version: '1.0', author: 'Edge tests', description: 'A sample plugin.', source: 'local', loaded: true, enabled: true,
        loading: false, error: '', update_available: false, trust: 'Approved locally', in_process_pipeline: false, running_unsandboxed: false,
        no_sandbox: false, sandbox_unavailable: false, sandbox_choice: '', lan_access: '', localhost_access: '', import_access: '', link_access: '',
        preset_access: '', storage_bytes: null, imports_bytes: null, can_run: true, run_state: '', run_message: '', types: ['script'],
        capabilities: [{ name: 'Probe', type: 'script', enabled: true }],
    }, extra || {});
}
const plugins = (items, count) => ({ type: 'plugins', items, loading: false, error: '', catalog: false, host_fallback: false, no_sandbox_count: count });

async function main() {
    const exe = findBrowser();
    if (!exe) { console.log('SKIP: no Edge / Chrome found (set CHROME_BIN)'); return 0; }
    await new Promise(ok => server.listen(0, '127.0.0.1', ok));
    const base = 'http://127.0.0.1:' + server.address().port;
    const dbgPort = 9900 + Math.floor(Math.random() * 90);
    const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'homesandbox-'));
    const br = spawn(exe, ['--headless=new', '--remote-debugging-port=' + dbgPort, '--user-data-dir=' + profile,
        '--no-first-run', '--no-default-browser-check', '--disable-gpu', 'about:blank'], { stdio: 'ignore' });
    try {
        let ver;
        for (let i = 0; i < 50 && !ver; i++) { try { ver = await (await fetch('http://127.0.0.1:' + dbgPort + '/json/version')).json(); } catch (e) { await sleep(200); } }
        const cdp = new Cdp(ver.webSocketDebuggerUrl); await cdp.open();
        const { result: { targetId } } = await cdp.send('Target.createTarget', { url: 'about:blank' });
        const { result: { sessionId } } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
        const S = (m, p) => cdp.send(m, p, sessionId);
        const evalJs = async expr => {
            const r = (await S('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true })).result;
            if (r.exceptionDetails) throw new Error('page eval failed: ' + (r.exceptionDetails.exception && r.exceptionDetails.exception.description || r.exceptionDetails.text));
            return r.result.value;
        };
        const key = async (k, code) => { for (const type of ['keyDown', 'keyUp']) await S('Input.dispatchKeyEvent', { type, key: k, code: k, windowsVirtualKeyCode: code, text: type === 'keyDown' && k === 'Enter' ? '\r' : undefined }); };
        const shot = async name => {
            if (!process.env.SHOT_DIR) return;
            fs.mkdirSync(process.env.SHOT_DIR, { recursive: true });
            fs.writeFileSync(path.join(process.env.SHOT_DIR, name + '.png'), Buffer.from((await S('Page.captureScreenshot', { format: 'png' })).result.data, 'base64'));
        };
        await S('Page.enable'); await S('Runtime.enable');
        await S('Page.addScriptToEvaluateOnNewDocument', { source: SHIM });
        await S('Emulation.setDeviceMetricsOverride', { width: 1100, height: 760, deviceScaleFactor: 1, mobile: false });
        const baseUa = ver['User-Agent'] || 'Mozilla/5.0';

        for (const dark of [false, true]) {
            const th = dark ? 'dark' : 'light';
            await S('Emulation.setUserAgentOverride', { userAgent: baseUa + (dark ? ' EdgeSlicer/theme-dark' : ' EdgeSlicer/theme-light') });

            // ---- Home > Plugins
            await S('Page.navigate', { url: base + '/home/index.html' });
            for (let i = 0; i < 50; i++) { if (await evalJs('!!(window.HomeApp && document.readyState === "complete")').catch(() => false)) break; await sleep(100); }
            await evalJs('HomeApp.receive({type:"init", strings:{}, section:"plugins", models:false, plugins:true}), true');
            const show = m => evalJs('HomeApp.receive(' + JSON.stringify(m) + '), window.__sent = [], true');
            const card = k => `document.querySelector('#plugins-grid .card[data-id="${k}"]')`;
            const badges = k => evalJs(`[...${card(k)}.querySelectorAll('.badge')].map(b => b.textContent + (b.classList.contains('warn') ? '!' : ''))`);
            const menuOf = async k => {
                await evalJs(`${card(k)}.querySelector('.more').click(), true`);
                const m = await evalJs(`[...document.querySelectorAll('#menu button')].map(b => b.textContent)`);
                await evalJs(`document.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape'})), true`);
                return m;
            };

            await show(plugins([plugin('off', 'Switch off')], 0));
            check(th + ': not offered -> no menu item', !(await menuOf('off')).some(x => /sandbox/i.test(x)));
            check(th + ': nothing runs without the sandbox -> no line', await evalJs(`document.getElementById('plug-nosandbox').hidden`));

            const all = [
                plugin('boxed', 'Boxed plugin', { sandbox_choice: 'offer' }),
                plugin('free', 'Free plugin', { sandbox_choice: 'chosen', no_sandbox: true }),
                plugin('next', 'Chosen, not running', { sandbox_choice: 'chosen' }),
                plugin('anyway', 'Run anyway plugin', { sandbox_choice: 'offer', running_unsandboxed: true, sandbox_unavailable: true }),
                plugin('stored', 'Run anyway, not running', { sandbox_choice: 'offer', running_unsandboxed: true }),
                plugin('evil', HOSTILE, { sandbox_choice: 'offer' }),
                plugin('waiting', 'Getting its packages', { sandbox_choice: 'preparing' }),
            ];
            await show(plugins(all, 3));
            check(th + ': running helper without the sandbox -> badge', (await badges('free'))[0] === 'No sandbox!', await badges('free'));
            check(th + ': stored choice alone -> not the badge', !(await badges('next')).some(b => /^No sandbox!?$/.test(b)), await badges('next'));
            check(th + ': Run anyway reads differently', (await badges('anyway')).includes('Sandbox unavailable (Run anyway)!'), await badges('anyway'));
            check(th + ': a stored Run anyway alone shows no badge', !(await badges('stored')).some(b => /sandbox/i.test(b)), await badges('stored'));
            check(th + ': boxed plugin has no sandbox badge', !(await badges('boxed')).some(b => /sandbox/i.test(b)));
            check(th + ': the line counts', (await evalJs(`document.getElementById('plug-nosandbox-text').textContent`)) === '3 plugins run without the sandbox');
            check(th + ': offered -> Run without the sandbox...', (await menuOf('boxed')).includes('Run without the sandbox...'));
            check(th + ': chosen -> Use the sandbox again', (await menuOf('free')).includes('Use the sandbox again') && !(await menuOf('free')).includes('Run without the sandbox...'));
            check(th + ': packages being installed -> said, not switchable yet', (await badges('waiting'))[0] === 'Installing its Python packages...' &&
                !(await menuOf('waiting')).some(x => /sandbox/i.test(x)), await badges('waiting'));
            check(th + ': a plugin name is text', (await evalJs(`${card('evil')}.querySelector('.name').textContent`)) === HOSTILE && !(await evalJs('!!window.__pwned')));
            await shot('home_plugins_' + th);

            // Keyboard: the menu takes the focus; Enter on the item posts the request and nothing else.
            await evalJs(`window.__sent = [], ${card('boxed')}.querySelector('.more').focus(), true`);
            await key('Enter', 13);
            await shot('home_plugins_menu_' + th);
            await evalJs(`[...document.querySelectorAll('#menu button')].find(b => b.textContent === 'Run without the sandbox...').focus(), true`);
            await key('Enter', 13);
            const sent = await evalJs('window.__sent');
            check(th + ': keyboard: exactly one request', sent.length === 1 && sent[0].command === 'plugin_no_sandbox' && sent[0].key === 'boxed' && Object.keys(sent[0]).length === 2, sent);
            check(th + ': the page did not change by itself', !(await badges('boxed')).some(b => /sandbox/i.test(b)));

            await evalJs(`document.getElementById('plug-nosandbox-review').click(), true`);
            const reviewed = await evalJs(`[...document.querySelectorAll('#plugins-grid .card')].map(c => c.dataset.id).sort()`);
            check(th + ': Review shows those plugins only', JSON.stringify(reviewed) === JSON.stringify(['anyway', 'free', 'next']), reviewed);
            await show(plugins([plugin('boxed', 'Boxed plugin', { sandbox_choice: 'offer' })], 0));
            check(th + ': none left -> line gone, cards back', await evalJs(`document.getElementById('plug-nosandbox').hidden && document.querySelectorAll('#plugins-grid .card').length === 1`));

            // ---- the inspector
            await S('Page.navigate', { url: base + '/dialog/PluginsInspector/index.html?tab=permissions' });
            for (let i = 0; i < 50; i++) { if (await evalJs('!!window.HandleStudio && document.readyState === "complete"').catch(() => false)) break; await sleep(100); }
            const perms = { fs_read: [], fs_readwrite: [], network_http: [], network_socket: [], process: [], threading: false, events: [], full_access: false, network_public_https: false, fs_save: [], slice_files: false };
            const text = { title: 'Sandbox', badge: 'No sandbox', badge_unavailable: 'Sandbox unavailable (Run anyway)', run: 'Run without the sandbox...', back: 'Use the sandbox again',
                help_offer: 'This plugin runs in the sandbox: it reaches only its own folder and what you allow here.',
                help_chosen: 'This plugin runs without the sandbox. It can read and change any of your files and use the network, like any program you run. The permissions below do not limit it.' };
            const inspect = sandbox => evalJs('HandleStudio(' + JSON.stringify({ command: 'inspector_plugin', data: { plugin_key: 'k', name: 'Free plugin', installed: true, permissions: perms,
                capabilities: [], config_capabilities: [], sandbox: Object.assign({ text }, sandbox) } }) + '), window.__sent = [], true');
            const button = `document.getElementById('sandboxChoice')`;
            await inspect({ choice: '', no_sandbox: false, unavailable: false, token: 't0' });
            check(th + ': inspector: not offered -> no button', !(await evalJs(`!!${button}`)));
            await inspect({ choice: 'offer', no_sandbox: false, unavailable: false, token: 't1' });
            check(th + ': inspector: offered', (await evalJs(`${button}.textContent`)) === text.run && !(await evalJs(`!!document.querySelector('.sandbox-badge')`)));
            await shot('inspector_offer_' + th);
            await inspect({ choice: 'offer', no_sandbox: false, unavailable: false, token: 't2' }); // same view, newer token
            await evalJs(`${button}.focus(), true`);
            await key('Enter', 13);
            const req = await evalJs('window.__sent');
            check(th + ': inspector: request with the newest token', req.length === 1 && req[0].command === 'plugin_no_sandbox' && req[0].plugin_key === 'k' && req[0].token === 't2', req);
            await inspect({ choice: 'preparing', no_sandbox: false, unavailable: false, token: 't2' });
            check(th + ': inspector: packages being installed -> button off', await evalJs(`${button}.disabled`));
            await inspect({ choice: 'chosen', no_sandbox: true, unavailable: false, token: 't3' });
            check(th + ': inspector: badge and way back', (await evalJs(`document.querySelector('.sandbox-badge').textContent + '|' + ${button}.textContent`)) === 'No sandbox|Use the sandbox again');
            await shot('inspector_chosen_' + th);

            // A capability's settings page runs in the inspector's sandboxed frame: no slicer channel, no
            // look at the parent, and a message it posts is not taken for the button.
            await evalJs(`(function(){ window.__sent = []; var f = document.getElementById('configCustom'); f.hidden = false;
                f.srcdoc = '<script>var o = {}; try { o.token = String(parent.document.body.innerHTML.length); } catch (e) { o.token = "blocked"; }' +
                    ' o.wx = typeof window.wx; parent.postMessage({ probe: o }, "*");' +
                    ' parent.postMessage({ command: "plugin_no_sandbox", plugin_key: "k" }, "*"); parent.postMessage({ __orca: "plugin_no_sandbox" }, "*");<\\/script>';
                window.addEventListener('message', function(e){ if (e.data && e.data.probe) window.__probe = e.data.probe; }); return true; })()`);
            // The browser starts a process of its own for this frame, which can take many seconds.
            for (let i = 0; i < 300 && !(await evalJs('!!window.__probe')); i++) await sleep(100);
            await sleep(200);
            const probe = await evalJs('window.__probe');
            check(th + ': inspector: the settings frame is cut off', probe && probe.token === 'blocked' && probe.wx === 'undefined', probe);
            check(th + ': inspector: its messages ask for nothing', !(await evalJs('window.__sent')).some(m => /sandbox/.test(m.command)), await evalJs('window.__sent'));
        }
        check('no uncaught exception', !cdp.events.some(d => d.method === 'Runtime.exceptionThrown'), cdp.events.filter(d => d.method === 'Runtime.exceptionThrown').slice(0, 2));
    } finally {
        try { br.kill(); } catch (e) { }
        server.close();
        await sleep(300);
        try { fs.rmSync(profile, { recursive: true, force: true }); } catch (e) { }
    }
    console.log(`\n${passed} passed, ${failures} failed`);
    return failures ? 1 : 0;
}

main().then(code => process.exit(code), e => { console.error(e); process.exit(2); });
