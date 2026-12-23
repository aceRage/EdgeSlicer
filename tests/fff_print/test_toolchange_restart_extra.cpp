// "Extra length on restart" of a tool change (retract_restart_extra_toolchange): what the first extrusion after the
// change is primed with on top of the tool change's retraction. The slices below are read back line by line: between two
// printed lines of a nozzle the filament must come back exactly, plus that extra length after a tool change.

#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

enum class Tower { None, Type1, Type2 };

struct Options
{
    bool                shared_nozzle = false; // single_extruder_multi_material
    Tower               tower         = Tower::None;
    bool                by_object     = false;
    bool                relative_e    = true;
    bool                firmware      = false; // use_firmware_retraction
    bool                wipe          = true;
    double              retraction    = 0.8;
    double              toolchange    = 3.;           // retract_length_toolchange
    double              travel_extra  = 0.;           // retract_restart_extra
    std::vector<double> extra         = { -0.8, 0.5 }; // retract_restart_extra_toolchange per filament
};

// One 20 mm wide box (two of them by object): walls with filament 1, infill with filament 2, so several changes per layer.
std::string slice_two_filaments(const Options &o)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values                = { 1.75, 1.75 };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values                  = { 0.4, 0.4 };
    config.option<ConfigOptionStrings>("filament_colour")->values                 = { "#FF0000", "#00FF00" };
    config.option<ConfigOptionFloats>("retraction_length")->values                = { o.retraction, o.retraction };
    config.option<ConfigOptionFloats>("retract_length_toolchange")->values        = { o.toolchange, o.toolchange };
    config.option<ConfigOptionFloats>("retract_restart_extra")->values            = { o.travel_extra, o.travel_extra };
    config.option<ConfigOptionFloats>("retract_restart_extra_toolchange")->values = o.extra;
    config.option<ConfigOptionFloats>("z_hop")->values                            = { 0.4, 0.4 };
    config.option<ConfigOptionBools>("wipe")->values                              = std::vector<unsigned char>(2, o.wipe);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value      = o.shared_nozzle;
    config.option<ConfigOptionBool>("use_firmware_retraction")->value             = o.firmware;
    config.option<ConfigOptionBool>("enable_prime_tower")->value                  = o.tower != Tower::None;
    config.set_deserialize_strict({
        { "printable_area",                         "0x0,200x0,200x200,0x200" },
        { "gcode_flavor",                           "marlin2" },
        { "use_relative_e_distances",               o.relative_e ? "1" : "0" },
        { "enable_arc_fitting",                     "0" },
        { "skirt_loops",                            0 },
        { "brim_type",                              "no_brim" },
        { "machine_start_gcode",                    "" },
        { "machine_end_gcode",                      "" },
        { "layer_change_gcode",                     "" },
        { "before_layer_change_gcode",              o.relative_e ? "G92 E0" : "" },
        { "change_filament_gcode",                  "G1 X150 Y190 F12000\nT[next_extruder]" },
        { "single_extruder_multi_material_priming", "0" },
        { "enable_filament_ramming",                "0" },
        { "purge_in_prime_tower",                   "0" },
        { "wipe_tower_type",                        o.tower == Tower::Type1 ? "type1" : "type2" },
        { "layer_height",                           "0.2" },
        { "initial_layer_print_height",             "0.2" },
        { "sparse_infill_density",                  "20%" },
        { "print_sequence",                         o.by_object ? "by object" : "by layer" },
        // Feedrates and fans that follow the layer time would follow the extra length too.
        { "slow_down_for_layer_cooling",            "0" },
        { "fan_cooling_layer_time",                 "0" },
    });
    if (o.tower != Tower::None) {
        config.option<ConfigOptionFloats>("wipe_tower_x")->values    = { 150. };
        config.option<ConfigOptionFloats>("wipe_tower_y")->values    = { 150. };
        config.option<ConfigOptionFloat>("prime_tower_width")->value = 20.;
    }

    Print print;
    Model model;
    for (int i = 0; i < (o.by_object ? 2 : 1); ++i) {
        ModelObject *object = model.add_object();
        object->add_volume(make_cube(20., 20., 2.));
        object->add_instance()->set_offset(Vec3d(20. + 90. * i, 50., 0.));
        object->volumes.front()->config.set("extruder", 1);
        for (const char *key : { "sparse_infill_filament", "solid_infill_filament", "top_surface_filament", "bottom_surface_filament" })
            object->config.set(key, 2);
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return Slic3r::Test::gcode(print);
}

struct Change
{
    int    from, to;
    bool   first; // the tool's first use
    double extra; // mm fed between the nozzle's last printed line and its next one, more than was retracted
};

struct Feed
{
    std::vector<Change> changes;
    int                 unbalanced = 0; // printed lines with no tool change before them that the filament did not come back for
    double              unprinted  = 0.; // all filament moved without printing, over the whole print
    double              left       = 0.; // of that, what the nozzles are left with after their last printed line
    int                 g10 = 0, g11 = 0;
    std::vector<std::string> lines; // without comments and the moves of the filament alone
};

Feed read_feed(const std::string &gcode, const Options &o)
{
    Feed                  out;
    std::map<int, double> balance;       // by nozzle
    std::map<int, Change> change;        // by nozzle: the tool change since its last printed line
    std::map<int, bool>   used;          // by tool
    int                   tool = 0;
    double                last_e = 0.;
    std::istringstream    in(gcode);
    for (std::string line; std::getline(in, line);) {
        std::string code = line.substr(0, line.find(';'));
        while (!code.empty() && std::isspace((unsigned char) code.back()))
            code.pop_back();
        if (code.empty())
            continue;
        if (code[0] == 'T' && code.size() > 1 && std::isdigit((unsigned char) code[1])) {
            const int next = std::atoi(code.c_str() + 1);
            if (next != tool)
                change[o.shared_nozzle ? 0 : next] = { tool, next, !used[next], 0. };
            tool = next;
        }
        out.g10 += code == "G10";
        out.g11 += code == "G11";
        const size_t e_pos = code.find(" E");
        const bool   g1    = code.rfind("G1 ", 0) == 0;
        const bool   xy    = code.find(" X") != std::string::npos || code.find(" Y") != std::string::npos;
        if (code.rfind("G92", 0) == 0 && e_pos != std::string::npos)
            last_e = std::atof(code.c_str() + e_pos + 2);
        if ((!g1 || xy || e_pos == std::string::npos) && code.rfind("M73", 0) != 0)
            out.lines.push_back(code);
        if (!g1 || e_pos == std::string::npos)
            continue;
        const double value  = std::atof(code.c_str() + e_pos + 2);
        const double e      = o.relative_e ? value : value - last_e;
        last_e              = value;
        const int    nozzle = o.shared_nozzle ? 0 : tool;
        if (xy && e > 0.) {
            if (auto it = change.find(nozzle); it != change.end()) {
                it->second.extra = balance[nozzle];
                out.changes.push_back(it->second);
                change.erase(it);
            } else if (std::abs(balance[nozzle] - o.travel_extra) > 1e-3 && std::abs(balance[nozzle]) > 1e-3)
                ++out.unbalanced;
            used[tool]      = true;
            balance[nozzle] = 0.;
        } else {
            balance[nozzle] += e;
            out.unprinted += e;
        }
    }
    for (const auto &[nozzle, e] : balance)
        out.left += e;
    return out;
}

} // namespace

TEST_CASE("Tool changer: a tool comes back with its extra length on restart", "[ToolchangeRestartExtra]")
{
    Options o;
    o.tower      = GENERATE(Tower::None, Tower::Type2);
    o.by_object  = GENERATE(false, true);
    o.wipe       = GENERATE(false, true);
    o.retraction = GENERATE(0.8, 3., 4.); // the travel's retraction: shorter than the tool change's, the same, longer
    if (o.tower != Tower::None && o.by_object)
        return;
    CAPTURE(int(o.tower), o.by_object, o.wipe, o.retraction);

    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.changes.size() >= 10);
    double sum = 0.;
    for (const Change &change : feed.changes) {
        INFO("T" << change.from << " -> T" << change.to << (change.first ? ", first use" : ""));
        // Nothing was retracted before a tool's first use, so there is nothing to add to.
        const double expected = change.first ? 0. : o.extra[change.to];
        CHECK(change.extra == Approx(expected).margin(2e-3));
        sum += expected;
    }
    CHECK(feed.unbalanced == 0);
    // Over the whole print: retracted + unretracted = the extra lengths, but for what is retracted at the end.
    CHECK(feed.unprinted - feed.left == Approx(sum).margin(0.05));
    CHECK(feed.left < 0.);

    // Nothing else changed.
    Options none = o;
    none.extra   = { 0., 0. };
    CHECK(read_feed(slice_two_filaments(none), none).lines == feed.lines);
}

TEST_CASE("One nozzle: every filament change primes the extra length of the filament that was retracted", "[ToolchangeRestartExtra]")
{
    Options o;
    o.shared_nozzle = true;
    o.tower         = GENERATE(Tower::None, Tower::Type1, Tower::Type2);
    o.by_object     = GENERATE(false, true);
    o.extra         = GENERATE(std::vector<double>{ -0.8, 0.5 }, std::vector<double>{ 0.5, 0.5 }, std::vector<double>{ -3., -3. });
    if (o.tower != Tower::None && o.by_object)
        return;
    CAPTURE(int(o.tower), o.by_object, o.extra[0], o.extra[1]);

    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.changes.size() >= 10);
    double sum = 0.;
    for (const Change &change : feed.changes) {
        INFO("T" << change.from << " -> T" << change.to << (change.first ? ", first load" : ""));
        CHECK(change.extra == Approx(o.extra[change.from]).margin(2e-3));
        sum += o.extra[change.from];
    }
    CHECK(feed.unbalanced == 0);
    CHECK(feed.unprinted - feed.left == Approx(sum).margin(0.05));

    Options none = o;
    none.extra   = { 0., 0. };
    CHECK(read_feed(slice_two_filaments(none), none).lines == feed.lines);
}

TEST_CASE("Tool changer: the extra length on restart with absolute E", "[ToolchangeRestartExtra]")
{
    Options o;
    o.relative_e = false;
    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.changes.size() >= 10);
    for (const Change &change : feed.changes)
        CHECK(change.extra == Approx(change.first ? 0. : o.extra[change.to]).margin(2e-3));
    CHECK(feed.unbalanced == 0);
}

TEST_CASE("No extra length for tool changes: the travel after the change primes its own", "[ToolchangeRestartExtra]")
{
    // As before: Sovol SV08 MAX, FELIX and others set retract_restart_extra only.
    Options o;
    o.travel_extra  = 0.1;
    o.extra         = { 0., 0. };
    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.changes.size() >= 10);
    for (const Change &change : feed.changes)
        CHECK((std::abs(change.extra) < 2e-3 || std::abs(change.extra - 0.1) < 2e-3));
    CHECK(feed.unbalanced == 0);
}

TEST_CASE("An extra length is not primed for a tool change that retracts nothing", "[ToolchangeRestartExtra]")
{
    // Orca #18062: the setting is greyed out then. The Sovol M1D presets ship 0 mm with 2 mm extra.
    Options o;
    o.tower         = GENERATE(Tower::None, Tower::Type2);
    o.toolchange    = 0.;
    o.extra         = { 2., 2. };
    CAPTURE(int(o.tower));
    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.changes.size() >= 10);
    for (const Change &change : feed.changes)
        CHECK(change.extra == Approx(0.).margin(2e-3));
    CHECK(feed.unbalanced == 0);
}

TEST_CASE("Firmware retraction: the extra length of a tool change changes nothing", "[ToolchangeRestartExtra]")
{
    Options o;
    o.firmware      = true;
    o.shared_nozzle = GENERATE(false, true);
    o.tower         = GENERATE(Tower::None, Tower::Type2);
    CAPTURE(o.shared_nozzle, int(o.tower));
    o.extra         = { 0., 0. };
    const Feed none = read_feed(slice_two_filaments(o), o);
    // -1 is what the writer counts a G10 as: it must not cancel the G11.
    o.extra         = { -1., -1. };
    const Feed feed = read_feed(slice_two_filaments(o), o);
    REQUIRE(feed.g10 > 10);
    CHECK(feed.g10 == none.g10);
    CHECK(feed.g11 == none.g11);
    CHECK(feed.lines == none.lines);
}
