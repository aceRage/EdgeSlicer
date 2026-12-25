#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// A nozzle_temperature ("Other layers") of 0 means "keep the first layer's". At a filament change it was written as it is and
// turned the heater off. A print with 0 has to give the same commands as one with the first layer temperatures typed in.

namespace {

struct ShippedMachine
{
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament_1;
    const char *filament_2;
};

// Its change_filament_gcode heats to [new_filament_temp], and to [old_filament_temp] before the cut.
const ShippedMachine X1C{ "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", "Bambu PETG HF @BBL X1C" };
// Its change_filament_gcode heats to {temperature[next_extruder]}.
const ShippedMachine U1{ "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle",
                         "Generic PETG @U1 0.4 nozzle" };

DynamicPrintConfig shipped_config(const ShippedMachine &m, bool tower)
{
    PresetBundle &bundle = Test::vendor_bundle(m.vendor);
    REQUIRE(bundle.printers.select_preset_by_name(m.printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(m.process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(m.filament_1, true));
    bundle.filament_presets = { m.filament_1 };
    bundle.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    bundle.filament_presets = { m.filament_1, m.filament_2 };
    DynamicPrintConfig config = bundle.full_config_secure();
    config.set_deserialize_strict({ { "machine_end_gcode", "" }, { "enable_prime_tower", tower ? "1" : "0" }, { "wipe_tower_x", 160. },
                                    { "wipe_tower_y", 180. }, { "enable_support", "0" } });
    // The shipped start G-code reads nozzle_temperature by itself: this is about the filament changes. It loads the first
    // filament, which the X1C's change_filament_gcode needs.
    config.set_key_value("machine_start_gcode", new ConfigOptionString("T[initial_extruder]\n"));
    return config;
}

// Two tools without a prime tower, and a change_filament_gcode that shows every placeholder of the nozzle temperature.
DynamicPrintConfig placeholder_config(const char *first_layer, const char *other_layers)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "single_extruder_multi_material", "0" }, { "enable_prime_tower", "0" },
                                    { "nozzle_temperature_initial_layer", first_layer }, { "nozzle_temperature", other_layers } });
    config.set_key_value("change_filament_gcode",
                         new ConfigOptionString("M109 S{temperature[next_extruder]} T[next_extruder]\n"
                                                "M118 list {nozzle_temperature[next_extruder]} new [new_filament_temp] old [old_filament_temp]\n"
                                                "T[next_extruder]\n"));
    return config;
}

// A cube of each filament, 15 layers. The G-code's commands, without the comment lines (the config block holds the setting).
std::vector<std::string> slice_commands(const DynamicPrintConfig &config, bool bambu)
{
    Model model;
    for (int filament = 1; filament <= 2; ++filament) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(filament);
        object->add_volume(TriangleMesh(its_make_cube(15., 15., 3.)));
        object->config.set("extruder", filament);
        object->add_instance()->set_offset(Vec3d(60. + 40. * filament, 80., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = bambu;
    print.apply(model, config);
    print.validate();
    std::vector<std::string> commands;
    std::istringstream       in(Test::gcode(print));
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line.front() != ';')
            commands.emplace_back(line);
    }
    return commands;
}

size_t count_prefix(const std::vector<std::string> &lines, const std::string &prefix)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [&prefix](const std::string &line) { return line.rfind(prefix, 0) == 0; }));
}

void check_same(const std::vector<std::string> &zero, const std::vector<std::string> &typed)
{
    size_t i = 0;
    while (i < zero.size() && i < typed.size() && zero[i] == typed[i])
        ++i;
    INFO("first difference at command " << i << ": \"" << (i < zero.size() ? zero[i] : "") << "\" instead of \""
                                        << (i < typed.size() ? typed[i] : "") << "\"");
    CHECK(i == typed.size());
    CHECK(zero.size() == typed.size());
}

} // namespace

TEST_CASE("Filament change: a nozzle temperature of 0 keeps the first layer's, with the shipped G-code",
          "[NozzleTemperature][FilamentChange][Regression][slow]")
{
    const bool bambu = GENERATE(true, false);
    const bool tower = GENERATE(true, false);
    CAPTURE(bambu, tower);
    DynamicPrintConfig     config      = shipped_config(bambu ? X1C : U1, tower);
    const std::vector<int> first_layer = config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values;
    REQUIRE(std::none_of(first_layer.begin(), first_layer.end(), [](int t) { return t == 0; }));

    config.option<ConfigOptionInts>("nozzle_temperature")->values = first_layer;
    const std::vector<std::string> typed = slice_commands(config, bambu);
    config.option<ConfigOptionInts>("nozzle_temperature")->values.assign(first_layer.size(), 0);
    const std::vector<std::string> zero = slice_commands(config, bambu);

    // One change per layer, and the G-code waits for the new filament's temperature at each.
    CHECK(count_prefix(typed, "M109 S") > 10);
    CHECK(count_prefix(zero, "M109 S0") == 0);
    check_same(zero, typed);
}

TEST_CASE("Filament change: every nozzle temperature placeholder reads 0 as the first layer's", "[NozzleTemperature][FilamentChange][Regression]")
{
    SECTION("both filaments, also with the filaments on each other's tool") {
        const bool swapped = GENERATE(false, true);
        CAPTURE(swapped);
        auto commands = [swapped](const char *other_layers) {
            DynamicPrintConfig config = placeholder_config("205,225", other_layers);
            if (swapped)
                config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 2, 1 };
            return slice_commands(config, false);
        };
        const std::vector<std::string> zero = commands("0,0");
        CHECK(count_prefix(zero, swapped ? "M109 S205 T1" : "M109 S205 T0") > 4);
        CHECK(count_prefix(zero, swapped ? "M109 S225 T0" : "M109 S225 T1") > 4);
        CHECK(count_prefix(zero, "M118 list 205 new 205 old 225") > 4);
        CHECK(count_prefix(zero, "M118 list 225 new 225 old 205") > 4);
        check_same(zero, commands("205,225"));
    }
    SECTION("one filament: the other keeps its own temperature") {
        const std::vector<std::string> zero = slice_commands(placeholder_config("205,225", "0,235"), false);
        CHECK(count_prefix(zero, "M118 list 205 new 205 old 235") > 4);
        CHECK(count_prefix(zero, "M118 list 235 new 235 old 205") > 4);
        check_same(zero, slice_commands(placeholder_config("205,225", "205,235"), false));
    }
    SECTION("0 for the first layer too stays 0") {
        const std::vector<std::string> zero = slice_commands(placeholder_config("0,0", "0,0"), false);
        CHECK(count_prefix(zero, "M118 list 0 new 0 old 0") > 10);
    }
}
