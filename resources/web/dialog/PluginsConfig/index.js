// A process preset's Plugin Configuration (Orca 2.5 PluginsConfigDialog page, same messages):
//   -> request_capabilities, get_capability_config, save_capability_config, remove_preset_override
//   <- list_capabilities, capability_config, capability_config_saved, status_message
// The dialog edits a working copy of the preset's *_plugin_config_overrides; EdgeSlicer writes it
// into the preset field when the dialog closes, and the preset is saved as usual.
(function () {
  "use strict";

  let capabilities = [];
  let selectedPluginKey = "";
  let selectedCapabilityName = "";
  let selectedCapabilityType = "";
  let selectedHasPresetOverride = false;
  let selectedReadOnly = false;
  let customFrameLoaded = false;

  function applyTheme() {
    const ua = navigator.userAgent || "";
    document.documentElement.classList.toggle("dark", /dark/i.test(ua) && !/light/i.test(ua));
  }

  function SafeJsonParse(text) {
    try {
      return JSON.parse(text);
    } catch (err) {
      return null;
    }
  }

  function SendMessage(command, payload = {}) {
    const message = Object.assign({ sequence_id: Math.round(Date.now() / 1000), command: command }, payload);
    if (window.wx && typeof window.wx.postMessage === "function")
      window.wx.postMessage(JSON.stringify(message));
  }

  function $(id) { return document.getElementById(id); }

  function ShowStatusMessage(message, level) {
    const bar = $("statusBar");
    const text = $("statusText");
    if (!bar || !text)
      return;
    const normalized = ["success", "warn", "error", "info"].includes(level) ? level : "info";
    text.textContent = message;
    text.title = message;
    bar.classList.remove("is-empty", "level-success", "level-warn", "level-error", "level-info");
    bar.classList.add(`level-${normalized}`);
  }

  function IsSameCapability(capability) {
    return String(capability.plugin_key || "") === selectedPluginKey &&
      String(capability.name || "") === selectedCapabilityName &&
      String(capability.type_key || "") === selectedCapabilityType;
  }

  function IsCurrentCapability(payload) {
    return String(payload?.plugin_key || "") === selectedPluginKey &&
      String(payload?.capability_name || "") === selectedCapabilityName &&
      String(payload?.capability_type || "") === selectedCapabilityType;
  }

  function Selection() {
    return { plugin_key: selectedPluginKey, capability_name: selectedCapabilityName, capability_type: selectedCapabilityType };
  }

  function ApplyCapabilities(payload) {
    capabilities = Array.isArray(payload.data) ? payload.data : [];
    const name = $("pagePresetName");
    if (name)
      name.textContent = String(payload.preset_name || "");
    // Opened for one pipeline plugin: show it first.
    const want = payload.select || null;
    if (want && want.name) {
      const found = capabilities.find((c) => String(c.name || "") === String(want.name) &&
        (!want.type || String(c.type_key || "") === String(want.type)));
      if (found) {
        selectedPluginKey = String(found.plugin_key || "");
        selectedCapabilityName = String(found.name || "");
        selectedCapabilityType = String(found.type_key || "");
        ClearCapabilityConfigView();
        RequestCapabilityConfig();
      }
    }
    RenderCapabilities();
  }

  function RenderCapabilities() {
    const empty = $("configEmpty");
    const layout = $("configLayout");
    const sidebar = $("configSidebar");
    if (!empty || !layout || !sidebar)
      return;
    if (capabilities.length === 0) {
      empty.hidden = false;
      layout.hidden = true;
      sidebar.replaceChildren();
      ClearCapabilityConfigView();
      selectedPluginKey = selectedCapabilityName = selectedCapabilityType = "";
      return;
    }
    empty.hidden = true;
    layout.hidden = false;
    if (!capabilities.some(IsSameCapability)) {
      selectedPluginKey = String(capabilities[0].plugin_key || "");
      selectedCapabilityName = String(capabilities[0].name || "");
      selectedCapabilityType = String(capabilities[0].type_key || "");
      ClearCapabilityConfigView();
      RequestCapabilityConfig();
    }
    sidebar.replaceChildren();
    for (const capability of capabilities) {
      const item = document.createElement("button");
      item.type = "button";
      item.className = "config-cap";
      item.dataset.pluginKey = String(capability.plugin_key || "");
      item.dataset.capabilityName = String(capability.name || "");
      item.dataset.capabilityType = String(capability.type_key || "");
      item.setAttribute("role", "option");
      const selected = IsSameCapability(capability);
      item.classList.toggle("selected", selected);
      item.setAttribute("aria-selected", selected ? "true" : "false");
      const label = document.createElement("span");
      label.className = "config-cap-name";
      label.textContent = String(capability.name || "");
      item.appendChild(label);
      const type = document.createElement("span");
      type.className = "config-cap-type";
      type.textContent = String(capability.type || "");
      item.appendChild(type);
      sidebar.appendChild(item);
    }
  }

  function OnConfigSidebarClick(event) {
    const item = event.target.closest(".config-cap");
    if (!item)
      return;
    const key = String(item.dataset.pluginKey || "");
    const name = String(item.dataset.capabilityName || "");
    const type = String(item.dataset.capabilityType || "");
    if (!name || (key === selectedPluginKey && name === selectedCapabilityName && type === selectedCapabilityType))
      return;
    selectedPluginKey = key;
    selectedCapabilityName = name;
    selectedCapabilityType = type;
    ClearCapabilityConfigView();
    RequestCapabilityConfig();
    RenderCapabilities();
  }

  function RequestCapabilityConfig() {
    if (selectedPluginKey && selectedCapabilityName)
      SendMessage("get_capability_config", Selection());
  }

  function ClearCapabilityConfigView() {
    const custom = $("configCustom");
    if ($("configEditor"))
      $("configEditor").hidden = true;
    if (custom) {
      custom.hidden = true;
      custom.removeAttribute("srcdoc");
    }
    customFrameLoaded = false;
    if ($("configText"))
      $("configText").value = "";
    if ($("configError")) {
      $("configError").hidden = true;
      $("configError").textContent = "";
    }
    if ($("configFooter"))
      $("configFooter").hidden = true;
    if ($("configScope"))
      $("configScope").textContent = "";
    selectedHasPresetOverride = false;
    selectedReadOnly = false;
    SetConfigValidation("");
  }

  function UpdateConfigActions(payload) {
    selectedHasPresetOverride = payload?.has_preset_override === true;
    selectedReadOnly = payload?.read_only === true;
    if ($("configSaveBtn"))
      $("configSaveBtn").disabled = selectedReadOnly;
    if ($("configRestoreBtn"))
      $("configRestoreBtn").disabled = selectedReadOnly || !selectedHasPresetOverride;
    if ($("configScope"))
      $("configScope").textContent = selectedHasPresetOverride
        ? "This preset overrides the global configuration."
        : "Using the global configuration. Saving here creates an override for this preset.";
  }

  function ApplyCapabilityConfig(payload) {
    if (!IsCurrentCapability(payload))
      return;
    const message = String(payload?.error || "");
    if ($("configError")) {
      $("configError").textContent = message;
      $("configError").hidden = message === "";
    }
    const config = payload && Object.prototype.hasOwnProperty.call(payload, "config") ? payload.config : {};
    const html = String(payload?.custom_html || "");
    UpdateConfigActions(payload);
    if ($("configFooter"))
      $("configFooter").hidden = html !== "";
    const custom = $("configCustom");
    if (html) {
      if (custom) {
        const context = OrcaConfigContext(payload, "preset");
        custom.hidden = false;
        // Already showing this page: hand it the new config (the save echo it waits for).
        if (customFrameLoaded && custom.contentWindow) {
          custom.contentWindow.postMessage({ __orca: "config", config: config, context: context }, "*");
        } else {
          customFrameLoaded = true;
          custom.srcdoc = BuildCustomConfigDocument(html, config, context, payload.theme);
        }
      }
      if ($("configEditor"))
        $("configEditor").hidden = true;
      return;
    }
    if (custom) {
      custom.hidden = true;
      custom.removeAttribute("srcdoc");
    }
    customFrameLoaded = false;
    if ($("configEditor"))
      $("configEditor").hidden = false;
    if ($("configText"))
      $("configText").value = JSON.stringify(config, null, 2);
    SetConfigValidation("");
  }

  function SetConfigValidation(message) {
    const node = $("configValidation");
    if (node) {
      node.textContent = message;
      node.classList.toggle("invalid", message !== "");
    }
    if ($("configSaveBtn"))
      $("configSaveBtn").disabled = selectedReadOnly || message !== "";
  }

  function ValidateConfigText() {
    const text = $("configText");
    if (!text)
      return false;
    try {
      JSON.parse(text.value);
      SetConfigValidation("");
      return true;
    } catch (err) {
      SetConfigValidation(String(err?.message || "Invalid JSON"));
      return false;
    }
  }

  function SaveCapabilityConfig() {
    if (!selectedPluginKey || !selectedCapabilityName || !ValidateConfigText())
      return;
    SendMessage("save_capability_config", Object.assign(Selection(), { config: $("configText").value }));
  }

  // For a preset, "Restore defaults" drops the override (back to the global configuration).
  function RestoreCapabilityConfig() {
    if (selectedPluginKey && selectedCapabilityName && selectedHasPresetOverride)
      SendMessage("remove_preset_override", Selection());
  }

  function ApplyCapabilityConfigSaved(payload) {
    if (!IsCurrentCapability(payload))
      return;
    const message = String(payload?.error || "");
    if ($("configError")) {
      $("configError").textContent = message;
      $("configError").hidden = message === "";
    }
  }

  function OnCustomConfigMessage(event) {
    const custom = $("configCustom");
    if (!custom || custom.hidden || !custom.contentWindow || event.source !== custom.contentWindow)
      return;
    const data = event.data;
    if (!data || !selectedPluginKey || !selectedCapabilityName)
      return;
    if (data.__orca === "save")
      SendMessage("save_capability_config", Object.assign(Selection(), { config: data.config === undefined ? {} : data.config }));
    else if (data.__orca === "restore")
      RestoreCapabilityConfig();
  }

  function HandleStudio(value) {
    const payload = (typeof value === "string") ? SafeJsonParse(value) : value;
    if (!payload || typeof payload !== "object")
      return;
    if (payload.command === "list_capabilities")
      ApplyCapabilities(payload);
    else if (payload.command === "status_message")
      ShowStatusMessage(String(payload.message || ""), String(payload.level || "info"));
    else if (payload.command === "capability_config")
      ApplyCapabilityConfig(payload);
    else if (payload.command === "capability_config_saved")
      ApplyCapabilityConfigSaved(payload);
  }

  window.HandleStudio = HandleStudio;
  document.addEventListener("DOMContentLoaded", () => {
    applyTheme();
    $("configSidebar")?.addEventListener("click", OnConfigSidebarClick);
    $("configSaveBtn")?.addEventListener("click", SaveCapabilityConfig);
    $("configRestoreBtn")?.addEventListener("click", RestoreCapabilityConfig);
    $("configText")?.addEventListener("keydown", (event) => event.stopPropagation());
    $("configText")?.addEventListener("input", ValidateConfigText);
    window.addEventListener("message", OnCustomConfigMessage);
    SendMessage("request_capabilities");
  });
})();
