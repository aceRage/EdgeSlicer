// Object filament overrides PR 1 (tests/design_object_filament_overrides.md): z-hop, retraction and wipe set for one
// object of a by-layer plate. Each test slices two small cubes, "ofo_a" and "ofo_b", and reads the G-code between the
// object labels (gcode_label_objects): inside "; printing object X" ... "; stop printing object X" is X's visit,
// everything else (layer changes, the tower, tool changes) is shared and keeps the filament's own values (D13).
// The travel to an object is inside its visit, so it takes the arriving object's values (D6).

#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::WithinAbs;

namespace {

const std::string A = "ofo_a";
const std::string B = "ofo_b";

// One or two filaments on one 0.4 nozzle each, relative E, no skirt or brim, wipe off, Normal z-hop of 0.4 mm and
// a 0.8 mm retraction for every filament.
DynamicPrintConfig base_config(int filaments, bool tower)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(filaments);
    config.set_num_filaments(filaments);
    const size_t n = size_t(filaments);
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(n, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(n, 0.4);
    config.option<ConfigOptionStrings>("filament_colour")->values  = std::vector<std::string>(n, "#FF0000");
    config.option<ConfigOptionFloats>("retraction_length")->values         = std::vector<double>(n, 0.8);
    config.option<ConfigOptionFloatsNullable>("filament_retraction_length", true)->values = std::vector<double>(n, 0.8);
    config.option<ConfigOptionFloats>("z_hop")->values                      = std::vector<double>(n, 0.4);
    config.option<ConfigOptionFloatsNullable>("filament_z_hop", true)->values     = std::vector<double>(n, 0.4);
    config.option<ConfigOptionEnumsGeneric>("z_hop_types")->values          = std::vector<int>(n, int(ZHopType::zhtNormal));
    config.option<ConfigOptionEnumsGenericNullable>("filament_z_hop_types", true)->values = std::vector<int>(n, int(ZHopType::zhtNormal));
    config.option<ConfigOptionBools>("wipe")->values                        = std::vector<unsigned char>(n, 0);
    config.option<ConfigOptionBoolsNullable>("filament_wipe", true)->values       = std::vector<unsigned char>(n, 0);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = tower;
    config.set_deserialize_strict({
        { "printable_area",             "0x0,200x0,200x200,0x200" },
        { "use_relative_e_distances",   "1" },
        { "gcode_label_objects",        "1" },
        { "gcode_comments",             "1" },
        { "skirt_loops",                0 },
        { "brim_type",                  "no_brim" },
        { "enable_support",             "0" },
        { "machine_start_gcode",        "" },
        { "change_filament_gcode",      "" },
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "print_sequence",             "by layer" },
    });
    if (tower) {
        config.option<ConfigOptionFloats>("wipe_tower_x")->values = { 140. };
        config.option<ConfigOptionFloats>("wipe_tower_y")->values = { 140. };
        config.option<ConfigOptionFloat>("prime_tower_width")->value = 20.;
    }
    return config;
}

// Two 10 x 10 x 2 mm cubes 30 mm apart. `b_object` is ofo_b's object config; `b_filament` (1-based) its filament.
std::string slice_two(const DynamicPrintConfig &config, const DynamicPrintConfig &b_object, int b_filament = 1)
{
    Print print;
    Model model;
    const Vec3d offsets[] = { Vec3d(40., 60., 0.), Vec3d(80., 60., 0.) };
    for (size_t i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = i == 0 ? A : B;
        object->add_volume(make_cube(10., 10., 2.));
        object->add_instance()->set_offset(offsets[i]);
        if (i == 1) {
            object->config.apply(b_object);
            if (b_filament > 1)
                object->volumes.front()->config.set("extruder", b_filament);
        }
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return Slic3r::Test::gcode(print);
}

// What happened inside each object's visits and outside every visit.
struct Visits
{
    std::map<std::string, double> max_retracted; // the most filament held retracted during the object's visits
    std::map<std::string, double> max_lift;      // the highest Z a visit writes above the layer it extrudes at
    std::map<std::string, int>    wipes;         // WIPE_START tags
    // The longest single E-only retraction move of a visit: its retraction length, whatever a tool change left.
    std::map<std::string, double> max_retract_move;
    // The most filament held retracted before a visit's first extrusion: the travel into the object (D6).
    std::map<std::string, double> max_arrival_retracted;
    double                        outside_max_retracted = 0.;
    std::vector<double>           outside_e_moves;     // E-only moves (retract < 0, unretract > 0) outside visits
};

double word_value(const std::string &code, char letter, bool &found)
{
    std::istringstream words(code);
    std::string        w;
    found = false;
    while (words >> w)
        if (w.size() > 1 && w[0] == letter) {
            found = true;
            return std::atof(w.c_str() + 1);
        }
    return 0.;
}

Visits read_visits(const std::string &gcode)
{
    Visits             out;
    std::istringstream in(gcode);
    std::string        line, open;
    double             z = 0., retracted = 0., visit_max_z = 0., visit_extrusion_z = -1.;
    bool               extruded_in_visit = false;
    auto end_visit = [&]() {
        if (!open.empty() && visit_extrusion_z >= 0.)
            out.max_lift[open] = std::max(out.max_lift[open], visit_max_z - visit_extrusion_z);
    };
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.rfind("; printing object ", 0) == 0) {
            end_visit();
            open              = line.substr(18, line.find(' ', 18) - 18);
            visit_max_z       = 0.;
            visit_extrusion_z = -1.;
            extruded_in_visit = false;
            // Every visited object gets an entry, so the tests can read 0 with at().
            out.wipes.emplace(open, 0);
            out.max_retracted.emplace(open, 0.);
            out.max_arrival_retracted.emplace(open, 0.);
            out.max_lift.emplace(open, 0.);
            out.max_retract_move.emplace(open, 0.);
            continue;
        }
        if (line.rfind("; stop printing object ", 0) == 0) {
            end_visit();
            open.clear();
            continue;
        }
        if (line.find("WIPE_START") != std::string::npos && !open.empty())
            ++out.wipes[open];
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        const std::string code = line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3);
        bool has_x, has_y, has_z, has_e;
        word_value(code, 'X', has_x);
        word_value(code, 'Y', has_y);
        const double nz = word_value(code, 'Z', has_z);
        const double e  = word_value(code, 'E', has_e);
        if (has_z)
            z = nz;
        if (!open.empty()) {
            // Only Z the visit writes itself: the Z it starts at may be the start G-code's.
            if (has_z)
                visit_max_z = std::max(visit_max_z, z);
            if (has_e && e > 0. && (has_x || has_y)) {
                visit_extrusion_z = z;
                extruded_in_visit = true;
            }
        }
        if (has_e && !has_x && !has_y) {
            retracted -= e;
            if (open.empty()) {
                out.outside_e_moves.push_back(e);
                out.outside_max_retracted = std::max(out.outside_max_retracted, retracted);
            } else {
                out.max_retracted[open] = std::max(out.max_retracted[open], retracted);
                out.max_retract_move[open] = std::max(out.max_retract_move[open], -e);
                if (!extruded_in_visit)
                    out.max_arrival_retracted[open] = std::max(out.max_arrival_retracted[open], retracted);
            }
        }
    }
    end_visit();
    return out;
}

DynamicPrintConfig object_config(std::initializer_list<DynamicPrintConfig::SetDeserializeItem> items)
{
    DynamicPrintConfig config;
    config.set_deserialize_strict(items);
    return config;
}

} // namespace

TEST_CASE("A z-hop override applies to its object only, the travel to it included", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = base_config(1, false);
    const Visits plain = read_visits(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.max_lift.count(A) == 1);
    REQUIRE(plain.max_lift.count(B) == 1);
    CHECK(plain.max_lift.at(A) > 0.3);
    CHECK(plain.max_lift.at(B) > 0.3);

    // z-hop off on ofo_b: no lift during its visits; ofo_a keeps the filament's 0.4 mm.
    const Visits v = read_visits(slice_two(config, object_config({ { "obj_z_hop", "0" } })));
    REQUIRE(v.max_lift.count(B) == 1);
    CHECK_THAT(v.max_lift.at(B), WithinAbs(0., 0.001));
    CHECK_THAT(v.max_lift.at(A), WithinAbs(plain.max_lift.at(A), 0.001));
}

TEST_CASE("Retraction precedence: object > Process tab > filament preset", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = base_config(1, false);
    // Level 2: the filament's own retraction override (1 mm) over the printer's 0.8 mm.
    config.option<ConfigOptionFloatsNullable>("filament_retraction_length", true)->values = { 1. };

    SECTION("filament preset only")
    {
        const Visits v = read_visits(slice_two(config, DynamicPrintConfig()));
        CHECK_THAT(v.max_retracted.at(A), WithinAbs(1., 1e-4));
        CHECK_THAT(v.max_retracted.at(B), WithinAbs(1., 1e-4));
    }
    SECTION("Process tab value: every object")
    {
        config.set_deserialize_strict({ { "obj_retraction_length", "1.5" } });
        const Visits v = read_visits(slice_two(config, DynamicPrintConfig()));
        CHECK_THAT(v.max_retracted.at(A), WithinAbs(1.5, 1e-4));
        CHECK_THAT(v.max_retracted.at(B), WithinAbs(1.5, 1e-4));
        // Outside the visits (the layer changes): the filament's.
        CHECK(v.outside_max_retracted <= 1. + 1e-4);
    }
    SECTION("object value: wins on its object, the Process tab value elsewhere")
    {
        config.set_deserialize_strict({ { "obj_retraction_length", "1.5" } });
        const Visits v = read_visits(slice_two(config, object_config({ { "obj_retraction_length", "2" } })));
        CHECK_THAT(v.max_retracted.at(A), WithinAbs(1.5, 1e-4));
        CHECK_THAT(v.max_retracted.at(B), WithinAbs(2., 1e-4));
        CHECK(v.outside_max_retracted <= 1. + 1e-4);
        // D6: the travel from ofo_a into ofo_b retracts ofo_b's length, the one back into ofo_a ofo_a's.
        CHECK_THAT(v.max_arrival_retracted.at(B), WithinAbs(2., 1e-4));
        CHECK_THAT(v.max_arrival_retracted.at(A), WithinAbs(1.5, 1e-4));
    }
    SECTION("an object set to -1 follows the filament, not the Process tab")
    {
        config.set_deserialize_strict({ { "obj_retraction_length", "1.5" } });
        const Visits v = read_visits(slice_two(config, object_config({ { "obj_retraction_length", "-1" } })));
        CHECK_THAT(v.max_retracted.at(A), WithinAbs(1.5, 1e-4));
        CHECK_THAT(v.max_retracted.at(B), WithinAbs(1., 1e-4));
    }
}

TEST_CASE("Wipe can be turned on for one object", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = base_config(1, false);
    const Visits plain = read_visits(slice_two(config, DynamicPrintConfig()));
    CHECK(plain.wipes.at(A) == 0);
    CHECK(plain.wipes.at(B) == 0);

    const Visits v = read_visits(slice_two(config, object_config({ { "obj_wipe", "on" }, { "obj_wipe_distance", "2" } })));
    CHECK(v.wipes.at(A) == 0);
    CHECK(v.wipes.at(B) > 0);
}

TEST_CASE("Overrides set to follow the filament leave the G-code as it was", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config   = base_config(1, false);
    const std::string        plain    = slice_two(config, DynamicPrintConfig());
    const std::string        followed = slice_two(config, object_config({ { "obj_z_hop", "-1" },
                                                                           { "obj_retraction_length", "-1" },
                                                                           { "obj_wipe", "follow" },
                                                                           { "obj_z_hop_types", "follow" } }));
    // The config block lists the object's keys only when they differ from the process; the moves must not differ.
    auto moves = [](const std::string &gcode) {
        std::istringstream in(gcode);
        std::string        line, out;
        while (std::getline(in, line))
            if (line.rfind("G0 ", 0) == 0 || line.rfind("G1 ", 0) == 0 || line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0)
                out += line + '\n';
        return out;
    };
    CHECK(moves(plain) == moves(followed));
}

TEST_CASE("Tool changes and the prime tower keep the filament's values", "[ObjectFilamentOverrides]")
{
    // ofo_a on filament 1, ofo_b on filament 2, a prime tower: every layer changes tools on the tower.
    const DynamicPrintConfig config = base_config(2, true);
    const Visits plain = read_visits(slice_two(config, DynamicPrintConfig(), 2));
    const Visits v     = read_visits(slice_two(config, object_config({ { "obj_retraction_length", "2" }, { "obj_z_hop", "0" } }), 2));

    // A tool change leaves filament retracted on the tower, so read single retraction moves here.
    REQUIRE(v.max_retract_move.count(B) == 1);
    CHECK_THAT(plain.max_retract_move.at(B), WithinAbs(0.8, 1e-4));
    CHECK_THAT(v.max_retract_move.at(B), WithinAbs(2., 1e-4));
    CHECK_THAT(v.max_lift.at(B), WithinAbs(0., 0.001));
    CHECK_THAT(v.max_retract_move.at(A), WithinAbs(0.8, 1e-4));
    // Everything outside the visits (tower, tool changes, layer changes) retracts as without the override.
    REQUIRE_FALSE(plain.outside_e_moves.empty());
    CHECK(v.outside_e_moves == plain.outside_e_moves);
    CHECK_THAT(v.outside_max_retracted, WithinAbs(plain.outside_max_retracted, 1e-6));

    SECTION("the filament selector limits the override to one filament")
    {
        // ofo_b prints with filament 2 only, so an override for filament 1 changes nothing.
        const Visits sel = read_visits(slice_two(config, object_config({ { "obj_retraction_length", "2" }, { "obj_override_filament", "1" } }), 2));
        CHECK_THAT(sel.max_retract_move.at(B), WithinAbs(plain.max_retract_move.at(B), 1e-6));
    }
}
