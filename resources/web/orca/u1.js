'use strict';

// The Snapmaker U1's Device page (u1.html): four panels, "Camera" and "Control" over "Printing Task" and "Filament".
// Ported from our Rust app (aceRage/EdgeSlicerRS, apps/desktop/ui/device-u1.js and what it uses of device.js).
//
// Everything it shows and does goes through `call`: a name and arguments to the app, for the printer whose id the
// page's address names (GUI/U1Page.hpp lists them). It knows nothing of how that printer is reached; what needs the
// printer's own address (a stream, a time-lapse) comes with it in the answer, or is not offered.
// Every command is asked about first and sent once confirmed ("Edit Filament" and the lamp are their own question).

const $ = (id) => document.getElementById(id);
const PRINTER = new URLSearchParams(location.search).get('id') || '';
const EVERY = 2500; // ms between two readings
// Over the account every question goes through Snapmaker's broker: fewer, and ever fewer while the printer is silent.
const EVERY_ACCOUNT = 5000;
const SILENT_ACCOUNT = [5000, 10000, 20000, 30000];

// ---- the app ----

const waiting = new Map();
let asked = 0;

// The answer to `name`, or an Error with what the app says went wrong.
function call(name, args = {}) {
  return new Promise((resolve, reject) => {
    const n = `${Date.now().toString(36)}-${++asked}`;
    // The app answers every call; this is for one that was lost with a view.
    const timer = setTimeout(() => {
      waiting.delete(n);
      reject(new Error(t('N/A')));
    }, 200000);
    waiting.set(n, { resolve, reject, timer });
    try {
      window.wx.postMessage(`u1_call:${JSON.stringify({ n, id: PRINTER, call: name, args })}`);
    } catch (error) {
      clearTimeout(timer);
      waiting.delete(n);
      reject(error);
    }
  });
}
window.__u1Answer = ({ n, ok, result, error }) => {
  const one = waiting.get(n);
  if (!one) return;
  waiting.delete(n);
  clearTimeout(one.timer);
  if (ok) one.resolve(result || {});
  else one.reject(new Error(error || t('N/A')));
};

// ---- words ----

let words = {};
const t = (text) => words[text] || text;

// The page's own words, which stand in it in English.
function translate() {
  for (const node of document.querySelectorAll('main *, dialog *, #status-line *')) {
    for (const name of ['title', 'aria-label', 'alt']) {
      if (node.hasAttribute(name)) node.setAttribute(name, t(node.getAttribute(name)));
    }
    if (!node.childElementCount && node.textContent.trim()) node.textContent = t(node.textContent);
  }
}

// ---- small helpers ----

function el(tag, props = {}, ...children) {
  const node = Object.assign(document.createElement(tag), props);
  node.append(...children);
  return node;
}
function svg(drawing, box = '0 0 20 20', className = '') {
  const node = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
  node.setAttribute('viewBox', box);
  node.setAttribute('aria-hidden', 'true');
  if (className) node.setAttribute('class', className);
  node.innerHTML = drawing;
  return node;
}
function label(node, text) {
  node.title = text;
  node.setAttribute('aria-label', text);
}
function say(text, isError = false) {
  $('status').textContent = text;
  $('status-line').hidden = !text;
  $('status-line').classList.toggle('error', isError);
}
$('status-close').addEventListener('click', () => say(''));
async function attempt(work) {
  say(''); // what was said about the one before
  try {
    await work();
  } catch (error) {
    say(error.message, true);
  }
}
function modal(dialog) {
  return new Promise((resolve) => {
    dialog.returnValue = 'cancel';
    dialog.showModal();
    dialog.addEventListener('close', () => resolve(dialog.returnValue === 'ok'), { once: true });
  });
}
function when(seconds) {
  if (!(seconds > 0)) return '';
  const d = new Date(seconds * 1000);
  const two = (n) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${two(d.getMonth() + 1)}-${two(d.getDate())} ${two(d.getHours())}:${two(d.getMinutes())}`;
}
const sizeText = (bytes) => (bytes >= 1e6 ? `${(bytes / 1e6).toFixed(2)} MB` : `${(bytes / 1e3).toFixed(1)} kB`);
const framable = (url) => /^https?:\/\//.test(url || '');
function brightness(colour) {
  const parts = [1, 3, 5].map((at) => parseInt(colour.slice(at, at + 2), 16));
  return (0.299 * parts[0] + 0.587 * parts[1] + 0.114 * parts[2]) / 255;
}

const icons = {
  // A toolhead's number in a nozzle.
  nozzle: (number) => `<path d="M4,2.5h12v9.2L11.6,16v1.8H8.4V16L4,11.7z"/><text x="10" y="11.2">${Number(number)}</text>`,
  bed: '<path d="M2.5,13.5h15v3h-15zM6,10.8c-1.6-1.8,1.6-3.4,0-5.6M10,10.8c-1.6-1.8,1.6-3.4,0-5.6M14,10.8c-1.6-1.8,1.6-3.4,0-5.6"/>',
  lamp: '<path d="M7.6,13.6c0-1.9-2.3-2.7-2.3-5.6a4.7,4.7,0,0,1,9.4,0c0,2.9-2.3,3.7-2.3,5.6zM7.8,15.6h4.4M8.6,17.5h2.8"/>',
  fan: '<circle cx="10" cy="10" r="1.6"/><path d="M10,8.4C7.4,6.6,8,2.7,10.8,2.7c2.6,0,2.6,3.4.6,5.9M11.4,10.8c2.9-1.3,6,1.2,4.6,3.6-1.3,2.3-4.2.6-5.4-2.4M8.6,10.8c-.3,3.2-4,4.6-5.4,2.2C1.9,10.8,4.8,9.1,8.4,9.6"/>',
  dial: '<circle cx="10" cy="10" r="7"/><path d="M10,10l3.2-3.2M5.8,12.5a4.9,4.9,0,0,1,6.3-6.9"/><circle cx="10" cy="10" r="0.8"/>',
  edit: '<path d="M4,16l.8-3.4L13.2,4.2l2.6,2.6L7.4,15.2zM11.6,5.8l2.6,2.6"/>',
  more: '<path d="M8,5.5l4.5,4.5L8,14.5"/>',
  plate: '<path d="M10,2.5l6.5,3.7v7.6L10,17.5l-6.5-3.7V6.2zM3.5,6.2L10,10l6.5-3.8M10,10v7.5"/>',
  head: '<path class="cable" d="M24,1h12v13H24z"/><rect class="body" x="4" y="13" width="52" height="86" rx="7"/><path class="edge" d="M4,86h52"/><path class="tip" d="M23,99h14v5l-4.5,5h-5l-4.5-5z"/>',
};

// ---- reading ----

const page = {
  caps: null, // what the printer has; kept while it is offline
  reading: null,
  asked: false, // it has answered, or not answered, once
  way: '', // 'lan' or 'account': how the last answer came
  silent: 0, // answers in a row that were none
  active: false, // on screen: asked for at the start, and said by the app at each change
  timer: 0,
  turn: 0,
  job: false, // Pause, Resume or Stop on its way
  tool: 0,
  step: 10,
  camera: 'live',
  setting: null,
};
const looking = () => page.active && !document.hidden;

function pause() {
  if (page.way !== 'account') return EVERY;
  return page.silent ? SILENT_ACCOUNT[Math.min(page.silent, SILENT_ACCOUNT.length) - 1] : EVERY_ACCOUNT;
}

function watch(refresh, after = refresh ? 0 : pause()) {
  clearTimeout(page.timer);
  if (refresh) {
    page.turn += 1;
    camera.failed = '';
    plate.of = null;
  }
  if (!looking()) return;
  const { turn } = page;
  page.timer = setTimeout(async () => {
    let answer;
    try {
      answer = await call('read', { refresh });
    } catch (error) {
      answer = { online: false, said: t('Offline'), error: error.message };
    }
    if (turn !== page.turn) return;
    page.asked = true;
    page.silent = answer.online ? 0 : page.silent + 1;
    // Another way to the printer is another list of what can be done over it.
    if (answer.way !== undefined && answer.way !== page.way) {
      page.way = answer.way;
      page.caps = null;
      files.of = null;
    }
    if (answer.caps) page.caps = answer.caps;
    page.reading = answer.reading || null;
    draw(answer);
    watch(false);
  }, after);
}

// The app says whether the page is on screen.
window.__printersActive = (on) => {
  const was = page.active;
  page.active = Boolean(on);
  looked(was !== page.active);
};
document.addEventListener('visibilitychange', () => looked(true));
window.addEventListener('pagehide', () => stopCamera());
function looked(changed) {
  if (!changed) return;
  if (looking()) {
    watch(true);
  } else {
    page.turn += 1;
    clearTimeout(page.timer);
    stopCamera();
    closeFilm();
  }
}

// The places of a printer that has not answered yet: each reading says so.
const places = () => ({
  heaters: [
    ...['', '1', '2', '3'].map((n, index) => ({ id: `extruder${n}`, label: `T${index + 1}` })),
    { id: 'heater_bed', label: t('Bed') },
  ],
  fans: [{ id: 'fan', label: t('Fan') }],
  light: true,
  speed: {},
});

// Nothing to show: signed out, signing in, a session that is over. Else null.
const STARTS = { login: 'Log in', again: 'Try again', add: 'Add by IP address', theirs: 'Open Snapmaker\'s page' };
function drawStart(start) {
  const box = $('u1-start');
  $('u1').hidden = Boolean(start);
  box.hidden = !start;
  const of = JSON.stringify(start || null);
  if (box.dataset.for === of) return;
  box.dataset.for = of;
  if (!start) return;
  say(''); // about a printer that is not shown any more
  $('u1-start-said').textContent = start.text;
  $('u1-start-buttons').replaceChildren(...start.buttons.filter((what) => STARTS[what]).map((what, index) => {
    const button = el('button', { type: 'button', className: index ? '' : 'primary', textContent: t(STARTS[what]) });
    button.addEventListener('click', () => attempt(() => call('account', { what })));
    return button;
  }));
}

function draw(answer) {
  drawStart(answer.start || null);
  const r = page.reading;
  const caps = page.caps || places();
  $('device').classList.toggle('offline', !r && page.asked);
  drawTask(caps, r, answer);
  drawReadings(caps, r);
  drawSetting(caps, r);
  drawMoves(caps, r);
  drawHeads(caps, r);
  const films = Boolean(page.caps && page.caps.timelapse);
  if (!films && !$('u1-lapse').hidden) $('u1-tab-live').click();
  $('u1-tab-lapse').hidden = !films;
  drawCamera(r);
  // Off while the printer is not there; the page still says what it is for.
  for (const control of document.querySelectorAll('.dv-control')) control.disabled = !r;
}

const headsOf = (caps) => caps.heaters.filter((heater) => heater.id.startsWith('extruder'));
const slotOf = (r, name) => (r ? r.slots.find((slot) => slot.name === name) : null) || null;
const onJob = (r) => Boolean(r && ['printing', 'paused', 'preparing'].includes(r.state));

// ---- commands ----

// One question at a time: what is pressed while one is being asked is dropped, so that no answer counts for two.
let questioning = false;
async function agreed(args) {
  if (questioning) return false;
  questioning = true;
  try {
    const { confirm } = await call('command', args);
    $('confirm-title').textContent = confirm.title;
    $('confirm-text').textContent = confirm.lines.join('\n\n');
    $('confirm-ok').textContent = confirm.ok;
    return await modal($('confirm'));
  } finally {
    questioning = false;
  }
}

// Asked first, as the app words it; sent once confirmed, and never again by itself. `confirmed`: a dialog of its own
// has just been answered; the app still refuses what cannot be done.
async function command(args, confirmed = false) {
  if (!confirmed && !await agreed(args)) return;
  const job = ['pause', 'resume', 'stop'].includes(args.action);
  if (job) {
    page.job = true;
    $('u1-pause').disabled = $('u1-stop').disabled = true;
  }
  say('');
  try {
    await call('command', { ...args, confirmed: true });
    say(t('Sent to the printer.'));
    setTimeout(() => { if (!$('status-line').classList.contains('error')) say(''); }, 6000);
  } finally {
    if (job) page.job = false;
    watch(false, 300); // what it did is seen soon
  }
}

// ---- "Control", left: an icon and what it reads; one that is set opens its setting beside it ----

function drawReadings(caps, r) {
  const box = $('u1-readings');
  const of = JSON.stringify([caps.heaters, caps.fans, caps.light, caps.speed]);
  if (box.dataset.for !== of) {
    box.dataset.for = of;
    closeSetting();
    const row = (key, icon, name, more) => {
      const button = el('button', { type: 'button', className: 'u1-reading dv-control' }, svg(icon), el('span', { className: 'num' }));
      if (more) button.append(svg(icons.more, undefined, 'more'));
      button.dataset.key = key;
      button.dataset.label = name;
      button.setAttribute('aria-expanded', 'false');
      button.setAttribute('aria-controls', 'u1-setting');
      button.addEventListener('click', () => openSetting(key));
      return button;
    };
    let lamp = [];
    if (caps.light) {
      const tick = el('input', { type: 'checkbox', className: 'dv-control', id: 'u1-light' });
      tick.setAttribute('role', 'switch');
      tick.setAttribute('aria-label', t('Lamp'));
      tick.addEventListener('change', () => attempt(async () => {
        const on = tick.checked;
        // Shown as it is until the printer says otherwise.
        tick.checked = !on;
        await command({ action: 'light', on }, true);
      }));
      lamp = [el('label', { className: 'switch u1-reading', title: t('Lamp') }, svg(icons.lamp), tick)];
    }
    const heads = headsOf(caps);
    box.replaceChildren(
      ...caps.heaters.map((heater) => row(heater.id, heads.includes(heater) ? icons.nozzle(heads.indexOf(heater) + 1) : icons.bed, heater.label, false)),
      ...lamp,
      ...(caps.fans.length ? [row('fans', icons.fan, t('Fan'), true)] : []),
      row('speed', icons.dial, t('Speed'), true));
  }
  for (const button of box.querySelectorAll('button')) {
    const { key } = button.dataset;
    const heater = r ? r.heaters.find((one) => one.id === key) : null;
    let said = heater ? `${Math.round(heater.now)} / ${Math.round(heater.target)} °C` : t('N/A');
    if (key === 'fans') said = '';
    if (key === 'speed') said = r && r.speed !== null ? `${r.speed}%` : t('N/A');
    button.querySelector('span').textContent = said;
    button.classList.toggle('on', Boolean(heater && heater.target > 0) || (key === 'fans' && Boolean(r) && r.fans.some((fan) => fan.percent > 0)));
    const fans = key === 'fans' && r ? r.fans.map((fan) => `${(caps.fans.find((one) => one.id === fan.id) || fan).label} ${fan.percent} %`).join(', ') : '';
    label(button, [button.dataset.label, fans || said].filter(Boolean).join(': '));
  }
  if (caps.light && document.activeElement !== $('u1-light')) $('u1-light').checked = Boolean(r && r.light);
}

function settingRow(name, control, unit) {
  const row = el('div', { className: 'dv-row' }, el('span', { className: 'dv-label', textContent: name }), el('span', { className: 'num dv-now' }), control);
  control.classList.add('dv-control');
  control.setAttribute('aria-label', name);
  if (unit) row.append(el('span', { className: 'quiet', textContent: unit }));
  return row;
}

function openSetting(key) {
  const again = page.setting === key;
  closeSetting();
  const { caps, reading } = page;
  if (again || !caps) return;
  page.setting = key;
  const button = $('u1-readings').querySelector(`[data-key="${key}"]`);
  button.setAttribute('aria-expanded', 'true');
  const box = $('u1-setting');
  const heater = caps.heaters.find((one) => one.id === key);
  box.setAttribute('aria-label', button.dataset.label);
  const typed = (min, max, step, unit, send) => {
    const input = el('input', { type: 'number', min, max, step, title: `${min} - ${max} ${unit}` });
    input.addEventListener('change', () => attempt(async () => {
      if (input.value === '') return;
      const value = Number(input.value);
      input.blur();
      await command(send(value));
    }));
    return input;
  };
  if (heater) {
    const input = typed(0, heater.max, 1, '°C', (target) => ({ action: 'temperature', heater: key, target }));
    box.replaceChildren(settingRow(heater.label, input, '°C'));
  } else if (key === 'speed') {
    const { min, max } = caps.speed;
    const input = typed(min, max, 10, '%', (value) => ({ action: 'speed', value }));
    box.replaceChildren(settingRow(t('Speed'), input, '%'));
  } else {
    // Off to full in tens.
    box.replaceChildren(...caps.fans.map((fan) => {
      const select = el('select', {}, new Option('…', ''), ...Array.from({ length: 11 }, (_, i) => new Option(`${i * 10} %`, i * 10)));
      select.addEventListener('change', () => attempt(async () => {
        if (select.value === '') return;
        const percent = Number(select.value);
        select.value = '';
        await command({ action: 'fan', fan: fan.id, percent });
      }));
      return settingRow(fan.label, select);
    }));
  }
  box.hidden = false;
  drawSetting(caps, reading);
  // Beside its reading, and never past the panel's foot.
  const room = box.parentElement.clientHeight - box.offsetHeight;
  box.style.top = `${Math.max(0, Math.min(button.offsetTop, room))}px`;
  const first = box.querySelector('input, select');
  if (first) first.focus();
}

function drawSetting(caps, r) {
  const key = page.setting;
  if (!key) return;
  const box = $('u1-setting');
  const heater = caps.heaters.some((one) => one.id === key);
  const now = [...box.querySelectorAll('.dv-now')];
  if (key === 'fans') {
    caps.fans.forEach((fan, index) => {
      const reading = r ? r.fans.find((one) => one.id === fan.id) : null;
      now[index].textContent = reading ? `${reading.percent} %` : t('N/A');
    });
    return;
  }
  const reading = heater && r ? r.heaters.find((one) => one.id === key) : null;
  if (heater) now[0].textContent = reading ? `${Math.round(reading.now)} °C` : t('N/A');
  else now[0].textContent = r && r.speed !== null ? `${r.speed} %` : t('N/A');
  // Not written over while it is typed in.
  const input = box.querySelector('input');
  const set = heater ? reading && Math.round(reading.target) : r && r.speed;
  if (document.activeElement !== input) input.value = set === null || set === undefined ? '' : set;
}

function closeSetting(back = false) {
  const key = page.setting;
  if (!key) return;
  page.setting = null;
  $('u1-setting').hidden = true;
  $('u1-setting').replaceChildren();
  const button = $('u1-readings').querySelector(`[data-key="${key}"]`);
  if (!button) return;
  button.setAttribute('aria-expanded', 'false');
  if (back) button.focus();
}
document.addEventListener('pointerdown', (event) => {
  if (page.setting && !event.target.closest('#u1-setting, #u1-readings, dialog')) closeSetting();
});
window.addEventListener('resize', () => closeSetting());
$('u1-control').addEventListener('keydown', (event) => {
  if (event.key !== 'Escape' || !page.setting) return;
  event.stopPropagation();
  closeSetting(true);
});

// ---- "Control", right: the toolhead picked, the step, home, and the moves ----

const STEPS = [10, 1, 0.1];
// The bed's up is Z-, the bed coming to the nozzle.
const JOGS = [['u1-x-left', 'x', -1], ['u1-x-right', 'x', 1], ['u1-y-up', 'y', 1], ['u1-y-down', 'y', -1], ['u1-z-up', 'z', -1], ['u1-z-down', 'z', 1]];

function choice(text, title, chosen) {
  const button = el('button', { type: 'button', textContent: text, title });
  button.addEventListener('click', () => {
    chosen();
    drawMoves(page.caps || places(), page.reading);
  });
  return button;
}

function drawMoves(caps, r) {
  const heads = headsOf(caps);
  if (page.tool >= heads.length) page.tool = 0;
  const tools = $('u1-tools');
  if (tools.dataset.for !== String(heads.length)) {
    tools.dataset.for = String(heads.length);
    tools.replaceChildren(...heads.map((head, index) => choice(`${t('Tool')}${index + 1}`, head.label, () => { page.tool = index; })));
  }
  const steps = $('u1-steps');
  if (!steps.childElementCount) steps.replaceChildren(...STEPS.map((mm) => choice(`${mm}mm`, `${mm} mm`, () => { page.step = mm; })));
  [...tools.children].forEach((button, index) => {
    const slot = slotOf(r, heads[index].label);
    button.setAttribute('aria-pressed', String(index === page.tool));
    button.classList.toggle('set', Boolean(slot && slot.held));
  });
  [...steps.children].forEach((button, index) => button.setAttribute('aria-pressed', String(STEPS[index] === page.step)));
  for (const [id, axis, way] of JOGS) {
    label($(id), `${axis === 'z' ? t('Heated Bed') : axis.toUpperCase()} ${way > 0 ? '+' : ''}${way * page.step} mm`);
  }
  const slot = heads.length ? slotOf(r, heads[page.tool].label) : null;
  $('u1-pick').textContent = slot && slot.held ? t('Park Extruder') : t('Pick Extruder');
  $('u1-pick').title = heads.length ? `${$('u1-pick').textContent}: ${heads[page.tool].label}` : '';
  // Off while a print runs: pressed, they say why.
  $('u1-moves').classList.toggle('off', Boolean(r && ['printing', 'preparing'].includes(r.state)));
}

for (const [id, axis, way] of JOGS) $(id).addEventListener('click', () => attempt(() => command({ action: 'jog', axis, mm: way * page.step })));
for (const [id, mm] of [['u1-e-up', -10], ['u1-e-down', 10]]) $(id).addEventListener('click', () => attempt(() => command({ action: 'extrude', mm })));
$('u1-xy').addEventListener('click', () => attempt(() => command({ action: 'home', axes: 'xy' })));
$('u1-home').addEventListener('click', () => attempt(() => command({ action: 'home' })));
$('u1-pick').addEventListener('click', () => attempt(async () => {
  const slot = slotOf(page.reading, headsOf(page.caps)[page.tool].label);
  await command({ action: 'tool', index: page.tool, park: Boolean(slot && slot.held) });
}));
for (const id of ['u1-refresh-control', 'u1-refresh-filament']) $(id).addEventListener('click', () => watch(true));

// ---- "Printing Task": the job, or the printer's files ----

function drawTask(caps, r, answer) {
  const state = r ? r.state : 'offline';
  const job = Boolean(r && r.file);
  $('u1-state').textContent = r ? r.said : answer.said;
  $('u1-state').className = `u1-state ${state}`;
  if (answer.name) $('u1-name').textContent = answer.name;
  const message = r ? (r.message === r.said ? '' : r.message) : answer.error;
  $('u1-message').hidden = !message;
  // Of a printer that does not answer the first line; the connection's own words are in its tip.
  $('u1-message').textContent = r ? message : (message || '').split('\n')[0];
  $('u1-message').title = message || '';
  $('u1-message').className = r ? 'quiet' : 'error';
  $('u1-way').hidden = page.way !== 'account';
  $('u1-again').hidden = Boolean(r) || !page.asked;
  $('u1-instead').hidden = !answer.instead;
  $('u1-info').classList.toggle('none', !job);
  $('u1-file').textContent = job ? r.file : t('N/A');
  $('u1-file').title = job ? r.file : '';
  const percent = (r && r.percent) || 0;
  $('u1-percent').textContent = `${percent}%`;
  $('u1-bar').style.width = `${percent}%`;
  $('u1-layer').textContent = `${(r && r.layer) || 0}/${(r && r.total_layers) || 0}`;
  $('u1-left').textContent = r && r.left_text ? `-${r.left_text}` : '0h0m';
  const pause = $('u1-pause');
  pause.classList.toggle('paused', state !== 'printing');
  label(pause, state === 'paused' ? t('Resume') : t('Pause'));
  pause.disabled = page.job || !['printing', 'paused'].includes(state);
  $('u1-stop').disabled = page.job || !onJob(r);
  drawPlate(r);
  drawFiles(r);
}
$('u1-pause').addEventListener('click', () => attempt(() => command({ action: page.reading && page.reading.state === 'paused' ? 'resume' : 'pause' })));
$('u1-stop').addEventListener('click', () => attempt(() => command({ action: 'stop' })));
$('u1-try').addEventListener('click', () => watch(true));
// For this printer and until it answers at its address again: the app decides that, not this page.
$('u1-instead').addEventListener('click', () => attempt(async () => {
  await call('instead');
  watch(true);
}));

// The picture the printer keeps beside the file it prints, asked for once for each.
const plate = { of: null };
function drawPlate(r) {
  // The printer serves pictures on its own network only.
  const file = (r && page.caps && page.caps.network && r.file) || '';
  if (!r || plate.of === file) return;
  plate.of = file;
  const show = (picture) => {
    $('u1-plate').hidden = !picture;
    $('u1-plate-none').toggleAttribute('hidden', Boolean(picture));
    if (picture) $('u1-plate').src = picture;
    else $('u1-plate').removeAttribute('src');
  };
  if (!file) show(null);
  else call('plate', { file }).then(({ picture }) => { if (plate.of === file) show(picture); }, () => { if (plate.of === file) show(null); });
}

// Listed when its tab is opened, and again when a print begins or ends.
const files = { of: null, turn: 0 };
function drawFiles(r) {
  const storage = Boolean(page.caps && page.caps.storage);
  $('u1-files-all').hidden = !storage;
  for (const button of $('u1-files').children) button.disabled = !storage;
  pumpThumbs();
  if (!r || $('u1-files-pane').hidden) return;
  const of = JSON.stringify([onJob(r), r.file, page.way]);
  if (files.of === of) return;
  files.of = of;
  readFiles();
}
async function readFiles() {
  const turn = ++files.turn;
  const said = (text) => {
    $('u1-files-note').textContent = text;
    $('u1-files-note').hidden = !text;
  };
  if (page.caps && !page.caps.network) {
    $('u1-files').replaceChildren();
    said(t('Needs the printer on your network.'));
    return;
  }
  if (!$('u1-files').childElementCount) said(t('Loading...'));
  let list = [];
  try {
    list = (await call('files')).files;
    if (turn !== files.turn) return;
    said(list.length ? '' : t('There are no G-code files on the printer.'));
  } catch (error) {
    if (turn !== files.turn) return;
    said(`${t('The printer\'s files could not be listed.')}\n${error.message}`);
  }
  forgetThumbs();
  $('u1-files').replaceChildren(...list.map((file) => {
    const thumb = el('span', { className: 'u1-thumb' }, svg(icons.plate));
    const button = el('button', { type: 'button', className: 'u1-file', title: file.name }, thumb,
      el('span', { className: 'u1-file-said' },
        el('span', { className: 'u1-file-name', textContent: file.name }),
        el('span', { className: 'quiet u1-file-more', textContent: [when(file.modified), file.size ? sizeText(file.size) : ''].filter(Boolean).join(' · ') })));
    button.disabled = !(page.caps && page.caps.storage);
    button.addEventListener('click', openStorage);
    watchThumb(thumb, file);
    return button;
  }));
}

// The plates of the files listed: those of the rows in sight, two at a time, and each asked for once. Kept by printer, file,
// date and size, so that a file sent again under its name gets its new picture.
const THUMBS_AT_ONCE = 2;
const THUMBS_KEPT = 90;
const THUMB_WIDTH = 40;
const thumbs = { kept: new Map(), rows: new Map(), busy: 0, turn: 0 };
const inSight = new IntersectionObserver((seen) => {
  for (const { target, isIntersecting } of seen) {
    const row = thumbs.rows.get(target);
    if (row) row.seen = isIntersecting;
  }
  pumpThumbs();
}, { root: $('u1-files') });

function forgetThumbs() {
  thumbs.turn += 1;
  inSight.disconnect();
  thumbs.rows.clear();
}
function watchThumb(place, file) {
  const key = JSON.stringify([PRINTER, file.name, file.modified, file.size]);
  if (thumbs.kept.has(key)) {
    showThumb(place, thumbs.kept.get(key));
    return;
  }
  thumbs.rows.set(place, { file: file.name, key, seen: false });
  inSight.observe(place);
}
// Only a picture the app has looked at; a file without one keeps its sign.
function showThumb(place, picture) {
  if (!/^data:image\/(png|jpeg);base64,/.test(picture || '')) return;
  place.replaceChildren(el('img', { src: picture, alt: '', decoding: 'async' }));
}
function pumpThumbs() {
  if (!looking() || !page.reading || $('u1-files-pane').hidden || !(page.caps && page.caps.network)) return;
  for (const [place, row] of thumbs.rows) {
    if (thumbs.busy >= THUMBS_AT_ONCE) return;
    if (!row.seen) continue;
    thumbs.rows.delete(place);
    inSight.unobserve(place);
    const { turn } = thumbs;
    thumbs.busy += 1;
    const width = Math.ceil(THUMB_WIDTH * (Number(document.body.style.zoom) || 1) * (window.devicePixelRatio || 1));
    call('thumb', { file: row.file, width }).then(({ picture }) => {
      thumbs.kept.set(row.key, picture || '');
      if (thumbs.kept.size > THUMBS_KEPT) thumbs.kept.delete(thumbs.kept.keys().next().value);
      if (turn === thumbs.turn) showThumb(place, picture);
    }, () => { /* The printer did not say: asked again with the next list. */ }).finally(() => {
      thumbs.busy -= 1;
      pumpThumbs();
    });
  }
}
// Printing, downloading and deleting a file are in the Storage tab beside this page.
const openStorage = () => attempt(() => call('storage'));
$('u1-files-all').addEventListener('click', openStorage);

function tabs(pairs, opened) {
  for (const [id, pane] of pairs) {
    $(id).addEventListener('click', () => {
      for (const [other, shown] of pairs) {
        $(other).setAttribute('aria-selected', String(other === id));
        $(shown).hidden = shown !== pane;
      }
      opened(pane);
    });
  }
}
tabs([['u1-tab-info', 'u1-info'], ['u1-tab-files', 'u1-files-pane']], () => {
  files.of = null;
  drawFiles(page.reading);
});
tabs([['u1-tab-live', 'u1-live'], ['u1-tab-lapse', 'u1-lapse']], (pane) => {
  page.camera = pane === 'u1-live' ? 'live' : 'lapse';
  closeFilm();
  drawCamera(page.reading);
  if (pane === 'u1-lapse') readFilms();
});

// ---- "Camera" ----

// The camera shown: what of, and the last picture. Let go as soon as nobody looks.
const camera = { on: '', kind: '', failed: '', seq: 0, turn: 0, timer: 0 };

function cameraNote(text, again = false) {
  $('u1-camera-note').hidden = !text;
  $('u1-camera-said').textContent = text;
  $('u1-camera-again').hidden = !again;
}
function stopCamera() {
  clearTimeout(camera.timer);
  if (!camera.on) return;
  camera.turn += 1;
  const { kind } = camera;
  Object.assign(camera, { on: '', kind: '', seq: 0 });
  for (const id of ['u1-camera-page', 'u1-camera-img']) {
    $(id).hidden = true;
    $(id).removeAttribute('src');
  }
  if (kind === 'frames') call('camera', { action: 'stop' }).catch(() => {});
}
// Said in its place, and nothing asked again until the person wants it.
function cameraFailed(why) {
  stopCamera();
  camera.failed = why || t('N/A');
  cameraNote(camera.failed, true);
}

function drawCamera(r) {
  const has = (page.caps && page.caps.camera) || {};
  const kind = has.kind === 'frames' || framable(has.url) ? has.kind : '';
  if (page.camera !== 'live' || !looking()) {
    stopCamera();
    cameraNote('');
  } else if (!r || !kind) {
    stopCamera();
    const none = page.caps && !page.caps.network ? t('Needs the printer on your network.') : t('N/A');
    cameraNote(r ? none : page.asked ? t('Offline') : t('Loading...'));
  } else if (camera.failed) {
    cameraNote(camera.failed, true);
  } else {
    showCamera(kind, has.url);
  }
}

function showCamera(kind, url) {
  const on = `${kind} ${url}`;
  if (camera.on === on) return;
  stopCamera();
  camera.turn += 1;
  Object.assign(camera, { on, kind });
  cameraNote(t('Loading...'));
  const { turn } = camera;
  const mine = () => camera.turn === turn;
  const failed = (error) => { if (mine()) cameraFailed(error.message); };
  if (kind === 'frames') {
    call('camera', { action: 'start' }).then(({ pace }) => {
      if (mine()) nextFrame(turn, pace || 500);
      else if (camera.kind !== 'frames') call('camera', { action: 'stop' }).catch(() => {}); // let go while it was starting
    }, failed);
  } else if (kind === 'stream') {
    const img = $('u1-camera-img');
    img.onload = () => { if (mine()) cameraNote(''); };
    img.onerror = () => { if (mine()) cameraFailed(''); };
    img.src = url;
    img.hidden = false;
  } else {
    // A frame says nothing when its page does not answer.
    call('camera', { action: 'check' }).then(() => {
      if (!mine()) return;
      $('u1-camera-page').src = url;
      $('u1-camera-page').hidden = false;
      cameraNote('');
    }, failed);
  }
}

// One picture after another, each asked for once the one before is there.
function nextFrame(turn, pace) {
  camera.timer = setTimeout(async () => {
    try {
      const frame = await call('camera', { action: 'frame' });
      if (camera.turn !== turn) return;
      if (frame.picture && frame.seq !== camera.seq) {
        camera.seq = frame.seq;
        const img = $('u1-camera-img');
        img.onload = img.onerror = null;
        img.src = frame.picture;
        img.hidden = false;
        cameraNote('');
      }
    } catch (error) {
      if (camera.turn === turn) cameraFailed(error.message);
      return;
    }
    nextFrame(turn, pace);
  }, pace);
}
$('u1-camera-again').addEventListener('click', () => {
  camera.failed = '';
  drawCamera(page.reading);
});

// Second tab: the time-lapses the printer keeps, asked for when it is opened; the one picked is played from the printer.
const films = { turn: 0 };
async function readFilms() {
  const turn = ++films.turn;
  const said = (text) => {
    $('u1-films-note').textContent = text;
    $('u1-films-note').hidden = !text;
  };
  $('u1-films').replaceChildren();
  said(t('Loading file list...'));
  let list;
  try {
    list = (await call('films')).files;
  } catch (error) {
    if (turn === films.turn) said(error.message);
    return;
  }
  if (turn !== films.turn) return;
  said(list.length ? '' : t('No files'));
  $('u1-films').replaceChildren(...list.map((film) => {
    const button = el('button', { type: 'button', className: 'u1-film', title: `${t('Play')}: ${film.name}` },
      el('span', { className: 'u1-film-picture' }, film.picture ? el('img', { src: film.picture, alt: '' }) : ''),
      el('span', { className: 'u1-file-name', textContent: film.name }),
      el('span', { className: 'quiet u1-file-more', textContent: [film.length, when(film.time), film.size ? sizeText(film.size) : ''].filter(Boolean).join(' · ') }));
    button.disabled = !framable(film.url);
    button.addEventListener('click', () => {
      $('u1-film-name').textContent = film.name;
      $('u1-film').hidden = false;
      const video = $('u1-film-video');
      video.onerror = () => { $('u1-film-name').textContent = t('The film could not be played here.'); };
      video.src = film.url;
      const playing = video.play();
      if (playing) playing.catch(() => {});
      $('u1-film-back').focus();
    });
    return button;
  }));
}
function closeFilm() {
  if ($('u1-film').hidden) return;
  $('u1-film').hidden = true;
  const video = $('u1-film-video');
  video.onerror = null;
  video.pause();
  video.removeAttribute('src');
  video.load();
}
$('u1-film-back').addEventListener('click', () => {
  closeFilm();
  const first = $('u1-films').querySelector('button');
  if (first) first.focus();
});

// ---- "Filament": the toolheads drawn as toolheads; only what is on them changes ----

function drawHeads(caps, r) {
  const box = $('u1-heads');
  const heads = headsOf(caps);
  if (box.dataset.for !== JSON.stringify(heads)) {
    box.dataset.for = JSON.stringify(heads);
    box.replaceChildren(...heads.map((heater, index) => {
      const edit = el('button', { type: 'button', className: 'icon tool u1-head-edit', hidden: true }, svg(icons.edit));
      label(edit, `${t('Edit Filament')}: ${heater.label}`);
      edit.addEventListener('click', () => attempt(() => editFilament(index)));
      const head = el('figure', { className: 'u1-head' },
        el('div', { className: 'u1-head-drawn' }, svg(icons.head, '0 0 60 110'),
          el('span', { className: 'u1-head-number', textContent: index + 1 }),
          el('span', { className: 'u1-head-type' }), edit),
        el('figcaption', { className: 'quiet' }));
      head.dataset.head = heater.label;
      return head;
    }));
  }
  for (const heater of heads) {
    const head = box.querySelector(`[data-head="${heater.label}"]`);
    const slot = slotOf(r, heater.label);
    const loaded = Boolean(slot && slot.loaded);
    const type = slot ? (loaded ? slot.type || '?' : t('Empty')) : t('N/A');
    head.classList.toggle('active', Boolean(slot && slot.active));
    head.classList.toggle('empty', !loaded);
    head.title = [heater.label, type, loaded ? slot.detail : ''].filter(Boolean).join(' ');
    // Not on a spool the printer has read itself, nor on an empty toolhead, nor while a print is on the printer: the
    // app refuses those.
    head.querySelector('.u1-head-edit').hidden = !(loaded && slot.edit) || onJob(r);
    const number = head.querySelector('.u1-head-number');
    const color = loaded && /^#[0-9a-f]{6}$/i.test(slot.color) ? slot.color : '';
    number.style.background = color;
    number.classList.toggle('on-light', Boolean(color) && brightness(color) > 0.55);
    head.querySelector('.u1-head-type').textContent = type;
    head.querySelector('figcaption').textContent = loaded ? slot.detail : '';
  }
}

const COLOURS = ['FFFFFF', 'E0E0E0', '8C9099', '000000', '6F4C2F', 'FEE5A5', 'F4C032', 'F8F81C', 'BEC9A5', '2D9E59', '39FF14', '1B5E20', '8BD5EE', '4DB6AC', '1E88E5', '003776', '6C5BB1', '8E24AA', 'D81B60', 'F55A7C', 'E72F1D', 'F3D6E5', 'F78E0E'];

async function editFilament(index) {
  const { caps, reading } = page;
  const head = headsOf(caps)[index];
  const slot = slotOf(reading, head.label);
  const list = caps.filaments;
  if (!slot || !list.length) return;
  const name = (one) => `${one.vendor} ${one.sub}`.trim();
  const now = list.find((one) => one.type === slot.type && name(one) === slot.detail) || list.find((one) => one.vendor === 'Generic' && one.type === slot.type) || list[0];
  const vendor = $('u1-filament-vendor');
  const type = $('u1-filament-type');
  vendor.replaceChildren(...[...new Set(list.map((one) => one.vendor))].map((one) => new Option(one, one)));
  vendor.value = now.vendor;
  const types = () => type.replaceChildren(...list.filter((one) => one.vendor === vendor.value).map((one) => new Option(one.name, list.indexOf(one))));
  types();
  type.value = list.indexOf(now);
  vendor.onchange = types;
  $('u1-filament-head').textContent = [head.label, slot.type, slot.detail].filter(Boolean).join(' ');
  $('u1-filament-color').value = slot.color || '#ffffff';
  $('u1-filament-colors').replaceChildren(...COLOURS.map((code) => {
    const swatch = el('button', { type: 'button', className: 'swatch', style: `background:#${code}` });
    label(swatch, `#${code}`);
    swatch.addEventListener('click', () => { $('u1-filament-color').value = `#${code.toLowerCase()}`; });
    return swatch;
  }));
  if (!await modal($('u1-filament-dialog'))) return;
  const one = list[Number(type.value)];
  await command({ action: 'filament', index, vendor: one.vendor, type: one.type, sub: one.sub, color: $('u1-filament-color').value }, true);
}

// ---- the window's size ----

// Drawn for FITS; in a larger window everything grows with it, and the picture leaves the lower panels their room.
const FITS = { width: 1280, height: 740 };
const LARGEST = 3;
const LOWER_PANELS = 392; // with the panels' heads, the gap and the page's edges
function fit() {
  const zoom = Math.min(LARGEST, Math.max(1, Math.min(window.innerWidth / FITS.width, window.innerHeight / FITS.height)));
  document.body.style.zoom = zoom.toFixed(3);
  const room = window.innerWidth >= 750 ? `${Math.max(292, Math.round(window.innerHeight / zoom - LOWER_PANELS))}px` : 'none';
  $('device').style.setProperty('--u1-picture-room', room);
}
window.addEventListener('resize', fit);
fit();

// ---- start ----

(async () => {
  try {
    words = await call('texts');
  } catch { /* In English. */ }
  translate();
  label($('u1-e-up'), `${t('Extruder')} -10 mm`);
  label($('u1-e-down'), `${t('Extruder')} +10 mm`);
  label($('u1-xy'), `${t('Go Home')}: X, Y`);
  if (!page.asked) draw({ said: t('Connecting...'), error: '' });
  window.__printersActive((await call('shown')).shown);
})();
