// Preset writes for plugins (owner go 2026-12-03, feat/plugins-preset-writes): plugin/PluginPresetWriteApi
// (key and value checks, secret and protected keys, batch atomicity, consent per plugin and version with
// the "Allow" window, rate limit, refused contexts) with a fake UI, and the orca.host.preset transaction
// API end to end through a real edge-plugin-host. Nothing here touches a real preset bundle, tab or
// file: the fake UI keeps an edited and a saved config per category and records what EdgeSlicer would
// have done. Only the fixture plugin written here runs.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Preset.hpp>
#include <atomic>
#include <libslic3r/PrintConfig.hpp>

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPresetWriteApi.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace pp = plugin_preset;
using json   = nlohmann::json;

namespace {

const char* const k_plugin = "PresetWrites_Unit";

DynamicPrintConfig config_of(const std::vector<std::string>& keys)
{
    DynamicPrintConfig out;
    out.apply_only(DynamicPrintConfig::full_print_config(), keys, /*ignore_nonexistent=*/true);
    return out;
}

// The edited presets of a pretend EdgeSlicer. "saved" stands for what is on disk (system or user
// preset): nothing in the API may change it.
struct FakePresetUi : pp::PresetUi
{
    std::mutex                               mutex;
    bool                                     shown  = true;
    pp::WriteAnswer                          answer{true, false};
    int                                      asked  = 0;
    std::vector<pp::WriteQuestion>           questions;
    std::map<pp::Category, std::string>      edited_name{{pp::Category::Process, "0.20mm Standard @Test"},
                                                         {pp::Category::Filament, "Generic PLA @Test"},
                                                         {pp::Category::Printer, "Test Printer 0.4 nozzle"}};
    std::map<pp::Category, DynamicPrintConfig> edited, saved;
    std::vector<std::string>                 slots{"Generic PLA @Test", "Generic PLA @Test", "Generic PETG @Test"};
    bool                                     cancel_selection = false;
    int                                      binds = 0, applies = 0, notified = 0;
    std::vector<std::string>                 applied_keys;
    // Trips to the "UI thread": every PresetUi call the core makes, except edited_config / apply
    // made from inside validate_and_apply (the GUI does those in the same trip).
    std::atomic<int>                         ui_trips{0};
    std::atomic<bool>                        in_combined{false};

    FakePresetUi()
    {
        edited[pp::Category::Process]  = config_of(Preset::print_options());
        edited[pp::Category::Filament] = config_of(Preset::filament_options());
        edited[pp::Category::Printer]  = config_of(Preset::printer_options());
        saved                          = edited;
    }

    bool window_shown() override
    {
        ++ui_trips;
        return shown;
    }

    pp::ApplyResult validate_and_apply(pp::ApplyRequest& request, const Validator& validate) override
    {
        ++ui_trips;
        in_combined = true;
        pp::ApplyResult r = pp::PresetUi::validate_and_apply(request, validate);
        in_combined = false;
        return r;
    }

    pp::WriteAnswer ask(const pp::WriteQuestion& q) override
    {
        ++ui_trips;
        std::lock_guard<std::mutex> lock(mutex);
        ++asked;
        questions.push_back(q);
        return answer;
    }

    pp::BindResult bind(const pp::BindRequest& r) override
    {
        ++ui_trips;
        std::lock_guard<std::mutex> lock(mutex);
        ++binds;
        pp::BindResult out;
        std::string    target = edited_name[r.category];
        if (r.slot_number > 0) {
            if (size_t(r.slot_number) > slots.size()) {
                out.error = std::string(pp::k_invalid_prefix) + "filament slot out of range";
                return out;
            }
            target = slots[size_t(r.slot_number) - 1];
        }
        if (!r.preset_name.empty())
            target = r.preset_name;
        if (target != edited_name[r.category]) {
            if (cancel_selection) {
                out.error = "selecting \"" + target + "\" was cancelled; nothing was changed";
                return out;
            }
            edited_name[r.category] = target;
            out.selection_changed   = true;
        }
        if (r.slot_number > 0) {
            if (slots[size_t(r.slot_number) - 1] != target) {
                slots[size_t(r.slot_number) - 1] = target;
                out.slot_assignment_changed       = true;
            }
            out.slot_snapshot = target;
        }
        out.ok          = true;
        out.target_name = target;
        return out;
    }

    bool edited_config(const pp::ApplyRequest& t, DynamicPrintConfig& out, std::string& error) override
    {
        if (!in_combined)
            ++ui_trips;
        std::lock_guard<std::mutex> lock(mutex);
        if (edited_name[t.category] != t.target_name) {
            error = "the edited preset is now \"" + edited_name[t.category] + "\"; nothing was applied";
            return false;
        }
        if (t.slot_number > 0 && slots[size_t(t.slot_number) - 1] != t.slot_snapshot) {
            error = "the slot mapping changed; nothing was applied";
            return false;
        }
        out = edited[t.category];
        return true;
    }

    pp::ApplyResult apply(const pp::ApplyRequest& r) override
    {
        if (!in_combined)
            ++ui_trips;
        std::lock_guard<std::mutex> lock(mutex);
        pp::ApplyResult out;
        ++applies;
        out.changed = int(edited[r.category].diff(r.delta).size());
        edited[r.category].apply(r.delta);
        out.dirty = !edited[r.category].diff(saved[r.category]).empty();
        for (const std::string& k : r.keys)
            applied_keys.push_back(k);
        if (r.category == pp::Category::Filament)
            for (size_t i = 0; i < slots.size(); ++i)
                if (slots[i] == r.target_name)
                    out.shared_slots.push_back(int(i) + 1);
        out.ok = true;
        return out;
    }

    void notify(const std::string&, const pp::ApplyRequest&, const pp::ApplyResult&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++notified;
    }
};

struct ScopedFakeUi
{
    FakePresetUi ui;
    ScopedFakeUi()
    {
        pp::set_preset_ui_for_testing(&ui);
        pp::reset_state_for_testing();
    }
    ~ScopedFakeUi()
    {
        pp::set_preset_ui_for_testing(nullptr);
        pp::set_rate_limit_for_testing(0);
        pp::advance_clock_for_testing(std::chrono::seconds(0));
        pp::reset_state_for_testing();
    }
};

pp::PresetCall begin_call(const std::string& category, const std::string& preset_name = "", int slot = 0, const std::string& version = "1.0")
{
    pp::PresetCall c;
    c.method         = pp::k_method_begin;
    c.plugin_key     = k_plugin;
    c.plugin_name    = "Preset Writes Unit";
    c.plugin_version = version;
    c.args           = json{{"category", category}, {"preset_name", preset_name}};
    if (slot > 0)
        c.args["slot_number"] = slot;
    return c;
}

pp::PresetCall commit_call(const std::string& category, const std::string& target, const std::vector<std::pair<std::string, std::string>>& values,
                           int slot = 0, const std::string& snapshot = "", const std::string& version = "1.0")
{
    pp::PresetCall c;
    c.method         = pp::k_method_commit;
    c.plugin_key     = k_plugin;
    c.plugin_name    = "Preset Writes Unit";
    c.plugin_version = version;
    json list        = json::array();
    for (const auto& [k, v] : values)
        list.push_back(json::array({k, v}));
    c.args = json{{"category", category}, {"target_name", target}, {"values", list}};
    if (slot > 0) {
        c.args["slot_number"]   = slot;
        c.args["slot_snapshot"] = snapshot;
    }
    return c;
}

bool refused(const pp::PresetOutcome& o) { return !o.ok && o.error.rfind(pp::k_refused_prefix, 0) == 0; }
bool invalid(const pp::PresetOutcome& o) { return !o.ok && o.error.rfind(pp::k_invalid_prefix, 0) == 0; }

void clear_trust()
{
    std::string error;
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Presets, k_plugin, error);
}

} // namespace

// ---- keys and values ------------------------------------------------------------------------------

TEST_CASE("Preset writes: secret, post-processing, identity and plugin keys are refused", "[PluginPresetWrites]")
{
    for (const char* key : {"print_host", "print_host_webui", "printhost_apikey", "printhost_password", "printhost_user", "printhost_cafile",
                            "printhost_port", "some_access_code", "cloud_token", "my_api_key", "secret_thing", "post_process", "inherits",
                            "print_settings_id", "filament_settings_id", "printer_settings_id", "printer_model", "compatible_printers",
                            "compatible_prints", "plugins", "print_plugin_config_overrides", "filament_plugin_config_overrides",
                            "printer_plugin_config_overrides", "slicing_pipeline_plugin", "bed_custom_texture", "bed_custom_model", ""}) {
        INFO(key);
        CHECK_FALSE(pp::key_refusal(key).empty());
    }
    for (const char* key : {"layer_height", "wall_loops", "filament_flow_ratio", "nozzle_temperature", "machine_start_gcode",
                            "compatible_printers_condition", "retraction_length"}) {
        INFO(key);
        CHECK(pp::key_refusal(key).empty());
    }
}

TEST_CASE("Preset writes: values are parsed strictly, range-checked and limited to the preset's own settings", "[PluginPresetWrites]")
{
    const DynamicPrintConfig process  = config_of(Preset::print_options());
    const DynamicPrintConfig filament = config_of(Preset::filament_options());
    DynamicPrintConfig       delta;
    std::string              error;

    REQUIRE(pp::validate_values(process, {{"layer_height", "0.16"}, {"wall_loops", "3"}}, delta, error));
    CHECK(delta.keys().size() == 2);
    CHECK(delta.opt_float("layer_height") == Approx(0.16));
    CHECK(delta.opt_int("wall_loops") == 3);

    // Unknown here: a filament setting in the process preset, a made-up key.
    CHECK_FALSE(pp::validate_values(process, {{"filament_flow_ratio", "0.9"}}, delta, error));
    CHECK(error.find("unknown setting") != std::string::npos);
    CHECK_FALSE(pp::validate_values(process, {{"no_such_setting_xyz", "1"}}, delta, error));
    // Not a number, out of range, twice in one batch.
    CHECK_FALSE(pp::validate_values(process, {{"layer_height", "thick"}}, delta, error));
    CHECK(error.find("invalid value") != std::string::npos);
    CHECK_FALSE(pp::validate_values(process, {{"wall_loops", "-1"}}, delta, error));
    CHECK(error.find("minimum") != std::string::npos);
    CHECK_FALSE(pp::validate_values(process, {{"wall_loops", "5000"}}, delta, error));
    CHECK(error.find("maximum") != std::string::npos);
    CHECK_FALSE(pp::validate_values(process, {{"wall_loops", "2"}, {"wall_loops", "3"}}, delta, error));
    CHECK(error.find("more than once") != std::string::npos);
    CHECK_FALSE(pp::validate_values(filament, {{"filament_flow_ratio", "2.5"}}, delta, error));
    CHECK_FALSE(pp::validate_values(process, {{"post_process", "calc.exe"}}, delta, error));
    CHECK_FALSE(pp::validate_values(process, {}, delta, error));

    // A list with one value per variant takes the same count, or one value for all of them.
    DynamicPrintConfig two = filament;
    two.option<ConfigOptionFloats>("filament_flow_ratio", true)->values = {1.0, 1.0};
    REQUIRE(pp::validate_values(two, {{"filament_flow_ratio", "0.95"}}, delta, error));
    CHECK(delta.option<ConfigOptionFloats>("filament_flow_ratio")->values == std::vector<double>{0.95, 0.95});
    REQUIRE(pp::validate_values(two, {{"filament_flow_ratio", "0.9,0.8"}}, delta, error));
    CHECK_FALSE(pp::validate_values(two, {{"filament_flow_ratio", "0.9,0.8,0.7"}}, delta, error));

    // A failed batch leaves delta as it was.
    DynamicPrintConfig kept;
    kept.set_key_value("layer_height", new ConfigOptionFloat(0.3));
    CHECK_FALSE(pp::validate_values(process, {{"layer_height", "0.1"}, {"wall_loops", "x"}}, kept, error));
    CHECK(kept.opt_float("layer_height") == Approx(0.3));
}

// ---- the call ------------------------------------------------------------------------------------

TEST_CASE("Preset writes: a commit is all or nothing and never touches the saved preset", "[PluginPresetWrites]")
{
    ScopedDataDir data_dir_guard("preset-writes-atomic");
    ScopedFakeUi  fake;
    clear_trust();

    const std::string target = fake.ui.edited_name[pp::Category::Process];
    const double      before = fake.ui.edited[pp::Category::Process].opt_float("layer_height");

    // One bad value fails the batch: nothing reaches the edited preset.
    pp::PresetOutcome o = pp::run_preset_call(commit_call("process", target, {{"layer_height", "0.12"}, {"wall_loops", "-3"}}));
    CHECK(invalid(o));
    CHECK(o.error.find("nothing was applied") != std::string::npos);
    CHECK(fake.ui.applies == 0);
    CHECK(fake.ui.edited[pp::Category::Process].opt_float("layer_height") == Approx(before));

    // A refused key in the batch: refused before any question or change.
    const int asked = fake.ui.asked;
    o               = pp::run_preset_call(commit_call("process", target, {{"layer_height", "0.12"}, {"post_process", "calc.exe"}}));
    CHECK(refused(o));
    o = pp::run_preset_call(commit_call("printer", fake.ui.edited_name[pp::Category::Printer], {{"printhost_apikey", "abc"}}));
    CHECK(refused(o));
    CHECK(fake.ui.asked == asked);
    CHECK(fake.ui.applies == 0);

    // A good batch: applied to the edited preset, the saved one unchanged, one notification.
    o = pp::run_preset_call(commit_call("process", target, {{"layer_height", "0.12"}, {"wall_loops", "4"}}));
    REQUIRE(o.ok);
    CHECK(fake.ui.applies == 1);
    CHECK(fake.ui.notified == 1);
    CHECK(o.value.value("dirty", false));
    CHECK(o.value["keys"] == json::array({"layer_height", "wall_loops"}));
    CHECK(fake.ui.edited[pp::Category::Process].opt_float("layer_height") == Approx(0.12));
    CHECK(fake.ui.saved[pp::Category::Process].opt_float("layer_height") == Approx(before));

    // The target moved on since begin_update: nothing applied.
    o = pp::run_preset_call(commit_call("process", "Some Other Process", {{"layer_height", "0.2"}}));
    CHECK_FALSE(o.ok);
    CHECK(fake.ui.applies == 1);
}

TEST_CASE("Preset writes: one update() is four trips to the UI thread, the commit one of them", "[PluginPresetWrites]")
{
    // Owner 2026-12-03: writes felt slow. A commit checks the target, validates and applies in ONE
    // trip (validate_and_apply), never edited_config + apply as separate trips; begin_update is the
    // window check plus the bind.
    ScopedDataDir data_dir_guard("preset-writes-trips");
    ScopedFakeUi  fake;
    clear_trust();
    std::string error;
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0", true, error));

    fake.ui.ui_trips = 0;
    pp::PresetOutcome b = pp::run_preset_call(begin_call("process"));
    REQUIRE(b.ok);
    CHECK(fake.ui.ui_trips == 2); // window check, bind
    fake.ui.ui_trips = 0;
    pp::PresetOutcome c = pp::run_preset_call(commit_call("process", b.value.value("target_name", std::string()), {{"layer_height", "0.16"}}));
    REQUIRE(c.ok);
    CHECK(fake.ui.ui_trips == 2); // window check, validate_and_apply
    CHECK(fake.ui.applies == 1);

    // An invalid batch is a ValueError from the same single trip, and nothing is applied.
    fake.ui.ui_trips = 0;
    c = pp::run_preset_call(commit_call("process", b.value.value("target_name", std::string()), {{"wall_loops", "-2"}}));
    CHECK(invalid(c));
    CHECK(c.error.find("nothing was applied") != std::string::npos);
    CHECK(fake.ui.ui_trips == 2);
    CHECK(fake.ui.applies == 1);
    clear_trust();
}

TEST_CASE("Preset writes: consent is asked first, Allow covers a while, Always is remembered per version and revocable",
          "[PluginPresetWrites]")
{
    ScopedDataDir data_dir_guard("preset-writes-consent");
    ScopedFakeUi  fake;
    clear_trust();

    // Don't allow (the dialog's default): refused, no selection, remembered for the window.
    fake.ui.answer      = {false, false};
    pp::PresetOutcome o = pp::run_preset_call(begin_call("filament", "Generic PETG @Test", 1));
    CHECK(refused(o));
    CHECK(fake.ui.asked == 1);
    CHECK(fake.ui.binds == 0); // asked BEFORE anything is selected
    REQUIRE_FALSE(fake.ui.questions.empty());
    CHECK(fake.ui.questions.back().switch_to == "Generic PETG @Test");
    CHECK(fake.ui.questions.back().slot_number == 1);
    o = pp::run_preset_call(begin_call("process"));
    CHECK(refused(o));
    CHECK(fake.ui.asked == 1); // no question storm

    // After the window: asked again. Allow covers the following calls (one sync of many slots).
    pp::advance_clock_for_testing(pp::k_once_window + std::chrono::seconds(1));
    fake.ui.answer = {true, false};
    for (int slot = 1; slot <= 3; ++slot) {
        o = pp::run_preset_call(begin_call("filament", "", slot));
        REQUIRE(o.ok);
        const std::string target = o.value.value("target_name", "");
        const std::string snap   = o.value.value("slot_snapshot", "");
        REQUIRE(pp::run_preset_call(commit_call("filament", target, {{"filament_flow_ratio", "0.97"}}, slot, snap)).ok);
    }
    CHECK(fake.ui.asked == 2);
    CHECK(fake.ui.applies == 3);
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0") == plugin_trust::LanAccess::Unknown);

    // Always: stored for this version, no more questions even after the window.
    pp::advance_clock_for_testing(pp::k_once_window + std::chrono::seconds(1));
    fake.ui.answer = {true, true};
    REQUIRE(pp::run_preset_call(begin_call("process")).ok);
    CHECK(fake.ui.asked == 3);
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0") == plugin_trust::LanAccess::Allowed);
    pp::advance_clock_for_testing(pp::k_once_window + std::chrono::seconds(1));
    REQUIRE(pp::run_preset_call(begin_call("process")).ok);
    CHECK(fake.ui.asked == 3);

    // A new version of the plugin asks again.
    fake.ui.answer = {true, false};
    REQUIRE(pp::run_preset_call(begin_call("process", "", 0, "2.0")).ok);
    CHECK(fake.ui.asked == 4);

    // Turned off on the card: refused without a question, also for the Allowed version.
    std::string error;
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0", false, error));
    CHECK(refused(pp::run_preset_call(begin_call("process"))));
    CHECK(fake.ui.asked == 4);
    // "Ask before changing presets" clears it: asked again.
    REQUIRE(plugin_trust::clear_network_access(plugin_trust::NetworkScope::Presets, k_plugin, error));
    pp::advance_clock_for_testing(pp::k_once_window + std::chrono::seconds(1));
    REQUIRE(pp::run_preset_call(begin_call("process")).ok);
    CHECK(fake.ui.asked == 5);
    clear_trust();
}

TEST_CASE("Preset writes: an unconfined plugin is not asked, but a turned-off card and the key checks stay",
          "[PluginPresetWrites][PluginUnconfined]")
{
    // Unsandboxed mode (design 2.5): consent is treated as given; content checks stay.
    ScopedDataDir data_dir_guard("preset-writes-unconfined");
    ScopedFakeUi  fake;
    clear_trust();

    fake.ui.answer          = {false, false}; // would refuse, if it were asked
    pp::PresetCall begin    = begin_call("process");
    begin.unconfined        = true;
    pp::PresetOutcome o     = pp::run_preset_call(begin);
    REQUIRE(o.ok);
    CHECK(fake.ui.asked == 0);
    pp::PresetCall commit = commit_call("process", o.value.value("target_name", ""), {{"layer_height", "0.16"}});
    commit.unconfined     = true;
    REQUIRE(pp::run_preset_call(commit).ok);
    CHECK(fake.ui.asked == 0);
    CHECK(fake.ui.applies == 1);
    // Nothing is stored.
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0") == plugin_trust::LanAccess::Unknown);

    // Key checks stay: a secret or post-processing key is refused in the mode too.
    pp::PresetCall secret = commit_call("process", o.value.value("target_name", ""), {{"post_process", "evil.exe"}});
    secret.unconfined     = true;
    CHECK_FALSE(pp::run_preset_call(secret).ok);

    // Turned off on the card: refused without a question.
    std::string error;
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0", false, error));
    CHECK(refused(pp::run_preset_call(begin)));
    CHECK(fake.ui.asked == 0);

    // The same plugin in the sandbox is asked.
    clear_trust();
    REQUIRE_FALSE(pp::run_preset_call(begin_call("process")).ok);
    CHECK(fake.ui.asked == 1);
    clear_trust();
}

TEST_CASE("Preset writes: refused in a slicing step, while loading, without a window, and when flooding", "[PluginPresetWrites]")
{
    ScopedDataDir data_dir_guard("preset-writes-contexts");
    ScopedFakeUi  fake;
    clear_trust();

    pp::PresetCall c  = begin_call("process");
    c.may_block_on_ui = false;
    CHECK(refused(pp::run_preset_call(c)));
    c.may_block_on_ui = true;
    c.during_load     = true;
    CHECK(refused(pp::run_preset_call(c))); // nobody is asked while a plugin loads
    fake.ui.shown = false;
    c.during_load = false;
    CHECK(refused(pp::run_preset_call(c)));
    fake.ui.shown = true;
    CHECK(fake.ui.asked == 0);

    // While loading with Always: allowed (a sync in on_load).
    std::string error;
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0", true, error));
    c.during_load = true;
    CHECK(pp::run_preset_call(c).ok);
    c.during_load = false;

    // Bad calls are ValueErrors, not refusals, and never asked about.
    CHECK(invalid(pp::run_preset_call(begin_call("toolhead"))));
    pp::PresetCall slot_on_process = begin_call("process");
    slot_on_process.args["slot_number"] = 1;
    CHECK(invalid(pp::run_preset_call(slot_on_process)));
    CHECK(invalid(pp::run_preset_call(begin_call("filament", "Generic PETG @Test")))); // a name needs a slot
    pp::PresetCall slot_zero      = begin_call("filament");
    slot_zero.args["slot_number"] = 0;
    CHECK(invalid(pp::run_preset_call(slot_zero)));
    pp::PresetCall bad_values = commit_call("process", "x", {{"layer_height", "0.2"}});
    bad_values.args["values"] = json::array({json::array({"layer_height", 0.2})});
    CHECK(invalid(pp::run_preset_call(bad_values)));

    // Rate limit: k_rate_limit calls in the window, then refused (also when always allowed).
    pp::reset_state_for_testing();
    pp::set_rate_limit_for_testing(5);
    for (int i = 0; i < 5; ++i)
        CHECK(pp::run_preset_call(c).ok);
    CHECK(refused(pp::run_preset_call(c)));
    pp::advance_clock_for_testing(pp::k_rate_window + std::chrono::seconds(1));
    CHECK(pp::run_preset_call(c).ok);
    clear_trust();
}

TEST_CASE("Preset writes: a cancelled selection and a changed slot apply nothing", "[PluginPresetWrites]")
{
    ScopedDataDir data_dir_guard("preset-writes-slots");
    ScopedFakeUi  fake;
    clear_trust();
    std::string error;
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, k_plugin, "1.0", true, error));

    fake.ui.cancel_selection = true;
    pp::PresetOutcome o      = pp::run_preset_call(begin_call("filament", "Generic PETG @Test", 1));
    CHECK_FALSE(o.ok);
    CHECK(o.error.find("cancelled") != std::string::npos);
    CHECK(fake.ui.slots[0] == "Generic PLA @Test");
    fake.ui.cancel_selection = false;

    o = pp::run_preset_call(begin_call("filament", "Generic PETG @Test", 1));
    REQUIRE(o.ok);
    CHECK(o.value.value("slot_assignment_changed", false));
    CHECK(o.value.value("selection_changed", false));
    const std::string snap = o.value.value("slot_snapshot", "");
    // Someone picks another filament for the slot before the commit.
    fake.ui.slots[0] = "Generic PLA @Test";
    o                = pp::run_preset_call(commit_call("filament", "Generic PETG @Test", {{"filament_flow_ratio", "0.9"}}, 1, snap));
    CHECK_FALSE(o.ok);
    CHECK(fake.ui.applies == 0);

    // Shared presets: every slot assigned the edited preset is reported.
    fake.ui.slots = {"Generic PETG @Test", "Generic PLA @Test", "Generic PETG @Test"};
    o             = pp::run_preset_call(commit_call("filament", "Generic PETG @Test", {{"filament_flow_ratio", "0.9"}}, 3, "Generic PETG @Test"));
    REQUIRE(o.ok);
    CHECK(o.value["shared_slots"] == json::array({1, 3}));
    clear_trust();
}

// ---- end to end through edge-plugin-host -------------------------------------------------------------

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-preset-writes-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

void write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
}

ScriptCompletion run_script(PluginManager& manager, const std::string& plugin_key, const std::string& cap)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, cap, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
    return completion;
}

// Orca's preset_transaction_demo shape, plus every refusal the plugin can meet.
const char* const PRESET_PROBE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Preset Write Probe"
# type = "script"
# ///
import json, orca

class PresetProbe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "PresetProbe"
    def execute(self):
        out = {}
        def t(name, fn):
            try:
                out[name] = repr(fn())
            except Exception as e:
                out[name] = type(e).__name__ + ": " + str(e)
        def tx_ok():
            tx = orca.host.preset.process.begin_update()
            tx.set("layer_height", "0.16")
            tx.set("wall_loops", 3)
            r = tx.commit()
            return (r.category, r.target_name, list(r.keys), r.dirty)
        t("ok", tx_ok)
        def slot():
            tx = orca.host.preset.filament.begin_update(2, "Generic PETG @Test")
            tx.set("filament_flow_ratio", "0.95")
            r = tx.commit()
            return (tx.slot_number, r.slot_assignment_changed, list(r.shared_slots))
        t("slot", slot)
        t("short", lambda: orca.host.preset.filament.update(3, "filament_flow_ratio", "0.9").keys)
        def bad():
            tx = orca.host.preset.process.begin_update()
            tx.set("layer_height", "0.2")
            tx.set("wall_loops", "-4")
            return tx.commit()
        t("bad", bad)
        t("secret", lambda: orca.host.preset.printer.update("printhost_apikey", "x"))
        t("post", lambda: orca.host.preset.process.update("post_process", "calc.exe"))
        def dup():
            tx = orca.host.preset.process.begin_update()
            tx.set("layer_height", "0.1")
            tx.set("layer_height", "0.2")
        t("dup", dup)
        t("bundles", lambda: orca.host.preset.bundles.list_ids())
        return orca.ExecutionResult.success(json.dumps(out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(PresetProbe)
)PY";

} // namespace

TEST_CASE("Preset writes: begin_update / set / commit in the helper reach EdgeSlicer's checks", "[PluginPresetWrites][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-preset-writes-hosted");
    ScopedFakeUi  fake;
    write_plugin(data_dir_guard, "PresetWrite_Probe", PRESET_PROBE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test("PresetWrite_Probe", error));
    manager.load_plugin("PresetWrite_Probe", /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load("PresetWrite_Probe", std::chrono::seconds(150), error));

    fake.ui.answer             = {true, false}; // Allow (once)
    const ScriptCompletion run = run_script(manager, "PresetWrite_Probe", "PresetProbe");
    INFO(run.error);
    REQUIRE(run.error.empty());
    INFO(run.result.message);
    const json out = json::parse(run.result.message);

    const std::string process = fake.ui.edited_name[pp::Category::Process];
    CHECK(out.value("ok", "") == "('process', '" + process + "', ['layer_height', 'wall_loops'], True)");
    CHECK(out.value("slot", "") == "(2, True, [2, 3])"); // slot 3 holds the same preset
    CHECK(out.value("short", "") == "['filament_flow_ratio']");
    CHECK(out.value("bad", "").rfind("ValueError: ", 0) == 0);
    CHECK(out.value("secret", "").rfind("PermissionError: ", 0) == 0);
    CHECK(out.value("post", "").rfind("PermissionError: ", 0) == 0);
    CHECK(out.value("dup", "").rfind("ValueError: ", 0) == 0);
    CHECK(out.value("bundles", "").find("not available") != std::string::npos);

    CHECK(fake.ui.asked == 1); // one question for the whole run
    CHECK(fake.ui.applies == 3);
    CHECK(fake.ui.edited[pp::Category::Process].opt_float("layer_height") == Approx(0.16));
    CHECK(fake.ui.edited[pp::Category::Process].opt_int("wall_loops") == 3);
    CHECK(fake.ui.saved[pp::Category::Process].opt_float("layer_height") != Approx(0.16));
    CHECK(fake.ui.slots[1] == "Generic PETG @Test");

    manager.unload_plugin("PresetWrite_Probe");
}
