#ifndef slic3r_HomePluginsLogic_hpp_
#define slic3r_HomePluginsLogic_hpp_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Display-only rules for Home > Plugins (resources/web/home, hosted by GUI/HomePlugins.cpp).
// Kept free of wx and of PluginManager so tests/slic3rutils/home_plugins_tests.cpp can run in
// every build, including EDGE_PYTHON_PLUGINS=OFF:
//   * a card carries name / version / author / types / status, never a package path,
//   * the page may only name plugin_keys the host itself listed,
//   * trust (Phase 5) is a display string the host fills: "Signed by …" / "Approved locally" /
//     "Untrusted". Catalog (Phase 11) stays false here.
namespace Slic3r { namespace HomeTab {

struct PluginCapabilityView
{
    std::string name;
    std::string type; // "script", "slicing-pipeline", ...
    bool        enabled{false};
};

struct PluginView
{
    std::string                       plugin_key;
    std::string                       name;
    std::string                       version;
    std::string                       author;
    std::string                       description;
    std::vector<std::string>          types;
    std::vector<PluginCapabilityView> capabilities;
    std::string                       source{"local"}; // "local" or, later, "catalog"
    bool                              loaded{false};
    bool                              enabled{false};
    bool                              loading{false};
    std::string                       error;
    bool                              update_available{false};
    // Phase 5: "Signed by …" / "Approved locally" / "Untrusted". Empty only when the host
    // has not evaluated the package yet (the page still has a reserved key).
    std::string trust;
    // Phase 6/8 label: early slicing-pipeline steps stay in-process.
    bool in_process_pipeline{false};
    // Phase 8: the user chose "Run anyway" when the OS sandbox could not be applied (stored choice:
    // it only offers "Revoke unsandboxed run"; the badge is sandbox_unavailable).
    bool running_unsandboxed{false};
    // Unsandboxed mode (tests/design_plugins_unsandboxed_mode.md, UM-2). The two badges come from the
    // running helper as EdgeSlicer saw it, never from a stored choice (apply_sandbox_view).
    bool no_sandbox{false};          // runs without the sandbox by the user's choice
    bool sandbox_unavailable{false}; // runs without it because it could not be applied (Run anyway)
    // The per-plugin switch: "" not offered, "offer" ("Run without the sandbox..."), "chosen" (the
    // choice counts for the plugin's current files: "Use the sandbox again"), "preparing" (chosen; its
    // Python packages are being installed into its own folder, and it runs sandboxed until then).
    std::string sandbox_choice;
    // Owner 2026-12-01: the user's local-network decision for this plugin version: "allowed",
    // "denied", or "" (not asked yet: default deny).
    std::string lan_access;
    // Owner 2026-12-01 (localhost relay): the same for services on this computer.
    std::string localhost_access;
    // Plugin imports (tests/design_plugin_downloads.md D5): "allowed" (always allow), "denied"
    // (revoked on the card), or "" (asked every time).
    std::string import_access;
    // Open shim (owner 2026-12-03): links "allowed" (always open), "denied" (turned off on the
    // card), or "" (asked every time).
    std::string link_access;
    // Preset writes (owner 2026-12-03): changes to the edited presets "allowed" (always), "denied"
    // (turned off on the card), or "" (asked).
    std::string preset_access;
    // PR 3 (D14): sizes measured off the UI thread; -1 while unknown.
    long long storage_bytes{-1};
    long long imports_bytes{-1};
    // Phase 3: Home > Plugins Run. Empty, "running", "success", or "failure".
    std::string run_state;
    std::string run_message;
};

// What EdgeSlicer knows about a plugin's sandbox, for the card and the inspector.
struct PluginSandboxView
{
    enum class Seen { Unknown, Confined, Unconfined };
    bool running{false};         // a helper of this plugin is running
    bool by_choice{false};       // it was started for the user's "Run without the sandbox"
    Seen seen{Seen::Unknown};    // EdgeSlicer's own look at its token
    bool report_applied{false};  // the helper's report; used only where EdgeSlicer cannot look
    bool switch_offered{false};  // global key on, platform supported, plugin approved
    bool choice_counts{false};   // stored for the current files, and the global key is on
    bool preparing{false};       // its packages are being installed for the choice just made
};
void apply_sandbox_view(PluginView& view, const PluginSandboxView& sandbox);

// A title a plugin chose for its window, panel, message or page tab. Without the sandbox `mark`
// ("No sandbox", translated) comes first; a plugin's own text never says it, in English or in the
// translation, so a sandboxed plugin cannot wear it and nothing can hide it behind a long title.
std::string plugin_title(const std::string& title, bool no_sandbox, const std::string& mark);

// For the line above the cards: plugins that run without the sandbox now, or will at their next use.
int plugins_without_sandbox(const std::vector<PluginView>& items);

// "Run without the sandbox" is asked only for a click, on the UI thread of a visible main window:
// never from a worker, in a hidden (hub- or phone-driven) instance, or while EdgeSlicer closes.
struct SandboxQuestionContext
{
    bool ui_thread{false};
    bool window_shown{false};
    bool hub_managed{false};
    bool closing{false};
};
bool may_ask_about_sandbox(const SandboxQuestionContext& ctx);

// One card for the page. Display fields only: never entry_path, plugin_root, or path.
nlohmann::json plugin_card(const PluginView& view);

// Drop keys the page must never see, even if a caller stuffed them onto a card object.
nlohmann::json sanitize_plugin_card(nlohmann::json card);

// Host → page envelope: {type:"plugins", items:[...], loading, error, catalog:false, host_fallback}.
nlohmann::json plugins_message(const std::vector<PluginView>& items, bool loading, const std::string& error, bool host_fallback = false);

// True when `key` is exactly one of `listed`. Empty keys and keys with a path separator are
// refused even if they appear in `listed`: the page names opaque plugin_keys, not files.
bool is_listed_plugin_key(const std::string& key, const std::vector<std::string>& listed);

// True when `(name, type)` is a capability the host last listed. Empty names are refused.
bool is_listed_capability(const std::string& name, const std::string& type, const std::vector<PluginCapabilityView>& listed);

// True when `card` still carries a filesystem path key (a defect if a host message has it).
bool plugin_card_leaks_path(const nlohmann::json& card);

// Keep a Python traceback but replace absolute File "..." paths with the basename so
// run_message never ships a host filesystem path to the page.
std::string sanitize_run_message(std::string text);

}} // namespace Slic3r::HomeTab

#endif
