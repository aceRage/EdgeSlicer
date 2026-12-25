// A printer whose start G-code sets no nozzle temperature: the slicer has to wait for the nozzle itself, and before
// the start G-code, because that G-code may already print a prime line (Folgertech, Dremel 3D45).
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <initializer_list>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

const char *START_MARK = "G28 ; start mark";

// The G-code lines up to the first layer change.
std::vector<std::string> lines_before_first_layer(std::initializer_list<ConfigBase::SetDeserializeItem> items, bool bbl = false)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "nozzle_temperature_initial_layer", "211" }, { "nozzle_temperature", "205" } });
    config.set_deserialize_strict(items);
    Print print;
    Model model;
    print.is_BBL_printer() = bbl;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    print.is_BBL_printer() = bbl;
    std::istringstream       stream(Test::gcode(print));
    std::vector<std::string> out;
    for (std::string line; std::getline(stream, line);) {
        if (line.find("LAYER_CHANGE") != std::string::npos || line.find("CHANGE_LAYER") != std::string::npos)
            return out;
        out.push_back(line);
    }
    FAIL("no layer change in the G-code");
    return out;
}

size_t count_starting(const std::vector<std::string> &lines, const std::string &prefix)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [&](const std::string &l) { return l.rfind(prefix, 0) == 0; }));
}

size_t index_starting(const std::vector<std::string> &lines, const std::string &prefix)
{
    const auto it = std::find_if(lines.begin(), lines.end(), [&](const std::string &l) { return l.rfind(prefix, 0) == 0; });
    REQUIRE(it != lines.end());
    return size_t(it - lines.begin());
}

} // namespace

TEST_CASE("The nozzle is waited for before a start G-code that primes without setting a temperature", "[GCode][StartGcodeNozzleWait]")
{
    // The start G-code of the shipped presets, and a printer that only homes (the slicer's own default start G-code).
    const auto [start, first_line, prime] = GENERATE(table<std::string, std::string, std::string>({
        std::make_tuple(std::string("G28 ; Home all axis\nG1 X0 Y5 Z0.2 F3000 ; Get ready to prime\nG92 E0 ; Reset extrusion distance\n"
                                    "G1 X250 E20 F600 ; Prime nozzle"), // Folgertech
                        std::string("G28 ; Home"), std::string("G1 X250 E20")),
        std::make_tuple(std::string("G28; home printer\nG1 Z50.00 F400; pruge line\nG1 F200 E3\nM132 X Y Z A; prepare printer\n"
                                    "M907 X100 Y100 Z50 A100"), // Dremel 3D45
                        std::string("G28; home"), std::string("G1 F200 E3")),
        std::make_tuple(std::string("G28 ; home all axes\nG1 Z5 F5000 ; lift nozzle\n"), std::string("G28 ; home"), std::string("G1 Z5")) }));
    const std::string flavor = GENERATE(std::string("marlin"), std::string("marlin2"), std::string("repetier"));
    CAPTURE(start, flavor);
    const auto lines = lines_before_first_layer({ { "gcode_flavor", flavor }, { "machine_start_gcode", start } });

    CHECK(count_starting(lines, "M104 S211") == 1);
    REQUIRE(count_starting(lines, "M109") == 1);
    const size_t wait = index_starting(lines, "M109 S211 ; set nozzle temperature and wait for it to be reached");
    CHECK(index_starting(lines, "M104 S211") < wait);
    CHECK(wait < index_starting(lines, first_line));
    CHECK(wait < index_starting(lines, prime));
}

TEST_CASE("RepRapFirmware waits with M116 before the start G-code", "[GCode][StartGcodeNozzleWait]")
{
    const auto lines = lines_before_first_layer({ { "gcode_flavor", "reprapfirmware" }, { "machine_start_gcode", START_MARK } });
    REQUIRE(count_starting(lines, "M116") == 1);
    CHECK(index_starting(lines, "G10 S211") < index_starting(lines, "M116"));
    CHECK(index_starting(lines, "M116") < index_starting(lines, START_MARK));
}

TEST_CASE("Every printing tool heats up at the same time before the first wait", "[GCode][StartGcodeNozzleWait]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        { "single_extruder_multi_material", "0" },
        { "gcode_flavor", "marlin2" },
        { "machine_start_gcode", START_MARK },
        { "nozzle_temperature_initial_layer", "211,212" },
        { "wall_filament", "1" },
        { "sparse_infill_filament", "2" },
        { "solid_infill_filament", "2" },
        { "top_surface_filament", "2" },
        { "bottom_surface_filament", "2" },
        { "enable_prime_tower", "0" },
    });
    std::istringstream       stream(Test::slice({ TestMesh::cube_20x20x20 }, config));
    std::vector<std::string> lines;
    for (std::string line; std::getline(stream, line) && line.rfind(START_MARK, 0) != 0;)
        lines.push_back(line);

    REQUIRE(count_starting(lines, "M104 S") == 2);
    REQUIRE(count_starting(lines, "M109 S") == 2);
    const size_t first_wait = index_starting(lines, "M109 S");
    CHECK(index_starting(lines, "M104 S211 T0") < first_wait);
    CHECK(index_starting(lines, "M104 S212 T1") < first_wait);
}

TEST_CASE("A start G-code that heats or waits by itself gets no extra wait", "[GCode][StartGcodeNozzleWait]")
{
    SECTION("it sets the temperature: nothing is added") {
        const std::string own = GENERATE(std::string("M109 S199"), std::string("M104 S199"), std::string("  M104 S199\nG28\nM109 S199"));
        const auto lines = lines_before_first_layer({ { "gcode_flavor", "marlin" }, { "machine_start_gcode", own + "\n" + START_MARK } });
        for (const std::string &l : lines)
            CHECK(l.find("S211") == std::string::npos);
        CHECK(count_starting(lines, "M109") == (own.find("M109") == std::string::npos ? 0 : 1));
    }
    SECTION("it waits or heats in a way the slicer can't see: M104 as before, no M109") {
        const std::string own = GENERATE(std::string("G28\nM6 T0\nM108 T0"), // Dremel 3D20 / 3D40
                                         std::string("M116"), std::string("M133 T0"), std::string("START_PRINT EXTRUDER=211 BED=60"),
                                         std::string("  print_start"), std::string("M98 P\"start.g\""), std::string("M810"));
        CAPTURE(own);
        const auto lines = lines_before_first_layer({ { "gcode_flavor", "marlin" }, { "machine_start_gcode", own + "\n" + START_MARK } });
        CHECK(count_starting(lines, "M104 S211") == 1);
        CHECK(count_starting(lines, "M109") == 0);
    }
    SECTION("comments and host commands are no macros") {
        const auto lines = lines_before_first_layer(
            { { "gcode_flavor", "marlin" }, { "machine_start_gcode", std::string("; START_PRINT\n\n@BEDLEVELVISUALIZER\n\tM117 M6 T0\nM600\n") + START_MARK } });
        CHECK(count_starting(lines, "M109 S211") == 1);
    }
}

TEST_CASE("Klipper and Bambu printers keep their nozzle temperature lines", "[GCode][StartGcodeNozzleWait]")
{
    SECTION("Klipper: the start macro heats, the slicer writes no temperature") {
        const auto lines = lines_before_first_layer({ { "gcode_flavor", "klipper" }, { "machine_start_gcode", START_MARK } });
        CHECK(count_starting(lines, "M104") == 0);
        CHECK(count_starting(lines, "M109") == 0);
    }
    SECTION("Bambu: one wait, after the start G-code") {
        const auto lines = lines_before_first_layer({ { "gcode_flavor", "marlin" }, { "machine_start_gcode", START_MARK } }, true);
        REQUIRE(count_starting(lines, "M109") == 1);
        CHECK(index_starting(lines, START_MARK) < index_starting(lines, "M109 S211"));
    }
}
