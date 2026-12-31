#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "gcode_tool_walk.hpp"
#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// No tool pushes filament before it has reached its print temperature. Ooze prevention parks a tool at its filament's idle
// temperature, or its print temperature + standby_temperature_delta; with a delta of 0 nothing heated it again, so a parked
// tool was picked up and printed cold unless the printer's own change G-code waits. And the priming lines at the start of
// the print went by tool_change_temprature_wait, although the tool pushes filament right after its first pick-up.

namespace {

struct Machine
{
    const char *name;
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament;
};

const Machine MACHINES[] = {
    // Its change G-code waits for the temperature itself, and tool_change_temprature_wait is off.
    { "Snapmaker U1", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle" },
    // These leave the wait to the slicer.
    { "Flashforge Creator 5", "Flashforge", "Flashforge Creator 5 0.4 nozzle", "0.20mm Standard @FF C5", "Flashforge Generic PLA" },
    { "WonderMaker ZR Ultra", "WonderMaker", "WonderMaker ZR Ultra 0.4 nozzle", "0.20mm Standard @WonderMaker ZR Ultra", "WonderMaker PLA Basic" },
    // Its change G-code waits as the U1's does, tool_change_temprature_wait is on.
    { "Prusa XL 5T", "Prusa", "Prusa XL 5T 0.4 nozzle", "0.20mm Speed @Prusa XL 5T 0.4", "Prusa Generic PLA @XL 5T" },
};

PresetBundle &bundle_for(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    std::unique_ptr<PresetBundle>                              &bundle = bundles[vendor];
    if (! bundle) {
        const std::string             saved_data_dir = data_dir();
        const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("coldtool_%%%%-%%%%");
        boost::filesystem::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        if (! library) {
            library = std::make_unique<PresetBundle>();
            library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                                   ForwardCompatibilitySubstitutionRule::EnableSilent);
        }
        bundle = std::make_unique<PresetBundle>();
        bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                              library.get());
        set_data_dir(saved_data_dir);
    }
    return *bundle;
}

constexpr int FIRST_LAYER_TEMPERATURE = 230;
constexpr int PRINT_TEMPERATURE       = 215;

// Three filaments, ooze prevention and the prime tower on.
DynamicPrintConfig machine_config(const Machine &m)
{
    PresetBundle &b = bundle_for(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    b.set_num_filaments(3u, std::vector<std::string>{ "#E01919", "#1943E0", "#19E043" });
    b.filament_presets = std::vector<std::string>(3, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "ooze_prevention", "1" },
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", "40" },
        { "wipe_tower_y", "180" },
        { "nozzle_temperature_initial_layer", "230,230,230" },
        { "nozzle_temperature", "215,215,215" },
    });
    return cfg;
}

std::string slice_three_cubes(const DynamicPrintConfig &cfg)
{
    Model model;
    Print print;
    print.is_BBL_printer() = false;
    for (int i = 0; i < 3; ++ i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(make_cube(15., 15., 2.));
        object->volumes.front()->name = object->name;
        object->config.set("extruder", i + 1);
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(90. + 30. * i, 120., 0.));
        object->ensure_on_bed();
    }
    print.apply(model, cfg);
    REQUIRE(print.validate().string == "");
    return Test::gcode(print);
}

// A tool may pre-cool before the retraction of its change, but not below Klipper's default min_extrude_temp.
int needed_temperature(const Test::ToolWalkExtrusion &e)
{
    return e.e < 0. ? 170 : e.priming ? FIRST_LAYER_TEMPERATURE : PRINT_TEMPERATURE;
}

bool primes(const std::vector<Test::ToolWalkExtrusion> &walk)
{
    for (const Test::ToolWalkExtrusion &e : walk)
        if (e.priming)
            return true;
    return false;
}

size_t count_tools(const std::vector<Test::ToolWalkExtrusion> &walk)
{
    std::map<int, bool> tools;
    for (const Test::ToolWalkExtrusion &e : walk)
        if (e.tool >= 0)
            tools[e.tool] = true;
    return tools.size();
}

// The most M109 lines for one tool and temperature between two extrusions, after the start G-code.
size_t most_waits_in_a_row(const std::string &gcode)
{
    std::istringstream          stream(gcode);
    std::map<std::string, size_t> waits;
    size_t                      most    = 0;
    bool                        started = false;
    for (std::string line; std::getline(stream, line);) {
        if (line.rfind(";LAYER_CHANGE", 0) == 0)
            started = true;
        const std::string command = line.substr(0, line.find(';'));
        double            e       = 0.;
        if (command.rfind("G1 ", 0) == 0 && Test::tool_walk_word(command, 'E', e) && e > 0.)
            waits.clear();
        else if (started && command.rfind("M109 ", 0) == 0) {
            double tool = -1., temperature = 0.;
            Test::tool_walk_word(command, 'T', tool);
            Test::tool_walk_word(command, 'S', temperature);
            most = std::max(most, ++ waits[std::to_string(int(tool)) + " " + std::to_string(int(temperature))]);
        }
    }
    return most;
}

} // namespace

TEST_CASE("Ooze prevention heats a parked tool before it prints, whatever the temperature variation", "[OozePrevention][ToolWalk][slow]")
{
    struct Case { const char *name; const char *delta; const char *idle; };
    const Case cases[] = { { "variation -60", "-60", "0,0,0" }, { "variation 0", "0", "0,0,0" }, { "variation 0, idle temperature", "0", "150,150,150" } };
    for (const Machine &m : MACHINES)
        for (const Case &c : cases)
            for (const bool priming : { false, true }) {
                DYNAMIC_SECTION(m.name << ", " << c.name << (priming ? ", primed at the start" : "")) {
                    DynamicPrintConfig cfg = machine_config(m);
                    cfg.set_deserialize_strict({
                        { "standby_temperature_delta", c.delta },
                        { "idle_temperature", c.idle },
                        { "single_extruder_multi_material_priming", priming ? "1" : "0" },
                    });
                    const std::string                          gcode = slice_three_cubes(cfg);
                    const std::vector<Test::ToolWalkExtrusion> walk  = Test::walk_tools(gcode, 3);
                    REQUIRE(count_tools(walk) == 3);
                    CHECK(primes(walk) == priming);
                    CHECK(Test::cold_tool_report(walk, needed_temperature) == "");
                    // A change G-code that waits by itself is not waited for twice.
                    if (std::string(c.delta) == "0")
                        CHECK(most_waits_in_a_row(gcode) == 1);
                }
            }
}

TEST_CASE("A tool that is waited for at the prime tower does not retract on its way there", "[OozePrevention][WaitForTemp][ToolWalk]")
{
    // The Creator 5 changes tools where the head is and goes in through the gap in the tower's wall. That travel retracted
    // the new tool on its first use, before the wait beside the tower.
    const Machine &m = MACHINES[1];
    DynamicPrintConfig cfg = machine_config(m);
    REQUIRE(cfg.opt_bool("wipe_tower_wall_gap"));
    cfg.set_deserialize_strict({ { "wait_for_temp_on_wipe_tower", "1" } });
    const std::string                          gcode = slice_three_cubes(cfg);
    const std::vector<Test::ToolWalkExtrusion> walk  = Test::walk_tools(gcode, 3);
    REQUIRE(gcode.find("_WAIT_FOR_TEMP_ON_WIPE_TOWER") != std::string::npos);
    REQUIRE(count_tools(walk) == 3);
    CHECK(Test::cold_tool_report(walk, needed_temperature) == "");
}

TEST_CASE("Priming waits for each tool when the printer's change G-code does not", "[OozePrevention][ToolWalk]")
{
    // The U1 turns tool_change_temprature_wait off because its own change G-code waits. Without that G-code the tool was
    // only told its temperature and primed at once.
    DynamicPrintConfig cfg = machine_config(MACHINES[0]);
    cfg.set_deserialize_strict({ { "single_extruder_multi_material_priming", "1" }, { "change_filament_gcode", "T[next_extruder]" } });
    REQUIRE_FALSE(cfg.opt_bool("tool_change_temprature_wait"));
    std::vector<Test::ToolWalkExtrusion> walk = Test::walk_tools(slice_three_cubes(cfg), 3);
    REQUIRE(primes(walk));
    walk.erase(std::remove_if(walk.begin(), walk.end(), [](const Test::ToolWalkExtrusion &e) { return ! e.priming; }), walk.end());
    CHECK(Test::cold_tool_report(walk, needed_temperature) == "");
}
