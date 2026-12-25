// Gate: the page script behind the MCP commands web_read, web_click, web_set and web_scroll
// (src/slic3r/GUI/Mcp/WebPageScript.cpp), run in a headless Edge / Chrome against the shipped pages.
//
// It takes the script's text out of the C++ source, so it tests what is compiled in. Home, the Vendors grid, the
// setup wizard, the Stream tab, the Printers page and the Work List page come from resources/web over a loopback
// server; a page of its own (FIXTURE) holds what must never be read or typed into: passwords, access codes, a frame,
// and script boxes. The masking the app adds on top of the script (mask_page_text) is tested in
// tests/slic3rutils/mcp_web_tools_tests.cpp.
//
// No slicer, no network beyond loopback, nothing touches the desktop.
// Run: node tests/phone/mcp_web_pages_gate.js     (skips, exit 0, when no Chromium is found)
// SHOT_DIR=<dir> saves screenshots there; DUMP=1 prints what each page reads as.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const http = require('http');
const { spawn } = require('child_process');

const ROOT = path.join(__dirname, '..', '..');
const WEB = path.join(ROOT, 'resources', 'web');
const SOURCE = path.join(ROOT, 'src', 'slic3r', 'GUI', 'Mcp', 'WebPageScript.cpp');

const pieces = fs.readFileSync(SOURCE, 'utf8').split('R"JS(').slice(2).map(p => p.slice(0, p.indexOf(')JS"')));
if (pieces.length !== 2) { console.error('FAIL - the script was not found in WebPageScript.cpp'); process.exit(1); }
const SCRIPT = pieces.join('');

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
    else { failures++; console.error('FAIL - ' + label + (extra !== undefined ? '  (' + String(extra).slice(0, 900) + ')' : '')); }
}
const sleep = ms => new Promise(r => setTimeout(r, ms));

const SHIM = `(function(){ window.__sent = [];
    window.wx = { postMessage: function(m) { try { window.__sent.push(JSON.parse(m)); } catch (e) { window.__sent.push({ bad: m }); } } };
})();`;

const FIXTURE = `<!doctype html><title>Fixture</title><style>.big{height:3000px}#under{position:relative;width:200px;height:40px}
#cover{position:absolute;inset:0;background:#fff}</style>
<h1>Heading</h1><p>A plain <b>sentence</b> here.</p>
<label for=pw>Password</label><input id=pw type=password value="hunter2-pw">
<div><span>LAN access code</span><input id=f1 value="code-in-field"></div>
<div><label>API key <input id=f2 value="key-in-field"></label></div>
<input id=f3 placeholder="Bearer value" value="bearer-in-field">
<div><span>Access code</span><span id=shown>87654321</span></div>
<label for=nm>Name</label><input id=nm value="Bob" maxlength=10 title="The printer's name">
<label><input id=cb type=checkbox> Keep it</label>
<select id=sel><option>One</option><option>Two</option><option disabled>Three</option></select>
<button id=ask onclick="window.__asked = confirm('Really delete?')">Delete</button>
<button id=off disabled>Off</button><button id=hid style="display:none">Hidden</button>
<div id=under><button id=below onclick="window.__below=1">Below</button><div id=cover></div></div>
<iframe id=fr title="Plugin page" srcdoc="<button>Inside the frame</button><input value='frame-secret'>"></iframe>
<span id=tip title="Only a tooltip" style="display:inline-block;width:12px;height:12px"></span>
<div id=jq style="cursor:pointer">Script click</div>
<div class=big></div><button id=far onclick="window.__far=1">Far down</button>
<script>document.cookie='sid=cookie-secret'; localStorage.setItem('t','storage-secret');
document.getElementById('jq').addEventListener('click',()=>{window.__jq=1});
document.getElementById('nm').addEventListener('change',e=>{window.__name=e.target.value});
document.getElementById('sel').addEventListener('change',e=>{window.__sel=e.target.value});</script>`;

const TYPES = { '.html': 'text/html; charset=utf-8', '.js': 'application/javascript', '.css': 'text/css', '.svg': 'image/svg+xml', '.png': 'image/png', '.json': 'application/json' };
const server = http.createServer((req, res) => {
    const p = decodeURIComponent(new URL(req.url, 'http://x').pathname);
    if (p === '/fixture.html') { res.writeHead(200, { 'Content-Type': TYPES['.html'] }); return res.end(FIXTURE); }
    const file = path.join(WEB, p.replace(/^\/web\//, ''));
    if (p.startsWith('/web/') && file.startsWith(WEB) && fs.existsSync(file) && fs.statSync(file).isFile()) {
        res.writeHead(200, { 'Content-Type': TYPES[path.extname(file)] || 'application/octet-stream', 'Cache-Control': 'no-store' });
        return res.end(fs.readFileSync(file));
    }
    res.writeHead(404); res.end();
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

const CONNECTORS = { type: 'vendors', connectors: [], items: [1, 2, 3].map(n => ({ key: 'k' + n, id: 'k' + n, connector: 'c1', name: 'Vendor model ' + n, title: 'Vendor model ' + n, tags: [], files: [] })) };

async function main() {
    const exe = findBrowser();
    if (!exe) { console.log('SKIP: no Edge / Chrome found (set CHROME_BIN)'); return 0; }
    await new Promise(ok => server.listen(0, '127.0.0.1', ok));
    const base = 'http://127.0.0.1:' + server.address().port;
    const dbgPort = 9700 + Math.floor(Math.random() * 200);
    const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'mcpweb-'));
    const br = spawn(exe, ['--headless=new', '--remote-debugging-port=' + dbgPort, '--user-data-dir=' + profile,
        '--no-first-run', '--no-default-browser-check', '--disable-gpu', 'about:blank'], { stdio: 'ignore' });
    let cdp = null;
    try {
        let ver;
        for (let i = 0; i < 300 && !ver; i++) { try { ver = await (await fetch('http://127.0.0.1:' + dbgPort + '/json/version')).json(); } catch (e) { await sleep(200); } }
        if (!ver) throw new Error('the headless browser did not start within 60 s');
        cdp = new Cdp(ver.webSocketDebuggerUrl); await cdp.open();
        const { result: { targetId } } = await cdp.send('Target.createTarget', { url: 'about:blank' });
        const { result: { sessionId } } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
        const S = (m, p) => cdp.send(m, p, sessionId);
        const evalJs = async expr => {
            const r = await S('Runtime.evaluate', { expression: expr, returnByValue: true });
            if (r.result && r.result.exceptionDetails) throw new Error('eval failed: ' + JSON.stringify(r.result.exceptionDetails).slice(0, 500));
            return r.result.result.value;
        };
        const shot = async name => {
            if (!process.env.SHOT_DIR) return;
            const r = await S('Page.captureScreenshot', { format: 'png' });
            fs.writeFileSync(path.join(process.env.SHOT_DIR, name + '.png'), Buffer.from(r.result.data, 'base64'));
        };
        let page = '', doc = 0, seq = 0;
        // As WebPages.cpp sends it: the page's address without its query, and a fresh document number.
        const run = async req => {
            const out = await evalJs(SCRIPT + '(' + JSON.stringify(Object.assign({ page, doc: ++seq }, req)) + ')');
            if (out && out.doc) doc = out.doc;
            return out;
        };
        const open = async (url, wait) => { await S('Page.navigate', { url: base + url }); await sleep(wait || 700); page = (base + url).split(/[?#]/)[0]; };
        const read = async extra => {
            const out = await run(Object.assign({ op: 'read' }, extra));
            if (process.env.DUMP) console.log(page + '\n' + (out.nodes || []).map(n => '  '.repeat(n.depth) + JSON.stringify(n)).join('\n'));
            return out;
        };
        const by = (out, fn) => { const n = out.nodes.find(fn); if (!n) throw new Error('not listed: ' + fn + '\n' + JSON.stringify(out.nodes).slice(0, 1500)); return n; };
        const act = async (op, node, extra) => { const out = await run(Object.assign({ op, element: node.n, refDoc: doc }, extra)); await sleep(60); return out; };
        await S('Page.enable'); await S('Runtime.enable');
        await S('Emulation.setDeviceMetricsOverride', { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });
        await S('Page.addScriptToEvaluateOnNewDocument', { source: SHIM });

        // ---- the fixture: secrets, frames, boxes, refusals ----------------------------------------
        await open('/fixture.html');
        let out = await read();
        const all = JSON.stringify(out);
        for (const secret of ['hunter2', 'code-in-field', 'key-in-field', 'bearer-in-field', '87654321', 'frame-secret', 'Inside the frame', 'cookie-secret', 'storage-secret'])
            check('never read: ' + secret, !all.includes(secret), all);
        for (const id of ['pw', 'f1', 'f2', 'f3']) {
            const n = by(out, x => x.id === id);
            check('#' + id + ' is marked secret, without a value', n.state.includes('secret') && !('value' in n), JSON.stringify(n));
            const r = await act('set', n, { value: 'typed' });
            check('#' + id + ' takes no text', r.error === 'secret_field' && (await evalJs(`document.getElementById('${id}').value`)) !== 'typed', JSON.stringify(r));
        }
        check('text in one piece', out.nodes.some(n => n.name === 'A plain sentence here.'));
        check('a heading is one', out.nodes.some(n => n.role === 'heading' && n.name === 'Heading'));
        check('a frame is named and not read', by(out, n => n.role === 'frame').name === 'Plugin page');
        check('a tooltip on an element without text', out.nodes.some(n => n.tip === 'Only a tooltip'));
        check('a hidden button is not listed', !out.nodes.some(n => n.id === 'hid'));
        const nm = by(out, n => n.id === 'nm');
        check('a field: label, value, tooltip', nm.role === 'field' && nm.name === 'Name' && nm.value === 'Bob' && nm.tip === "The printer's name", JSON.stringify(nm));
        await act('set', nm, { value: 'Alice' });
        check('set types and tells the page', (await evalJs('window.__name')) === 'Alice');
        check('set refuses more than the field holds', (await act('set', nm, { value: 'much too long a name' })).error === 'invalid_arguments');
        const sel = by(out, n => n.id === 'sel');
        check('a select lists its rows', sel.value === 'One' && /One \| Two \| Three/.test(sel.note), JSON.stringify(sel));
        await act('set', sel, { value: 'two' });
        check('a select takes a row by its label', (await evalJs('window.__sel')) === 'Two');
        check('a disabled row is refused', (await act('set', sel, { value: 'Three' })).error === 'invalid_arguments');
        const cb = by(out, n => n.id === 'cb');
        check('a checkbox: unchecked, named by its label', cb.state.includes('unchecked') && cb.name === 'Keep it', JSON.stringify(cb));
        await act('set', cb, { value: true });
        check('set checks it', await evalJs(`document.getElementById('cb').checked`));
        check('set again changes nothing', (await act('set', cb, { value: true })).changed === false);
        await act('click', by(out, n => n.id === 'ask'));
        out = await read();
        check('confirm() is cancelled, not waited for, and reported', (await evalJs('window.__asked')) === false && out.boxes && out.boxes[0].text === 'Really delete?', JSON.stringify(out.boxes));
        check('a disabled button is refused', (await act('click', by(out, n => n.id === 'off'))).error === 'disabled');
        check('a covered button is refused', (await act('click', by(out, n => n.id === 'below'))).error === 'covered' && !(await evalJs('window.__below')));
        await evalJs(`(function () { var i = document.createElement('input'); i.id = 'belowfield'; i.placeholder = 'Find'; var b = document.getElementById('below');
          var box = document.createElement('div'), h = document.createElement('h2'); h.textContent = 'Section'; box.append(h, i); b.parentElement.appendChild(box);
          var r = i.getBoundingClientRect(), o = document.createElement('div'); o.id = 'overfield';
          o.style.cssText = 'position:absolute;z-index:99;left:' + (r.left + scrollX) + 'px;top:' + (r.top + scrollY) + 'px;width:' + r.width + 'px;height:' + r.height + 'px'; document.body.appendChild(o); })()`);
        const field = (await run({ op: 'read' })).nodes.find(n => n.id === 'belowfield');
        check('a heading does not name the field after it', field && field.name === 'Find', JSON.stringify(field));
        check('a covered field is refused', field && (await act('set', field, { value: 'x' })).error === 'covered' && (await evalJs("document.getElementById('belowfield').value")) === '');
        await evalJs("document.getElementById('overfield').remove()");
        check('the same field takes a value uncovered', field && (await act('set', field, { value: 'x' })).queued === true);
        await act('click', by(out, n => n.name === 'Script click'));
        check('an element with a script listener is listed and clicked', (await evalJs('window.__jq')) === 1);
        const far = by(out, n => n.id === 'far');
        check('an element below the fold says so', far.state.includes('scrolled out'));
        await act('scroll', far);
        check('scroll brings it into view', !by(await read(), n => n.id === 'far').state.includes('scrolled out'));
        await act('click', far);
        check('and it takes a click', (await evalJs('window.__far')) === 1);
        const rev = (await run({ op: 'state' })).rev;
        await evalJs(`document.body.appendChild(document.createElement('i')); 1`);
        check('a change is counted', (await run({ op: 'state' })).rev > rev);
        await evalJs(`document.getElementById('far').remove(); 1`);
        check('a ref of a removed element is stale', (await act('click', far)).error === 'stale_ref');
        const oldDoc = doc;
        await S('Page.reload'); await sleep(500);
        check('a ref of the page before a reload is stale', (await run({ op: 'click', element: nm.n, refDoc: oldDoc })).error === 'stale_ref');
        const other = await evalJs(SCRIPT + '(' + JSON.stringify({ op: 'read', page: 'http://127.0.0.1:1/web/home/index.html', doc: 1 }) + ')');
        check('another address than the one checked reads nothing', other.error === 'page_changed' && !other.nodes);

        // ---- Home and its Vendors grid ------------------------------------------------------------
        await open('/web/home/index.html');
        await evalJs(`window.HomeApp.receive({ type: 'init', strings: {}, section: 'recent', models: false }); 1`);
        out = await read();
        const vendors = by(out, n => n.role === 'button' && n.name === 'Vendors');
        check('Home: the rail is listed', ['Recent', 'Library', 'Vaults', 'Print History'].every(x => out.nodes.some(n => n.name === x)), JSON.stringify(out.nodes.slice(0, 20)));
        await act('click', vendors);
        check('Home: a click opens Vendors', (await evalJs(`document.getElementById('title').textContent`)) === 'Vendors');
        out = await read();
        check('Home: Vendors is marked selected', by(out, n => n.role === 'button' && n.name === 'Vendors').state.includes('selected'));
        await evalJs(`window.HomeApp.receive(${JSON.stringify(CONNECTORS)}); 1`);
        const search = by(out, n => n.role === 'field' || n.role === 'searchbox' || n.role === 'search');
        await act('set', search, { value: 'model 2' });
        await shot('home_vendors');

        // ---- the setup wizard ---------------------------------------------------------------------
        for (const step of ['1', '11', '21', '22', '24', '5', '6', '4orca']) {
            await open('/web/guide/' + step + '/index.html');
            out = await read();
            // Most of the wizard's buttons are plain <div>s: they are listed as "clickable".
            check('wizard page ' + step + ': its buttons are listed', out.ok && out.nodes.some(n => ['button', 'clickable', 'link'].includes(n.role)), JSON.stringify(out).slice(0, 700));
        }
        await open('/web/guide/21/index.html');
        out = await read();
        await act('click', by(out, n => n.id === 'PreBtn'));
        await sleep(600);
        check('the wizard\'s Back goes a page back', (await evalJs('location.pathname')) === '/web/guide/11/index.html');

        // ---- the page server's pages --------------------------------------------------------------
        for (const p of ['stream_center.html', 'monitor.html', 'worklist.html']) {
            if (!fs.existsSync(path.join(WEB, 'orca', p))) { console.log('# no ' + p + ' in this tree'); continue; }
            await open('/web/orca/' + p + '?edge_page_token=page-secret-0123456789', 1000);
            out = await read();
            check(p + ': buttons are listed', out.ok && out.nodes.some(n => n.role === 'button'), JSON.stringify(out).slice(0, 700));
            check(p + ': the page token is not in it', !JSON.stringify(out).includes('page-secret'));
            await shot(p);
        }
        await open('/web/orca/stream_center.html', 1000);
        out = await read();
        const add = out.nodes.find(n => n.role === 'button' && /add/i.test(n.name + (n.tip || '') + (n.id || '')));
        if (add) {
            await act('click', add);
            out = await read();
            check('Stream: the page\'s own dialog is read after a click', out.nodes.some(n => n.role === 'field' || n.role === 'select' || n.role === 'dialog'), JSON.stringify(out.nodes.slice(-15)));
            await shot('stream_add');
        } else check('Stream: an add button', false, JSON.stringify(out.nodes));
    } finally {
        if (cdp) { try { await Promise.race([cdp.send('Browser.close'), sleep(2000)]); } catch (e) {} }
        br.kill();
        await sleep(500);
        try { fs.rmSync(profile, { recursive: true, force: true }); } catch (e) {}
        server.close();
        if (server.closeAllConnections) server.closeAllConnections();
    }
    console.log(passed + ' passed, ' + failures + ' failed');
    return failures ? 1 : 0;
}
main().then(c => process.exit(c), e => { console.error(e); process.exit(2); });
