#pragma once

// Preset writes for plugins (owner go 2026-12-03, feat/plugins-preset-writes).
//
// Orca's orca.host.preset API (docs/HLSD/preset-plugin-api.md upstream): begin_update() binds one
// target preset (process, printer, or the filament of a 1-based slot, optionally selecting another
// preset for it), set() stages serialized values in the plugin, commit() applies the batch to the
// EDITED preset. Nothing is saved to disk: the preset shows as modified until the user saves or
// discards it through EdgeSlicer's normal preset workflow. Orca's API creates, renames and deletes
// no preset, and neither does this.
//
// A sandboxed plugin reaches this over two host calls; an in-process plugin calls run_preset_call
// directly. Either way everything is checked here, in EdgeSlicer:
//
//   host.preset.begin_update {"category": "process"|"printer"|"filament", "preset_name": str?,
//                             "slot_number": int?}            -> the bound target
//   host.preset.commit       {"category", "target_name", "slot_number"?, "slot_snapshot"?,
//                             "values": [[key, value], ...]}  -> what was applied
//
// Rules (lead decisions, PR body):
//  - Consent per plugin like the other grants: the first change asks (Allow / Always for this plugin
//    version / Don't allow, the default). "Allow" covers this plugin for k_once_window (one sync of
//    many slots asks once); "Don't allow" is remembered for the same window, so a refused plugin
//    cannot raise a question storm. Always is stored in trust.json (NetworkScope::Presets) and is
//    revocable on the plugin's card in Home > Plugins, which can also turn preset changes off.
//  - Asked BEFORE begin_update selects anything, because selecting another preset is a change too.
//  - Never while loading (unless Always), never in a slicing step, never without EdgeSlicer's window.
//  - Keys: only settings the edited preset of that category has; never secrets (print host,
//    passwords, API keys, tokens, access codes: the snapshot list), never post_process (it runs
//    programs outside the sandbox), never identity / inheritance / plugin keys (k_protected_keys).
//  - Values: parsed strictly by the normal config code and range-checked against the option's
//    min/max into a scratch copy first; any bad key or value fails the whole batch, nothing applied.
//  - At most k_rate_limit calls per plugin in any k_rate_window (also after Always); successful
//    commits are summed into one notification per burst by the GUI, never a popup per change.
//
// No wx here: the GUI implements PresetUi (GUI/PluginPresetWriteDialog.cpp), tests replace it.

#include <libslic3r/PrintConfig.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace plugin_preset {

inline constexpr const char* k_method_begin  = "host.preset.begin_update";
inline constexpr const char* k_method_commit = "host.preset.commit";
// Error prefixes the plugin gets as PermissionError / ValueError (the rest is the reason). Any
// other error text is a RuntimeError (a changed target, a cancelled selection, no window).
inline constexpr const char* k_refused_prefix = "PermissionError: ";
inline constexpr const char* k_invalid_prefix = "ValueError: ";

inline constexpr std::size_t k_max_values      = 512;
inline constexpr std::size_t k_max_key_bytes   = 128;
inline constexpr std::size_t k_max_value_bytes = 256 * 1024; // G-code templates can be long
inline constexpr std::size_t k_max_name_bytes  = 512;
inline constexpr int         k_max_slot        = 64;
// Calls (begin_update and commit) per plugin in any k_rate_window.
inline constexpr int                  k_rate_limit = 60;
inline constexpr std::chrono::seconds k_rate_window{10};
// How long "Allow" (and "Don't allow") answers for the plugin.
inline constexpr std::chrono::seconds k_once_window{120};
// A begin_update / commit slower than this (UI thread work included) is logged as a warning with
// its stages; faster ones at info.
inline constexpr long long k_slow_call_ms = 250;

enum class Category { Process, Filament, Printer };
const char* category_name(Category c); // "process", "filament", "printer"
bool        parse_category(const std::string& text, Category& out);

// "" when a plugin may write `key` in principle, else why not (secret, protected). Does not check
// that the key belongs to the category: validate_values does, against the edited preset.
std::string key_refusal(const std::string& key);

// Checks a batch against the edited preset's config: every key a setting of that preset and not
// refused, no key twice, every value parsed strictly and inside the option's min/max. On success
// `delta` holds exactly the batch's options; on failure `error` says what (no prefix) and `delta`
// is untouched.
bool validate_values(const DynamicPrintConfig&                                edited,
                     const std::vector<std::pair<std::string, std::string>>& values,
                     DynamicPrintConfig&                                      delta,
                     std::string&                                             error);

// ---- the user interface seam -----------------------------------------------------------------------

struct BindRequest
{
    Category    category = Category::Process;
    std::string preset_name; // "" keeps the active preset (or the slot's assignment)
    int         slot_number = 0; // 1-based filament slot, 0 = the edited filament preset
};

struct BindResult
{
    bool        ok = false;
    std::string error; // with k_invalid_prefix for a bad target; plain for a cancel / changed state
    std::string target_name;
    bool        selection_changed       = false;
    bool        slot_assignment_changed = false;
    std::string slot_snapshot; // the slot's assigned preset after binding (filament slot form)
};

struct ApplyRequest
{
    Category                 category = Category::Process;
    std::string              target_name;
    int                      slot_number = 0;
    std::string              slot_snapshot;
    DynamicPrintConfig       delta; // validated: only the batch's options
    std::vector<std::string> keys;  // in the plugin's order
};

struct ApplyResult
{
    bool             ok = false;
    bool             invalid = false; // the batch failed validation (error has no prefix)
    std::string      error;
    bool             dirty   = false; // the edited preset differs from its saved state
    int              changed = 0;     // options whose value actually changed
    std::vector<int> shared_slots;    // filament: 1-based slots assigned the edited preset
};

struct WriteQuestion
{
    std::string plugin_key;
    std::string plugin_name;
    Category    category = Category::Process;
    int         slot_number = 0;
    std::string switch_to;                                  // a preset the plugin wants selected
    std::vector<std::pair<std::string, std::string>> values; // commit-time question only
};

struct WriteAnswer
{
    bool allow  = false;
    bool always = false; // "Always for this plugin" (this version)
};

// What the GUI does. Called on the thread that serves the plugin; implementations marshal to the UI
// thread themselves. Every method may fail with a message instead of throwing.
class PresetUi
{
public:
    virtual ~PresetUi() = default;
    virtual bool        window_shown()                         = 0;
    virtual WriteAnswer ask(const WriteQuestion& question)     = 0;
    virtual BindResult  bind(const BindRequest& request)       = 0;
    // The edited preset's config, when its name is `target_name` (and, for a slot, the slot still
    // holds `slot_snapshot`). false + error otherwise.
    virtual bool        edited_config(const ApplyRequest& target, DynamicPrintConfig& out, std::string& error) = 0;
    virtual ApplyResult apply(const ApplyRequest& request)     = 0;
    // A whole commit: checks the target, runs `validate` against the edited preset's config (it
    // fills request.delta; false = an invalid batch, nothing applied), then applies. The GUI does
    // all of it in ONE trip to the UI thread (owner 2026-12-03: writes felt slow); this default is
    // the three-step form, for test doubles.
    using Validator = std::function<bool(const DynamicPrintConfig& edited, ApplyRequest& request, std::string& error)>;
    virtual ApplyResult validate_and_apply(ApplyRequest& request, const Validator& validate)
    {
        ApplyResult        failed;
        DynamicPrintConfig edited;
        if (!edited_config(request, edited, failed.error))
            return failed;
        if (!validate(edited, request, failed.error)) {
            failed.invalid = true;
            return failed;
        }
        return apply(request);
    }
    // One commit done; the GUI sums a burst into one notification.
    virtual void        notify(const std::string& plugin_name, const ApplyRequest& request, const ApplyResult& result) = 0;
};

// The GUI's implementation (GUI/PluginPresetWriteDialog.cpp).
PresetUi& gui_preset_ui();
// Replaces the GUI for tests; nullptr restores it.
void set_preset_ui_for_testing(PresetUi* ui);
// Forgets rate-limit history and the "Allow" / "Don't allow" windows (tests).
void reset_state_for_testing();
// Replaces k_rate_limit for a test; 0 restores it.
void set_rate_limit_for_testing(int limit);
// Moves this module's clock forward (tests of k_once_window); 0 resets.
void advance_clock_for_testing(std::chrono::seconds by);

struct PresetCall
{
    std::string    method; // k_method_begin or k_method_commit
    std::string    plugin_key;
    std::string    plugin_name;
    std::string    plugin_version;
    nlohmann::json args;
    bool           may_block_on_ui = true;  // false in a slicing step
    bool           during_load     = false; // the plugin is being imported
    // The plugin runs without the sandbox by the user's choice (design 2.5): no question (an explicit
    // "turned off" on its card is still honoured); key checks, system-preset rules and rate limits stay.
    bool           unconfined      = false;
};

struct PresetOutcome
{
    bool           ok = false;
    nlohmann::json value;
    std::string    error; // k_refused_prefix / k_invalid_prefix / plain
};

// The whole call: argument checks, refused contexts, consent, rate limit, then PresetUi.
PresetOutcome run_preset_call(const PresetCall& call);

}} // namespace Slic3r::plugin_preset
