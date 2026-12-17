// The host surface a plugin capability's custom configuration UI gets (Orca 2.5's
// resources/web/dialog/js/plugin-config-ui.js contract), shared by the plugin card's Configure
// window (global defaults) and a process preset's Plugin Configuration dialog (per-preset
// override). Both put the page in a sandboxed srcdoc frame (opaque origin), so this bridge is its
// only channel:
//   window.orca.getConfig()        the config shown (the effective one in a preset dialog)
//   window.orca.saveConfig(cfg)    store it; the host echoes the stored config back (onConfig)
//   window.orca.restoreDefaults()  global: the plugin's get_default_config(); preset: drop the override
//   window.orca.getContext()       { scope: "global" | "preset", readOnly, hasPresetOverride }
//   window.orca.onConfig(cb)       called now and after every accepted save / restore
//   window.orca.onTheme(cb)        "light" | "dark"
// EdgeSlicer: the page gets the same lock-down as a hosted plugin window (#1262): no network, no
// remote script/style/images, no frames, no form posts.

/* exported BuildCustomConfigDocument, OrcaConfigContext */

const ORCA_CONFIG_PAGE_CSP =
  "default-src 'none'; script-src 'unsafe-inline' 'unsafe-eval'; style-src 'unsafe-inline'; img-src data: blob:; " +
  "font-src data:; media-src data: blob:; connect-src 'none'; frame-src 'none'; child-src 'none'; worker-src 'none'; " +
  "form-action 'none'; base-uri 'none'";

// Inlined into a <script>: a stored "</script>" would close the tag early, so escape "<" (the
// literal stays valid JSON).
function OrcaInlineJson(value) {
  return JSON.stringify(value === undefined ? null : value).replace(/</g, "\\u003c");
}

// What a custom UI can learn about where it is edited: "Restore defaults" writes the plugin's
// defaults in the global window but drops the preset's override in a preset dialog, so a page
// needs the scope to label its own button.
function OrcaConfigContext(payload, scope) {
  return {
    scope: scope,
    readOnly: payload ? payload.read_only === true : false,
    hasPresetOverride: payload ? payload.has_preset_override === true : false
  };
}

// theme: { theme: "light" | "dark", css: ":root{--orca-*...}" } from the host (C++), may be absent.
function BuildCustomConfigDocument(html, config, context, theme) {
  const t = theme && typeof theme.css === "string" ? theme : { theme: "light", css: "" };
  const head = `<meta http-equiv="Content-Security-Policy" content="${ORCA_CONFIG_PAGE_CSP}">
<style id="orca-host-theme-vars"></style>
<script>
(function () {
  var handlers = [];
  var themeHandlers = [];
  var current = ${OrcaInlineJson(config === undefined || config === null ? {} : config)};
  var context = ${OrcaInlineJson(context || {})};
  var theme = ${OrcaInlineJson(t)};

  function applyTheme(next) {
    if (next && typeof next.css === "string") theme = next;
    var style = document.getElementById("orca-host-theme-vars");
    if (style) style.textContent = theme.css;
    if (document.documentElement) document.documentElement.setAttribute("data-orca-theme", theme.theme);
    themeHandlers.forEach(function (handler) {
      try { handler(theme.theme); } catch (e) {}
    });
  }

  window.orca = {
    getConfig: function () { return current; },
    saveConfig: function (cfg) { parent.postMessage({ __orca: "save", config: cfg }, "*"); },
    restoreDefaults: function () { parent.postMessage({ __orca: "restore" }, "*"); },
    getContext: function () { return context; },
    onConfig: function (cb) {
      if (typeof cb !== "function") return;
      handlers.push(cb);
      try { cb(current); } catch (e) {}
    },
    onTheme: function (cb) {
      if (typeof cb !== "function") return;
      themeHandlers.push(cb);
      try { cb(theme.theme); } catch (e) {}
    }
  };

  window.addEventListener("message", function (event) {
    if (!event.data || event.source !== parent) return;
    if (event.data.__orca === "theme") { applyTheme(event.data.theme); return; }
    if (event.data.__orca !== "config") return;
    current = event.data.config || {};
    if (event.data.context) context = event.data.context;
    handlers.forEach(function (handler) {
      try { handler(current); } catch (e) {}
    });
  });

  applyTheme();
})();
<\/script>`;
  return head + String(html || "");
}
