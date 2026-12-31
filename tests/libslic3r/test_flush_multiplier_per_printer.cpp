// Edge (CC2 under-flush, 2026-12-03): the flush multiplier is per printer (printer_flush_multiplier, 1.0 by
// default; the old app-wide value, Orca's 0.3, is ignored), and printer makers' measured flushing volumes for
// colour pairs (resources/flush/printer_flush_overrides.json) replace the computed ones on their printer.
#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/FlushVolumeOverrides.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <sstream>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

const fs::path resources_root() { return fs::path(TEST_DATA_DIR) / ".." / ".." / "resources"; }

std::string read_overrides_text()
{
    boost::nowide::ifstream in((resources_root() / "flush" / "printer_flush_overrides.json").string());
    REQUIRE(in.is_open());
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

FlushVolumeOverrides::Rgb rgb(unsigned char r, unsigned char g, unsigned char b) { return {r, g, b}; }

const char *CC2 = "Elegoo Centauri Carbon 2";

} // namespace

TEST_CASE("Flush multiplier: a saved per-printer value wins, then the printer's, then 1.0", "[FlushMultiplier]")
{
    const ConfigOptionFloat printer_value(0.7);

    CHECK(PresetBundle::resolve_flush_multiplier("0.5", &printer_value) == Approx(0.5));
    CHECK(PresetBundle::resolve_flush_multiplier("", &printer_value) == Approx(0.7));
    CHECK(PresetBundle::resolve_flush_multiplier("", nullptr) == Approx(1.0));
    // A saved value is read with a decimal point whatever the locale, and a broken or out-of-range one
    // (the dialog allows [0, 3]) falls through to the printer's.
    CHECK(PresetBundle::resolve_flush_multiplier("1.25", nullptr) == Approx(1.25));
    CHECK(PresetBundle::resolve_flush_multiplier("abc", &printer_value) == Approx(0.7));
    CHECK(PresetBundle::resolve_flush_multiplier("5", &printer_value) == Approx(0.7));
    CHECK(PresetBundle::resolve_flush_multiplier("-1", nullptr) == Approx(1.0));
    // 0 is a valid choice (no flush).
    CHECK(PresetBundle::resolve_flush_multiplier("0", &printer_value) == Approx(0.0));
}

TEST_CASE("Flush multiplier: the config defaults are 1.0", "[FlushMultiplier]")
{
    const DynamicPrintConfig defaults = DynamicPrintConfig::full_print_config();
    CHECK(defaults.opt_float("flush_multiplier") == Approx(1.0));
    CHECK(defaults.opt_float("printer_flush_multiplier") == Approx(1.0));
    CHECK(std::find(Preset::printer_options().begin(), Preset::printer_options().end(), "printer_flush_multiplier") !=
          Preset::printer_options().end());
}

TEST_CASE("Flush multiplier: the old app-wide value is ignored and a dialog change is kept per printer", "[FlushMultiplier]")
{
    PresetBundle bundle;
    AppConfig    config;
    const std::string printer = bundle.printers.get_selected_preset().name;

    // Orca's old default and a user's own value alike: the [app] key no longer decides.
    for (const char *old_value : { "0.3", "0.5" }) {
        config.set("flush_multiplier", old_value);
        bundle.project_config.option<ConfigOptionFloat>("flush_multiplier", true)->value = 0.3;
        CHECK(bundle.printer_flush_multiplier(config) == Approx(1.0));
        bundle.apply_printer_flush_multiplier(config);
        CHECK(bundle.project_config.opt_float("flush_multiplier") == Approx(1.0));
    }

    // A changed multiplier is kept for this printer and comes back.
    bundle.store_printer_flush_multiplier(config, 0.6);
    CHECK(config.get_printer_setting(printer, PresetBundle::FLUSH_MULTIPLIER_PRINTER_SETTING) == "0.6");
    bundle.apply_printer_flush_multiplier(config);
    CHECK(bundle.project_config.opt_float("flush_multiplier") == Approx(0.6));

    // Setting it back to the printer's own value drops the saved change, so a vendor update reaches the printer.
    bundle.store_printer_flush_multiplier(config, 1.0);
    CHECK_FALSE(config.has_printer_setting(printer, PresetBundle::FLUSH_MULTIPLIER_PRINTER_SETTING));
    CHECK(bundle.printer_flush_multiplier(config) == Approx(1.0));
}

TEST_CASE("Flush multiplier: vendor profiles set it per printer", "[FlushMultiplier]")
{
    const std::string saved_data_dir = data_dir();
    const fs::path    scratch        = fs::temp_directory_path() / ("flush_mult_" + std::to_string(get_current_pid()));
    fs::create_directories(scratch / "datadir");
    set_data_dir((scratch / "datadir").string());

    const std::string profiles = (resources_root() / "profiles").string();
    PresetBundle      library;
    library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                          ForwardCompatibilitySubstitutionRule::EnableSilent);
    AppConfig config;

    SECTION("Elegoo Centauri Carbon 2: 1.0, written out in its profile")
    {
        PresetBundle bundle;
        bundle.load_vendor_configs_from_json(profiles, "Elegoo", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library);
        for (const char *nozzle : { "0.2", "0.4", "0.6", "0.8" }) {
            const std::string name = std::string("Elegoo Centauri Carbon 2 ") + nozzle + " nozzle";
            REQUIRE(bundle.printers.select_preset_by_name(name, true));
            CHECK(bundle.printers.get_edited_preset().config.opt_float("printer_flush_multiplier") == Approx(1.0));
            CHECK(bundle.printer_flush_multiplier(config) == Approx(1.0));
        }
    }
    SECTION("Anycubic: Kobra X 0.7, the others 1")
    {
        PresetBundle bundle;
        bundle.load_vendor_configs_from_json(profiles, "Anycubic", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library);
        REQUIRE(bundle.printers.select_preset_by_name("Anycubic Kobra X 0.4 nozzle", true));
        CHECK(bundle.printer_flush_multiplier(config) == Approx(0.7));
        // A per-printer change still wins over the vendor's value.
        bundle.store_printer_flush_multiplier(config, 0.9);
        CHECK(bundle.printer_flush_multiplier(config) == Approx(0.9));
        REQUIRE(bundle.printers.select_preset_by_name("Anycubic Kobra S1 Max 0.4 nozzle", true));
        CHECK(bundle.printer_flush_multiplier(config) == Approx(1.0));
    }
    SECTION("Creality: SPARKX i8 0.17, K3 1.3, as Creality Print")
    {
        // The four filaments meet just above the i8's nozzle, so it needs far less than the computed volume. At 1.0 a
        // black -> white change purges 568 mm3; Creality Print purges about 97.
        PresetBundle bundle;
        bundle.load_vendor_configs_from_json(profiles, "Creality", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library);
        REQUIRE(bundle.printers.select_preset_by_name("Creality SPARKX i8 0.4 nozzle", true));
        CHECK(bundle.printer_flush_multiplier(config) == Approx(0.17));
        REQUIRE(bundle.printers.select_preset_by_name("Creality K3 0.4 nozzle", true));
        CHECK(bundle.printer_flush_multiplier(config) == Approx(1.3));
    }

    set_data_dir(saved_data_dir);
    boost::system::error_code ec;
    fs::remove_all(scratch, ec);
}

TEST_CASE("CC2 flush overrides: measured volumes for snapped colour pairs", "[FlushMultiplier][FlushOverrides]")
{
    FlushVolumeOverrides table;
    REQUIRE(table.load_json(read_overrides_text()));
    REQUIRE_FALSE(table.empty());

    // The five pairs, given as the palette colours.
    CHECK(table.lookup(CC2, rgb(0xFF, 0xF2, 0x42), rgb(0xFF, 0xFF, 0xFF)) == 900); // yellow -> white
    CHECK(table.lookup(CC2, rgb(0x00, 0x00, 0x00), rgb(0xFF, 0xF2, 0x42)) == 900); // black -> yellow
    CHECK(table.lookup(CC2, rgb(0x00, 0x00, 0x00), rgb(0xFF, 0xFF, 0xFF)) == 900); // black -> white
    CHECK(table.lookup(CC2, rgb(0x00, 0x00, 0x00), rgb(0xF3, 0x2F, 0xF8)) == 900); // black -> pink purple
    CHECK(table.lookup(CC2, rgb(0x00, 0x00, 0x00), rgb(0x09, 0xCC, 0x3A)) == 810); // black -> green

    // Nearby colours snap to the same palette colours: near-black to near-white, Bambu yellow to white.
    CHECK(table.lookup(CC2, rgb(0x10, 0x10, 0x10), rgb(0xF5, 0xF5, 0xF5)) == 900);
    CHECK(table.lookup(CC2, rgb(0xF4, 0xEE, 0x2A), rgb(0xFF, 0xFF, 0xFF)) == 900);

    // Pairs the table has no number for, and the reverse direction, keep the computed volume.
    CHECK_FALSE(table.lookup(CC2, rgb(0xFF, 0xFF, 0xFF), rgb(0x00, 0x00, 0x00)).has_value());
    CHECK_FALSE(table.lookup(CC2, rgb(0xF7, 0x22, 0x21), rgb(0xFF, 0xFF, 0xFF)).has_value());
    CHECK_FALSE(table.lookup(CC2, rgb(0x00, 0x00, 0x00), rgb(0x05, 0x05, 0x05)).has_value());

    // Only on the CC2: other printers, the CC1 included, and an unknown model keep the computed volume.
    CHECK_FALSE(table.lookup("Elegoo Centauri Carbon", rgb(0, 0, 0), rgb(0xFF, 0xFF, 0xFF)).has_value());
    CHECK_FALSE(table.lookup("Bambu Lab X1 Carbon", rgb(0, 0, 0), rgb(0xFF, 0xFF, 0xFF)).has_value());
    CHECK_FALSE(table.lookup("", rgb(0, 0, 0), rgb(0xFF, 0xFF, 0xFF)).has_value());
}

TEST_CASE("CC2 flush overrides: a broken table reads as empty", "[FlushMultiplier][FlushOverrides]")
{
    FlushVolumeOverrides table;
    CHECK_FALSE(table.load_json("not json"));
    CHECK(table.empty());
    CHECK_FALSE(table.load_json(R"({"palette":[{"hex":"#FFFFFF"}],"rules":[{"printer_models":["X"],"pairs":[["#FFFFFF","nope",5]]}]})"));
    CHECK(table.empty());
    CHECK_FALSE(table.lookup("X", rgb(0, 0, 0), rgb(0xFF, 0xFF, 0xFF)).has_value());
}
