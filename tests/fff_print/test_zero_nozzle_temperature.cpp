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

// A nozzle_temperature ("Other layers") of 0 means "keep the first layer's". Written as it is, at a filament change, in a
// custom G-code or for the pre-heating of an idle nozzle, it turns the heater off. A print with 0 has to give the same
// commands as one with the first layer temperatures typed in.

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
// Two nozzles, the idle one pre-heated for its next filament.
const ShippedMachine H2D{ "BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", "Bambu PETG HF @BBL H2D 0.4 nozzle" };
const ShippedMachine H2C{ "BBL", "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C", "Bambu PETG HF @BBL H2C" };
// One nozzle and a rack: the hotend of the next filament is pre-heated.
const ShippedMachine H3C{ "BBL", "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C", "Bambu PETG HF @BBL H3C" };
// Its filament_start_gcode heats to [nozzle_temperature], at every filament change.
const ShippedMachine K2{ "Creality", "Creality K2 0.4 nozzle", "0.20mm Standard @Creality K2 0.4 nozzle", "CR-PLA @K2-all", "CR-PETG @K2-all" };

// whole: with the shipped start and end G-code too.
DynamicPrintConfig shipped_config(const ShippedMachine &m, bool tower, bool whole = false)
{
    PresetBundle &bundle = Test::vendor_bundle(m.vendor);
    REQUIRE(bundle.printers.select_preset_by_name(m.printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(m.process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(m.filament_1, true));
    bundle.filament_presets = { m.filament_1 };
    bundle.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    bundle.filament_presets = { m.filament_1, m.filament_2 };
    DynamicPrintConfig config = bundle.full_config_secure();
    config.set_deserialize_strict({ { "enable_prime_tower", tower ? "1" : "0" }, { "wipe_tower_x", 160. }, { "wipe_tower_y", 180. },
                                    { "enable_support", "0" } });
    if (config.option<ConfigOptionFloats>("nozzle_diameter")->values.size() == 2)
        config.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" } });
    if (!whole) {
        // The shipped start G-code reads nozzle_temperature by itself: this is about the filament changes. It loads the first
        // filament, which the X1C's change_filament_gcode needs.
        config.set_key_value("machine_start_gcode", new ConfigOptionString("T[initial_extruder]\n"));
        config.set_key_value("machine_end_gcode", new ConfigOptionString(""));
    }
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
std::vector<std::string> slice_commands(const DynamicPrintConfig &config, bool bambu, const std::vector<CustomGCode::Item> &by_height = {})
{
    Model model;
    if (!by_height.empty())
        model.plates_custom_gcodes[model.curr_plate_index].gcodes = by_height;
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

size_t count_containing(const std::vector<std::string> &lines, const std::string &text)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [&text](const std::string &line) { return line.find(text) != std::string::npos; }));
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

TEST_CASE("Shipped profiles: a print with a nozzle temperature of 0 is the one with the first layer's typed in",
          "[NozzleTemperature][Regression][slow]")
{
    struct Case
    {
        const char           *name;
        const ShippedMachine *machine;
        bool                  bambu;
        bool                  pre_heats;
        // The print must have these lines (written by a custom G-code that reads nozzle_temperature), or the comparison says nothing.
        const char           *reads_it;
        size_t                at_least;
    };
    const Case c = GENERATE(Case{ "X1C", &X1C, true, false, "M109 S", 1 }, Case{ "U1", &U1, false, false, "M109 T0 S", 1 },
                            Case{ "H2D", &H2D, true, true, "M109 S", 1 }, Case{ "H2C", &H2C, true, true, "M109 S", 1 },
                            Case{ "H3C", &H3C, true, true, "M109 S", 1 }, Case{ "K2", &K2, false, false, "M104 S250", 5 });
    const bool tower = GENERATE(true, false);
    CAPTURE(c.name, tower);
    DynamicPrintConfig     config      = shipped_config(*c.machine, tower, true);
    const std::vector<int> first_layer = config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values;
    REQUIRE(std::none_of(first_layer.begin(), first_layer.end(), [](int t) { return t == 0; }));

    config.option<ConfigOptionInts>("nozzle_temperature")->values = first_layer;
    const std::vector<std::string> typed = slice_commands(config, c.bambu);
    config.option<ConfigOptionInts>("nozzle_temperature")->values.assign(first_layer.size(), 0);
    const std::vector<std::string> zero = slice_commands(config, c.bambu);

    CHECK(count_prefix(typed, c.reads_it) >= c.at_least);
    const std::string pre_heating = ";Multi extruder pre heating";
    CHECK((count_containing(typed, pre_heating) > 0) == c.pre_heats);
    CHECK(count_containing(zero, pre_heating) == count_containing(typed, pre_heating));
    // "M104 T1 S0 N0 W ;Multi extruder pre heating": the next part was printed with the heater off.
    CHECK(std::none_of(zero.begin(), zero.end(), [&pre_heating](const std::string &line) {
        return line.find(pre_heating) != std::string::npos && (line.find(" S0 ") != std::string::npos || line.find(" S-") != std::string::npos);
    }));
    check_same(zero, typed);
}

TEST_CASE("Every custom G-code reads a nozzle temperature of 0 as the first layer's", "[NozzleTemperature][Regression]")
{
    // With the filaments on each other's tool the lists are in the G-code's tool order.
    const bool swapped   = GENERATE(false, true);
    const bool by_object = GENERATE(false, true);
    CAPTURE(swapped, by_object);
    std::vector<std::string> names{ "file_start_gcode", "machine_start_gcode", "machine_end_gcode", "before_layer_change_gcode", "layer_change_gcode",
                                    "change_filament_gcode", "change_extrusion_role_gcode", "process_change_extrusion_role_gcode" };
    const std::vector<std::string> per_filament{ "filament_start_gcode", "filament_end_gcode", "filament_change_extrusion_role_gcode" };
    if (by_object)
        names.emplace_back("printing_by_object_gcode");
    else
        names.insert(names.end(), { "time_lapse_gcode", "machine_pause_gcode", "template_custom_gcode" });

    const std::string lists = " {temperature[0]} {temperature[1]} {nozzle_temperature[0]} {nozzle_temperature[1]}";
    auto commands = [&](const char *first_layer, const char *other_layers, const char *object_change = "0") {
        DynamicPrintConfig config = placeholder_config(first_layer, other_layers);
        for (const std::string &name : names)
            config.set_key_value(name, new ConfigOptionString("M118 " + name + lists + "\n"));
        config.set_key_value("change_filament_gcode", new ConfigOptionString("M118 change_filament_gcode" + lists + "\nT[next_extruder]\n"));
        config.set_key_value("machine_start_gcode", new ConfigOptionString("M118 machine_start_gcode" + lists + "\n"
                                                                           "M118 leveling {bed_leveling_nozzle_temperature} mode {print_mode_temperature}\n"));
        for (const std::string &name : per_filament)
            config.set_key_value(name, new ConfigOptionStrings(std::vector<std::string>(2, "M118 " + name + lists + " own [nozzle_temperature]\n")));
        if (swapped)
            config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 2, 1 };
        config.set_deserialize_strict({ { "obj_nozzle_temperature_delta", object_change } });
        std::vector<CustomGCode::Item> by_height;
        if (by_object)
            // The cubes stand 25 mm apart.
            config.set_deserialize_strict({ { "print_sequence", "by object" }, { "extruder_clearance_radius", "10" } });
        else
            by_height = { CustomGCode::Item{ 1., CustomGCode::PausePrint, 1, "", "" }, CustomGCode::Item{ 2., CustomGCode::Template, 1, "", "" } };
        return slice_commands(config, false, by_height);
    };

    const std::vector<std::string> zero = commands("205,225", "0,0");
    check_same(zero, commands("205,225", "205,225"));
    names.insert(names.end(), per_filament.begin(), per_filament.end());
    for (const std::string &name : names) {
        CAPTURE(name);
        const size_t written = count_prefix(zero, "M118 " + name + " ");
        CHECK(written > 0);
        CHECK(count_prefix(zero, "M118 " + name + (swapped ? " 225 205 225 205" : " 205 225 205 225")) == written);
    }
    CHECK(count_prefix(zero, "M118 leveling 0") == 0);
    CHECK(count_containing(zero, " mode 0") == 0);

    // Every object asks for 10 degrees more: that much on top of the first layer's temperature, once.
    const std::vector<std::string> raised = commands("205,225", "0,0", "10");
    check_same(raised, commands("205,225", "205,225", "10"));
    CHECK(count_prefix(raised, swapped ? "M118 layer_change_gcode 235 215 235 215" : "M118 layer_change_gcode 215 235 215 235") > 10);

    // Each filament on its own, and 0 where the first layer has 0 as well (food printers).
    check_same(commands("205,225", "0,235"), commands("205,225", "205,235"));
    const std::vector<std::string> cold = commands("0,0", "0,0");
    CHECK(count_prefix(cold, "M118 layer_change_gcode 0 0 0 0") > 10);
    CHECK(count_prefix(cold, "M118 leveling 0 mode 0") == 1);
}
