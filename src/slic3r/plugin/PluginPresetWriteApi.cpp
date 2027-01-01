#include "PluginPresetWriteApi.hpp"

#include "PluginTrust.hpp"
#include "host/PluginHostSnapshot.hpp"

#include <libslic3r/Config.hpp>
#include <libslic3r/LocalesUtils.hpp>
#include <libslic3r/Preset.hpp>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <set>

namespace Slic3r { namespace plugin_preset {

namespace {

using Clock = std::chrono::steady_clock;

// ---- keys ------------------------------------------------------------------------------------------

// Keys no plugin may write, on top of the secret list (host_snapshot::is_secret_config_key):
//  - post_process: EdgeSlicer runs these programs after an export, outside the plugin sandbox;
//  - identity and inheritance: what the preset is, which system preset it derives from, which
//    printers/processes list it (the condition keys stay writable, as a user may edit them);
//  - plugin keys: which plugins a preset runs and their configuration (a plugin must not enable
//    itself or another plugin as a slicing step); plugin-backed options are refused too;
//  - file paths EdgeSlicer reads (custom bed texture and model).
const std::set<std::string>& protected_keys()
{
    static const std::set<std::string> k = {
        "post_process",
        "inherits", "name", "from", "setting_id", "base_id", "user_id", "updated_time", "version", "instantiation",
        "print_settings_id", "filament_settings_id", "printer_settings_id", "sla_print_settings_id",
        "sla_material_settings_id", "physical_printer_settings_id",
        "printer_model", "printer_variant", "printer_technology", "default_print_profile", "default_filament_profile",
        "compatible_printers", "compatible_prints",
        "plugins", Preset::plugin_overrides_key(Preset::TYPE_PRINT), Preset::plugin_overrides_key(Preset::TYPE_FILAMENT),
        Preset::plugin_overrides_key(Preset::TYPE_PRINTER),
        "bed_custom_texture", "bed_custom_model",
        "host_type",
    };
    return k;
}

bool is_numeric_vector(ConfigOptionType t)
{
    switch (t) {
    case coFloats:
    case coInts:
    case coPercents:
    case coFloatsOrPercents:
    case coBools: return true;
    default: return false;
    }
}

std::string number_text(double v) { return float_to_string_decimal_point(v); }

// "" when every number of `opt` lies in def's [min, max].
std::string range_refusal(const ConfigOptionDef& def, const ConfigOption& opt)
{
    const double lo = def.min;
    const double hi = def.max;
    auto check = [&](double v) -> std::string {
        if (!std::isfinite(v))
            return "is not a finite number";
        if (v < lo)
            return "is below the minimum " + number_text(lo);
        if (v > hi)
            return "is above the maximum " + number_text(hi);
        return {};
    };
    switch (opt.type()) {
    case coFloat: return check(static_cast<const ConfigOptionFloat&>(opt).value);
    case coInt: return check(double(static_cast<const ConfigOptionInt&>(opt).value));
    case coFloats: {
        // Nullable and plain lists share ConfigOptionVector<double> (and <int> below).
        const auto& o = static_cast<const ConfigOptionVector<double>&>(opt);
        for (size_t i = 0; i < o.values.size(); ++i)
            if (!o.is_nil(i))
                if (std::string why = check(o.values[i]); !why.empty())
                    return why;
        return {};
    }
    case coInts: {
        const auto& o = static_cast<const ConfigOptionVector<int>&>(opt);
        for (size_t i = 0; i < o.values.size(); ++i)
            if (!o.is_nil(i))
                if (std::string why = check(double(o.values[i])); !why.empty())
                    return why;
        return {};
    }
    // Percent values are not compared with an absolute min/max (the GUI field does not either).
    default: return {};
    }
}

// ---- consent and rate state -------------------------------------------------------------------------

std::mutex                                      g_mutex;
std::map<std::string, std::deque<Clock::time_point>> g_recent;      // plugin -> recent calls
std::set<std::string>                           g_asking;           // plugin keys with an open question
struct Window
{
    bool              allowed = false;
    Clock::time_point until;
};
std::map<std::string, Window> g_answers; // plugin_key + "\n" + version -> last "Allow" / "Don't allow"
std::atomic<int>              g_rate_limit{k_rate_limit};
std::atomic<long long>        g_clock_offset_s{0};

std::mutex& ui_mutex()
{
    static std::mutex m;
    return m;
}
PresetUi*& ui_for_testing()
{
    static PresetUi* p = nullptr;
    return p;
}
PresetUi& current_ui()
{
    std::lock_guard<std::mutex> lock(ui_mutex());
    if (PresetUi* t = ui_for_testing())
        return *t;
    return gui_preset_ui();
}

Clock::time_point now() { return Clock::now() + std::chrono::seconds(g_clock_offset_s.load()); }

bool take_rate_slot(const std::string& plugin_key, std::string& reason)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto&                       q = g_recent[plugin_key];
    const auto                  t = now();
    while (!q.empty() && t - q.front() > k_rate_window)
        q.pop_front();
    if (int(q.size()) >= g_rate_limit.load()) {
        reason = "too many preset changes in a short time; wait a few seconds";
        return false;
    }
    q.push_back(t);
    return true;
}

std::string window_key(const std::string& plugin_key, const std::string& version) { return plugin_key + "\n" + version; }

// 1 allowed, -1 refused, 0 nothing remembered (or expired).
int remembered_answer(const std::string& plugin_key, const std::string& version)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_answers.find(window_key(plugin_key, version));
    if (it == g_answers.end())
        return 0;
    if (now() >= it->second.until) {
        g_answers.erase(it);
        return 0;
    }
    return it->second.allowed ? 1 : -1;
}

void remember_answer(const std::string& plugin_key, const std::string& version, bool allowed)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_answers[window_key(plugin_key, version)] = Window{allowed, now() + k_once_window};
}

// ---- argument parsing -------------------------------------------------------------------------------

bool get_category(const nlohmann::json& args, Category& out, std::string& error)
{
    if (!args.contains("category") || !args["category"].is_string() || !parse_category(args["category"].get<std::string>(), out)) {
        error = "'category' must be \"process\", \"filament\" or \"printer\"";
        return false;
    }
    return true;
}

bool get_string(const nlohmann::json& args, const char* key, std::string& out, std::string& error, bool required)
{
    if (!args.contains(key) || args[key].is_null()) {
        if (required) {
            error = std::string("'") + key + "' is required";
            return false;
        }
        out.clear();
        return true;
    }
    if (!args[key].is_string()) {
        error = std::string("'") + key + "' must be a string";
        return false;
    }
    out = args[key].get<std::string>();
    if (out.size() > k_max_name_bytes || out.find('\0') != std::string::npos) {
        error = std::string("'") + key + "' is too long or not text";
        return false;
    }
    return true;
}

bool get_slot(const nlohmann::json& args, Category category, int& slot, std::string& error)
{
    slot = 0;
    if (!args.contains("slot_number") || args["slot_number"].is_null())
        return true;
    if (!args["slot_number"].is_number_integer()) {
        error = "'slot_number' must be an integer";
        return false;
    }
    const long long n = args["slot_number"].get<long long>();
    if (category != Category::Filament) {
        error = "slot_number is only accepted for filament";
        return false;
    }
    if (n < 1 || n > k_max_slot) {
        error = "filament slot " + std::to_string(n) + " is out of range; slot numbers are 1-based";
        return false;
    }
    slot = int(n);
    return true;
}

} // namespace

const char* category_name(Category c)
{
    switch (c) {
    case Category::Process: return "process";
    case Category::Filament: return "filament";
    case Category::Printer: return "printer";
    }
    return "process";
}

bool parse_category(const std::string& text, Category& out)
{
    if (text == "process" || text == "print") {
        out = Category::Process;
        return true;
    }
    if (text == "filament") {
        out = Category::Filament;
        return true;
    }
    if (text == "printer") {
        out = Category::Printer;
        return true;
    }
    return false;
}

std::string key_refusal(const std::string& key)
{
    if (key.empty())
        return "a setting key is required";
    if (key.size() > k_max_key_bytes)
        return "the setting key is too long";
    if (host_snapshot::is_secret_config_key(key))
        return "\"" + key + "\" holds a credential or a print-host address; plugins cannot change it";
    if (protected_keys().count(key) != 0)
        return "\"" + key + "\" cannot be changed by a plugin";
    if (const ConfigOptionDef* def = print_config_def.get(key); def != nullptr && def->is_plugin_backed())
        return "\"" + key + "\" chooses plugins; plugins cannot change it";
    return {};
}

bool validate_values(const DynamicPrintConfig&                                edited,
                     const std::vector<std::pair<std::string, std::string>>& values,
                     DynamicPrintConfig&                                      delta,
                     std::string&                                             error)
{
    if (values.empty()) {
        error = "no settings to apply";
        return false;
    }
    if (values.size() > k_max_values) {
        error = "too many settings in one commit (at most " + std::to_string(k_max_values) + ")";
        return false;
    }
    std::set<std::string> seen;
    DynamicPrintConfig    scratch(edited);
    DynamicPrintConfig    out;
    for (const auto& [key, value] : values) {
        if (std::string why = key_refusal(key); !why.empty()) {
            error = why;
            return false;
        }
        if (!seen.insert(key).second) {
            error = "setting \"" + key + "\" is set more than once in the same update";
            return false;
        }
        if (value.size() > k_max_value_bytes) {
            error = "the value of \"" + key + "\" is too long";
            return false;
        }
        const ConfigOption* before = edited.option(key);
        const ConfigOptionDef* def = edited.def() != nullptr ? edited.def()->get(key) : nullptr;
        if (before == nullptr || def == nullptr) {
            error = "unknown setting \"" + key + "\" for this preset";
            return false;
        }
        try {
            scratch.set_deserialize_strict(key, value);
        } catch (const std::exception& ex) {
            error = "invalid value for \"" + key + "\": " + ex.what();
            return false;
        }
        ConfigOption* after = scratch.option(key);
        if (after == nullptr) {
            error = "invalid value for \"" + key + "\"";
            return false;
        }
        // A numeric list of several values (one per extruder or nozzle variant) takes the same
        // number of values, or one value for all of them.
        if (is_numeric_vector(after->type())) {
            auto*       av = static_cast<ConfigOptionVectorBase*>(after);
            const auto* bv = static_cast<const ConfigOptionVectorBase*>(before);
            if (bv->size() > 1 && av->size() == 1)
                av->resize(bv->size()); // copies the one value
            else if (bv->size() > 1 && av->size() != bv->size()) {
                error = "\"" + key + "\" takes " + std::to_string(bv->size()) + " values (or one for all), not " + std::to_string(av->size());
                return false;
            }
        }
        if (std::string why = range_refusal(*def, *after); !why.empty()) {
            error = "the value of \"" + key + "\" " + why;
            return false;
        }
        out.set_key_value(key, after->clone());
    }
    delta = out;
    return true;
}

// ---- the call ------------------------------------------------------------------------------------

void set_preset_ui_for_testing(PresetUi* ui)
{
    std::lock_guard<std::mutex> lock(ui_mutex());
    ui_for_testing() = ui;
}

void set_rate_limit_for_testing(int limit) { g_rate_limit.store(limit > 0 ? limit : k_rate_limit); }

void advance_clock_for_testing(std::chrono::seconds by)
{
    if (by.count() == 0)
        g_clock_offset_s.store(0);
    else
        g_clock_offset_s.fetch_add(by.count());
}

void reset_state_for_testing()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_recent.clear();
    g_asking.clear();
    g_answers.clear();
}

PresetOutcome run_preset_call(const PresetCall& call)
{
    PresetOutcome out;
    auto          refuse = [&out](const std::string& reason) {
        out.ok    = false;
        out.error = std::string(k_refused_prefix) + reason;
        return out;
    };
    auto invalid = [&out](const std::string& reason) {
        out.ok    = false;
        out.error = std::string(k_invalid_prefix) + reason;
        return out;
    };
    auto failed = [&out](const std::string& reason) {
        out.ok    = false;
        out.error = reason;
        return out;
    };

    const bool is_begin  = call.method == k_method_begin;
    const bool is_commit = call.method == k_method_commit;
    if (!is_begin && !is_commit)
        return failed("bad " + call.method + " call: unknown method");
    if (call.plugin_key.empty())
        return failed("bad " + call.method + " call: no plugin");
    if (!call.args.is_object())
        return invalid("bad " + call.method + " call: arguments must be an object");

    // Arguments first: a malformed call never reaches a question.
    std::string arg_error;
    Category    category = Category::Process;
    if (!get_category(call.args, category, arg_error))
        return invalid(arg_error);
    int slot = 0;
    if (!get_slot(call.args, category, slot, arg_error))
        return invalid(arg_error);

    BindRequest  bind;
    ApplyRequest apply;
    std::vector<std::pair<std::string, std::string>> values;
    if (is_begin) {
        bind.category    = category;
        bind.slot_number = slot;
        if (!get_string(call.args, "preset_name", bind.preset_name, arg_error, false))
            return invalid(arg_error);
        if (category == Category::Filament && slot == 0 && !bind.preset_name.empty())
            return invalid("a filament preset_name needs a slot_number: use begin_update(slot_number, preset_name)");
    } else {
        apply.category    = category;
        apply.slot_number = slot;
        if (!get_string(call.args, "target_name", apply.target_name, arg_error, true) ||
            !get_string(call.args, "slot_snapshot", apply.slot_snapshot, arg_error, false))
            return invalid(arg_error);
        if (apply.target_name.empty())
            return invalid("'target_name' is required");
        const nlohmann::json* list = call.args.contains("values") ? &call.args["values"] : nullptr;
        if (list == nullptr || !list->is_array())
            return invalid("'values' must be a list of [key, value] pairs");
        if (list->size() > k_max_values)
            return invalid("too many settings in one commit (at most " + std::to_string(k_max_values) + ")");
        for (const nlohmann::json& kv : *list) {
            if (!kv.is_array() || kv.size() != 2 || !kv[0].is_string() || !kv[1].is_string())
                return invalid("every value must be a [key, value] pair of strings (serialized values)");
            values.emplace_back(kv[0].get<std::string>(), kv[1].get<std::string>());
            apply.keys.push_back(values.back().first);
        }
        if (values.empty())
            return invalid("no settings to apply");
        // Cheap key checks before any question: a refused key is refused, not asked about.
        for (const auto& kv : values)
            if (std::string why = key_refusal(kv.first); !why.empty())
                return refuse(why);
    }

    if (!call.may_block_on_ui)
        return refuse("presets cannot be changed from a slicing step");

    const plugin_trust::LanAccess access = plugin_trust::network_access(plugin_trust::NetworkScope::Presets, call.plugin_key, call.plugin_version);
    if (access == plugin_trust::LanAccess::Denied)
        return refuse("preset changes are turned off for this plugin; allow them again from its card in Home > Plugins");

    // Per-stage time, logged with every write (owner 2026-12-03: "taking more than a few seconds").
    using clock           = std::chrono::steady_clock;
    const auto started    = clock::now();
    auto       stage_from = started;
    std::string stages;
    auto stage = [&](const char* name) {
        const auto now = clock::now();
        stages += std::string(stages.empty() ? "" : ", ") + name + " " +
                  std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - stage_from).count()) + " ms";
        stage_from = now;
    };
    auto log_time = [&](const char* what) {
        const long long total = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - started).count();
        if (total >= k_slow_call_ms)
            BOOST_LOG_TRIVIAL(warning) << "plugin " << call.plugin_key << ": slow preset " << what << ", " << total << " ms (" << stages << ")";
        else
            BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": preset " << what << " in " << total << " ms (" << stages << ")";
    };

    PresetUi& ui = current_ui();
    const bool shown = ui.window_shown();
    stage("window check");
    if (!shown)
        return refuse("EdgeSlicer has no window to change presets in (it runs without its GUI)");

    std::string rate_reason;
    if (!take_rate_slot(call.plugin_key, rate_reason))
        return refuse(rate_reason);

    if (access != plugin_trust::LanAccess::Allowed && !call.unconfined) {
        const int remembered = remembered_answer(call.plugin_key, call.plugin_version);
        if (remembered < 0)
            return refuse("you did not allow this plugin to change your presets");
        if (remembered == 0) {
            if (call.during_load)
                return refuse("presets cannot be changed while the plugin is being loaded unless you always allow it; "
                              "do it from a script, a page or a window callback");
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (!g_asking.insert(call.plugin_key).second)
                    return refuse("EdgeSlicer is already asking about a preset change from this plugin");
            }
            struct GateEnd
            {
                const std::string& key;
                ~GateEnd()
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_asking.erase(key);
                }
            } gate_end{call.plugin_key};
            WriteQuestion q;
            q.plugin_key  = call.plugin_key;
            q.plugin_name = call.plugin_name.empty() ? call.plugin_key : call.plugin_name;
            q.category    = category;
            q.slot_number = slot;
            q.switch_to   = bind.preset_name;
            q.values      = values;
            const WriteAnswer answer = ui.ask(q);
            stage("question");
            remember_answer(call.plugin_key, call.plugin_version, answer.allow);
            if (!answer.allow) {
                BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": the user did not allow a " << category_name(category) << " preset change";
                return refuse("you did not allow this plugin to change your presets");
            }
            if (answer.always) {
                std::string trust_error;
                if (!plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, call.plugin_key, call.plugin_version, true, trust_error))
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << call.plugin_key << ": \"always allow preset changes\" not saved: " << trust_error;
            }
        }
    }

    if (is_begin) {
        const BindResult r = ui.bind(bind);
        stage("bind");
        log_time("begin_update");
        if (!r.ok)
            return failed(r.error.empty() ? std::string("the preset could not be selected") : r.error);
        out.ok    = true;
        out.value = {{"category", category_name(category)},
                     {"target_name", r.target_name},
                     {"selection_changed", r.selection_changed},
                     {"slot_number", slot > 0 ? slot : -1},
                     {"slot_assignment_changed", r.slot_assignment_changed},
                     {"slot_snapshot", r.slot_snapshot}};
        BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": bound the " << category_name(category) << " preset \"" << r.target_name
                                << "\"" << (r.selection_changed ? " (selected)" : "") << (slot > 0 ? " for slot " + std::to_string(slot) : std::string());
        return out;
    }

    // Target check, validation and apply in one trip to the UI thread.
    const ApplyResult r = ui.validate_and_apply(
        apply, [values](const DynamicPrintConfig& edited, ApplyRequest& request, std::string& error) {
            return validate_values(edited, values, request.delta, error);
        });
    stage("apply");
    log_time("commit");
    if (!r.ok && r.invalid)
        return invalid((r.error.empty() ? std::string("invalid settings") : r.error) + "; nothing was applied");
    if (!r.ok)
        return failed((r.error.empty() ? std::string("the settings could not be applied") : r.error));
    ui.notify(call.plugin_name.empty() ? call.plugin_key : call.plugin_name, apply, r);
    BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": applied " << apply.keys.size() << " setting(s) (" << r.changed
                            << " changed) to the edited " << category_name(category) << " preset \"" << apply.target_name << "\"";
    out.ok    = true;
    out.value = {{"category", category_name(category)},
                 {"target_name", apply.target_name},
                 {"slot_number", slot > 0 ? slot : -1},
                 {"keys", apply.keys},
                 {"changed", r.changed},
                 {"dirty", r.dirty},
                 {"shared_slots", r.shared_slots}};
    return out;
}

}} // namespace Slic3r::plugin_preset
