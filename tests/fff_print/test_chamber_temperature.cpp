#include <catch2/catch.hpp>

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <string>
#include <vector>

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {
// Number of G-code lines that start with `needle` (the trailing config dump repeats the start G-code
// as a comment, so a plain substring count would double-count it).
size_t count_of(const std::string& gcode, const std::string& needle)
{
    size_t n = 0;
    size_t pos = 0;
    while (pos < gcode.size()) {
        size_t eol = gcode.find('\n', pos);
        if (eol == std::string::npos)
            eol = gcode.size();
        if (gcode.compare(pos, needle.size(), needle) == 0)
            ++n;
        pos = eol + 1;
    }
    return n;
}
} // namespace

TEST_CASE("chamber_minimal_temperature is a defined filament option", "[ChamberTemperature]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    REQUIRE(config.has("chamber_minimal_temperature"));
    REQUIRE(config.option<ConfigOptionInts>("chamber_minimal_temperature")->get_at(0) == 0);

    // It is part of the filament preset, next to the target chamber temperature.
    bool in_filament_options = false;
    for (const std::string& key : Preset::filament_options())
        in_filament_options |= key == "chamber_minimal_temperature";
    REQUIRE(in_filament_options);
}

TEST_CASE("chamber_minimal_temperature is exposed to the start G-code", "[ChamberTemperature]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "chamber_minimal_temperature", "40" },
        { "machine_start_gcode", "; chamber_min=[chamber_minimal_temperature]" }
    });
    const std::string gcode = Slic3r::Test::slice({TestMesh::cube_20x20x20}, config);
    REQUIRE(gcode.find("; chamber_min=40") != std::string::npos);
}

TEST_CASE("Automatic chamber M191 is skipped when the start G-code sets the chamber temperature", "[ChamberTemperature]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "activate_chamber_temp_control", "1" },
        { "chamber_temperature", "45" }
    });

    SECTION("start G-code without M141/M191: the automatic M191 is emitted once")
    {
        config.set_deserialize_strict({ { "machine_start_gcode", "G28" } });
        const std::string gcode = Slic3r::Test::slice({TestMesh::cube_20x20x20}, config);
        REQUIRE(count_of(gcode, "M191 S45") == 1);
    }

    SECTION("start G-code with its own M191: no automatic M191")
    {
        config.set_deserialize_strict({ { "machine_start_gcode", "G28\nM191 S35" } });
        const std::string gcode = Slic3r::Test::slice({TestMesh::cube_20x20x20}, config);
        REQUIRE(count_of(gcode, "M191 S45") == 0);
        REQUIRE(count_of(gcode, "M191 S35") == 1);
    }

    SECTION("start G-code with its own M141: no automatic M191")
    {
        config.set_deserialize_strict({ { "machine_start_gcode", "G28\nM141 S35" } });
        const std::string gcode = Slic3r::Test::slice({TestMesh::cube_20x20x20}, config);
        REQUIRE(count_of(gcode, "M191 S45") == 0);
        REQUIRE(count_of(gcode, "M141 S35") == 1);
    }
}

// Chamber wait on printers without chamber control (owner, 2026-12-05): an X1C with a filament that had chamber
// temperature control switched on got "M191 S50" before its start G-code, a wait for a heater the printer does not
// have. The automatic M191 (start) and M141 S0 (end) now need support_chamber_temp_control, and Bambu printers never
// get the automatic M191 (Bambu Studio's rule: their start G-code heats and waits for the chamber).
namespace {

struct ChamberSlice
{
    std::string              gcode;
    std::vector<std::string> warnings; // SlicingChamberNoControl messages
};

ChamberSlice chamber_slice(const DynamicPrintConfig& config, bool bbl)
{
    Print print;
    Model model;
    Slic3r::Test::init_print({TriangleMesh(make_cube(20., 20., 20.))}, print, model, config);
    print.is_BBL_printer() = bbl;
    ChamberSlice out;
    out.gcode = Slic3r::Test::gcode(print);
    for (const PrintStateBase::Warning& w : print.step_state_with_warnings(psGCodeExport).warnings)
        if (w.message_id == int(PrintStateBase::SlicingChamberNoControl))
            out.warnings.push_back(w.message);
    return out;
}

DynamicPrintConfig chamber_config(bool support_chamber_control, const std::string& start_gcode)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"activate_chamber_temp_control", "1"},
        {"chamber_temperature", "50"},
        {"chamber_minimal_temperature", "45"},
        {"support_chamber_temp_control", support_chamber_control ? "1" : "0"},
        {"machine_start_gcode", start_gcode},
    });
    return config;
}

// Lines (not comments) that start with M141 or M191.
size_t chamber_commands(const std::string& gcode) { return count_of(gcode, "M141") + count_of(gcode, "M191"); }

// Position of the first line that starts with `needle`, or npos.
size_t line_pos(const std::string& gcode, const std::string& needle)
{
    if (gcode.compare(0, needle.size(), needle) == 0)
        return 0;
    const size_t p = gcode.find("\n" + needle);
    return p == std::string::npos ? p : p + 1;
}

// The chamber part of Bambu's H2D/H2S/H2C/X2D/X1E start G-code templates: heat early when the chamber target is 40
// or more (else wait for the chamber to cool), then wait for the target later on.
const char* const bambu_heater_start = "{if (overall_chamber_temperature >= 40)}\n"
                                       "M141 S[overall_chamber_temperature] ; Let Chamber begin to heat\n"
                                       "{else}\n"
                                       "M191 S0 ; wait for chamber temp\n"
                                       "{endif}\n"
                                       "G28 ; START_MARKER\n"
                                       "{if (overall_chamber_temperature >= 40)}\n"
                                       "M191 S[overall_chamber_temperature] ; wait for chamber temp\n"
                                       "{endif}\n";

} // namespace

TEST_CASE("Chamber control on, printer without chamber control: no chamber command", "[ChamberTemp]")
{
    SECTION("X1C (Bambu, support_chamber_temp_control off)")
    {
        const ChamberSlice s = chamber_slice(chamber_config(false, "G28"), true);
        CHECK(chamber_commands(s.gcode) == 0);
        REQUIRE(s.warnings.size() == 1);
        CHECK(s.warnings.front().find("50") != std::string::npos);
    }
    SECTION("Non-Bambu printer with support_chamber_temp_control off")
    {
        const ChamberSlice s = chamber_slice(chamber_config(false, "G28"), false);
        CHECK(chamber_commands(s.gcode) == 0);
        CHECK(s.warnings.size() == 1);
    }
    SECTION("Placeholders still resolve for the start G-code")
    {
        const ChamberSlice s = chamber_slice(chamber_config(false, "; chamber=[chamber_temperature] overall=[overall_chamber_temperature]"),
                                             true);
        CHECK(count_of(s.gcode, "; chamber=50 overall=50") == 1);
        CHECK(chamber_commands(s.gcode) == 0);
    }
}

TEST_CASE("Chamber control on, Bambu printer with a chamber heater: the template heats and waits", "[ChamberTemp]")
{
    SECTION("Bambu-style template: one M141 and one M191 at the target, both from the template")
    {
        const ChamberSlice s = chamber_slice(chamber_config(true, bambu_heater_start), true);
        CHECK(count_of(s.gcode, "M141 S50") == 1);
        CHECK(count_of(s.gcode, "M191 S50") == 1);
        CHECK(count_of(s.gcode, "M191 S0") == 0);
        CHECK(count_of(s.gcode, "M191 S45") == 0); // Bambu waits for the target, not the minimal temperature
        // The wait comes from the template, after the start of the start G-code.
        CHECK(line_pos(s.gcode, "M191 S50") > line_pos(s.gcode, "M141 S50"));
        CHECK(line_pos(s.gcode, "M191 S50") > line_pos(s.gcode, "G28 ; START_MARKER"));
        // The chamber heater is switched off at the end.
        CHECK(count_of(s.gcode, "M141 S0") == 1);
        CHECK(s.warnings.empty());
    }
    SECTION("Bambu printer whose start G-code sets no chamber temperature: no automatic M191 (Bambu Studio)")
    {
        const ChamberSlice s = chamber_slice(chamber_config(true, "G28"), true);
        CHECK(count_of(s.gcode, "M191") == 0);
        CHECK(count_of(s.gcode, "M141 S0") == 1);
    }
}

TEST_CASE("Chamber control on, non-Bambu printer with chamber control: unchanged", "[ChamberTemp]")
{
    SECTION("Automatic M191 before the start G-code, M141 S0 at the end")
    {
        const ChamberSlice s = chamber_slice(chamber_config(true, "G28 ; START_MARKER"), false);
        CHECK(count_of(s.gcode, "M191 S50") == 1);
        CHECK(line_pos(s.gcode, "M191 S50") < line_pos(s.gcode, "G28 ; START_MARKER"));
        CHECK(count_of(s.gcode, "M141 S0") == 1);
        CHECK(s.warnings.empty());
    }
    SECTION("Default support_chamber_temp_control is on")
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        CHECK(config.opt_bool("support_chamber_temp_control"));
    }
    SECTION("Klipper macro reading [chamber_temperature]: resolves, automatic M191 as before")
    {
        const ChamberSlice s = chamber_slice(chamber_config(true, "PRINT_START CHAMBER=[chamber_temperature]"), false);
        CHECK(count_of(s.gcode, "PRINT_START CHAMBER=50") == 1);
        CHECK(count_of(s.gcode, "M191 S50") == 1);
    }
    SECTION("Start G-code with its own M141: no automatic M191")
    {
        const ChamberSlice s = chamber_slice(chamber_config(true, "M141 S[chamber_temperature]"), false);
        CHECK(count_of(s.gcode, "M141 S50") == 1);
        CHECK(count_of(s.gcode, "M191") == 0);
    }
}

TEST_CASE("Chamber control off: no chamber command and no warning", "[ChamberTemp]")
{
    for (const bool support : {false, true})
        for (const bool bbl : {false, true}) {
            DynamicPrintConfig config = chamber_config(support, "G28");
            config.set_deserialize_strict({{"activate_chamber_temp_control", "0"}});
            const ChamberSlice s = chamber_slice(config, bbl);
            CHECK(chamber_commands(s.gcode) == 0);
            CHECK(s.warnings.empty());
        }
}
