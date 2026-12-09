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
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;

// Owner report 2026-12-09: switching between the Bambu Lab H3C and the Snapmaker U1 with Polymaker "Panchroma PLA"
// selected landed on "Panchroma PLA @System" instead of "Panchroma PLA @U1". On a user copy of a system printer
// (what the owner runs) Orca's excluded_from does not hide the library "@System" preset, both share the alias
// "Panchroma PLA", and the alias match took the first by name: "@BBL H3C" < "@System" < "@U1".
// PresetBundle::update_compatible now ranks the printer's own preset first, a user preset second, "@System" last.
// These cases load this tree's real OrcaFilamentLibrary, Snapmaker and BBL profiles over a scratch data dir.

namespace {

const char *const H3C = "Bambu Lab H3C 0.4 nozzle";
const char *const U1  = "Snapmaker U1 (0.4 nozzle)";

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

void write_user_preset(const fs::path &datadir, const char *dir, const char *type, const std::string &name, const std::string &parent)
{
    const fs::path folder = datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / dir;
    fs::create_directories(folder);
    std::ofstream((folder / (name + ".json")).string(), std::ios::binary)
        << R"({"type":")" << type << R"(","name":")" << name << R"(","from":"User","version":"2.0.0.0","inherits":")" << parent
        << R"("})";
}

// User presets of the cases below.
const char *const MINE_H3C     = "Panchroma PLA @BBL H3C - Mine";  // the owner's own tuned H3C Panchroma
const char *const MINE_U1      = "Panchroma PLA @U1 - Mine";       // ... and U1 one
const char *const MINE_GENERIC = "Bambu PLA Basic @System - Mine"; // made from a generic library filament

PresetBundle &switch_bundle()
{
    static std::unique_ptr<PresetBundle> bundle = [] {
        const fs::path profiles = fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles";
        const fs::path scratch  = fs::temp_directory_path() / fs::unique_path("filswitch_%%%%-%%%%");
        const fs::path system   = scratch / PRESET_SYSTEM_DIR;
        fs::create_directories(system);
        for (const char *vendor : { PresetBundle::ORCA_FILAMENT_LIBRARY, "Snapmaker", "BBL" }) {
            fs::copy_file(profiles / (std::string(vendor) + ".json"), system / (std::string(vendor) + ".json"));
            copy_tree(profiles / vendor, system / vendor);
        }
        // User copies of both printers, as the owner runs them ("... - Copy").
        for (const char *printer : { H3C, U1 })
            write_user_preset(scratch, PRESET_PRINTER_NAME, "machine", std::string(printer) + " - Copy", printer);
        write_user_preset(scratch, PRESET_FILAMENT_NAME, "filament", MINE_H3C, "Panchroma PLA @BBL H3C");
        write_user_preset(scratch, PRESET_FILAMENT_NAME, "filament", MINE_U1, "Panchroma PLA @U1");
        write_user_preset(scratch, PRESET_FILAMENT_NAME, "filament", MINE_GENERIC, "Bambu PLA Basic @System");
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

std::string printer_name(const char *printer, bool copy) { return copy ? std::string(printer) + " - Copy" : std::string(printer); }

void select_printer(PresetBundle &b, const std::string &name, PresetSelectCompatibleType select)
{
    // The empty app config installs no printer model, and select_preset_by_name skips a hidden preset.
    Preset *preset = b.printers.find_preset(name, false);
    REQUIRE(preset != nullptr);
    preset->is_visible = true;
    REQUIRE(b.printers.select_preset_by_name(name, true));
    REQUIRE(b.printers.get_selected_preset().name == name);
    b.update_compatible(select);
}

// Every filament installed (listed) except the user presets not in `users`; then the old printer with
// `filaments` in the slots, the way the sidebar holds them before a switch.
void start_on(PresetBundle &b, const std::string &printer, const std::vector<std::string> &filaments,
              const std::vector<std::string> &users = {})
{
    for (const Preset &p : b.filaments)
        const_cast<Preset &>(p).is_visible = p.is_system || p.is_default ||
                                             std::find(users.begin(), users.end(), p.name) != users.end();
    select_printer(b, printer, PresetSelectCompatibleType::Never);
    b.filament_presets = filaments;
    REQUIRE(b.filaments.select_preset_by_name(filaments.front(), true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    for (const std::string &name : filaments) {
        const Preset *p = b.filaments.find_preset(name, false);
        REQUIRE(p != nullptr);
        REQUIRE(p->is_visible);
        REQUIRE(p->is_compatible); // a valid starting point
    }
}

// What Tab::select_preset does on a printer switch (the Filament tab hides incompatible presets: Always).
void switch_to(PresetBundle &b, const std::string &printer) { select_printer(b, printer, PresetSelectCompatibleType::Always); }

bool compatible(PresetBundle &b, const std::string &name)
{
    const Preset *p = b.filaments.find_preset(name, false);
    return p != nullptr && p->is_visible && p->is_compatible;
}

} // namespace

TEST_CASE("Filament switch: rank of a preset for a filament alias", "[FilamentSwitch][slow]")
{
    PresetBundle &b = switch_bundle();
    auto rank = [&b](const char *name, const char *alias) {
        const Preset *p = b.filaments.find_preset(name, false);
        REQUIRE(p != nullptr);
        return PresetBundle::filament_alias_rank(b.filaments, *p, alias);
    };
    using R = PresetBundle::FilamentAliasRank;
    CHECK(rank("Panchroma PLA @U1", "Panchroma PLA") == R::PrinterSpecific);
    CHECK(rank("Panchroma PLA @BBL H3C", "Panchroma PLA") == R::PrinterSpecific);
    CHECK(rank("Panchroma PLA @System", "Panchroma PLA") == R::Generic);
    CHECK(rank(MINE_U1, "Panchroma PLA") == R::UserDerived);      // no alias of its own: its parent's
    CHECK(rank(MINE_GENERIC, "Bambu PLA Basic") == R::UserDerived);
    CHECK(rank("Panchroma PLA Matte @U1", "Panchroma PLA") == R::None);
    CHECK(rank("Panchroma PLA @U1", "") == R::None);
}

TEST_CASE("Filament switch: H3C <-> U1 with Panchroma PLA keeps the printer's own preset", "[FilamentSwitch][slow]")
{
    PresetBundle &b = switch_bundle();

    // Both directions, on the owner's user copies and on the system printers, single slot and every slot.
    for (const bool copy : { true, false }) {
        const std::string h3c = printer_name(H3C, copy), u1 = printer_name(U1, copy);
        DYNAMIC_SECTION("H3C -> U1, one slot, " << (copy ? "user copies" : "system printers")) {
            start_on(b, h3c, { "Panchroma PLA @BBL H3C" });
            if (copy)
                CHECK(compatible(b, "Panchroma PLA @System")); // the cause: both share the alias here
            switch_to(b, u1);
            CHECK(b.filament_presets == std::vector<std::string>{ "Panchroma PLA @U1" });
            CHECK(b.filaments.get_edited_preset().name == "Panchroma PLA @U1");
            CHECK(b.filament_generic_fallbacks({ "Panchroma PLA @BBL H3C" }).empty());
        }
        DYNAMIC_SECTION("U1 -> H3C, one slot, " << (copy ? "user copies" : "system printers")) {
            start_on(b, u1, { "Panchroma PLA @U1" });
            switch_to(b, h3c);
            CHECK(b.filament_presets == std::vector<std::string>{ "Panchroma PLA @BBL H3C" });
            CHECK(b.filaments.get_edited_preset().name == "Panchroma PLA @BBL H3C");
        }
        DYNAMIC_SECTION("H3C -> U1 -> H3C, every slot, " << (copy ? "user copies" : "system printers")) {
            const std::vector<std::string> h3c_slots(4, "Panchroma PLA @BBL H3C");
            start_on(b, h3c, h3c_slots);
            switch_to(b, u1);
            CHECK(b.filament_presets == std::vector<std::string>(4, "Panchroma PLA @U1"));
            switch_to(b, h3c);
            CHECK(b.filament_presets == h3c_slots);
        }
    }
}

TEST_CASE("Filament switch: no printer profile, still compatible, user presets", "[FilamentSwitch][slow]")
{
    PresetBundle &b = switch_bundle();
    const std::string h3c = printer_name(H3C, true), u1 = printer_name(U1, true);

    SECTION("No U1 profile of Bambu PLA Basic: @System, with a note") {
        start_on(b, h3c, { "Bambu PLA Basic @BBL H3C" });
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>{ "Bambu PLA Basic @System" });
        const auto fallbacks = b.filament_generic_fallbacks({ "Bambu PLA Basic @BBL H3C" });
        REQUIRE(fallbacks.size() == 1);
        CHECK(fallbacks.front().slot == 0);
        CHECK(fallbacks.front().from == "Bambu PLA Basic @BBL H3C");
        CHECK(fallbacks.front().to == "Bambu PLA Basic @System");
        // ... and back. On the H3C copy @System is still compatible, so it stays (nothing moves silently);
        // the system H3C excludes it (Orca excluded_from), so that one takes its own again.
        switch_to(b, h3c);
        CHECK(b.filament_presets == std::vector<std::string>{ "Bambu PLA Basic @System" });
        switch_to(b, u1);
        switch_to(b, printer_name(H3C, false));
        CHECK(b.filament_presets == std::vector<std::string>{ "Bambu PLA Basic @BBL H3C" });
    }

    SECTION("A user preset of the filament beats the generic @System") {
        start_on(b, h3c, { "Bambu PLA Basic @BBL H3C" }, { MINE_GENERIC });
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>{ MINE_GENERIC });
        CHECK(b.filament_generic_fallbacks({ "Bambu PLA Basic @BBL H3C" }).empty());
    }

    SECTION("The printer's own system preset beats a user preset of it") {
        start_on(b, h3c, { "Panchroma PLA @BBL H3C" }, { MINE_U1 });
        REQUIRE_FALSE(compatible(b, MINE_U1));
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>{ "Panchroma PLA @U1" });
    }

    SECTION("From the owner's own H3C preset: the U1's preset of the same filament") {
        start_on(b, h3c, { MINE_H3C }, { MINE_H3C });
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>{ "Panchroma PLA @U1" });
        // A user preset that still fits stays where it is.
        start_on(b, u1, { MINE_U1 }, { MINE_U1 });
        switch_to(b, printer_name(U1, false));
        CHECK(b.filament_presets == std::vector<std::string>{ MINE_U1 });
    }

    SECTION("Still compatible: @System stays @System, nothing moves silently") {
        start_on(b, h3c, { "Panchroma PLA @System", "Panchroma PLA @System" });
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>(2, "Panchroma PLA @System"));
        CHECK(b.filament_generic_fallbacks({ "Panchroma PLA @System", "Panchroma PLA @System" }).empty());
    }

    SECTION("Every slot of a mixed set") {
        const std::vector<std::string> before = { "Panchroma PLA @BBL H3C", "Bambu PLA Basic @BBL H3C", "Panchroma PLA @System", MINE_H3C };
        start_on(b, h3c, before, { MINE_H3C });
        switch_to(b, u1);
        CHECK(b.filament_presets == std::vector<std::string>{ "Panchroma PLA @U1", "Bambu PLA Basic @System", "Panchroma PLA @System",
                                                              "Panchroma PLA @U1" });
        const auto fallbacks = b.filament_generic_fallbacks(before);
        REQUIRE(fallbacks.size() == 1);
        CHECK(fallbacks.front().slot == 1);
    }
}
