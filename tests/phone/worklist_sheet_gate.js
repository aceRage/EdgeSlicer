// Gate: the Work List page's Start confirm sheet and the PR 5 row actions
// (resources/web/orca/worklist.html; design tests/design_work_list_queue.md, PR 5).
//
// A plain Node http server (loopback) serves the real page; a stand-in for WorkListPanel is injected
// as window.wx and answers worklist_get / worklist_start_preview the way the panel does
// (__worklist, __worklistSheet, __worklistDone). A headless Edge / Chrome is driven over the
// DevTools protocol. No slicer, no hub, no printer.
//
// It checks: the page loads with no uncaught exception; a waiting job on a printer that can be sent
// to has Start; a Bambu printer without LAN has Start dimmed and Hand off; Start opens the sheet and
// asks for the preview of that job on that printer; the sheet's Start stays off until "The plate is
// clear" is ticked and the preview answered; a changed filament target goes out as the mapping wire;
// the message carries plate_clear and never dry_run / force; a sheet that cannot send keeps Start
// off; a refused start shows its reason; printer-supplied text is never markup; Queue again,
// It printed and Export send the right messages; no redraw while the sheet is open.
// PR 6: a nozzle mismatch dims Start and says why in words; "not checked" shows as a badge and
// leaves Start on; a pool job's sheet preselects the printer the hub resolved it to and labels a
// busy candidate.
//
// Run: node tests/phone/worklist_sheet_gate.js     (skips, exit 0, when no Chromium is found)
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

const PRINTERS = [
    { id: 'sm:U1-GATE', name: 'U1 Lab', model: 'Snapmaker U1', kind: 'snapmaker', online: true, state: 'idle', can_send: true },
    { id: '01P00AGATE01', name: 'P1S cloud', model: 'Bambu Lab P1S', kind: 'bambu', online: true, state: 'idle', can_send: false },
    { id: 'sm:U1-GATE2', name: 'U1 Two', model: 'Snapmaker U1', kind: 'snapmaker', online: true, state: 'idle', can_send: true },
];
const NOZZLE_TEXT = 'U1 Lab has a 0.6 mm nozzle; the file needs 0.4 mm.';
const FIL_NOTE = 'Filament not checked: U1 Lab does not report its loaded filament.';
const job = (id, state, printer, extra) => Object.assign({ id, title: 'Job ' + id, state, target: { printer },
    sliced_for: { printer_model: 'Snapmaker U1', nozzles: [0.4] }, start: 'manual' }, extra || {});
const LIST = { rev: 7, paused: true, jobs: [
    job('j-u1', 'queued', 'sm:U1-GATE'),
    job('j-bbl', 'queued', '01P00AGATE01', { sliced_for: { printer_model: 'Bambu Lab P1S', nozzles: [0.4] } }),
    job('j-fail', 'failed', 'sm:U1-GATE', { attempt: { id: 'a1', printer: 'sm:U1-GATE', error: 'the printer refused the print start' } }),
    job('j-unk', 'unknown', 'sm:U1-GATE'),
    job('j-noz', 'queued', 'sm:U1-GATE', { compat: { state: 'mismatch', block: 'nozzle_mismatch', text: NOZZLE_TEXT, notes: [],
        model: 'ok', nozzle: 'mismatch', filament: 'ok', colour: 'ok' } }),
    job('j-fil', 'queued', 'sm:U1-GATE', { compat: { state: 'not_checked', block: '', text: FIL_NOTE, notes: [FIL_NOTE],
        model: 'ok', nozzle: 'ok', filament: 'not_checked', colour: 'ok' } }),
    Object.assign(job('j-pool', 'queued', null), { target: { model: 'Snapmaker U1' }, compat: { pool: true, state: 'ok', printer: 'sm:U1-GATE2',
        block: '', text: 'Next free: U1 Two.', candidates: [
            { id: 'sm:U1-GATE', name: 'U1 Lab', eligible: false, reason: 'printer_busy', text: 'busy', compat: { state: 'ok' } },
            { id: 'sm:U1-GATE2', name: 'U1 Two', eligible: true, reason: '', text: '', compat: { state: 'ok' } }] } }),
], plate_tokens: {} };

const SHIM = `(function(){
    window.__sent = []; window.__list = ${JSON.stringify(LIST)}; window.__printers = ${JSON.stringify(PRINTERS)};
    window.__sheetMode = 'ok';
    window.wx = { postMessage: function(m) {
        window.__sent.push(m);
        if (m === 'worklist_get') setTimeout(function() { window.__worklist({ ok: true, list: window.__list, printers: window.__printers }); }, 20);
        else if (m.indexOf('worklist_start_preview:') === 0) {
            var a = JSON.parse(m.slice(23));
            setTimeout(function() {
                if (window.__sheetMode === 'hold') return;
                window.__worklistSheet({ id: a.id, ok: true, printer: a.printer, sheet: {
                    mapping_kind: 'toolheads', can_send: window.__sheetMode !== 'cannot',
                    targets: [{ id: 't0', label: 'Toolhead 1', type: 'PLA', wire: '0', ready: true },
                              { id: 't1', label: 'Toolhead 2', type: 'PLA', wire: '1', ready: true }],
                    filaments: [{ index: 0, type: 'PLA<img src=x onerror="window.__xss=1">', colour: '#ff0000', target: 't0' }],
                    warnings: window.__sheetMode === 'cannot' ? ['Toolhead 2 is empty.'] : [] } });
            }, 20);
        }
    } };
})();`;

const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://x');
    if (u.pathname === '/web/orca/worklist.html') {
        res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
        return res.end(fs.readFileSync(path.join(WEB, 'worklist.html')));
    }
    res.writeHead(404); res.end('not found');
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

async function main() {
    const exe = findBrowser();
    if (!exe) { console.log('SKIP: no Edge / Chrome found (set CHROME_BIN)'); return 0; }
    await new Promise(ok => server.listen(0, '127.0.0.1', ok));
    const port = server.address().port;
    const dbgPort = 9500 + Math.floor(Math.random() * 200);
    const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'wlsheet-'));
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
            if (r.result && r.result.exceptionDetails) throw new Error('eval failed: ' + JSON.stringify(r.result.exceptionDetails).slice(0, 300));
            return r.result.result.value;
        };
        await S('Page.enable'); await S('Runtime.enable');
        await S('Emulation.setDeviceMetricsOverride', { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });
        await S('Page.addScriptToEvaluateOnNewDocument', { source: SHIM });
        await S('Page.navigate', { url: 'http://127.0.0.1:' + port + '/web/orca/worklist.html?embed=1&theme=dark' });
        await sleep(1200);
        await js(`document.getElementById('v-list') && document.getElementById('v-list').click(), 1`);
        await sleep(300);
        const exceptions = () => cdp.events.filter(e => e.method === 'Runtime.exceptionThrown');
        check('the page loads with no uncaught exception', exceptions().length === 0, JSON.stringify(exceptions().map(e => e.params.exceptionDetails.text)));

        // Buttons of one job card, by its data-job.
        const buttons = id => js(`(function(){ var c = document.querySelector('[data-job="${id}"]'); if (!c) return null;
            return Array.prototype.map.call(c.querySelectorAll('button'), function(b) { return { t: b.textContent, d: b.disabled }; }); })()`);
        const click = (id, text) => js(`(function(){ var c = document.querySelector('[data-job="${id}"]');
            var b = Array.prototype.filter.call(c.querySelectorAll('button'), function(b) { return b.textContent.indexOf('${text}') === 0; })[0];
            if (!b) return false; b.click(); return true; })()`);
        const sentSince = async n => (await js('window.__sent')).slice(n);

        const u1 = await buttons('j-u1');
        check('a waiting U1 job has an enabled Start', !!u1 && u1.some(b => b.t.indexOf('Start') === 0 && !b.d), JSON.stringify(u1));
        check('... and Export', !!u1 && u1.some(b => b.t === 'Export'));
        const bbl = await buttons('j-bbl');
        check('a Bambu printer without LAN: Start dimmed', !!bbl && bbl.some(b => b.t.indexOf('Start') === 0 && b.d), JSON.stringify(bbl));
        check('... and Hand off offered', !!bbl && bbl.some(b => b.t === 'Hand off'));
        const fl = await buttons('j-fail');
        check('a failed job has Queue again, no Start', !!fl && fl.some(b => b.t === 'Queue again') && !fl.some(b => b.t.indexOf('Start') === 0), JSON.stringify(fl));
        check('... and shows why it failed', await js(`document.querySelector('[data-job="j-fail"]').textContent.indexOf('refused the print start') >= 0`));
        const uk = await buttons('j-unk');
        check('an unknown job has It printed and Queue again', !!uk && uk.some(b => b.t === 'It printed') && uk.some(b => b.t === 'Queue again'), JSON.stringify(uk));

        // ---- the sheet ----
        let n = (await js('window.__sent')).length;
        await click('j-u1', 'Start');
        await sleep(300);
        check('Start opens the confirm sheet', await js(`document.getElementById('start').open`));
        let s = await sentSince(n);
        const prev = s.find(m => m.indexOf('worklist_start_preview:') === 0);
        check('it asks for the preview of that job on that printer', !!prev && JSON.parse(prev.slice(23)).id === 'j-u1' && JSON.parse(prev.slice(23)).printer === 'sm:U1-GATE', prev);
        check('no start was sent by opening it', !s.some(m => m.indexOf('worklist_start:') === 0));
        check('the mapping preview shows a row per filament with a slot choice', await js(`document.querySelectorAll('#start-sheet select').length === 1`));
        check('printer-supplied text is not markup', await js(`!window.__xss && !document.querySelector('#start-sheet img')`));
        check('Start is off until the plate is ticked', await js(`document.getElementById('start-go').disabled`));
        await js(`(function(){ var c = document.getElementById('start-plate'); c.click(); return 1; })()`);
        check('... and on once it is ticked', await js(`!document.getElementById('start-go').disabled`));
        // A redraw now must not take the sheet away.
        await js(`window.__list = JSON.parse(JSON.stringify(window.__list)); window.__list.rev = 8; window.__worklist({ ok: true, list: window.__list, printers: window.__printers }); 1`);
        check('a list read while the sheet is open does not close it', await js(`document.getElementById('start').open`));
        await js(`(function(){ var sel = document.querySelector('#start-sheet select'); sel.value = 't1'; sel.dispatchEvent(new Event('change')); return 1; })()`);
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('start-go').click(), 1`);
        await sleep(200);
        s = await sentSince(n);
        const st = s.find(m => m.indexOf('worklist_start:') === 0);
        const msg = st ? JSON.parse(st.slice(15)) : {};
        check('the sheet\'s Start sends worklist_start for that job', msg.id === 'j-u1', st);
        check('... with plate_clear true and the list\'s rev', msg.plate_clear === true && typeof msg.rev === 'number', st);
        check('... with the changed mapping as the wire (0:1)', msg.mapping === '0:1', st);
        check('... and never dry_run or force', !('dry_run' in msg) && !('force' in msg), st);
        check('... no printer field for a job that has its own printer', !('printer' in msg), st);
        check('the sheet closes', !(await js(`document.getElementById('start').open`)));
        await js(`window.__worklistDone({ action: 'start', ok: false, code: 'not_delivered', status: 503 }), 1`);
        check('a refused start shows its reason', (await js(`document.getElementById('result') ? document.getElementById('result').textContent : document.body.textContent`)).indexOf('No EdgeSlicer window took the job') >= 0);

        // A sheet that cannot send keeps Start off, ticked or not.
        await js(`window.__sheetMode = 'cannot', 1`);
        await click('j-u1', 'Start');
        await sleep(300);
        await js(`document.getElementById('start-plate').click(), 1`);
        check('a sheet that cannot send keeps Start off', await js(`document.getElementById('start-go').disabled`));
        check('... and says why', (await js(`document.getElementById('start-msg').textContent`)).indexOf('Toolhead 2 is empty') >= 0);
        await js(`document.getElementById('start-cancel').click(), 1`);
        check('Cancel closes it', !(await js(`document.getElementById('start').open`)));

        // ---- PR 6: compatibility ----
        const noz = await buttons('j-noz');
        check('a nozzle mismatch dims Start', !!noz && noz.some(b => b.t.indexOf('Start') === 0 && b.d), JSON.stringify(noz));
        check('... and says why in words', (await js(`document.querySelector('[data-job="j-noz"]').textContent`)).indexOf(NOZZLE_TEXT) >= 0);
        const fil = await buttons('j-fil');
        check('"filament not checked" leaves Start on', !!fil && fil.some(b => b.t.indexOf('Start') === 0 && !b.d), JSON.stringify(fil));
        check('... and shows a Filament not checked badge', await js(`Array.prototype.some.call(document.querySelectorAll('[data-job="j-fil"] .chip'), function(c) { return c.textContent === 'Filament not checked'; })`));
        check('a pool job says which printer is next', (await js(`document.querySelector('[data-job="j-pool"]').textContent`)).indexOf('Next free: U1 Two.') >= 0);
        await js(`window.__sheetMode = 'ok', 1`);
        n = (await js('window.__sent')).length;
        await click('j-pool', 'Start');
        await sleep(300);
        check('the pool sheet preselects the resolved printer', (await js(`document.getElementById('start-printer').value`)) === 'sm:U1-GATE2');
        check('... and labels the busy one', await js(`Array.prototype.some.call(document.querySelectorAll('#start-printer option'), function(o) { return o.value === 'sm:U1-GATE' && o.textContent.indexOf('busy') >= 0; })`));
        s = await sentSince(n);
        const pprev = s.find(m => m.indexOf('worklist_start_preview:') === 0);
        check('... and previews on the resolved printer', !!pprev && JSON.parse(pprev.slice(23)).printer === 'sm:U1-GATE2', pprev);
        await js(`document.getElementById('start-plate').click(), 1`);
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('start-go').click(), 1`);
        await sleep(200);
        const pst = (await sentSince(n)).find(m => m.indexOf('worklist_start:') === 0);
        check('... and starts there, naming the printer', !!pst && JSON.parse(pst.slice(15)).printer === 'sm:U1-GATE2', pst);

        // ---- row actions ----
        n = (await js('window.__sent')).length;
        await click('j-fail', 'Queue again');
        await click('j-unk', 'It printed');
        await click('j-u1', 'Export');
        s = await sentSince(n);
        check('Queue again sends worklist_requeue:<rev>:<id>', s.some(m => /^worklist_requeue:\d+:j-fail$/.test(m)), JSON.stringify(s));
        check('It printed sends worklist_printed:<rev>:<id>', s.some(m => /^worklist_printed:\d+:j-unk$/.test(m)), JSON.stringify(s));
        check('Export sends worklist_export:<id>', s.includes('worklist_export:j-u1'), JSON.stringify(s));
        n = (await js('window.__sent')).length;
        await click('j-bbl', 'Hand off');
        await sleep(100);
        check('Hand off asks first', (await sentSince(n)).length === 0 && await js(`document.getElementById('confirm').open`));
        await js(`document.getElementById('confirm-yes').click(), 1`);
        check('... then sends worklist_handoff:<rev>:<id>', (await sentSince(n)).some(m => /^worklist_handoff:\d+:j-bbl$/.test(m)));
        check('no uncaught exception along the way', exceptions().length === 0, JSON.stringify(exceptions().map(e => e.params.exceptionDetails.text)));
        await cdp.send('Browser.close').catch(() => {});
    } finally {
        try { br.kill(); } catch (e) {}
        server.close();
        try { fs.rmSync(profile, { recursive: true, force: true }); } catch (e) {}
    }
    console.log(`\n${passed} passed, ${failures} failed`);
    return failures ? 1 : 0;
}

main().then(c => process.exit(c), e => { console.error(e); process.exit(1); });
