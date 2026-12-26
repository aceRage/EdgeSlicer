// The one script the web page commands run in a page (WebPageRules.hpp, page_script()). It is fixed text: a caller's
// words reach it only as the JSON argument at its end. It runs in the app's own pages alone, and checks that itself
// too: the address it was sent for is compared with the page's own before anything is read.
//
// It never reads the value of a field that holds a secret, and touches neither storage nor cookies. The text it does
// read is masked again in the app (mask_page_text()). tests/phone/mcp_web_pages_gate.js runs it against the shipped
// pages in a headless browser; it takes the text between R"JS( and )JS" below, in order.

#include "WebPageRules.hpp"

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

// Two pieces: MSVC takes at most 16380 characters in one literal.
const char* const kScriptHead = R"JS((function (req) {
  'use strict';
  if (window.top !== window || location.href.split(/[?#]/)[0] !== req.page)
    return { error: 'page_changed', message: 'The page is being replaced by another one; read it again' };

  var KEY = '__edgeAgentPage';
  var S = window[KEY];
  if (!S) {
    S = { doc: req.doc, rev: 0, next: 0, byNumber: new Map(), numbers: new WeakMap(), boxes: [] };
    Object.defineProperty(window, KEY, { value: S });
    new MutationObserver(function () { S.rev++; }).observe(document, { subtree: true, childList: true, attributes: true, characterData: true });
    // A script box (confirm, alert, prompt) would hold the page until somebody answered it, and nobody can here. It is
    // answered in a test copy: cancelled, and reported.
    ['confirm', 'alert', 'prompt'].forEach(function (kind) {
      window[kind] = function (text) {
        S.boxes.push({ kind: kind, text: String(text === undefined ? '' : text).slice(0, 300) });
        if (S.boxes.length > 10) S.boxes.shift();
        return kind === 'confirm' ? false : kind === 'prompt' ? null : undefined;
      };
    });
  }

  var SECRET = /pass(word|code|phrase)|pwd|access[\s_-]*(code|key|token)|api[\s_-]*key|account[\s_-]*key|private[\s_-]*key|secret|token|credential|serial|bearer|\bpin\b|\bsas\b|one-time/i;
  var ACTIVE = 'a[href],button,input,select,textarea,summary,[onclick],[tabindex],[contenteditable=""],[contenteditable="true"],' +
    '[role=button],[role=tab],[role=menuitem],[role=menuitemcheckbox],[role=menuitemradio],[role=checkbox],[role=switch],[role=option],[role=link],[role=radio],[role=combobox],[role=slider]';

  function reply(extra) {
    var out = { ok: true, doc: S.doc, rev: S.rev, loading: document.readyState !== 'complete' };
    for (var k in extra) out[k] = extra[k];
    if (S.boxes.length) out.boxes = S.boxes.slice();
    return out;
  }
  function refuse(code, message) { return { error: code, message: message, doc: S.doc, rev: S.rev }; }
  function clean(text, most) {
    text = String(text || '').replace(/[ \t\u00a0]+/g, ' ').replace(/\s*\n\s*/g, ' | ').trim();
    return text.length > most ? text.slice(0, most) + '...' : text;
  }
  function numberOf(el) {
    var n = S.numbers.get(el);
    if (!n) { n = ++S.next; S.numbers.set(el, n); S.byNumber.set(n, new WeakRef(el)); }
    return n;
  }
  function find(n) {
    var ref = S.byNumber.get(n), el = ref && ref.deref();
    return el && el.isConnected ? el : null;
  }
  function own(el) { // the text directly in an element
    var s = '';
    for (var c = el.firstChild; c; c = c.nextSibling) if (c.nodeType === 3) s += c.nodeValue;
    return s.trim();
  }
  function hasSize(el) { var r = el.getBoundingClientRect(); return r.width > 0 && r.height > 0; }
  function visible(el) { return hasSize(el) && getComputedStyle(el).visibility === 'visible'; }
  function isField(el) { return el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.tagName === 'SELECT'; }
  function checkable(el) { return el.tagName === 'INPUT' && (el.type === 'checkbox' || el.type === 'radio'); }
  function typed(el) {
    return el.tagName === 'TEXTAREA' || (el.tagName === 'INPUT' &&
      ['checkbox', 'radio', 'button', 'submit', 'reset', 'image', 'file', 'hidden'].indexOf(el.type) < 0);
  }
  // What stands before an element as its label: the nearest earlier sibling's text, or its parent's.
  // `naming`: a heading names its page or section, not the field after it (for a secret it counts all the same).
  function before(el, naming) {
    for (var at = el, up = 0; at && at !== document.body && up < 2; at = at.parentElement, up++)
      for (var p = at.previousElementSibling; p; p = p.previousElementSibling) {
        if (naming && /^H[1-6]$/.test(p.tagName)) return '';
        var s = p.querySelector('input,select,textarea') ? '' : clean(p.textContent, 80);
        if (s) return s;
      }
    return '';
  }
  function labels(el) {
    var out = [];
    if (el.labels) for (var i = 0; i < el.labels.length; i++) {
      var l = el.labels[i];
      out.push(l.querySelector('select,textarea') ? own(l) : l.innerText || l.textContent);
    }
    var by = el.getAttribute('aria-labelledby');
    if (by) by.split(/\s+/).forEach(function (id) { var e = document.getElementById(id); if (e) out.push(e.textContent); });
    return clean(out.join(' '), 160);
  }
  function secretField(el) {
    if (el.type === 'password') return true;
    if (el.dataset && el.dataset.secret !== undefined) return true;
    return SECRET.test([el.id, el.name, el.className, el.placeholder, el.title, el.autocomplete, el.getAttribute('aria-label'), labels(el), before(el),
      el.parentElement ? own(el.parentElement) : ''].join(' \n '));
  }
  // A shown value next to a label that names a secret ("Access code" | "12345678").
  function secretText(el, text) {
    if (/\s/.test(text) || text.length < 4) return false;
    if (SECRET.test(el.id + ' ' + el.className)) return true;
    var b = before(el);
    return b.length < 60 && SECRET.test(b);
  }
  function roleOf(el, clickable) {
    var r = el.getAttribute('role');
    if (r) return r;
    switch (el.tagName) {
      case 'A': return 'link';
      case 'BUTTON': case 'SUMMARY': return 'button';
      case 'SELECT': return 'select';
      case 'TEXTAREA': return 'field';
      case 'LABEL': return 'label';
      case 'INPUT':
        if (el.type === 'checkbox' || el.type === 'radio') return el.type;
        if (['button', 'submit', 'reset', 'image'].indexOf(el.type) >= 0) return 'button';
        if (el.type === 'range') return 'slider';
        return el.type === 'file' ? 'file' : 'field';
    }
    return el.isContentEditable ? 'field' : clickable ? 'clickable' : 'item';
  }
  function nameOf(el) {
    var s = clean(el.getAttribute('aria-label'), 160) || labels(el);
    if (!s && isField(el)) s = el.tagName === 'INPUT' && !typed(el) && !checkable(el) ? el.value : before(el, true) || el.placeholder;
    if (!s && !isField(el)) {
      s = clean(el.innerText, 160);
      if (!s) { var img = el.querySelector('img[alt],svg title'); s = img ? img.getAttribute('alt') || img.textContent : ''; }
    }
    return clean(s, 160);
  }
  function disabled(el) { return (el.matches && el.matches(':disabled')) || !!el.closest('[aria-disabled=true],[inert]'); }
  function states(el) {
    var out = [], a = function (n) { return el.getAttribute('aria-' + n); };
    if (disabled(el)) out.push('disabled');
    if (checkable(el)) out.push(el.indeterminate ? 'mixed' : el.checked ? 'checked' : 'unchecked');
    else if (a('checked')) out.push(a('checked') === 'true' ? 'checked' : a('checked') === 'mixed' ? 'mixed' : 'unchecked');
    if (a('pressed')) out.push(a('pressed') === 'true' ? 'pressed' : 'not pressed');
    if (a('selected') === 'true' || (a('current') && a('current') !== 'false')) out.push('selected');
    if (a('expanded')) out.push(a('expanded') === 'true' ? 'expanded' : 'collapsed');
    if (typed(el) && el.readOnly) out.push('read-only');
    if (el === document.activeElement && el !== document.body) out.push('focused');
    var r = el.getBoundingClientRect();
    if (r.bottom <= 0 || r.right <= 0 || r.top >= innerHeight || r.left >= innerWidth) out.push('scrolled out');
    return out;
  }
)JS";

const char* const kScriptTail = R"JS(
  function read() {
    var nodes = [], walked = 0, most = req.most || 2000, cut = 0;
    function push(node) { if (nodes.length < most) nodes.push(node); else cut++; }
    function describe(el, role, name, depth) {
      var node = { n: numberOf(el), role: role, name: name, depth: depth, state: states(el) };
      if (el.id) node.id = el.id;
      if (el.title && clean(el.title, 300) !== name) node.tip = clean(el.title, 300);
      if (isField(el)) {
        if (secretField(el)) node.state.push('secret');
        else if (el.tagName === 'SELECT') {
          var o = Array.prototype.slice.call(el.options);
          node.value = el.selectedIndex >= 0 ? clean(o[el.selectedIndex].text, 120) : '';
          node.note = 'options: ' + o.slice(0, 30).map(function (x) { return clean(x.text, 60); }).join(' | ') + (o.length > 30 ? ' (+' + (o.length - 30) + ' more)' : '');
        } else if (typed(el)) node.value = clean(el.value, 200);
      }
      push(node);
    }
    function walk(el, depth, inside, pointer) {
      if (++walked > 30000 || /^(SCRIPT|STYLE|TEMPLATE|NOSCRIPT|SVG|LINK|META|OPTION|OPTGROUP|BR|HR)$/i.test(el.tagName)) return;
      var cs = getComputedStyle(el);
      if (cs.display === 'none' || el.getAttribute('aria-hidden') === 'true') return;
      var points = cs.cursor === 'pointer', seen = visible(el), below = depth, within = inside;
      if (el.tagName === 'IFRAME') {
        // A frame may hold another site's or a plug-in's page: it is named, never entered.
        if (seen) push({ role: 'frame', name: clean(el.title, 120), depth: depth, state: [], note: 'not read' });
        return;
      }
      var active = el.matches(ACTIVE) && el !== document.body;
      if (seen && (active || (points && !pointer && !inside))) {
        describe(el, roleOf(el, points), nameOf(el), depth);
        if (isField(el)) return;
        below = depth + 1;
        within = true;
      } else if (seen && !inside) {
        var text = own(el), image = el.tagName === 'IMG' ? el.alt : '';
        if (text || image || el.title) {
          var whole = !el.querySelector(ACTIVE) && el.textContent.length < 400;
          var said = clean(whole ? el.innerText : text || image, 400);
          if (said && secretText(el, said)) said = '[masked]';
          var role = el.getAttribute('role') || (/^H[1-6]$/.test(el.tagName) ? 'heading' : image ? 'image' : 'text');
          if (said || el.title) {
            var node = { n: numberOf(el), role: role, name: said, depth: depth, state: [] };
            var r = el.getBoundingClientRect();
            if (r.bottom <= 0 || r.top >= innerHeight) node.state.push('scrolled out');
            if (el.id) node.id = el.id;
            if (el.title && clean(el.title, 300) !== said) node.tip = clean(el.title, 300);
            push(node);
          }
          if (whole && said) return;
        }
      }
      for (var c = el.firstElementChild; c; c = c.nextElementSibling) walk(c, below, within, points);
    }
    var root = document.body;
    if (req.under) {
      root = find(req.under);
      if (!root) return stale();
    }
    if (root) walk(root, 0, false, false);
    return reply({ nodes: nodes, cut: cut, title: clean(document.title, 120) });
  }
  function stale() { return refuse('stale_ref', 'That element is gone from the page; call web_read again'); }

  // Brings an element into view and says why it cannot take a click there, or nothing.
  function reach(el) {
    if (!visible(el)) return refuse('not_shown', 'That element is not shown');
    el.scrollIntoView({ block: 'center', inline: 'nearest', behavior: 'instant' });
    var r = el.getBoundingClientRect();
    var left = Math.max(r.left, 0), right = Math.min(r.right, innerWidth), top = Math.max(r.top, 0), bottom = Math.min(r.bottom, innerHeight);
    if (right <= left || bottom <= top) return refuse('not_shown', 'That element cannot be scrolled into view');
    var hit = document.elementFromPoint((left + right) / 2, (top + bottom) / 2);
    var label = hit && hit.closest('label');
    if (!hit || !(hit === el || el.contains(hit) || (label && label.control === el)))
      return refuse('covered', 'Something else on the page lies over that element (an open menu, a dialog of the page)');
    return null;
  }
  function press(el) {
    var r = el.getBoundingClientRect();
    var at = { bubbles: true, cancelable: true, composed: true, view: window, button: 0, clientX: r.left + r.width / 2, clientY: r.top + r.height / 2 };
    el.dispatchEvent(new MouseEvent('mousedown', Object.assign({ buttons: 1, detail: 1 }, at)));
    if (typeof el.focus === 'function') el.focus({ preventScroll: true });
    el.dispatchEvent(new MouseEvent('mouseup', Object.assign({ detail: 1 }, at)));
    el.click();
  }
  function later(el, act) { setTimeout(function () { if (el.isConnected) act(); }, 0); }
  function target(el) { return { role: roleOf(el, true), name: nameOf(el) }; }

  function click(el) {
    if (el.tagName === 'INPUT' && el.type === 'file') return refuse('unsupported', 'A file field in a page opens the browser part's own file picker, which a test copy does not answer');
    if (disabled(el)) return refuse('disabled', 'That element is disabled');
    var no = reach(el);
    if (no) return no;
    later(el, function () { press(el); });
    return reply({ queued: true, target: target(el) });
  }

  function set(el) {
    var want = req.value;
    if (disabled(el)) return refuse('disabled', 'That element is disabled');
    if (isField(el) && !checkable(el) && secretField(el))
      return refuse('secret_field', 'That field holds a secret (a password, an access code, a key): nothing is typed into it');
    var role = el.getAttribute('role');
    if (checkable(el) || role === 'checkbox' || role === 'switch') {
      if (typeof want !== 'boolean') return refuse('invalid_arguments', 'Give true or false for a checkbox, a switch or a radio button');
      var is = checkable(el) ? el.checked : el.getAttribute('aria-checked') === 'true';
      if (is === want) return reply({ changed: false, target: target(el) });
      if (el.type === 'radio' && !want) return refuse('invalid_arguments', 'A radio button is cleared by choosing another one');
      return click(el);
    }
    var no = reach(el);
    if (no) return no;
    if (el.tagName === 'SELECT' && !el.multiple) {
      var options = Array.prototype.slice.call(el.options), pick = -1;
      if (typeof want === 'number') pick = want;
      else {
        var text = String(want).trim().toLowerCase();
        var same = options.filter(function (o) { return clean(o.text, 1000).toLowerCase() === text; });
        if (same.length === 1) pick = same[0].index;
        else if (same.length > 1) return refuse('invalid_arguments', 'More than one row has that label: give its index');
      }
      if (!options[pick] || options[pick].disabled || typeof want === 'boolean')
        return refuse('invalid_arguments', 'No such row; web_read lists the rows of a select');
      if (pick === el.selectedIndex) return reply({ changed: false, target: target(el) });
      later(el, function () {
        el.selectedIndex = pick;
        el.dispatchEvent(new Event('input', { bubbles: true }));
        el.dispatchEvent(new Event('change', { bubbles: true }));
      });
      return reply({ queued: true, target: target(el) });
    }
    if (!typed(el)) return refuse('unsupported', 'web_set sets text fields, selects, checkboxes, switches and radio buttons');
    if (el.readOnly) return refuse('read_only', 'That field is read-only');
    if (typeof want === 'boolean') return refuse('invalid_arguments', 'Give a string or a number for a field');
    want = String(want);
    if (el.maxLength >= 0 && want.length > el.maxLength) return refuse('invalid_arguments', 'The field takes at most ' + el.maxLength + ' characters');
    later(el, function () {
      el.focus({ preventScroll: true });
      // The prototype's setter: a page may have put its own on the element.
      Object.getOwnPropertyDescriptor(Object.getPrototypeOf(el), 'value').set.call(el, want);
      el.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: 'insertText', data: want }));
      if (req.enter) {
        var key = { key: 'Enter', code: 'Enter', keyCode: 13, which: 13, bubbles: true, cancelable: true };
        el.dispatchEvent(new KeyboardEvent('keydown', key));
        el.dispatchEvent(new KeyboardEvent('keyup', key));
      }
      el.dispatchEvent(new Event('change', { bubbles: true }));
      el.blur();
    });
    return reply({ queued: true, target: target(el) });
  }

  if (req.op === 'state') return reply({});
  if (req.op === 'read') return req.under && req.refDoc !== S.doc ? stale() : read();
  var el = req.refDoc === S.doc ? find(req.element) : null;
  if (!el) return stale();
  if (req.op === 'click') return click(el);
  if (req.op === 'set') return set(el);
  if (req.op === 'scroll') {
    if (!hasSize(el)) return refuse('not_shown', 'That element is not shown');
    el.scrollIntoView({ block: 'center', inline: 'nearest', behavior: 'instant' });
    return reply({ target: target(el) });
  }
  return refuse('unsupported', 'No such operation');
}))JS";

} // namespace

std::string page_script(const nlohmann::json& request)
{
    // ensure_ascii: no character of a value can end the literal or read as a line break in the script.
    return std::string(kScriptHead) + kScriptTail + "(" + request.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace) + ")";
}

}}} // namespace Slic3r::GUI::Mcp
