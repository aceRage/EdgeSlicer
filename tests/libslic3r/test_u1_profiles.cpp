// Snapmaker U1 profile guards, run against the shipped resources/profiles tree.
//
//  * A new install must land on the 0.4 mm U1 with 0.4 on all four heads. The Setup Wizard and the Add
//    Printer dialog enable every nozzle variant of the model and then activate "the first variant of the
//    sorted set" - which is "0.2" - unless PresetBundle::default_printer_variant picks the default.
//  * The mixed-nozzle machine "Snapmaker U1 (0.4+0.6 nozzle)" (OrcaSlicer #12824) is a real, selectable
//    variant of the model, with 0.4 on heads 1-2 and 0.6 on heads 3-4, and filaments for both sizes.
//  * Pressure advance stays OFF in the Snapmaker-brand U1 filaments added with it. A filament with its own
//    pressure advance stops the U1's dynamic flow calibration from taking effect (owner rule).

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PlaceholderParser.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

constexpr const char *U1_MODEL = "Snapmaker U1";

// The Snapmaker vendor (with OrcaFilamentLibrary behind it) loaded from this tree's resources/profiles.
// Built once: it is read-only for every case below.
struct SnapmakerTree
{
    fs::path                     scratch;
    std::unique_ptr<PresetBundle> library;
    std::unique_ptr<PresetBundle> bundle;

    SnapmakerTree()
    {
        const std::string saved_data_dir = data_dir();
        // Keep anything the loader writes (preset caches) out of the user's data directory.
        scratch = edge_test::snorca_tests_dir() / fs::unique_path("u1_profiles_%%%%%%%%");
        fs::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
        bundle = std::make_unique<PresetBundle>();
        bundle->load_vendor_configs_from_json(profiles, PresetBundle::SM_BUNDLE, PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSilent, library.get());
        // Put the data directory back now, not in the destructor: this object lives until the process exits.
        // Until then every later test would run in the scratch folder and could save it as its own "previous"
        // one, and at exit the run's folder is gone, so set_data_dir() throws out of a destructor.
        try {
            set_data_dir(saved_data_dir);
        } catch (const std::exception &) {
        }
    }
    ~SnapmakerTree()
    {
        boost::system::error_code ec;
        fs::remove_all(scratch, ec);
    }

    std::set<std::string> u1_variants() const
    {
        std::set<std::string> out;
        const auto            vit = bundle->vendors.find(PresetBundle::SM_BUNDLE);
        REQUIRE(vit != bundle->vendors.end());
        for (const VendorProfile::PrinterModel &model : vit->second.models)
            if (model.name == U1_MODEL)
                for (const VendorProfile::PrinterVariant &variant : model.variants)
                    out.insert(variant.name);
        return out;
    }

    // What the wizard writes to app_config for a model it enables: every nozzle variant.
    AppConfig wizard_enabled_u1() const
    {
        AppConfig config;
        for (const std::string &variant : u1_variants())
            config.set_variant(PresetBundle::SM_BUNDLE, U1_MODEL, variant, true);
        return config;
    }
};

SnapmakerTree &tree()
{
    static SnapmakerTree instance;
    return instance;
}

std::vector<double> nozzle_diameters(const Preset &printer)
{
    const auto *opt = printer.config.option<ConfigOptionFloats>("nozzle_diameter");
    REQUIRE(opt != nullptr);
    return opt->values;
}

} // namespace

TEST_CASE("default_printer_variant prefers the 0.4 nozzle", "[Preset][U1]")
{
    CHECK(PresetBundle::default_printer_variant({}) == "");
    CHECK(PresetBundle::default_printer_variant({ "0.2", "0.4", "0.6", "0.8" }) == "0.4");
    CHECK(PresetBundle::default_printer_variant({ "0.2", "0.4", "0.4+0.6", "0.6", "0.8" }) == "0.4");
    // No 0.4 in the set: fall back to the first one, as the pickers always did.
    CHECK(PresetBundle::default_printer_variant({ "0.2", "0.6" }) == "0.2");
    CHECK(PresetBundle::default_printer_variant({ "0.6" }) == "0.6");
    // "0.4HF" is not the plain 0.4 default.
    CHECK(PresetBundle::default_printer_variant({ "0.4HF", "0.6" }) == "0.4HF");
}

TEST_CASE("Saving the wizard with new variants activates 0.4, not the first new variant", "[Preset][U1]")
{
    const std::set<std::string> all = { "0.2", "0.4", "0.4+0.6", "0.6", "0.8" };
    // Only 0.4 was enabled before (an earlier session): the first NEW variant would be "0.2".
    CHECK(PresetBundle::variant_to_activate({ "0.4" }, all) == "0.4");
    CHECK(PresetBundle::variant_to_activate({ "0.4", "0.6" }, all) == "0.4");
    // Nothing added: the active printer is left alone.
    CHECK(PresetBundle::variant_to_activate(all, all) == "");
    // A model without 0.4 still gets its first variant.
    CHECK(PresetBundle::variant_to_activate({ "0.6" }, { "0.2", "0.6" }) == "0.2");
}

TEST_CASE("The Snapmaker U1 model offers every nozzle variant, 0.4 default among them", "[Preset][U1]")
{
    const std::set<std::string> variants = tree().u1_variants();
    for (const char *wanted : { "0.2", "0.4", "0.6", "0.8", "0.4+0.6" })
        CHECK(variants.count(wanted) == 1);
    // The sort order is what made "0.2" the activated variant.
    CHECK(*variants.begin() == "0.2");
    CHECK(PresetBundle::default_printer_variant(variants) == PresetBundle::SM_DEFAULT_PRINTER_VARIANT);
}

TEST_CASE("A new install that enables the U1 activates the 0.4 machine with four 0.4 heads", "[Preset][U1]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();

    // The wizard's choice (WebGuideDialog / WebPresetDialog / ConfigWizard::apply_config).
    const std::string variant = PresetBundle::default_printer_variant(t.u1_variants());
    REQUIRE(variant == "0.4");

    PresetBundle::PresetPreferences preferred;
    preferred.printer_model_id = U1_MODEL;
    preferred.printer_variant  = variant;
    t.bundle->load_selections(config, preferred);

    const Preset &selected = t.bundle->printers.get_selected_preset();
    CHECK(selected.name == "Snapmaker U1 (0.4 nozzle)");
    CHECK(selected.config.opt_string("printer_variant") == "0.4");
    CHECK(nozzle_diameters(selected) == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
    CHECK(nozzle_diameters(t.bundle->printers.get_edited_preset()) == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
}

TEST_CASE("The 0.2, 0.6, 0.8 and mixed U1 machines stay selectable", "[Preset][U1]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();

    struct Expect { const char *variant; const char *name; std::vector<double> nozzles; };
    const Expect expected[] = {
        { "0.2",     "Snapmaker U1 (0.2 nozzle)",     { 0.2, 0.2, 0.2, 0.2 } },
        { "0.4",     "Snapmaker U1 (0.4 nozzle)",     { 0.4, 0.4, 0.4, 0.4 } },
        { "0.6",     "Snapmaker U1 (0.6 nozzle)",     { 0.6, 0.6, 0.6, 0.6 } },
        { "0.8",     "Snapmaker U1 (0.8 nozzle)",     { 0.8, 0.8, 0.8, 0.8 } },
        { "0.4+0.6", "Snapmaker U1 (0.4+0.6 nozzle)", { 0.4, 0.4, 0.6, 0.6 } },
    };
    for (const Expect &e : expected) {
        INFO(e.variant);
        PresetBundle::PresetPreferences preferred;
        preferred.printer_model_id = U1_MODEL;
        preferred.printer_variant  = e.variant;
        t.bundle->load_selections(config, preferred);
        const Preset &selected = t.bundle->printers.get_selected_preset();
        CHECK(selected.name == e.name);
        CHECK(nozzle_diameters(selected) == e.nozzles);
        CHECK(selected.is_visible);
    }
}

TEST_CASE("The mixed U1 machine carries per-head layer limits and no High Flow", "[Preset][U1]")
{
    SnapmakerTree &t     = tree();
    const Preset  *mixed = t.bundle->printers.find_preset("Snapmaker U1 (0.4+0.6 nozzle)", false);
    REQUIRE(mixed != nullptr);
    CHECK(mixed->is_system);
    CHECK(mixed->config.opt_string("printer_model") == U1_MODEL);
    CHECK(mixed->config.opt_string("printer_variant") == "0.4+0.6");
    CHECK(supports_mixed_nozzle_diameters(mixed->config));
    CHECK(has_mixed_nozzle_diameters(mixed->config));
    const auto *min_h = mixed->config.option<ConfigOptionFloats>("min_layer_height");
    const auto *max_h = mixed->config.option<ConfigOptionFloats>("max_layer_height");
    REQUIRE(min_h != nullptr);
    REQUIRE(max_h != nullptr);
    CHECK(min_h->values == std::vector<double>{ 0.08, 0.08, 0.12, 0.12 });
    CHECK(max_h->values == std::vector<double>{ 0.32, 0.32, 0.42, 0.42 });
    // A 0.6 head cannot be High Flow here, so the machine does not advertise it.
    const auto *flow = mixed->config.option<ConfigOptionStrings>("printer_flow_support");
    CHECK((flow == nullptr || flow->values.empty() ||
           std::find(flow->values.begin(), flow->values.end(), "high_flow") == flow->values.end()));
}

namespace {

const std::vector<std::string> NEW_SNAPMAKER_U1_FILAMENTS = {
    "Snapmaker PET @U1",       "Snapmaker PETG Basic @U1",       "Snapmaker PLA @U1",
    "Snapmaker PLA Eco @U1",   "Snapmaker PLA Lite @U1",   "Snapmaker PLA Metal @U1",
    "Snapmaker TPE @U1",       "Snapmaker TPU 95A @U1",    "Snapmaker TPU High-Flow @U1",
};

const Preset &filament_preset(const char *name)
{
    const Preset *p = tree().bundle->filaments.find_preset(name, false);
    INFO(name);
    REQUIRE(p != nullptr);
    return *p;
}

} // namespace

TEST_CASE("The Snapmaker-brand U1 filaments are present, compatible with the U1 and keep pressure advance off", "[Preset][U1]")
{
    for (const std::string &name : NEW_SNAPMAKER_U1_FILAMENTS) {
        INFO(name);
        const Preset &preset = filament_preset(name.c_str());
        CHECK(preset.is_system);
        const auto *compatible = preset.config.option<ConfigOptionStrings>("compatible_printers");
        REQUIRE(compatible != nullptr);
        auto lists = [&](const char *printer) {
            return std::find(compatible->values.begin(), compatible->values.end(), printer) != compatible->values.end();
        };
        CHECK(lists("Snapmaker U1 (0.4 nozzle)"));
        CHECK(lists("Snapmaker U1 (0.4+0.6 nozzle)"));

        // Pressure advance stays OFF in every slot (standard and High Flow): a filament that carries its
        // own pressure advance stops the U1's dynamic flow calibration from taking effect.
        const auto *pa = preset.config.option<ConfigOptionBools>("enable_pressure_advance");
        REQUIRE(pa != nullptr);
        REQUIRE(!pa->values.empty());
        for (unsigned char on : pa->values)
            CHECK(on == 0);
        // ... and no pressure-advance command hides in the filament G-code.
        for (const char *key : { "filament_start_gcode", "filament_end_gcode" }) {
            const auto *gcode = preset.config.option<ConfigOptionStrings>(key);
            if (gcode == nullptr)
                continue;
            for (const std::string &g : gcode->values) {
                CHECK(g.find("PRESSURE_ADVANCE") == std::string::npos);
                CHECK(g.find("M900") == std::string::npos);
            }
        }
        const auto *adaptive = preset.config.option<ConfigOptionBools>("adaptive_pressure_advance");
        if (adaptive != nullptr)
            for (unsigned char on : adaptive->values)
                CHECK(on == 0);

        // High-Flow aware like the other 0.4 U1 filaments.
        const auto *flow = preset.config.option<ConfigOptionStrings>("filament_flow_support");
        REQUIRE(flow != nullptr);
        CHECK(flow->values == std::vector<std::string>{ "standard", "high_flow" });
    }
}

TEST_CASE("The new Snapmaker-brand U1 filaments resolve to real material settings", "[Preset][U1]")
{
    // Temperatures are integer vectors; a null option here would be a crash, so fail loudly instead.
    auto first = [](const Preset &p, const char *key) {
        const auto *opt = p.config.option<ConfigOptionInts>(key);
        REQUIRE(opt != nullptr);
        REQUIRE(!opt->values.empty());
        return double(opt->values.front());
    };
    auto type = [](const Preset &p) {
        const auto *opt = p.config.option<ConfigOptionStrings>("filament_type");
        REQUIRE(opt != nullptr);
        REQUIRE(!opt->values.empty());
        return opt->values.front();
    };

    // A thin parent chain would leave these at PrintConfig defaults (the mistake this guards against).
    CHECK(type(filament_preset("Snapmaker PLA @U1")) == "PLA");
    CHECK(type(filament_preset("Snapmaker PLA Metal @U1")) == "PLA");
    CHECK(type(filament_preset("Snapmaker PLA Lite @U1")) == "PLA");
    CHECK(type(filament_preset("Snapmaker PLA Eco @U1")) == "PLA");
    CHECK(type(filament_preset("Snapmaker PETG Basic @U1")) == "PETG");
    CHECK(type(filament_preset("Snapmaker PET @U1")) == "PET");
    CHECK(type(filament_preset("Snapmaker TPE @U1")) == "TPU");
    CHECK(type(filament_preset("Snapmaker TPU 95A @U1")) == "TPU");
    CHECK(type(filament_preset("Snapmaker TPU High-Flow @U1")) == "TPU");
    // Upstream's Snapmaker TPU base prints at 225 C (the library's generic TPU would be 240).
    CHECK(first(filament_preset("Snapmaker TPE @U1"), "nozzle_temperature") == Approx(225.));
    CHECK(first(filament_preset("Snapmaker TPU High-Flow @U1"), "nozzle_temperature") == Approx(225.));
    CHECK(first(filament_preset("Snapmaker PET @U1"), "nozzle_temperature") == Approx(278.));
    CHECK(first(filament_preset("Snapmaker PLA @U1"), "nozzle_temperature") == Approx(220.));
    CHECK(first(filament_preset("Snapmaker PETG Basic @U1"), "nozzle_temperature") == Approx(245.));
    CHECK(first(filament_preset("Snapmaker PETG Basic @U1"), "nozzle_temperature_initial_layer") >= 250.);
    // TPU High-Flow is the one that also fits the 0.6 and 0.8 machines.
    const auto *compatible = filament_preset("Snapmaker TPU High-Flow @U1").config.option<ConfigOptionStrings>("compatible_printers");
    CHECK(std::find(compatible->values.begin(), compatible->values.end(), "Snapmaker U1 (0.8 nozzle)") != compatible->values.end());
}

TEST_CASE("On the mixed U1 each head only offers filaments cut for its own nozzle", "[Preset][U1][MixedNozzle]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();
    PresetBundle::PresetPreferences preferred;
    preferred.printer_model_id = U1_MODEL;
    preferred.printer_variant  = "0.4+0.6";
    t.bundle->load_selections(config, preferred);
    REQUIRE(t.bundle->printers.get_selected_preset().name == "Snapmaker U1 (0.4+0.6 nozzle)");

    const Preset &for_06 = filament_preset("Snapmaker PLA SnapSpeed @U1 0.6 nozzle");
    const Preset &for_04 = filament_preset("Snapmaker PLA @U1");
    CHECK(filament_preset_nozzle_diameter(for_04, t.bundle->printers) == Approx(0.4));
    CHECK(filament_preset_nozzle_diameter(for_06, t.bundle->printers) == Approx(0.6));
    // Filament slots are 1-based; heads 1-2 are 0.4, heads 3-4 are 0.6.
    for (unsigned slot : { 1u, 2u }) {
        CHECK(filament_preset_fits_slot(for_04, t.bundle->printers, slot));
        CHECK_FALSE(filament_preset_fits_slot(for_06, t.bundle->printers, slot));
    }
    for (unsigned slot : { 3u, 4u }) {
        CHECK_FALSE(filament_preset_fits_slot(for_04, t.bundle->printers, slot));
        CHECK(filament_preset_fits_slot(for_06, t.bundle->printers, slot));
    }
}

TEST_CASE("The mixed U1 process is compatible with the mixed machine only and leaves the prime tower off", "[Preset][U1][MixedNozzle]")
{
    const Preset *process = tree().bundle->prints.find_preset("0.20mm Standard @Snapmaker U1 (0.4+0.6 nozzle)", false);
    REQUIRE(process != nullptr);
    const auto *compatible = process->config.option<ConfigOptionStrings>("compatible_printers");
    REQUIRE(compatible != nullptr);
    CHECK(compatible->values == std::vector<std::string>{ "Snapmaker U1 (0.4+0.6 nozzle)" });
    // Print::validate refuses a prime tower across different nozzle diameters, so the process must not
    // turn it on (a two-colour job on the mixed machine would otherwise refuse to slice).
    CHECK_FALSE(process->config.opt_bool("enable_prime_tower"));
    // Percent line widths follow each tool's own nozzle.
    CHECK(process->config.option<ConfigOptionFloatOrPercent>("outer_wall_line_width")->percent);
    // The 0.4 U1 processes do not list the mixed machine.
    const Preset *p04 = tree().bundle->prints.find_preset("0.20mm Standard @Snapmaker U1 (0.4 nozzle)", false);
    REQUIRE(p04 != nullptr);
    const auto *c04 = p04->config.option<ConfigOptionStrings>("compatible_printers");
    CHECK(std::find(c04->values.begin(), c04->values.end(), "Snapmaker U1 (0.4+0.6 nozzle)") == c04->values.end());
}

namespace {
bool is_u1_filament(const Preset &preset)
{
    if (!preset.is_system)
        return false;
    if (preset.name.find("@U1") != std::string::npos)
        return true;
    const auto *compatible = preset.config.option<ConfigOptionStrings>("compatible_printers");
    if (compatible == nullptr)
        return false;
    return std::any_of(compatible->values.begin(), compatible->values.end(),
                       [](const std::string &p) { return p.rfind("Snapmaker U1 (", 0) == 0; });
}
} // namespace

// Owner rule: a filament that carries its own pressure advance stops the U1's dynamic flow calibration from
// taking effect. The presets below are the resolved configs (inherited values included), every slot.
TEST_CASE("No U1 filament preset enables pressure advance, in any slot", "[Preset][U1]")
{
    size_t checked = 0;
    for (const Preset &preset : tree().bundle->filaments) {
        if (!is_u1_filament(preset))
            continue;
        ++checked;
        INFO(preset.name);
        const auto *pa = preset.config.option<ConfigOptionBools>("enable_pressure_advance");
        if (pa != nullptr)
            for (unsigned char on : pa->values)
                CHECK(on == 0);
        const auto *adaptive = preset.config.option<ConfigOptionBools>("adaptive_pressure_advance");
        if (adaptive != nullptr)
            for (unsigned char on : adaptive->values)
                CHECK(on == 0);
        for (const char *key : { "filament_start_gcode", "filament_end_gcode" }) {
            const auto *gcode = preset.config.option<ConfigOptionStrings>(key);
            if (gcode == nullptr)
                continue;
            for (const std::string &g : gcode->values) {
                CHECK(g.find("PRESSURE_ADVANCE") == std::string::npos);
                CHECK(g.find("M900") == std::string::npos);
            }
        }
    }
    CHECK(checked > 150);
}

TEST_CASE("Snapmaker PETG Basic keeps the old Snapmaker PETG @U1 alias on the HF preset", "[Preset][U1]")
{
    Preset *hf = tree().bundle->filaments.find_preset("Snapmaker PETG HF", false);
    REQUIRE(hf != nullptr);
    CHECK(std::find(hf->renamed_from.begin(), hf->renamed_from.end(), "Snapmaker PETG @U1") != hf->renamed_from.end());
    // The alias only works while no live preset takes the name.
    CHECK(tree().bundle->filaments.find_preset("Snapmaker PETG @U1", false) == nullptr);
    CHECK(tree().bundle->filaments.find_preset("Snapmaker PETG Basic @U1", false) != nullptr);
}

TEST_CASE("Generic PETG HF prints at 230 C on every U1 nozzle", "[Preset][U1]")
{
    for (const char *nozzle : { "0.2", "0.6", "0.8" }) {
        const std::string name = std::string("Generic PETG HF @U1 ") + nozzle + " nozzle";
        const Preset &preset = filament_preset(name.c_str());
        INFO(name);
        for (const char *key : { "nozzle_temperature", "nozzle_temperature_initial_layer" }) {
            const auto *opt = preset.config.option<ConfigOptionInts>(key);
            REQUIRE(opt != nullptr);
            for (int v : opt->values)
                CHECK(v == 230);
        }
    }
}

TEST_CASE("Asking for a nozzle size the U1 has no machine for falls back to the 0.4, not the 0.2", "[Preset][U1]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();
    PresetBundle::PresetPreferences preferred;
    preferred.printer_model_id = U1_MODEL;
    preferred.printer_variant  = "0.2";
    t.bundle->load_selections(config, preferred);
    REQUIRE(t.bundle->printers.get_selected_preset().name == "Snapmaker U1 (0.2 nozzle)");
    // The map of presets is ordered by name, so its first entry used to win: the 0.2 machine.
    const Preset *fallback = t.bundle->get_similar_printer_preset({}, "0.9");
    REQUIRE(fallback != nullptr);
    CHECK(fallback->name == "Snapmaker U1 (0.4 nozzle)");
    // A size that exists is still honoured.
    const Preset *exact = t.bundle->get_similar_printer_preset({}, "0.6");
    REQUIRE(exact != nullptr);
    CHECK(exact->name == "Snapmaker U1 (0.6 nozzle)");
}

TEST_CASE("On the mixed U1 an alias resolves to the variant for the slot's own nozzle", "[Preset][U1][MixedNozzle]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();
    PresetBundle::PresetPreferences preferred;
    preferred.printer_model_id = U1_MODEL;
    preferred.printer_variant  = "0.4+0.6";
    t.bundle->load_selections(config, preferred);
    REQUIRE(t.bundle->printers.get_selected_preset().name == "Snapmaker U1 (0.4+0.6 nozzle)");
    for (Preset &p : t.bundle->filaments)
        p.is_visible = true;
    t.bundle->update_compatible(PresetSelectCompatibleType::Never);

    // Both nozzle variants of one filament are compatible with the mixed machine and share one alias, so the
    // plain lookup returns whichever was registered first. The slot lookup picks by the slot's nozzle.
    const std::string plain = t.bundle->filaments.get_preset_name_by_alias("Snapmaker PLA SnapSpeed");
    CHECK((plain == "Snapmaker PLA SnapSpeed @U1" || plain == "Snapmaker PLA SnapSpeed @U1 0.6 nozzle"));
    for (size_t slot : { size_t(0), size_t(1) })
        CHECK(t.bundle->get_filament_name_by_alias_for_slot("Snapmaker PLA SnapSpeed", slot) == "Snapmaker PLA SnapSpeed @U1");
    for (size_t slot : { size_t(2), size_t(3) })
        CHECK(t.bundle->get_filament_name_by_alias_for_slot("Snapmaker PLA SnapSpeed", slot) == "Snapmaker PLA SnapSpeed @U1 0.6 nozzle");
    // A name that is not an alias comes back unchanged.
    CHECK(t.bundle->get_filament_name_by_alias_for_slot("Snapmaker PLA SnapSpeed @U1 0.6 nozzle", 2) == "Snapmaker PLA SnapSpeed @U1 0.6 nozzle");

    // A single-nozzle U1 behaves exactly as before: the slot makes no difference.
    preferred.printer_variant = "0.4";
    t.bundle->load_selections(config, preferred);
    for (Preset &p : t.bundle->filaments)
        p.is_visible = true;
    t.bundle->update_compatible(PresetSelectCompatibleType::Never);
    const std::string base = t.bundle->filaments.get_preset_name_by_alias("Snapmaker PLA SnapSpeed");
    for (size_t slot = 0; slot < 4; ++slot)
        CHECK(t.bundle->get_filament_name_by_alias_for_slot("Snapmaker PLA SnapSpeed", slot) == base);
}

TEST_CASE("Every U1 filament that fits the 0.4 or 0.6 machine also fits the mixed machine", "[Preset][U1][MixedNozzle]")
{
    SnapmakerTree &t = tree();
    size_t         checked = 0;
    for (const Preset &preset : t.bundle->filaments) {
        if (!preset.is_system || preset.name.find("@U1") == std::string::npos)
            continue;
        const auto *compatible = preset.config.option<ConfigOptionStrings>("compatible_printers");
        if (compatible == nullptr || compatible->values.empty())
            continue;
        const auto &v = compatible->values;
        const bool  fits_04_or_06 = std::find(v.begin(), v.end(), "Snapmaker U1 (0.4 nozzle)") != v.end() ||
                                    std::find(v.begin(), v.end(), "Snapmaker U1 (0.6 nozzle)") != v.end();
        if (!fits_04_or_06)
            continue;
        ++checked;
        INFO(preset.name);
        CHECK(std::find(v.begin(), v.end(), "Snapmaker U1 (0.4+0.6 nozzle)") != v.end());
    }
    CHECK(checked > 100);
}

// Snapmaker #876: an empty flush_volumes_matrix / flush_volumes_vector (written after a device
// filament sync) made boost::lexical_cast throw and aborted the whole preset load.
TEST_CASE("parse_flush_volume_list tolerates empty and malformed lists", "[Preset][U1][FlushVolumes]")
{
    std::vector<double> out{ 1.0 };
    CHECK_FALSE(PresetBundle::parse_flush_volume_list("", out));
    CHECK(out.empty());
    CHECK_FALSE(PresetBundle::parse_flush_volume_list("||", out));
    CHECK_FALSE(PresetBundle::parse_flush_volume_list("abc", out));

    REQUIRE(PresetBundle::parse_flush_volume_list("0|140.5||bad|280", out));
    CHECK(out == std::vector<double>{ 0., 140.5, 280. });
}

TEST_CASE("Loading selections with empty flush volumes does not throw and keeps the defaults", "[Preset][U1][FlushVolumes]")
{
    SnapmakerTree &t = tree();
    AppConfig      config = t.wizard_enabled_u1();
    PresetBundle::PresetPreferences preferred;
    preferred.printer_model_id = U1_MODEL;
    preferred.printer_variant  = "0.4";
    t.bundle->load_selections(config, preferred);
    const std::string printer = t.bundle->printers.get_selected_preset_name();
    const std::vector<double> before = t.bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values;

    config.set_printer_setting(printer, "flush_volumes_matrix", "");
    config.set_printer_setting(printer, "flush_volumes_vector", "");
    CHECK_NOTHROW(t.bundle->load_selections(config, preferred));
    CHECK_NOTHROW(t.bundle->update_selections(config));
    CHECK(t.bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values == before);

    // A well-formed list is still read (update_multi_material_filament_presets then resizes it to the
    // filament count, so only check that loading it is fine and leaves a matrix behind).
    config.set_printer_setting(printer, "flush_volumes_matrix", "0|10|20|0");
    CHECK_NOTHROW(t.bundle->update_selections(config));
    CHECK_FALSE(t.bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values.empty());
}

// Snapmaker #759 + #920: the U1 has no Cool Steel Plate (btSuperTack). It stays available only
// through support_multi_bed_types (the "ex" list), and the start G-code never branches on it.
// Edge (owner 2026-10-15): Cool Plate (btPC) is the fourth U1 plate.
TEST_CASE("The U1 plate list has its three plates plus Cool Plate and no Cool Steel Plate", "[Preset][U1][BedType]")
{
    const ConfigOptionDef *def = print_config_def.get("curr_bed_type");
    REQUIRE(def != nullptr);

    CHECK(def->enum_values_u1 == std::vector<std::string>{ "Textured PEI Plate", "High Temp Plate", "Graphic Effect Plate", "Cool Plate" });
    REQUIRE(def->enum_labels_u1.size() == def->enum_values_u1.size());
    CHECK(def->enum_labels_u1 == std::vector<std::string>{ "Textured PEI Plate", "Smooth PEI Plate", "Graphic Effect Plate", "Cool Plate" });
    for (const std::string &label : def->enum_labels_u1)
        CHECK(label != "Cool Steel Plate");

    const auto &ex = def->enum_values_ex;
    CHECK(std::find(ex.begin(), ex.end(), "Supertack Plate") != ex.end());
    CHECK(def->enum_values_ex.size() == def->enum_labels_ex.size());
    REQUIRE(def->enum_labels_ex.size() >= 6);
    CHECK(def->enum_labels_ex[0] == "Smooth Cool Plate");
    CHECK(def->enum_labels_ex[2] == "Smooth PEI Plate");
    CHECK(def->enum_labels_ex[5] == "Cool Steel Plate");
}

TEST_CASE("The U1 start G-code does not branch on the Cool Steel Plate", "[Preset][U1][BedType]")
{
    SnapmakerTree &t = tree();
    for (const char *name : { "Snapmaker U1 (0.4 nozzle)", "Snapmaker U1 (0.2 nozzle)", "Snapmaker U1 (0.6 nozzle)", "Snapmaker U1 (0.8 nozzle)" }) {
        const Preset *printer = t.bundle->printers.find_preset(name, false);
        REQUIRE(printer != nullptr);
        const std::string &start = printer->config.opt_string("machine_start_gcode");
        INFO(name);
        CHECK(start.find("Supertack") == std::string::npos);
        CHECK(start.find("Cool Steel") == std::string::npos);
    }
}

// Edge (owner 2026-10-15): Cool Plate is on the U1 list, so every @U1 PLA, PLA support, PVA and TPU
// preset can print on it at a cool-plate temperature (30-45 C), not 0 (unsupported) or 60 C.
TEST_CASE("U1 PLA, PVA and TPU presets have Cool Plate bed temperatures", "[Preset][U1][BedType]")
{
    size_t checked = 0;
    for (const Preset &preset : tree().bundle->filaments) {
        if (!preset.is_system || preset.name.find("@U1") == std::string::npos)
            continue;
        const auto *type = preset.config.option<ConfigOptionStrings>("filament_type");
        if (type == nullptr || type->values.empty())
            continue;
        const std::string &t = type->values.front();
        if (t != "PLA" && t != "PVA" && t != "TPU")
            continue;
        ++checked;
        INFO(preset.name);
        for (const char *key : { "cool_plate_temp", "cool_plate_temp_initial_layer" }) {
            const auto *temp = preset.config.option<ConfigOptionInts>(key);
            REQUIRE(temp != nullptr);
            for (int v : temp->values) {
                INFO(key);
                CHECK(v >= 30);
                CHECK(v <= 45);
            }
        }
    }
    CHECK(checked > 50);
}

TEST_CASE("The U1 model lists Generic PLA @U1 as default materials for the wizard deselect-all path", "[Preset][U1]")
{
    SnapmakerTree &t  = tree();
    const auto     vit = t.bundle->vendors.find(PresetBundle::SM_BUNDLE);
    REQUIRE(vit != t.bundle->vendors.end());
    const VendorProfile::PrinterModel *model = nullptr;
    for (const VendorProfile::PrinterModel &m : vit->second.models)
        if (m.name == U1_MODEL) {
            model = &m;
            break;
        }
    REQUIRE(model != nullptr);

    const std::vector<std::string> wanted = {
        "Generic PLA @U1 0.2 nozzle",
        "Generic PLA @U1 0.4 nozzle",
        "Generic PLA @U1 0.6 nozzle",
        "Generic PLA @U1 0.8 nozzle",
    };
    for (const std::string &name : wanted) {
        INFO(name);
        CHECK(std::find(model->default_materials.begin(), model->default_materials.end(), name) !=
              model->default_materials.end());
        const Preset *filament = t.bundle->filaments.find_preset(name, false);
        REQUIRE(filament != nullptr);
        CHECK(filament->is_system);
    }
}

TEST_CASE("Each U1 machine falls back to a compatible Generic PLA @U1 filament", "[Preset][U1]")
{
    SnapmakerTree &t = tree();

    struct Expect {
        const char               *printer;
        std::vector<std::string>  filaments;
    };
    const Expect expected[] = {
        { "Snapmaker U1 (0.2 nozzle)",     { "Generic PLA @U1 0.2 nozzle" } },
        { "Snapmaker U1 (0.4 nozzle)",     { "Generic PLA @U1 0.4 nozzle" } },
        { "Snapmaker U1 (0.6 nozzle)",     { "Generic PLA @U1 0.6 nozzle" } },
        { "Snapmaker U1 (0.8 nozzle)",     { "Generic PLA @U1 0.8 nozzle" } },
        { "Snapmaker U1 (0.4+0.6 nozzle)",
          { "Generic PLA @U1 0.4 nozzle", "Generic PLA @U1 0.4 nozzle", "Generic PLA @U1 0.6 nozzle",
            "Generic PLA @U1 0.6 nozzle" } },
    };
    for (const Expect &e : expected) {
        INFO(e.printer);
        const Preset *printer = t.bundle->printers.find_preset(e.printer, false);
        REQUIRE(printer != nullptr);
        const auto *dfp = printer->config.option<ConfigOptionStrings>("default_filament_profile");
        REQUIRE(dfp != nullptr);
        CHECK(dfp->values == e.filaments);
        for (const std::string &name : e.filaments) {
            INFO(name);
            const Preset *filament = t.bundle->filaments.find_preset(name, false);
            REQUIRE(filament != nullptr);
            const auto *compat = filament->config.option<ConfigOptionStrings>("compatible_printers");
            REQUIRE(compat != nullptr);
            CHECK(std::find(compat->values.begin(), compat->values.end(), e.printer) != compat->values.end());
        }
    }
}

TEST_CASE("U1 toolchange lift is absolute and capped by object, relative by layer", "[Preset][U1]")
{
    // Snap #958 / D-09a–c: 20261003 templates on all five U1 machines, including Edge's
    // 0.4+0.6. End G-code keeps filament_volume_type metadata. By-layer lift feed is F600.
    const char *names[] = {
        "Snapmaker U1 (0.2 nozzle)",
        "Snapmaker U1 (0.4 nozzle)",
        "Snapmaker U1 (0.6 nozzle)",
        "Snapmaker U1 (0.8 nozzle)",
        "Snapmaker U1 (0.4+0.6 nozzle)",
    };

    auto render_change = [](const Preset &preset, const char *sequence, double max_layer_z) {
        PlaceholderParser parser;
        parser.apply_config(preset.config);
        parser.set("print_sequence", sequence);
        parser.set("previous_extruder", 0);
        parser.set("next_extruder", 1);
        parser.set("layer_num", 10);
        parser.set("max_layer_z", max_layer_z);
        parser.set("max_print_height", 270);
        parser.set("z_offset", 0.0);
        parser.set("initial_tool", 0);
        parser.set("initial_extruder", 0);
        parser.set("temperature", new ConfigOptionInts({200, 200, 200, 200}));
        parser.set("first_layer_temperature", new ConfigOptionInts({210, 210, 210, 210}));
        parser.set("filament_type", std::vector<std::string>{"PLA", "PLA", "PLA", "PLA"});
        if (!parser.option("travel_speed"))
            parser.set("travel_speed", 200.0);
        // The template writes position[2]; GCode passes "position" as a writable output
        // (GCode::output_config), so it goes here rather than into the read-only parser config.
        DynamicConfig outputs;
        outputs.set_key_value("position", new ConfigOptionFloats({0., 0., 14.}));
        const auto *tmpl = preset.config.option<ConfigOptionString>("change_filament_gcode");
        REQUIRE(tmpl != nullptr);
        return parser.process(tmpl->value, 0, nullptr, &outputs, nullptr);
    };

    auto render_end = [](const Preset &preset, double max_layer_z) {
        PlaceholderParser parser;
        parser.apply_config(preset.config);
        parser.set("print_sequence", "by object");
        parser.set("layer_num", 10);
        parser.set("max_layer_z", max_layer_z);
        parser.set("max_print_height", 270);
        parser.set("z_offset", 0.0);
        parser.set("filament_volume_type_list", new ConfigOptionString("Standard,Standard")); // set by GCode at export
        const auto *tmpl = preset.config.option<ConfigOptionString>("machine_end_gcode");
        REQUIRE(tmpl != nullptr);
        return parser.process(tmpl->value);
    };

    for (const char *name : names) {
        const Preset *preset = tree().bundle->printers.find_preset(name, false);
        REQUIRE(preset != nullptr);
        INFO(name);
        const auto *change = preset->config.option<ConfigOptionString>("change_filament_gcode");
        const auto *end    = preset->config.option<ConfigOptionString>("machine_end_gcode");
        REQUIRE(change != nullptr);
        REQUIRE(end != nullptr);
        CHECK(change->value.find("20261003") != std::string::npos);
        CHECK(end->value.find("20261003") != std::string::npos);
        CHECK(end->value.find("filament_volume_type = {filament_volume_type_list}") != std::string::npos);
        CHECK(change->value.find("G90\nG1 Z\" + move_z + \" F600") != std::string::npos);
        CHECK(change->value.find("G91\nG1 Z\" + move_z + \" F600\nG90") != std::string::npos);
        CHECK(change->value.find("move_z = max_print_height;") != std::string::npos);
        CHECK(end->value.find("local move_z = 0.0;") != std::string::npos);
        CHECK(change->value.find("F1800") == std::string::npos);
        CHECK(end->value.find("max_layer_z+2") == std::string::npos);

        const std::string by_object = render_change(*preset, "by object", 25.12);
        CHECK(by_object.find("G90\nG1 Z27.12 F600") != std::string::npos);
        CHECK(by_object.find("G91\nG1 Z") == std::string::npos);

        const std::string by_layer = render_change(*preset, "by layer", 25.12);
        CHECK(by_layer.find("G91\nG1 Z1.5 F600\nG90") != std::string::npos);

        const std::string capped = render_change(*preset, "by object", 269.0);
        CHECK(capped.find("G1 Z270 F600") != std::string::npos);

        const std::string end_g = render_end(*preset, 25.12);
        CHECK(end_g.find("G1 Z27.12 F600") != std::string::npos);
        CHECK(end_g.find("G1 Z27 F600") == std::string::npos);
    }
}
