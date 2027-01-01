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
// PR 7: the per-printer auto-start switch (offered for U1 / Moonraker only) asks first and sends the
// person's acknowledgement; turning it off needs no dialog; a paused lane offers Resume lane; quiet
// hours go out as minutes of the day; an automatic job says why it is waiting.
// PR 10: "Start while closed" is Off by default; turning it on asks first (Turn on stays off until
// "I understand" is ticked) and sends the acknowledgement; Cancel sends nothing; off needs no dialog.
//
// A nozzle warning a person may overrule (a Bambu printer, found by the live check) has a tick of its own:
// Start needs it besides the plate's, sends exactly that warning's id, and every new sheet starts unticked.
// Without the AMS the sheet names the spool holder and offers no slot.
//
// A pool job whose printer is only connected through the account says so and offers "Enter address...":
// the dialog sends the address once, shows a refusal in place, closes on success; a pool nothing is
// known for has no such button. SHOT_DIR=<folder> saves pictures of the message and the dialog.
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
    { id: 'sm:U1-GATE', name: 'U1 Lab', model: 'Snapmaker U1', kind: 'snapmaker', online: true, state: 'idle', can_send: true, can_auto: true },
    { id: '01P00AGATE01', name: 'P1S cloud', model: 'Bambu Lab P1S', kind: 'bambu', online: true, state: 'idle', can_send: false, can_auto: false,
      auto_why: 'Bambu Lab printers start only by hand in this version.' },
    { id: '0948GATE0001', name: 'H2D Lab', model: 'Bambu Lab H2D', kind: 'bambu', online: true, state: 'idle', can_send: true, can_auto: false },
    { id: 'sm:U1-GATE2', name: 'U1 Two', model: 'Snapmaker U1', kind: 'snapmaker', online: true, state: 'idle', can_send: true, can_auto: true },
];
const NOZZLE_TEXT = 'U1 Lab has a 0.6 mm nozzle; the file needs 0.4 mm.';
const WARN_TEXT = 'This job was sliced for a 0.4 mm nozzle on the left extruder, and H2D Lab has 0.6 mm there.';
const WARN_TEXT2 = 'This job was sliced for a 0.4 mm nozzle on the left extruder, and H2D Lab has 0.8 mm there.';
const NEED_TEXT = 'Not started: ' + WARN_TEXT2.charAt(0).toLowerCase() + WARN_TEXT2.slice(1, -1) +
    '; change the nozzle, or slice again for it. Press Start on the PC to see this warning and decide.';
const FIL_NOTE = 'Filament not checked: U1 Lab does not report its loaded filament.';
const CLOUD_TEXT = "Workshop U1 is reached through the Snapmaker cloud. The file is stored on Snapmaker's servers under the account signed in on the Device tab.";
const BACK_TEXT = 'Not started: the Device tab is no longer connected to Workshop U1 through the Snapmaker cloud.';
const ACCT_TEXT = 'Workshop U1 cannot be reached through the Snapmaker cloud right now. Check that it is on, or enter its address on your network.';
const job = (id, state, printer, extra) => Object.assign({ id, title: 'Job ' + id, state, target: { printer },
    sliced_for: { printer_model: 'Snapmaker U1', nozzles: [0.4] }, start: 'manual' }, extra || {});
const LIST = { rev: 7, paused: true, jobs: [
    job('j-u1', 'queued', 'sm:U1-GATE'),
    job('j-bbl', 'queued', '01P00AGATE01', { sliced_for: { printer_model: 'Bambu Lab P1S', nozzles: [0.4] } }),
    job('j-h2d', 'queued', '0948GATE0001', { sliced_for: { printer_model: 'Bambu Lab H2D', nozzles: [0.4, 0.4] },
        compat: { state: 'ok', block: '', text: '', notes: [], model: 'ok', nozzle: 'ok', filament: 'ok', colour: 'ok' } }),
    job('j-fix', 'queued', 'sm:U1-GATE', { mapping: 'fixed' }),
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
    Object.assign(job('j-acct', 'queued', null), { target: { model: 'Snapmaker U1' }, compat: { pool: true, state: 'none', printer: '',
        block: 'no_printer_of_model', text: ACCT_TEXT, needs_address: true, candidates: [] } }),
    Object.assign(job('j-back', 'queued', 'sm:U1-GATE'), { attempt: { error: BACK_TEXT } }),
    Object.assign(job('j-none', 'queued', null), { target: { model: 'Snapmaker J1' }, compat: { pool: true, state: 'none', printer: '',
        block: 'no_printer_of_model', text: 'No Snapmaker J1 is set up on this PC.', needs_address: false, candidates: [] } }),
    job('j-auto', 'blocked', 'sm:U1-GATE2', { start: 'auto', not_before: 1800000000,
        auto_wait: { reason: 'plate_not_cleared', printer_name: 'U1 Two', text: 'Waiting for someone to confirm the plate of U1 Two is clear.' } }),
], plate_tokens: {}, settings: { stagger_s: 30, quiet_hours: null },
    rules: { 'sm:U1-GATE2': { auto_start: true, lane_paused: true, lane_pause_reason: 'An automatic send failed: HTTP 500.' } } };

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
                if (a.printer === '0948GATE0001') { // a Bambu sheet (BambuReprint::evaluate for the Work List)
                    var big = window.__sheetMode === 'nozzle2', off = window.__sheetMode === 'holders';
                    window.__worklistSheet({ id: a.id, ok: true, printer: a.printer, sheet: {
                        can_send: true, editable: off ? false : undefined, ams_off: off || undefined, warnings: [],
                        trays: [{ id: '0-0', name: 'A1', type: 'PLA', ready: true }, { id: '254-0', name: 'Ext-L', type: 'PLA', ready: true }],
                        filaments: [{ index: 0, type: 'PLA', colour: '#ff0000', tray: off ? '254-0' : '0-0', problems: [] }],
                        confirm_warnings: off ? [] : [{ id: 'nozzle_size:0=0.4/' + (big ? '0.8' : '0.6'),
                                                       text: big ? ${JSON.stringify(WARN_TEXT2)} : ${JSON.stringify(WARN_TEXT)} }] } });
                    return;
                }
                // PR 11: a U1 is asked again with the picked toolheads. 'misfit': toolhead 1 has the wrong nozzle.
                var head = a.mapping === '0:1' ? 't1' : 't0', bad = window.__sheetMode === 'misfit' && head === 't0';
                window.__worklistSheet({ id: a.id, ok: true, printer: a.printer, sheet: {
                    mapping_kind: 'toolheads', can_send: window.__sheetMode !== 'cannot' && !bad,
                    targets: [{ id: 't0', label: 'Toolhead 1', type: 'PLA', wire: '0', ready: true },
                              { id: 't1', label: 'Toolhead 2', type: 'PLA', wire: '1', ready: true }],
                    filaments: [{ index: 0, type: 'PLA<img src=x onerror="window.__xss=1">', colour: '#ff0000', target: head,
                                 problems: bad ? ['toolhead 1 has a 0.4 mm nozzle'] : [] }],
                    route: window.__sheetMode === 'cloud' ? 'cloud' : undefined,
                    warnings: window.__sheetMode === 'cannot' ? ['Toolhead 2 is empty.'] : window.__sheetMode === 'cloud' ? [${JSON.stringify(CLOUD_TEXT)}] : [] } });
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
        n = (await js('window.__sent')).length;
        await js(`(function(){ var sel = document.querySelector('#start-sheet select'); sel.value = 't1'; sel.dispatchEvent(new Event('change')); return 1; })()`);
        check('Start is off while a picked toolhead is checked', await js(`document.getElementById('start-go').disabled`));
        await sleep(200);
        const again = (await sentSince(n)).find(m => m.indexOf('worklist_start_preview:') === 0);
        check('a picked toolhead is checked with the printer (mapping 0:1)', !!again && JSON.parse(again.slice(23)).mapping === '0:1', again);
        check('... and Start is on again, the pick kept', await js(`!document.getElementById('start-go').disabled && document.querySelector('#start-sheet select').value === 't1'`));
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('start-go').click(), 1`);
        await sleep(200);
        s = await sentSince(n);
        const st = s.find(m => m.indexOf('worklist_start:') === 0);
        const msg = st ? JSON.parse(st.slice(15)) : {};
        check('the sheet\'s Start sends worklist_start for that job', msg.id === 'j-u1', st);
        check('... with plate_clear true and the list\'s rev', msg.plate_clear === true && typeof msg.rev === 'number', st);
        check('... with the changed mapping as the wire (0:1)', msg.mapping === '0:1', st);
        check('... and no route: this sheet was the LAN\'s', !('route' in msg), st);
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

        // ---- PR 12: a U1 reached through the Snapmaker cloud ----
        await js(`window.__sheetMode = 'cloud', 1`);
        n = (await js('window.__sent')).length;
        await click('j-u1', 'Start');
        await sleep(300);
        check('a cloud sheet says where the file goes', (await js(`document.getElementById('start').textContent`)).indexOf(CLOUD_TEXT) >= 0);
        if (process.env.SHOT_DIR) {
            const r = await S('Page.captureScreenshot', { format: 'png' });
            fs.writeFileSync(path.join(process.env.SHOT_DIR, 'worklist_cloud_sheet.png'), Buffer.from(r.result.data, 'base64'));
        }
        await js(`document.getElementById('start-plate').click(), document.getElementById('start-go').click(), 1`);
        await sleep(200);
        const cst = (await sentSince(n)).find(m => m.indexOf('worklist_start:') === 0);
        check('... and its Start says so to the hub', !!cst && JSON.parse(cst.slice(15)).route === 'cloud', cst);
        check('a job that came back says why', (await js(`document.querySelector('[data-job="j-back"]').textContent`)).indexOf(BACK_TEXT) >= 0);
        await js(`window.__sheetMode = 'ok', 1`);

        // ---- a warning a person may overrule: another nozzle size ----
        const snap = async name => {
            if (!process.env.SHOT_DIR) return;
            const r = await S('Page.captureScreenshot', { format: 'png' });
            fs.writeFileSync(path.join(process.env.SHOT_DIR, name), Buffer.from(r.result.data, 'base64'));
        };
        const goOff = () => js(`document.getElementById('start-go').disabled`);
        const warnBox = () => js(`document.getElementById('start-warn').textContent`);
        const tickWarn = () => js(`document.querySelector('#start-warn input').click(), 1`);
        const tickPlate = () => js(`document.getElementById('start-plate').click(), 1`);
        await js(`window.__sheetMode = 'nozzle', 1`);
        n = (await js('window.__sent')).length;
        await click('j-h2d', 'Start');
        await sleep(300);
        check('the sheet shows the nozzle warning before Start', (await warnBox()).indexOf(WARN_TEXT) >= 0);
        check('... with its own tick, not ticked', await js(`document.querySelectorAll('#start-warn input').length === 1 && !document.querySelector('#start-warn input').checked`));
        check('... and does not say "nozzle checked" above it', (await js(`document.getElementById('start-compat').textContent`)).indexOf('checked') < 0);
        await snap('worklist_nozzle_warning.png');
        await tickPlate();
        check('the plate tick alone keeps Start off', await goOff());
        await tickWarn(); await tickPlate();
        check('the warning tick alone keeps Start off', await goOff());
        await tickPlate();
        check('both ticks put Start on', !(await goOff()));
        await snap('worklist_nozzle_warning_accepted.png');
        await js(`document.getElementById('start-cancel').click(), 1`);
        check('nothing was sent by ticking', !(await sentSince(n)).some(m => m.indexOf('worklist_start:') === 0));
        await click('j-h2d', 'Start');
        await sleep(300);
        check('a new sheet starts unticked', await js(`!document.querySelector('#start-warn input').checked`));
        await tickPlate(); await tickWarn();
        await js(`document.getElementById('start-go').click(), 1`);
        await sleep(200);
        const wst = (await sentSince(n)).find(m => m.indexOf('worklist_start:') === 0);
        const wm = wst ? JSON.parse(wst.slice(15)) : {};
        check('the Start names exactly the accepted warning', JSON.stringify(wm.accept_warnings) === '["nozzle_size:0=0.4/0.6"]' && !('force' in wm), wst);
        // The nozzle was changed again before the send: the job is back with the reason, the next sheet shows the new warning.
        await js(`(function(){ var l = JSON.parse(JSON.stringify(window.__list)); l.rev++; l.jobs.forEach(function(j) { if (j.id === 'j-h2d') j.attempt = { error: ${JSON.stringify(NEED_TEXT)} }; });
            window.__list = l; window.__sheetMode = 'nozzle2'; window.__worklist({ ok: true, list: l, printers: window.__printers }); return 1; })()`);
        check('a job refused for a new warning says why on its row', (await js(`document.querySelector('[data-job="j-h2d"]').textContent`)).indexOf(NEED_TEXT) >= 0);
        await js(`document.querySelector('[data-job="j-h2d"]').scrollIntoView({ block: 'center' }), 1`);
        await snap('worklist_nozzle_returned.png');
        await click('j-h2d', 'Start');
        await sleep(300);
        check('... and its next sheet shows the new one, unticked', (await warnBox()).indexOf(WARN_TEXT2) >= 0 && await js(`!document.querySelector('#start-warn input').checked`));
        await js(`document.getElementById('start-cancel').click(), 1`);
        await js(`window.__sheetMode = 'holders', 1`);
        await click('j-h2d', 'Start');
        await sleep(300);
        check('without the AMS the sheet names the spool holder', (await js(`document.getElementById('start-sheet').textContent`)).indexOf('Ext-L') >= 0);
        check('... and offers no slot that would be ignored', await js(`!document.querySelector('#start-sheet select')`));
        check('... and no warning tick is left over', (await warnBox()) === '');
        await snap('worklist_spool_holder.png');
        await js(`document.getElementById('start-cancel').click(), 1`);
        check('a sheet without such a warning sends no acceptance', !('accept_warnings' in msg));
        check('the page never says force=1', (await js(`document.body.textContent`)).indexOf('force=1') < 0);
        await js(`window.__sheetMode = 'ok', 1`);

        // ---- PR 11: toolheads chosen when the job was queued, and picking another one ----
        await js(`window.__sheetMode = 'misfit', 1`);
        await click('j-fix', 'Start');
        await sleep(300);
        check('the sheet says the toolheads were chosen when the job was queued', (await js(`document.getElementById('start-msg').textContent`)).indexOf('as chosen when the job was queued') >= 0);
        await js(`document.getElementById('start-plate').click(), 1`);
        check('a toolhead with the wrong nozzle keeps Start off and says so', await js(`document.getElementById('start-go').disabled && document.getElementById('start-sheet').textContent.indexOf('0.4 mm nozzle') >= 0`));
        await js(`(function(){ var sel = document.querySelector('#start-sheet select'); sel.value = ''; sel.dispatchEvent(new Event('change')); return 1; })()`);
        await sleep(100);
        check('a filament without a toolhead keeps Start off', (await js(`document.getElementById('start-go').disabled`)) && (await js(`document.getElementById('start-msg').textContent`)).indexOf('needs a toolhead') >= 0);
        await js(`(function(){ var sel = document.querySelector('#start-sheet select'); sel.value = 't1'; sel.dispatchEvent(new Event('change')); return 1; })()`);
        await sleep(300);
        check('picking one that fits puts Start on', await js(`!document.getElementById('start-go').disabled`));
        await js(`document.getElementById('start-cancel').click(), 1`);
        await js(`window.__sheetMode = 'ok', 1`);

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

        // ---- a printer known only through the account ----
        const shot = async name => {
            if (!process.env.SHOT_DIR) return;
            const r = await S('Page.captureScreenshot', { format: 'png' });
            fs.writeFileSync(path.join(process.env.SHOT_DIR, name), Buffer.from(r.result.data, 'base64'));
        };
        const ac = await buttons('j-acct');
        check('an account-only printer is named, not "not set up"', (await js(`document.querySelector('[data-job="j-acct"]').textContent`)).indexOf(ACCT_TEXT) >= 0);
        check('... Start is dimmed and Enter address is offered', !!ac && ac.some(b => b.t.indexOf('Start') === 0 && b.d) && ac.some(b => b.t.indexOf('Enter address') === 0 && !b.d), JSON.stringify(ac));
        const no = await buttons('j-none');
        check('nothing known: no address button', !!no && !no.some(b => b.t.indexOf('Enter address') === 0), JSON.stringify(no));
        await js(`document.querySelector('[data-job="j-acct"]').scrollIntoView({ block: 'center' }), 1`);
        await shot('worklist_account_only.png');
        n = (await js('window.__sent')).length;
        await click('j-acct', 'Enter address');
        check('Enter address opens its dialog, Add printer off', await js(`document.getElementById('addrdlg').open && document.getElementById('addr-go').disabled`));
        const typeAddr = v => js(`(function(){ document.getElementById('addr-in').value = ${JSON.stringify(v)}; return 1; })()`);
        await typeAddr('http://192.0.2.10/');
        await js(`document.getElementById('addr-in').oninput(), document.getElementById('addr-go').click(), 1`);
        check('... something that is no address is not sent', !(await sentSince(n)).some(m => m.indexOf('worklist_add_address:') === 0));
        await typeAddr(' 192.0.2.10 ');
        await js(`document.getElementById('addr-go').click(), document.getElementById('addr-go').click(), 1`);
        let am = (await sentSince(n)).filter(m => m.indexOf('worklist_add_address:') === 0);
        check('... an address is sent once', am.length === 1 && JSON.parse(am[0].slice(21)).address === '192.0.2.10', JSON.stringify(am));
        await js(`window.__worklistDone({ action: 'address', ok: false, error: 'no Snapmaker answered at 192.0.2.10' }), 1`);
        check('... a refusal stays in the dialog', await js(`document.getElementById('addrdlg').open && document.getElementById('addr-msg').textContent.indexOf('no Snapmaker answered') === 0 && !document.getElementById('addr-go').disabled`));
        await shot('worklist_enter_address.png');
        await js(`window.__worklistDone({ action: 'address', ok: true, message: 'Added Workshop U1.' }), 1`);
        check('... success closes it and says so', await js(`!document.getElementById('addrdlg').open && document.getElementById('result-text').textContent === 'Added Workshop U1.'`));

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

        // ---- PR 7: automatic start ----
        check('an automatic job shows why it waits', (await js(`document.querySelector('[data-job="j-auto"]').textContent`)).indexOf('Waiting for someone to confirm the plate of U1 Two is clear.') >= 0);
        check('... and an Auto chip', await js(`Array.prototype.some.call(document.querySelectorAll('[data-job="j-auto"] .chip'), function(c) { return c.textContent === 'Auto'; })`));
        await js(`document.getElementById('v-lanes').click(), 1`);
        await sleep(300);
        const sw = name => js(`(function(){ var l = document.querySelector('section.lane[aria-label="Printer ${name}"]'); if (!l) return null;
            var b = l.querySelector('button.autosw'); return b ? { t: b.textContent, d: b.disabled, on: b.getAttribute('aria-checked'), ti: b.title } : null; })()`);
        const clickIn = (name, sel) => js(`(function(){ var l = document.querySelector('section.lane[aria-label="Printer ${name}"]'); var b = l && l.querySelector('${sel}');
            if (!b) return false; b.click(); return true; })()`);
        const u1sw = await sw('U1 Lab');
        check('a U1 lane has an auto-start switch, off by default', !!u1sw && !u1sw.d && u1sw.on === 'false', JSON.stringify(u1sw));
        const bsw = await sw('P1S cloud');
        check('a Bambu lane has the switch dimmed (manual in this version)', !!bsw && bsw.d, JSON.stringify(bsw));
        check('... with the reason the hub gives (PR 8: auto_why)', !!bsw && bsw.ti === 'Bambu Lab printers start only by hand in this version.', JSON.stringify(bsw));
        n = (await js('window.__sent')).length;
        await clickIn('U1 Lab', 'button.autosw');
        await sleep(100);
        check('turning it on asks first', await js(`document.getElementById('autoon').open`) && (await sentSince(n)).length === 0);
        check('... Turn on stays off until "I understand" is ticked', await js(`document.getElementById('autoon-go').disabled`));
        await js(`(function(){ var c = document.getElementById('autoon-ok'); c.checked = true; c.onchange(); return 1; })()`);
        check('... and on once it is', !(await js(`document.getElementById('autoon-go').disabled`)));
        await js(`document.getElementById('autoon-go').click(), 1`);
        let ms = (await sentSince(n)).filter(m => m.indexOf('worklist_rule:') === 0);
        const on = ms.length ? JSON.parse(ms[0].slice(14)) : {};
        check('... then sends worklist_rule for that printer with the acknowledgement', on.printer === 'sm:U1-GATE' && on.auto_start === true && on.acknowledged === true && typeof on.rev === 'number', JSON.stringify(ms));
        const twosw = await sw('U1 Two');
        check('a printer with the switch on shows it on', !!twosw && twosw.on === 'true', JSON.stringify(twosw));
        n = (await js('window.__sent')).length;
        await clickIn('U1 Two', 'button.autosw');
        await sleep(100);
        ms = (await sentSince(n)).filter(m => m.indexOf('worklist_rule:') === 0);
        const off = ms.length ? JSON.parse(ms[0].slice(14)) : {};
        check('turning it off sends at once, without an acknowledgement', off.printer === 'sm:U1-GATE2' && off.auto_start === false && !('acknowledged' in off) && !(await js(`document.getElementById('autoon').open`)), JSON.stringify(ms));
        check('a paused lane says so', (await js(`document.querySelector('section.lane[aria-label="Printer U1 Two"]').textContent`)).indexOf('Lane paused: An automatic send failed: HTTP 500.') >= 0);
        n = (await js('window.__sent')).length;
        await clickIn('U1 Two', '.lpause button');
        check('Resume lane sends worklist_resume:<rev>:<printer>', (await sentSince(n)).some(m => /^worklist_resume:\d+:sm:U1-GATE2$/.test(m)), JSON.stringify(await sentSince(n)));
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('quiet').click(), 1`);
        check('Quiet hours opens its dialog', await js(`document.getElementById('quietdlg').open`));
        await js(`(function(){ document.getElementById('quiet-on').checked = true; document.getElementById('quiet-from').value = '22:00';
            document.getElementById('quiet-to').value = '07:00'; document.getElementById('quiet-save').click(); return 1; })()`);
        ms = (await sentSince(n)).filter(m => m.indexOf('worklist_settings:') === 0);
        const qs = ms.length ? JSON.parse(ms[0].slice(18)) : {};
        check('... and sends the times as minutes of the day', qs.quiet_hours && qs.quiet_hours.start_min === 1320 && qs.quiet_hours.end_min === 420, JSON.stringify(ms));
        check('Start while closed shows Off by default', (await js(`document.getElementById('hdisp').textContent`)) === 'Start while closed: Off' &&
            (await js(`document.getElementById('hdisp').getAttribute('aria-pressed')`)) === 'false');
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('hdisp').click(), 1`);
        check('... turning it on opens the warning first', await js(`document.getElementById('hdispdlg').open`));
        check('... Turn on stays off until "I understand" is ticked', await js(`document.getElementById('hdisp-go').disabled`));
        await js(`document.getElementById('hdisp-cancel').click(), 1`);
        check('... Cancel sends nothing', !(await sentSince(n)).some(m => m.indexOf('worklist_settings:') === 0) && !(await js(`document.getElementById('hdispdlg').open`)));
        await js(`document.getElementById('hdisp').click(), 1`);
        await js(`(function(){ var c = document.getElementById('hdisp-ok'); c.checked = true; c.onchange(); return 1; })()`);
        check('... ticking enables Turn on', !(await js(`document.getElementById('hdisp-go').disabled`)));
        await js(`document.getElementById('hdisp-go').click(), 1`);
        ms = (await sentSince(n)).filter(m => m.indexOf('worklist_settings:') === 0);
        const hd = ms.length ? JSON.parse(ms[0].slice(18)) : {};
        check('... and sends hidden_dispatcher with the acknowledgement', ms.length === 1 && hd.hidden_dispatcher === true && hd.acknowledged === true && !('quiet_hours' in hd), JSON.stringify(ms));
        await js(`window.__list = JSON.parse(JSON.stringify(window.__list)); window.__list.settings.hidden_dispatcher = true; window.__worklist({ ok: true, list: window.__list, printers: window.__printers }); 1`);
        check('the switch shows On when the hub says so', (await js(`document.getElementById('hdisp').textContent`)) === 'Start while closed: On' &&
            (await js(`document.getElementById('hdisp').getAttribute('aria-pressed')`)) === 'true');
        n = (await js('window.__sent')).length;
        await js(`document.getElementById('hdisp').click(), 1`);
        ms = (await sentSince(n)).filter(m => m.indexOf('worklist_settings:') === 0);
        const hoff = ms.length ? JSON.parse(ms[0].slice(18)) : {};
        check('turning it off sends at once, no dialog, no acknowledgement', hoff.hidden_dispatcher === false && !('acknowledged' in hoff) && !(await js(`document.getElementById('hdispdlg').open`)), JSON.stringify(ms));
        check('nothing on the page ever sends a start by itself', !(await js('window.__sent')).some(m => m.indexOf('worklist_start:') === 0 && JSON.parse(m.slice(15)).id === 'j-auto'));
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
