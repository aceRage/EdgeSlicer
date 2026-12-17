#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <fstream>
#include <memory>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;

// Generic filament dedupe: the sidebar filament lists and Apply All leave out an OrcaFilamentLibrary
// "@System" filament when the active printer has its own system preset of the same filament
// (PresetBundle::shadowed_generic_filaments). These cases load this tree's real OrcaFilamentLibrary,
// Snapmaker and BBL profiles the way the app does (load_presets over a scratch data dir).

namespace {

void copy_tree(const fs::path &from, const fs::path &to)
{
    fs::create_directories(to);
    for (fs::recursive_directory_iterator it(from), end; it != end; ++it) {
        const fs::path rel = fs::relative(it->path(), from);
        if (fs::is_directory(it->path()))
            fs::create_directories(to / rel);
        else
            fs::copy_file(it->path(), to / rel, fs::copy_option::overwrite_if_exists);
    }
}

const char *const k_printers[] = { "Snapmaker U1 (0.4 nozzle)", "Bambu Lab H2C 0.4 nozzle", "Bambu Lab X1 Carbon 0.4 nozzle" };

// A user printer saved from a system one, what the owner runs ("Snapmaker U1 (0.4 nozzle) - Copy").
void write_user_printer(const fs::path &datadir, const std::string &parent)
{
    const fs::path folder = datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / PRESET_PRINTER_NAME;
    fs::create_directories(folder);
    const std::string name = parent + " - Copy";
    std::ofstream((folder / (name + ".json")).string(), std::ios::binary)
        << R"({"type":"machine","name":")" << name << R"(","from":"User","version":"2.0.0.0","inherits":")" << parent << R"("})";
}

PresetBundle &dupes_bundle()
{
    static std::unique_ptr<PresetBundle> bundle = [] {
        const fs::path profiles = fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles";
        const fs::path scratch  = fs::temp_directory_path() / fs::unique_path("fildupes_%%%%-%%%%");
        const fs::path system   = scratch / PRESET_SYSTEM_DIR;
        fs::create_directories(system);
        for (const char *vendor : { PresetBundle::ORCA_FILAMENT_LIBRARY, "Snapmaker", "BBL" }) {
            fs::copy_file(profiles / (std::string(vendor) + ".json"), system / (std::string(vendor) + ".json"));
            copy_tree(profiles / vendor, system / vendor);
        }
        for (const char *printer : k_printers)
            write_user_printer(scratch, printer);
        const std::string saved = data_dir();
        set_data_dir(scratch.string());
        auto      b = std::make_unique<PresetBundle>();
        AppConfig app_config;
        b->load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        set_data_dir(saved);
        boost::system::error_code ec;
        fs::remove_all(scratch, ec);
        return b;
    }();
    return *bundle;
}

// Selects `printer` (a system printer) or, with `copy`, its user copy. Every filament is listed
// (installed) unless a case hides one.
void select_printer(PresetBundle &b, const std::string &printer, bool copy)
{
    for (const Preset &p : b.filaments)
        const_cast<Preset &>(p).is_visible = true;
    const std::string name = copy ? printer + " - Copy" : printer;
    // The empty app config installs no printer model, and select_preset_by_name skips a hidden preset.
    Preset *preset = b.printers.find_preset(name, false);
    REQUIRE(preset != nullptr);
    preset->is_visible = true;
    REQUIRE(b.printers.select_preset_by_name(name, true));
    REQUIRE(b.printers.get_selected_preset().name == name);
    REQUIRE(b.printers.get_selected_preset().is_system == !copy);
    REQUIRE(b.printers.get_selected_preset().is_system == !copy);
    b.update_compatible(PresetSelectCompatibleType::Never);
}

std::vector<unsigned int> all_slots(PresetBundle &b)
{
    const auto *nd = b.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    std::vector<unsigned int> ids;
    for (size_t i = 0; nd != nullptr && i < nd->values.size(); ++i)
        ids.push_back(unsigned(i + 1));
    return ids;
}

bool listed(const PresetBundle &b, const std::string &name)
{
    const Preset *p = const_cast<PresetCollection &>(b.filaments).find_preset(name, false);
    return p != nullptr && p->is_visible && p->is_compatible;
}

} // namespace

TEST_CASE("Generic filament dupes: the matching rule", "[FilamentDupes]")
{
    auto make = [](const std::string &name, const std::string &vendor, const std::string &type) {
        Preset p(Preset::TYPE_FILAMENT, name);
        p.alias = name.substr(0, name.find(" @"));
        p.config.set_key_value("filament_vendor", new ConfigOptionStrings({ vendor }));
        p.config.set_key_value("filament_type", new ConfigOptionStrings({ type }));
        return p;
    };
    const Preset cf     = make("Fiberon PA12-CF @System", "Polymaker", "PA-CF");
    const Preset cf10   = make("Fiberon PA12-CF10 @BBL H2C", "Polymaker", "PA-CF");
    const Preset other  = make("Fiberon PA12-CF10 @BBL H2C", "Other", "PA-CF");
    const Preset pla    = make("PolyLite PLA @System", "Polymaker", "PLA");
    const Preset plapro = make("PolyLite PLA Pro @U1", "Polymaker", "PLA");
    const Preset same   = make("PolyLite PLA @U1", "Polymaker", "PLA");
    CHECK(PresetBundle::generic_filament_matches(cf, cf10));         // digits-only suffix, same vendor + type
    CHECK_FALSE(PresetBundle::generic_filament_matches(cf, other));  // another vendor
    CHECK_FALSE(PresetBundle::generic_filament_matches(cf10, cf));   // never the other way round
    CHECK_FALSE(PresetBundle::generic_filament_matches(pla, plapro)); // " Pro" is another product
    CHECK(PresetBundle::generic_filament_matches(pla, same));         // same alias
}

TEST_CASE("Generic filament dupes: real U1, H2C and X1C profiles", "[FilamentDupes][slow]")
{
    PresetBundle &b = dupes_bundle();

    const Preset *cope_generic = b.filaments.find_preset("Panchroma CoPE @System", false);
    const Preset *cf_generic   = b.filaments.find_preset("Fiberon PA12-CF @System", false);
    REQUIRE(cope_generic != nullptr);
    REQUIRE(cf_generic != nullptr);
    CHECK(PresetBundle::is_generic_library_filament(*cope_generic));
    REQUIRE(b.filaments.find_preset("Panchroma CoPE @U1", false) != nullptr);
    CHECK_FALSE(PresetBundle::is_generic_library_filament(*b.filaments.find_preset("Panchroma CoPE @U1", false)));

    SECTION("U1 user copy: Panchroma CoPE @System is hidden behind @U1, per slot and in Apply All") {
        select_printer(b, "Snapmaker U1 (0.4 nozzle)", true);
        // Orca's excluded_from only knows the system printer's name, so on a copy both are listed today.
        REQUIRE(listed(b, "Panchroma CoPE @System"));
        REQUIRE(listed(b, "Panchroma CoPE @U1"));
        const auto per_slot  = b.shadowed_generic_filaments({ 1 });
        const auto apply_all = b.shadowed_generic_filaments(all_slots(b));
        CHECK(all_slots(b).size() == 4);
        CHECK(per_slot.count("Panchroma CoPE @System") == 1);
        CHECK(per_slot.count("Fiberon PA12-CF @System") == 1); // "Fiberon PA12-CF10 @U1"
        CHECK(apply_all == per_slot);                            // one rule for both lists
        WARN("U1 user copy: " << per_slot.size() << " generic filaments hidden");
        // The one sidebar row "Panchroma CoPE" picks the printer's own preset; off, the old first-sorted one.
        CHECK(b.get_filament_name_by_alias_for_slot("Panchroma CoPE", 0) == "Panchroma CoPE @U1");
        CHECK(b.get_filament_name_by_alias_for_slot("Panchroma CoPE", 0, false) == "Panchroma CoPE @System");
        // A generic with no printer counterpart stays; Generic PLA has the U1's own "Generic PLA".
        REQUIRE(listed(b, "Generic PHA @System"));
        CHECK(per_slot.count("Generic PHA @System") == 0);
    }

    SECTION("U1 system printer: the fibre-percentage renames are new, exact aliases were already incompatible") {
        select_printer(b, "Snapmaker U1 (0.4 nozzle)", false);
        CHECK_FALSE(listed(b, "Panchroma CoPE @System")); // Orca excluded_from (unchanged)
        const auto hidden = b.shadowed_generic_filaments(all_slots(b));
        CHECK(hidden.count("Fiberon PA12-CF @System") == 1);
        CHECK(hidden.count("Fiberon PA6-CF @System") == 1);
        WARN("U1 system printer: " << hidden.size() << " generic filaments hidden");
    }

    SECTION("H2C: Fiberon PA12-CF @System is hidden behind Fiberon PA12-CF10 @BBL H2C") {
        select_printer(b, "Bambu Lab H2C 0.4 nozzle", false);
        REQUIRE(listed(b, "Fiberon PA12-CF @System"));
        REQUIRE(listed(b, "Fiberon PA12-CF10 @BBL H2C"));
        const auto hidden = b.shadowed_generic_filaments(all_slots(b));
        CHECK(hidden.count("Fiberon PA12-CF @System") == 1);
        CHECK(hidden == b.shadowed_generic_filaments({ 1 }));
        WARN("H2C: " << hidden.size() << " generic filaments hidden");
        select_printer(b, "Bambu Lab H2C 0.4 nozzle", true);
        WARN("H2C user copy: " << b.shadowed_generic_filaments(all_slots(b)).size() << " generic filaments hidden");
    }

    SECTION("X1C") {
        select_printer(b, "Bambu Lab X1 Carbon 0.4 nozzle", false);
        WARN("X1C: " << b.shadowed_generic_filaments(all_slots(b)).size() << " generic filaments hidden");
        select_printer(b, "Bambu Lab X1 Carbon 0.4 nozzle", true);
        const auto hidden = b.shadowed_generic_filaments(all_slots(b));
        CHECK(hidden.count("Fiberon PA12-CF @System") == 1); // "Fiberon PA12-CF @BBL X1C", same alias
        WARN("X1C user copy: " << hidden.size() << " generic filaments hidden");
    }

    SECTION("The generic stays when the printer's own preset is not installed") {
        select_printer(b, "Bambu Lab H2C 0.4 nozzle", false);
        const_cast<Preset *>(b.filaments.find_preset("Fiberon PA12-CF10 @BBL H2C", false))->is_visible = false;
        CHECK(b.shadowed_generic_filaments({ 1 }).count("Fiberon PA12-CF @System") == 0);
    }

    SECTION("A user preset made from the generic is never hidden") {
        Preset user = *cope_generic;
        user.name      = "Panchroma CoPE @System - mine";
        user.is_system = false;
        CHECK_FALSE(PresetBundle::is_generic_library_filament(user));
    }
}
