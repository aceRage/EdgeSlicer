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
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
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

// ---------------------------------------------------------------------------------------------------------------------
// PR 2: the flow cap (obj_filament_max_volumetric_speed) and a fixed pressure advance (obj_pressure_advance).

namespace {

// Per object visit and outside every visit: the highest volumetric rate of an extrusion move (mm3/s, from F, the
// relative E and the move's XY length), and the pressure advance values ("M900 K") in force at extrusion moves.
struct FlowAndPa
{
    std::map<std::string, double>                max_rate;
    std::map<std::string, double>                extrusion_time;  // s, sum of the extrusion moves' length / F
    bool                                         clt_sped_up = false; // a CONSISTENT_LAYER_TIME comment with speed > 1
    std::string                                  clt_comments;
    bool                                         smoothing_sped_up = false; // a LAYER_TIME_SPEED_SMOOTH factor > 1
    std::map<std::string, std::vector<double>>   pa_at_extrusion; // distinct values, in order of first use
    std::vector<double>                          outside_pa_at_extrusion;
    std::vector<double>                          pa_lines;        // every K value written, in order
    bool                                         has_cap_tag = false;
};

void add_distinct(std::vector<double> &values, double v)
{
    if (std::none_of(values.begin(), values.end(), [v](double x) { return std::abs(x - v) < 1e-6; }))
        values.push_back(v);
}

FlowAndPa read_flow_and_pa(const std::string &gcode)
{
    FlowAndPa          out;
    std::istringstream in(gcode);
    std::string        line, open;
    double             x = 0., y = 0., f = 0., pa = -1.;
    const double       area = 0.25 * PI * 1.75 * 1.75;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.find("_OBJ_MAX_VOLUMETRIC_SPEED") != std::string::npos)
            out.has_cap_tag = true;
        if (const size_t p = line.find("LAYER_TIME_SPEED_SMOOTH "); p != std::string::npos)
            if (const size_t fp = line.find("factor=", p); fp != std::string::npos && std::atof(line.c_str() + fp + 7) > 1.005)
                out.smoothing_sped_up = true;
        if (line.find("CONSISTENT_LAYER_TIME") != std::string::npos)
            out.clt_comments += line + " | ";
        if (const size_t p = line.find("CONSISTENT_LAYER_TIME t_raw="); p != std::string::npos)
            if (const size_t sp = line.find("speed=", p); sp != std::string::npos && std::atof(line.c_str() + sp + 6) > 1.05)
                out.clt_sped_up = true;
        if (line.rfind("; printing object ", 0) == 0) {
            open = line.substr(18, line.find(' ', 18) - 18);
            out.max_rate.emplace(open, 0.);
            out.extrusion_time.emplace(open, 0.);
            out.pa_at_extrusion.emplace(open, std::vector<double>());
            continue;
        }
        if (line.rfind("; stop printing object ", 0) == 0) {
            open.clear();
            continue;
        }
        if (line.rfind("M900 ", 0) == 0) {
            bool found;
            const double k = word_value(line.substr(5, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 5), 'K', found);
            if (found) {
                pa = k;
                out.pa_lines.push_back(k);
            }
            continue;
        }
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        const std::string code = line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3);
        bool has_x, has_y, has_e, has_f;
        const double nx = word_value(code, 'X', has_x);
        const double ny = word_value(code, 'Y', has_y);
        const double e  = word_value(code, 'E', has_e);
        const double nf = word_value(code, 'F', has_f);
        if (has_f)
            f = nf;
        const double len = std::hypot((has_x ? nx : x) - x, (has_y ? ny : y) - y);
        if (has_x)
            x = nx;
        if (has_y)
            y = ny;
        if (!has_e || e <= 0. || len < 0.5)
            continue;
        const double rate = f / 60. * e * area / len;
        if (open.empty()) {
            if (pa >= 0.)
                add_distinct(out.outside_pa_at_extrusion, pa);
        } else {
            out.max_rate[open] = std::max(out.max_rate[open], rate);
            if (f > 0.)
                out.extrusion_time[open] += len / (f / 60.);
            if (pa >= 0.)
                add_distinct(out.pa_at_extrusion[open], pa);
        }
    }
    return out;
}

DynamicPrintConfig flow_config(double filament_cap)
{
    DynamicPrintConfig config = base_config(1, false);
    config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = { filament_cap };
    config.set_deserialize_strict({ { "gcode_flavor", "marlin2" } });
    return config;
}

DynamicPrintConfig pa_config(int filaments, bool tower)
{
    DynamicPrintConfig config = base_config(filaments, tower);
    const size_t n = size_t(filaments);
    config.set_deserialize_strict({ { "gcode_flavor", "marlin2" } });
    config.option<ConfigOptionBools>("enable_pressure_advance")->values = std::vector<unsigned char>(n, 1);
    std::vector<double> pa;
    for (size_t i = 0; i < n; ++i)
        pa.push_back(0.02 + 0.01 * double(i)); // filament 1: 0.02, filament 2: 0.03
    config.option<ConfigOptionFloats>("pressure_advance")->values = pa;
    return config;
}

bool only_value(const std::vector<double> &values, double v)
{
    return values.size() == 1 && std::abs(values.front() - v) < 1e-6;
}

bool contains_value(const std::vector<double> &values, double v)
{
    return std::any_of(values.begin(), values.end(), [v](double x) { return std::abs(x - v) < 1e-6; });
}

} // namespace

TEST_CASE("A lower flow cap limits its object's extrusion rate only", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = flow_config(20.);
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
    // The cap below must bite: both objects extrude faster than 1.5 mm3/s without it.
    REQUIRE(plain.max_rate.at(A) > 2.5);
    REQUIRE(plain.max_rate.at(B) > 2.5);

    const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_filament_max_volumetric_speed", "1.5" } })));
    CHECK(v.max_rate.at(B) <= 1.5 * 1.03);
    CHECK_THAT(v.max_rate.at(A), WithinAbs(plain.max_rate.at(A), 1e-3));
    // No layer-time stage runs, so no tag is written.
    CHECK_FALSE(v.has_cap_tag);
}

TEST_CASE("An object's flow cap may be higher than the filament's (D10)", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = flow_config(2.);
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.max_rate.at(B) <= 2. * 1.03);

    const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_filament_max_volumetric_speed", "15" } })));
    CHECK(v.max_rate.at(B) > 2.5);
    CHECK(v.max_rate.at(B) <= 15. * 1.03);
    CHECK(v.max_rate.at(A) <= 2. * 1.03);
}

TEST_CASE("Layer-time speed-ups keep an object's lower flow cap", "[ObjectFilamentOverrides]")
{
    // A 1 mm3/s cap on ofo_b (its moves at about 11 mm/s), and a stage that speeds every layer up to its limit.
    DynamicPrintConfig config = flow_config(20.);
    // Inner moves at 30 mm/s (about 2.7 mm3/s) stay above the 10 mm/s minimum print speed, which the speed-up skips.
    config.set_deserialize_strict({ { "outer_wall_speed", "30" }, { "inner_wall_speed", "30" }, { "sparse_infill_speed", "30" },
                                    { "internal_solid_infill_speed", "30" }, { "top_surface_speed", "30" },
                                    { "slow_down_for_layer_cooling", "1" }, { "slow_down_layer_time", "1" },
                                    { "slow_down_min_speed", "10" }, { "dont_slow_down_outer_wall", "0" },
                                    { "enable_arc_fitting", "0" } });
    const DynamicPrintConfig b_cap = object_config({ { "obj_filament_max_volumetric_speed", "1" } });
    const FlowAndPa          no_stage = read_flow_and_pa(slice_two(config, b_cap));
    REQUIRE(no_stage.max_rate.at(B) <= 1. * 1.03);

    SECTION("consistent layer time")
    {
        config.set_deserialize_strict({ { "consistent_layer_time", "1" }, { "consistent_layer_time_target", "15" },
                                        { "consistent_layer_time_tolerance", "1" },
                                        { "consistent_layer_time_max_speedup", "300%" }, { "consistent_layer_time_wait", "off" } });
        const FlowAndPa v = read_flow_and_pa(slice_two(config, b_cap));
        // The mode did speed the layers it can bring to 15 s up (ofo_a's inner moves got faster; the solid layers of
        // about 30 s are out of reach and left alone), and left ofo_b at its own cap.
        INFO(v.clt_comments);
        REQUIRE(v.clt_sped_up);
        CHECK(v.extrusion_time.at(A) < no_stage.extrusion_time.at(A) - 0.5);
        CHECK(v.max_rate.at(B) <= 1. * 1.03);
        // The tags never reach the file.
        CHECK_FALSE(v.has_cap_tag);
    }
    SECTION("layer time speed smoothing")
    {
        // The solid layers take about twice as long as the sparse ones next to them, so the smoothing speeds them up.
        config.set_deserialize_strict({ { "layer_time_speed_smoothing", "speed_up_all" } });
        const FlowAndPa v = read_flow_and_pa(slice_two(config, b_cap));
        REQUIRE(v.smoothing_sped_up);
        CHECK(v.extrusion_time.at(A) < no_stage.extrusion_time.at(A) - 0.5);
        CHECK(v.max_rate.at(B) <= 1. * 1.03);
        CHECK_FALSE(v.has_cap_tag);
    }
}

TEST_CASE("An object's pressure advance is set for its visits and the filament's after them", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = pa_config(1, false);
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
    CHECK(only_value(plain.pa_at_extrusion.at(A), 0.02));
    CHECK(only_value(plain.pa_at_extrusion.at(B), 0.02));
    CHECK_FALSE(contains_value(plain.pa_lines, 0.05));

    SECTION("one object")
    {
        const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_pressure_advance", "0.05" } })));
        CHECK(only_value(v.pa_at_extrusion.at(B), 0.05));
        CHECK(only_value(v.pa_at_extrusion.at(A), 0.02));
        // One line in and one back per layer at most (10 layers, both objects every layer).
        const auto n_in = std::count_if(v.pa_lines.begin(), v.pa_lines.end(), [](double k) { return std::abs(k - 0.05) < 1e-6; });
        CHECK(n_in >= 1);
        CHECK(n_in <= 10);
    }
    SECTION("the same value on both objects (Process tab): written once, never put back between them")
    {
        DynamicPrintConfig process = config;
        process.set_deserialize_strict({ { "obj_pressure_advance", "0.05" } });
        const FlowAndPa v = read_flow_and_pa(slice_two(process, DynamicPrintConfig()));
        CHECK(only_value(v.pa_at_extrusion.at(A), 0.05));
        CHECK(only_value(v.pa_at_extrusion.at(B), 0.05));
        CHECK(std::count_if(v.pa_lines.begin(), v.pa_lines.end(), [](double k) { return std::abs(k - 0.05) < 1e-6; }) == 1);
    }
    SECTION("adaptive pressure advance is off while the object prints")
    {
        DynamicPrintConfig adaptive = config;
        adaptive.option<ConfigOptionBools>("adaptive_pressure_advance")->values = { 1 };
        adaptive.option<ConfigOptionStrings>("adaptive_pressure_advance_model")->values = { "0.03,2,1000\n0.035,10,1000" };
        const FlowAndPa v = read_flow_and_pa(slice_two(adaptive, object_config({ { "obj_pressure_advance", "0.05" } })));
        // Adaptive PA did act on ofo_a (values from its model, not only the filament's 0.02)...
        INFO("ofo_a PA values: " << v.pa_at_extrusion.at(A).size());
        CHECK(std::any_of(v.pa_at_extrusion.at(A).begin(), v.pa_at_extrusion.at(A).end(),
                          [](double k) { return k > 0.025 && k < 0.036; }));
        // ...and never on ofo_b.
        CHECK(only_value(v.pa_at_extrusion.at(B), 0.05));
    }
}

TEST_CASE("An object's pressure advance never turns pressure advance on for a filament that keeps it off", "[ObjectFilamentOverrides]")
{
    // U1 presets (and most Bambu presets) keep enable_pressure_advance off: the slicer writes no PA command at all.
    DynamicPrintConfig config = pa_config(1, false);
    config.option<ConfigOptionBools>("enable_pressure_advance")->values = { 0 };
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.pa_lines.empty());
    const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_pressure_advance", "0.05" } })));
    CHECK(v.pa_lines.empty());
}

TEST_CASE("The prime tower and tool changes keep the filament's pressure advance", "[ObjectFilamentOverrides]")
{
    // ofo_a on filament 1 (PA 0.02), ofo_b on filament 2 (PA 0.03) with its own 0.05, a tower changing tools each layer.
    const DynamicPrintConfig config = pa_config(2, true);
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig(), 2));
    REQUIRE_FALSE(plain.outside_pa_at_extrusion.empty());

    const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_pressure_advance", "0.05" } }), 2));
    CHECK(only_value(v.pa_at_extrusion.at(B), 0.05));
    CHECK(only_value(v.pa_at_extrusion.at(A), 0.02));
    // The tower prints outside every visit: never with the object's value.
    CHECK_FALSE(contains_value(v.outside_pa_at_extrusion, 0.05));
    CHECK(v.outside_pa_at_extrusion == plain.outside_pa_at_extrusion);
}

TEST_CASE("PR 2 overrides set to follow the filament leave the G-code as it was", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = pa_config(1, false);
    const std::string plain    = slice_two(config, DynamicPrintConfig());
    const std::string followed = slice_two(config, object_config({ { "obj_filament_max_volumetric_speed", "-1" },
                                                                   { "obj_pressure_advance", "-1" } }));
    auto body = [](const std::string &gcode) {
        std::istringstream in(gcode);
        std::string        line, out;
        while (std::getline(in, line))
            if (line.rfind("G", 0) == 0 || line.rfind("M", 0) == 0)
                out += line + '\n';
        return out;
    };
    CHECK(body(plain) == body(followed));
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 3: the part cooling fan (obj_fan_min_speed, obj_fan_max_speed, obj_fan_cooling_layer_time) and the auxiliary fans
// (obj_additional_cooling_fan_speed, obj_optional_cooling_fan_speed), applied by CoolingBuffer from an internal tag.

namespace {

// The fan speeds in force at the extrusion moves of each visit (in print order, so visit k is layer k on these one-copy
// by-layer plates), and outside every visit. Part fan: "M106 S", auxiliary fans: "M106 P<n> S" (raw S values).
struct Fans
{
    std::map<std::string, std::vector<std::vector<int>>> part;     // object -> visits -> distinct values
    std::map<std::string, std::vector<std::vector<int>>> aux;      // the P2 fan
    std::vector<int>                                     outside_part;
    int  part_lines     = 0; // "M106 S" lines
    int  aux_lines      = 0; // "M106 P2" and "M106 P10" lines
    bool has_tag        = false; // an "_OBJ_" tag reached the file
    std::map<int, int>  part_value_count; // S value -> number of "M106 S" lines writing it
};

void add_distinct_int(std::vector<int> &values, int v)
{
    if (std::find(values.begin(), values.end(), v) == values.end())
        values.push_back(v);
}

Fans read_fans(const std::string &gcode)
{
    Fans               out;
    std::istringstream in(gcode);
    std::string        line, open;
    double             x = 0., y = 0.;
    int                part = -1, aux = -1;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.find("_OBJ_") != std::string::npos)
            out.has_tag = true;
        if (line.rfind("; printing object ", 0) == 0) {
            open = line.substr(18, line.find(' ', 18) - 18);
            out.part[open].emplace_back();
            out.aux[open].emplace_back();
            continue;
        }
        if (line.rfind("; stop printing object ", 0) == 0) {
            open.clear();
            continue;
        }
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("M107", 0) == 0) {
            part = 0;
            ++out.part_lines;
            continue;
        }
        if (code.rfind("M106 ", 0) == 0) {
            bool has_p, has_s;
            const int p = int(word_value(code.substr(5), 'P', has_p));
            const int s = int(word_value(code.substr(5), 'S', has_s));
            if (has_p) {
                if (p == 2 || p == 10)
                    ++out.aux_lines;
                if (p == 2 && has_s)
                    aux = s;
            } else if (has_s) {
                part = s;
                ++out.part_lines;
                ++out.part_value_count[s];
            }
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        bool has_x, has_y, has_e;
        const double nx = word_value(code.substr(3), 'X', has_x);
        const double ny = word_value(code.substr(3), 'Y', has_y);
        const double e  = word_value(code.substr(3), 'E', has_e);
        const double len = std::hypot((has_x ? nx : x) - x, (has_y ? ny : y) - y);
        if (has_x)
            x = nx;
        if (has_y)
            y = ny;
        if (!has_e || e <= 0. || len < 0.5)
            continue;
        if (open.empty())
            add_distinct_int(out.outside_part, part);
        else {
            add_distinct_int(out.part[open].back(), part);
            add_distinct_int(out.aux[open].back(), aux);
        }
    }
    return out;
}

// GCodeWriter's S value of a part fan percent, and of an auxiliary fan percent.
int part_s(int percent) { return int(255.5 * percent / 100.); }
int aux_s(int percent) { return int(255.0 * percent / 100.); }

// The visits of `object` from visit `from` on all extrude with only `value`.
bool visits_only(const std::vector<std::vector<int>> &visits, size_t from, size_t to, int value)
{
    if (visits.size() < to)
        return false;
    for (size_t k = from; k < to; ++k)
        if (visits[k].size() != 1 || visits[k].front() != value)
            return false;
    return true;
}

// The part fan at its max speed on every layer from the fourth (the layers are far shorter than 100 s), no role fans,
// no slowdown, no arcs. `filaments` filaments, each at max 40 %.
DynamicPrintConfig fan_config(int filaments, bool tower)
{
    DynamicPrintConfig config = base_config(filaments, tower);
    const size_t n = size_t(filaments);
    auto each = [n](const char *v) {
        std::string s = v;
        for (size_t i = 1; i < n; ++i)
            s += std::string(",") + v;
        return s;
    };
    config.set_deserialize_strict({ { "gcode_flavor", "marlin2" },
                                    { "enable_arc_fitting", "0" },
                                    { "fan_max_speed", each("40") },
                                    { "fan_min_speed", each("20") },
                                    { "slow_down_layer_time", each("100") },
                                    { "fan_cooling_layer_time", each("200") },
                                    { "slow_down_for_layer_cooling", each("0") },
                                    { "close_fan_the_first_x_layers", each("3") },
                                    { "full_fan_speed_layer", each("0") },
                                    { "initial_layer_fan_speed", each("-1") },
                                    { "reduce_fan_stop_start_freq", each("0") },
                                    { "enable_overhang_bridge_fan", each("0") },
                                    { "ironing_fan_speed", each("-1") },
                                    { "support_material_interface_fan_speed", each("-1") },
                                    { "fan_speedup_time", "0" },
                                    { "auxiliary_fan", "0" },
                                    { "additional_cooling_fan_speed", each("60") },
                                    { "close_additional_fan_first_x_layers", each("3") },
                                    { "first_x_layer_fan_speed", each("0") },
                                    { "additional_fan_full_speed_layer", each("0") } });
    return config;
}

std::string gm_lines(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        line, out;
    while (std::getline(in, line))
        if (line.rfind("G", 0) == 0 || line.rfind("M", 0) == 0)
            out += line + '\n';
    return out;
}

} // namespace

TEST_CASE("An object's part fan applies to its visits and the filament's fan after them", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = fan_config(1, false);
    // Control: without the override both objects print every layer from the fourth at the filament's 40 %, and the
    // first three with the fan off.
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(visits_only(plain.part.at(A), 3, 10, part_s(40)));
    REQUIRE(visits_only(plain.part.at(B), 3, 10, part_s(40)));
    REQUIRE(visits_only(plain.part.at(B), 0, 3, 0));
    REQUIRE(part_s(70) != part_s(40));

    const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "70" } })));
    CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    CHECK(visits_only(v.part.at(A), 3, 10, part_s(40)));
    // The filament's "No cooling for the first 3 layers" wins over the object's speed.
    CHECK(visits_only(v.part.at(B), 0, 3, 0));
    CHECK(visits_only(v.part.at(A), 0, 3, 0));
    // One line in and one back per layer at most, and no tag in the file.
    CHECK(v.part_lines <= 2 * 10 + 2);
    CHECK_FALSE(v.has_tag);
    CHECK_FALSE(plain.has_tag);
}

TEST_CASE("Part fan min speed and fan-speed layer time per object", "[ObjectFilamentOverrides]")
{
    // Layers longer than the 2 s fan-speed layer time: "Keep fan always on" runs the fan at its min speed.
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "reduce_fan_stop_start_freq", "1" }, { "slow_down_layer_time", "1" },
                                    { "fan_cooling_layer_time", "2" }, { "fan_max_speed", "80" } });
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(visits_only(plain.part.at(B), 3, 10, part_s(20)));

    SECTION("min speed")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_min_speed", "50" } })));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(50)));
        CHECK(visits_only(v.part.at(A), 3, 10, part_s(20)));
    }
    SECTION("fan-speed layer time")
    {
        // A 1000 s fan-speed layer time puts every layer in the band between min and max, close to max.
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_cooling_layer_time", "1000" } })));
        CHECK(visits_only(v.part.at(A), 3, 10, part_s(20)));
        for (size_t k = 3; k < 10; ++k) {
            INFO("visit " << k);
            REQUIRE(v.part.at(B)[k].size() == 1);
            CHECK(v.part.at(B)[k].front() > part_s(70));
            CHECK(v.part.at(B)[k].front() <= part_s(80));
        }
    }
}

TEST_CASE("A Process-tab fan value is written once, not again at each object or layer", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "obj_fan_max_speed", "70" } });
    Fans v = read_fans(slice_two(config, DynamicPrintConfig()));
    CHECK(visits_only(v.part.at(A), 3, 10, part_s(70)));
    CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    CHECK(v.part_value_count[part_s(70)] == 1);
    CHECK(v.part_value_count[part_s(40)] == 0);
}

TEST_CASE("An object turns the auxiliary fan off on a printer that has one", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "auxiliary_fan", "1" } });
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(visits_only(plain.aux.at(A), 3, 10, aux_s(60)));
    REQUIRE(visits_only(plain.aux.at(B), 3, 10, aux_s(60)));

    const Fans v = read_fans(slice_two(config, object_config({ { "obj_additional_cooling_fan_speed", "0" } })));
    CHECK(visits_only(v.aux.at(B), 3, 10, 0));
    CHECK(visits_only(v.aux.at(A), 3, 10, aux_s(60)));
    // The part fan is the filament's for both.
    CHECK(visits_only(v.part.at(B), 3, 10, part_s(40)));
    CHECK_FALSE(v.has_tag);
}

TEST_CASE("An auxiliary fan override writes nothing on a printer without an auxiliary fan", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = fan_config(1, false);
    const std::string plain = slice_two(config, DynamicPrintConfig());
    const std::string v     = slice_two(config, object_config({ { "obj_additional_cooling_fan_speed", "0" },
                                                                { "obj_optional_cooling_fan_speed", "0" } }));
    CHECK(read_fans(v).aux_lines == 0);
    CHECK(read_fans(plain).aux_lines == 0);
    CHECK(gm_lines(plain) == gm_lines(v));
    CHECK_FALSE(read_fans(v).has_tag);
}

TEST_CASE("The prime tower and tool changes keep the filament's part fan", "[ObjectFilamentOverrides]")
{
    // ofo_a on filament 1, ofo_b on filament 2 with its own 70 %, a tower changing tools each layer.
    const DynamicPrintConfig config = fan_config(2, true);
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig(), 2));
    REQUIRE_FALSE(plain.outside_part.empty());

    const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "70" } }), 2));
    CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    CHECK(visits_only(v.part.at(A), 3, 10, part_s(40)));
    // The tower prints outside every visit: never at the object's speed.
    CHECK(v.outside_part == plain.outside_part);
    CHECK_FALSE(v.has_tag);
}

TEST_CASE("Object fans by object", "[ObjectFilamentOverrides]")
{
    SECTION("an override on one object, tool change between the objects")
    {
        DynamicPrintConfig config = fan_config(2, false);
        config.set_deserialize_strict({ { "print_sequence", "by object" } });
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "70" } }), 2));
        CHECK_FALSE(v.has_tag);
        CHECK(visits_only(v.part.at(A), 3, 10, part_s(40)));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    }
    // A Process-tab value: whichever object prints first ends with its fans in force. The tool change between the
    // copies is written outside the cooling pass (no tag may leak there) and the CoolingBuffer reset forgets the fans:
    // the generator must forget them too, so the second copy gets its tag again.
    SECTION("a Process-tab value, two filaments (tool change between the copies)")
    {
        DynamicPrintConfig config = fan_config(2, false);
        config.set_deserialize_strict({ { "print_sequence", "by object" }, { "obj_fan_max_speed", "70" } });
        const Fans v = read_fans(slice_two(config, DynamicPrintConfig(), 2));
        CHECK_FALSE(v.has_tag);
        CHECK(visits_only(v.part.at(A), 3, 10, part_s(70)));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    }
    SECTION("a Process-tab value, one filament")
    {
        DynamicPrintConfig config = fan_config(1, false);
        config.set_deserialize_strict({ { "print_sequence", "by object" }, { "obj_fan_max_speed", "70" } });
        const Fans v = read_fans(slice_two(config, DynamicPrintConfig()));
        CHECK_FALSE(v.has_tag);
        CHECK(visits_only(v.part.at(A), 3, 10, part_s(70)));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
    }
}

TEST_CASE("Role fan regions keep working across an object's fan switch", "[ObjectFilamentOverrides]")
{
    // Every outer wall under the overhang fan (threshold 0 %) at 90 %, the layer fan at 40 %.
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "enable_overhang_bridge_fan", "1" }, { "overhang_fan_threshold", "0%" },
                                    { "overhang_fan_speed", "90" } });
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    // Control: the role fan acts inside ofo_a (both speeds at its extrusions).
    REQUIRE(plain.part.at(A).size() >= 10);
    for (size_t k = 3; k < 10; ++k) {
        INFO("visit " << k);
        std::vector<int> a = plain.part.at(A)[k];
        std::sort(a.begin(), a.end());
        REQUIRE(a == std::vector<int>({ part_s(40), part_s(90) }));
    }

    SECTION("object base below the overhang speed: its outer walls still get the overhang fan")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "70" } })));
        CHECK(v.part.at(A) == plain.part.at(A));
        REQUIRE(v.part.at(B).size() >= 10);
        for (size_t k = 3; k < 10; ++k) {
            INFO("visit " << k);
            std::vector<int> b = v.part.at(B)[k];
            std::sort(b.begin(), b.end());
            CHECK(b == std::vector<int>({ part_s(70), part_s(90) }));
        }
        CHECK_FALSE(v.has_tag);
    }
    SECTION("object base above the overhang speed: the object never leaves its base")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "95" } })));
        CHECK(v.part.at(A) == plain.part.at(A));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(95)));
        CHECK_FALSE(v.has_tag);
    }
}

TEST_CASE("PR 3 overrides set to follow the filament leave the G-code as it was", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "auxiliary_fan", "1" } });
    const std::string plain    = slice_two(config, DynamicPrintConfig());
    const std::string followed = slice_two(config, object_config({ { "obj_fan_min_speed", "-1" }, { "obj_fan_max_speed", "-1" },
                                                                   { "obj_fan_cooling_layer_time", "-1" },
                                                                   { "obj_additional_cooling_fan_speed", "-1" },
                                                                   { "obj_optional_cooling_fan_speed", "-1" } }));
    CHECK(gm_lines(plain) == gm_lines(followed));
    // Negative control: a set value does change the G-code.
    const std::string set = slice_two(config, object_config({ { "obj_additional_cooling_fan_speed", "0" } }));
    CHECK(gm_lines(plain) != gm_lines(set));
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 4: the role fan speeds (obj_overhang_fan_speed, obj_internal_bridge_fan_speed, obj_support_material_interface_fan_speed,
// obj_ironing_fan_speed), the first layers' fan (obj_close_fan_the_first_x_layers, obj_full_fan_speed_layer) and the
// layer-time slowdown (obj_slow_down_layer_time, obj_slow_down_min_speed, obj_dont_slow_down_outer_wall,
// obj_slow_down_for_layer_cooling), carried by PR 3's fan tag.

TEST_CASE("An object's overhang fan speed governs its own overhang boost", "[ObjectFilamentOverrides]")
{
    // Every outer wall under the overhang fan (threshold 0 %) at 90 %, the layer fan at 40 %.
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "enable_overhang_bridge_fan", "1" }, { "overhang_fan_threshold", "0%" },
                                    { "overhang_fan_speed", "90" } });
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.part.at(B).size() >= 10);
    for (size_t k = 3; k < 10; ++k) {
        INFO("visit " << k);
        std::vector<int> b = plain.part.at(B)[k];
        std::sort(b.begin(), b.end());
        REQUIRE(b == std::vector<int>({ part_s(40), part_s(90) }));
    }

    SECTION("an overhang speed at the object's base stops the boost on that object only")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_overhang_fan_speed", "40" } })));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(40)));
        CHECK(v.part.at(A) == plain.part.at(A));
        CHECK_FALSE(v.has_tag);
    }
    SECTION("a lower part fan with its own overhang speed (the PR 3 gap): no filament boost")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_fan_max_speed", "70" }, { "obj_overhang_fan_speed", "70" } })));
        CHECK(visits_only(v.part.at(B), 3, 10, part_s(70)));
        CHECK(v.part.at(A) == plain.part.at(A));
    }
    SECTION("another overhang speed")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_overhang_fan_speed", "60" } })));
        for (size_t k = 3; k < 10; ++k) {
            INFO("visit " << k);
            std::vector<int> b = v.part.at(B)[k];
            std::sort(b.begin(), b.end());
            CHECK(b == std::vector<int>({ part_s(40), part_s(60) }));
        }
        CHECK(v.part.at(A) == plain.part.at(A));
    }
}

TEST_CASE("An object's overhang fan threshold", "[ObjectFilamentOverrides]")
{
    // The filament's threshold 95 %: the cubes' straight walls never reach it, so no overhang fan. Internal bridges
    // (over the sparse infill) run at the layer's 40 %.
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "enable_overhang_bridge_fan", "1" }, { "overhang_fan_threshold", "95%" },
                                    { "overhang_fan_speed", "90" }, { "internal_bridge_fan_speed", "40" } });
    const auto has = [](const std::vector<int> &values, int v) { return std::find(values.begin(), values.end(), v) != values.end(); };
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.part.at(B).size() >= 10);
    for (const std::vector<int> &visit : plain.part.at(B))
        REQUIRE_FALSE(has(visit, part_s(90)));

    // ofo_b at 0 %: every outer wall of it gets the overhang fan.
    const Fans v = read_fans(slice_two(config, object_config({ { "obj_overhang_fan_threshold", "0%" } })));
    REQUIRE(v.part.at(B).size() >= 10);
    for (size_t k = 3; k < 10; ++k) {
        INFO("visit " << k);
        CHECK(has(v.part.at(B)[k], part_s(90)));
    }
    CHECK(v.part.at(A) == plain.part.at(A));
    CHECK_FALSE(v.has_tag);
}

TEST_CASE("An object's ironing fan speed applies where the filament sets none", "[ObjectFilamentOverrides]")
{
    // The filament's ironing fan is -1 (no region): only the object's value opens one, on its ironed top layer.
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "ironing_type", "top" } });
    const auto count = [](const std::vector<std::vector<int>> &visits, int value) {
        size_t n = 0;
        for (const std::vector<int> &visit : visits)
            n += std::count(visit.begin(), visit.end(), value);
        return n;
    };
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.part.at(B).size() >= 10);
    REQUIRE(part_s(10) != part_s(40));
    REQUIRE(count(plain.part.at(B), part_s(10)) == 0);

    const Fans v = read_fans(slice_two(config, object_config({ { "obj_ironing_fan_speed", "10" } })));
    // The ironed top of ofo_b, and nothing else, runs at 10 %.
    CHECK(count(v.part.at(B), part_s(10)) >= 1);
    CHECK(count(v.part.at(B), part_s(10)) <= 2);
    CHECK(v.part.at(A) == plain.part.at(A));
    CHECK_FALSE(v.has_tag);
}

TEST_CASE("No cooling for the first N layers per object", "[ObjectFilamentOverrides]")
{
    // The filament: fan off for the first 3 layers, then 40 %.
    const DynamicPrintConfig config = fan_config(1, false);
    const Fans plain = read_fans(slice_two(config, DynamicPrintConfig()));
    REQUIRE(visits_only(plain.part.at(B), 0, 3, 0));
    REQUIRE(visits_only(plain.part.at(B), 3, 10, part_s(40)));

    SECTION("fewer layers: the object's fan starts on layer 2")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_close_fan_the_first_x_layers", "1" } })));
        CHECK(visits_only(v.part.at(B), 0, 1, 0));
        CHECK(visits_only(v.part.at(B), 1, 10, part_s(40)));
        CHECK(v.part.at(A) == plain.part.at(A));
        CHECK_FALSE(v.has_tag);
    }
    SECTION("more layers: the object's fan stays off until layer 7")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_close_fan_the_first_x_layers", "6" } })));
        CHECK(visits_only(v.part.at(B), 0, 6, 0));
        CHECK(visits_only(v.part.at(B), 6, 10, part_s(40)));
        CHECK(v.part.at(A) == plain.part.at(A));
    }
    SECTION("full fan speed layer: the object ramps up, the other does not")
    {
        const Fans v = read_fans(slice_two(config, object_config({ { "obj_full_fan_speed_layer", "8" } })));
        REQUIRE(v.part.at(B).size() >= 10);
        REQUIRE(v.part.at(B)[3].size() == 1);
        CHECK(v.part.at(B)[3].front() > 0);
        CHECK(v.part.at(B)[3].front() < part_s(40));
        CHECK(visits_only(v.part.at(B), 8, 10, part_s(40)));
        CHECK(v.part.at(A) == plain.part.at(A));
    }
}

namespace {

// Inner and outer moves at 30 mm/s, the layer-time slowdown on with a 1 s minimum layer time (never reached: no
// slowdown), a 1 mm/s minimum print speed.
DynamicPrintConfig slowdown_config()
{
    DynamicPrintConfig config = flow_config(20.);
    config.set_deserialize_strict({ { "outer_wall_speed", "30" }, { "inner_wall_speed", "30" }, { "sparse_infill_speed", "30" },
                                    { "internal_solid_infill_speed", "30" }, { "top_surface_speed", "30" },
                                    { "initial_layer_speed", "30" }, { "initial_layer_infill_speed", "30" },
                                    { "gap_infill_speed", "30" }, { "enable_overhang_bridge_fan", "0" },
                                    { "slow_down_for_layer_cooling", "1" }, { "slow_down_layer_time", "1" },
                                    { "slow_down_min_speed", "1" }, { "dont_slow_down_outer_wall", "0" },
                                    { "enable_arc_fitting", "0" } });
    return config;
}

} // namespace

TEST_CASE("An object's own minimum layer time slows only that object", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = slowdown_config();
    const FlowAndPa plain = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.extrusion_time.at(B) > 1.);

    SECTION("a longer minimum layer time on ofo_b")
    {
        const std::string gcode = slice_two(config, object_config({ { "obj_slow_down_layer_time", "60" } }));
        const FlowAndPa   v     = read_flow_and_pa(gcode);
        CHECK(v.extrusion_time.at(B) > 2. * plain.extrusion_time.at(B));
        CHECK_THAT(v.extrusion_time.at(A), WithinAbs(plain.extrusion_time.at(A), 1e-3));
        CHECK(gcode.find("_OBJ_") == std::string::npos);
    }
    SECTION("ofo_b opts out: ofo_a takes the whole slowdown")
    {
        config.set_deserialize_strict({ { "slow_down_layer_time", "60" } });
        const FlowAndPa slowed = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
        REQUIRE(slowed.extrusion_time.at(B) > 2. * plain.extrusion_time.at(B));
        const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_slow_down_for_layer_cooling", "off" } })));
        CHECK_THAT(v.extrusion_time.at(B), WithinAbs(plain.extrusion_time.at(B), 1e-3));
        CHECK(v.extrusion_time.at(A) > slowed.extrusion_time.at(A) + 1.);
    }
    SECTION("ofo_b's own minimum print speed")
    {
        config.set_deserialize_strict({ { "slow_down_layer_time", "60" } });
        const FlowAndPa slowed = read_flow_and_pa(slice_two(config, DynamicPrintConfig()));
        const FlowAndPa v = read_flow_and_pa(slice_two(config, object_config({ { "obj_slow_down_min_speed", "25" } })));
        // Never below 25 mm/s from 30: at most 30 / 25 longer (plus rounding).
        CHECK(v.extrusion_time.at(B) <= plain.extrusion_time.at(B) * 1.25);
        CHECK(slowed.extrusion_time.at(B) > plain.extrusion_time.at(B) * 1.5);
        CHECK(v.extrusion_time.at(A) > slowed.extrusion_time.at(A) + 1.);
    }
}

namespace {

// The slowest outer-wall extrusion of each object, mm/s (the moves after a ";TYPE:Outer wall" role tag).
std::map<std::string, double> slowest_outer_wall(const std::string &gcode)
{
    std::map<std::string, double> out;
    std::istringstream            in(gcode);
    std::string                   line, open;
    double                        x = 0., y = 0., f = 0.;
    bool                          outer = false;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.rfind("; printing object ", 0) == 0) {
            open = line.substr(18, line.find(' ', 18) - 18);
            out.emplace(open, 1e9);
            continue;
        }
        if (line.rfind("; stop printing object ", 0) == 0) {
            open.clear();
            continue;
        }
        if (line.find("TYPE:") != std::string::npos || line.find("FEATURE:") != std::string::npos)
            outer = line.find("Outer wall") != std::string::npos;
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        const std::string code = line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3);
        bool has_x, has_y, has_e, has_f;
        const double nx = word_value(code, 'X', has_x);
        const double ny = word_value(code, 'Y', has_y);
        const double e  = word_value(code, 'E', has_e);
        const double nf = word_value(code, 'F', has_f);
        if (has_f)
            f = nf;
        const double len = std::hypot((has_x ? nx : x) - x, (has_y ? ny : y) - y);
        if (has_x)
            x = nx;
        if (has_y)
            y = ny;
        if (outer && !open.empty() && has_e && e > 0. && len >= 0.5 && f > 0.)
            out[open] = std::min(out[open], f / 60.);
    }
    return out;
}

} // namespace

TEST_CASE("An object may keep its outer walls out of the slowdown", "[ObjectFilamentOverrides]")
{
    // Every layer slowed to 60 s, outer walls included (the filament's "Don't slow down outer walls" off).
    DynamicPrintConfig config = slowdown_config();
    config.set_deserialize_strict({ { "slow_down_layer_time", "60" } });
    const std::map<std::string, double> plain = slowest_outer_wall(slice_two(config, DynamicPrintConfig()));
    REQUIRE(plain.at(B) < 25.);

    const std::map<std::string, double> v =
        slowest_outer_wall(slice_two(config, object_config({ { "obj_dont_slow_down_outer_wall", "on" } })));
    CHECK(v.at(B) > 29.9);
    CHECK(v.at(A) < 25.);
}

TEST_CASE("An object's slowdown values are ignored while consistent layer time is on", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = slowdown_config();
    config.set_deserialize_strict({ { "consistent_layer_time", "1" }, { "consistent_layer_time_target", "15" },
                                    { "consistent_layer_time_tolerance", "1" },
                                    { "consistent_layer_time_max_speedup", "300%" }, { "consistent_layer_time_wait", "off" } });
    const std::string plain = slice_two(config, DynamicPrintConfig());
    // The mode did act on this plate (else the comparison proves nothing): it writes its comment on the layers it controls.
    REQUIRE_FALSE(read_flow_and_pa(plain).clt_comments.empty());
    const std::string v     = slice_two(config, object_config({ { "obj_slow_down_layer_time", "60" }, { "obj_slow_down_min_speed", "25" },
                                                                { "obj_slow_down_for_layer_cooling", "off" } }));
    CHECK(gm_lines(plain) == gm_lines(v));
    CHECK(v.find("_OBJ_") == std::string::npos);
}

TEST_CASE("PR 4 overrides set to follow the filament leave the G-code as it was", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = slowdown_config();
    config.set_deserialize_strict({ { "slow_down_layer_time", "20" }, { "enable_overhang_bridge_fan", "1" },
                                    { "overhang_fan_threshold", "0%" }, { "overhang_fan_speed", "90" } });
    const std::string plain    = slice_two(config, DynamicPrintConfig());
    const std::string followed = slice_two(config, object_config({ { "obj_overhang_fan_speed", "-1" }, { "obj_internal_bridge_fan_speed", "-1" },
                                                                   { "obj_support_material_interface_fan_speed", "-1" },
                                                                   { "obj_ironing_fan_speed", "-1" },
                                                                   { "obj_close_fan_the_first_x_layers", "-1" },
                                                                   { "obj_full_fan_speed_layer", "-1" },
                                                                   { "obj_slow_down_layer_time", "-1" },
                                                                   { "obj_slow_down_min_speed", "-1" },
                                                                   { "obj_dont_slow_down_outer_wall", "follow" },
                                                                   { "obj_slow_down_for_layer_cooling", "follow" } }));
    CHECK(gm_lines(plain) == gm_lines(followed));
    // Negative control: a set value does change the G-code.
    const std::string set = slice_two(config, object_config({ { "obj_slow_down_layer_time", "60" } }));
    CHECK(gm_lines(plain) != gm_lines(set));
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 5: the nozzle temperature delta (obj_nozzle_temperature_delta, design 7.2). Case A: a filament every object of which
// asks for the same delta takes it for the whole plate. Case B: print by object, a wait before each copy whose delta
// differs. Case C: by layer and shared, ignored unless the object opts in (obj_temperature_change_in_layers): then M104
// without waits inside the layer.

namespace {

const std::string C = "ofo_c";

// First layer 215, other layers 210, recommended range 190-240, for every filament. Marlin 2.
DynamicPrintConfig temperature_config(int filaments, bool tower)
{
    DynamicPrintConfig config = base_config(filaments, tower);
    const size_t n = size_t(filaments);
    config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values = std::vector<int>(n, 215);
    config.option<ConfigOptionInts>("nozzle_temperature")->values               = std::vector<int>(n, 210);
    config.option<ConfigOptionInts>("nozzle_temperature_range_low")->values     = std::vector<int>(n, 190);
    config.option<ConfigOptionInts>("nozzle_temperature_range_high")->values    = std::vector<int>(n, 240);
    config.set_deserialize_strict({ { "gcode_flavor", "marlin2" }, { "enable_arc_fitting", "0" } });
    return config;
}

// Cubes "ofo_a", "ofo_b", "ofo_c" 40 mm apart, each with its object config and 1-based filament.
void build_model(Model &model, const std::vector<std::pair<DynamicPrintConfig, int>> &parts)
{
    const std::string names[] = { A, B, C };
    for (size_t i = 0; i < parts.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = names[i];
        object->add_volume(make_cube(10., 10., 2.));
        object->add_instance()->set_offset(Vec3d(40. + 40. * double(i), 60., 0.));
        object->config.apply(parts[i].first);
        if (parts[i].second > 1)
            object->volumes.front()->config.set("extruder", parts[i].second);
        object->ensure_on_bed();
    }
}

std::string slice_parts(const DynamicPrintConfig &config, const std::vector<std::pair<DynamicPrintConfig, int>> &parts,
                        double *estimated_time = nullptr)
{
    Print print;
    Model model;
    build_model(model, parts);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    GCodeProcessorResult result;
    const std::string gcode = Slic3r::Test::gcode(print, result);
    if (estimated_time != nullptr)
        *estimated_time = double(result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time);
    return gcode;
}

ObjectTemperatureDeltas resolve_parts(const DynamicPrintConfig &config, const std::vector<std::pair<DynamicPrintConfig, int>> &parts)
{
    Print print;
    Model model;
    build_model(model, parts);
    print.apply(model, config);
    return print.object_temperature_deltas();
}

void add_distinct_temp(std::vector<int> &values, int v)
{
    if (std::find(values.begin(), values.end(), v) == values.end())
        values.push_back(v);
}

// The nozzle temperature of the printing tool at every extrusion move, per object visit (first layer and the others
// apart) and outside the visits, and every temperature line.
struct Temps
{
    std::map<std::string, std::vector<int>> first_layer; // distinct temperatures at the visit's extrusions, Z <= 0.2
    std::map<std::string, std::vector<int>> other_layers;
    std::vector<int>                        outside_at_extrusion;
    std::vector<int>                        outside_values;     // S > 0 of the M104 / M109 outside visits after the first extrusion
    std::vector<std::string>                lines;              // every M104 / M109 line
    int                                     waits_after_start = 0; // M109 after the first extrusion
    std::vector<int>                        wait_tags;          // the seconds of each OBJ_TEMPERATURE_WAIT tag
};

Temps read_temps(const std::string &gcode)
{
    Temps              out;
    std::istringstream in(gcode);
    std::string        line, open;
    std::map<int, int> temp;
    int                tool = 0;
    double             z    = 0.;
    bool               extruded = false;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.rfind("; printing object ", 0) == 0) {
            open = line.substr(18, line.find(' ', 18) - 18);
            continue;
        }
        if (line.rfind("; stop printing object ", 0) == 0) {
            open.clear();
            continue;
        }
        if (line.rfind("; OBJ_TEMPERATURE_WAIT ", 0) == 0) {
            out.wait_tags.push_back(std::atoi(line.c_str() + 23));
            continue;
        }
        if (line.size() > 1 && line[0] == 'T' && std::isdigit((unsigned char) line[1])) {
            tool = std::atoi(line.c_str() + 1);
            continue;
        }
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("M104 ", 0) == 0 || code.rfind("M109 ", 0) == 0) {
            out.lines.push_back(code);
            bool has_s, has_t;
            const int s = int(word_value(code.substr(5), 'S', has_s));
            const int t = int(word_value(code.substr(5), 'T', has_t));
            if (has_s)
                temp[has_t ? t : tool] = s;
            if (extruded && code[3] == '9')
                ++out.waits_after_start;
            // The end G-code's heaters off (S0) is not a print temperature.
            if (extruded && open.empty() && has_s && s > 0)
                add_distinct_temp(out.outside_values, s);
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        bool has_x, has_y, has_z, has_e;
        word_value(code.substr(3), 'X', has_x);
        word_value(code.substr(3), 'Y', has_y);
        const double nz = word_value(code.substr(3), 'Z', has_z);
        const double e  = word_value(code.substr(3), 'E', has_e);
        if (has_z)
            z = nz;
        if (!(has_e && e > 0. && (has_x || has_y)))
            continue;
        extruded = true;
        const int t = temp.count(tool) ? temp[tool] : -1;
        if (open.empty())
            add_distinct_temp(out.outside_at_extrusion, t);
        else
            add_distinct_temp(z <= 0.2 + 1e-6 ? out.first_layer[open] : out.other_layers[open], t);
    }
    return out;
}

bool only_temp(const std::map<std::string, std::vector<int>> &m, const std::string &object, int v)
{
    auto it = m.find(object);
    return it != m.end() && it->second == std::vector<int>{ v };
}

} // namespace

TEST_CASE("PR 5: how the temperature delta is resolved per filament", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig plus10 = object_config({ { "obj_nozzle_temperature_delta", "10" } });
    const DynamicPrintConfig plus10_in_layers = object_config({ { "obj_nozzle_temperature_delta", "10" },
                                                                { "obj_temperature_change_in_layers", "1" } });
    using Ignored = ObjectTemperatureDeltas::Ignored;
    SECTION("nothing set: nothing")
    {
        CHECK(resolve_parts(temperature_config(1, false), { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }).empty());
    }
    SECTION("the filament prints only that object: the whole plate (case A)")
    {
        const ObjectTemperatureDeltas d = resolve_parts(temperature_config(2, false), { { DynamicPrintConfig(), 1 }, { plus10, 2 } });
        CHECK(d.plate == std::map<unsigned int, int>{ { 1u, 10 } });
        CHECK(d.by_object.empty());
        CHECK(d.ignored.empty());
    }
    SECTION("the same delta on every object (Process tab): the whole plate (case A)")
    {
        DynamicPrintConfig config = temperature_config(1, false);
        config.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "-5" } });
        CHECK(resolve_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }).plate ==
              std::map<unsigned int, int>{ { 0u, -5 } });
    }
    SECTION("shared by layer: ignored (D8)")
    {
        const ObjectTemperatureDeltas d = resolve_parts(temperature_config(1, false), { { DynamicPrintConfig(), 1 }, { plus10, 1 } });
        CHECK(d.plate.empty());
        CHECK(d.in_layers.empty());
        REQUIRE(d.ignored.size() == 1);
        CHECK(d.ignored.front().reason == Ignored::SharedByLayer);
        CHECK(d.ignored.front().object == B);
        CHECK(d.ignored.front().delta == 10);
    }
    SECTION("shared by layer, the object opts in: inside layers (case C)")
    {
        const ObjectTemperatureDeltas d = resolve_parts(temperature_config(1, false), { { DynamicPrintConfig(), 1 }, { plus10_in_layers, 1 } });
        CHECK(d.in_layers == std::set<unsigned int>{ 0u });
        CHECK(d.ignored.empty());
    }
    SECTION("the opt-in is refused while consistent layer time is on")
    {
        DynamicPrintConfig config = temperature_config(1, false);
        config.set_deserialize_strict({ { "consistent_layer_time", "1" } });
        const ObjectTemperatureDeltas d = resolve_parts(config, { { DynamicPrintConfig(), 1 }, { plus10_in_layers, 1 } });
        CHECK(d.in_layers.empty());
        REQUIRE(d.ignored.size() == 1);
        CHECK(d.ignored.front().reason == Ignored::ConsistentLayerTime);
    }
    SECTION("shared, print by object: per object block (case B)")
    {
        DynamicPrintConfig config = temperature_config(1, false);
        config.set_deserialize_strict({ { "print_sequence", "by object" } });
        const ObjectTemperatureDeltas d = resolve_parts(config, { { DynamicPrintConfig(), 1 }, { plus10, 1 } });
        CHECK(d.by_object == std::set<unsigned int>{ 0u });
        CHECK(d.plate.empty());
    }
    SECTION("the filament selector names a filament the object does not print: nothing")
    {
        const DynamicPrintConfig sel = object_config({ { "obj_nozzle_temperature_delta", "10" }, { "obj_override_filament", "2" } });
        CHECK(resolve_parts(temperature_config(2, false), { { DynamicPrintConfig(), 1 }, { sel, 1 } }).empty());
    }
}

TEST_CASE("PR 5: a filament that prints only the object takes its delta for the whole plate (case A)", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig plus10 = object_config({ { "obj_nozzle_temperature_delta", "10" } });
    SECTION("no tower")
    {
        const DynamicPrintConfig config = temperature_config(2, false);
        const Temps plain = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 2 } }));
        const Temps v     = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { plus10, 2 } }));
        CHECK(only_temp(plain.first_layer, B, 215));
        CHECK(only_temp(plain.other_layers, B, 210));
        CHECK(only_temp(v.first_layer, B, 225));
        CHECK(only_temp(v.other_layers, B, 220));
        CHECK(only_temp(v.first_layer, A, 215));
        CHECK(only_temp(v.other_layers, A, 210));
        // No line added: the filament's own temperature lines carry it, no wait anywhere.
        CHECK(v.lines.size() == plain.lines.size());
        CHECK(v.waits_after_start == plain.waits_after_start);
        CHECK(v.wait_tags.empty());
    }
    SECTION("with a prime tower: the tower heats the filament to the plate's temperature, nothing more is written")
    {
        const DynamicPrintConfig config = temperature_config(2, true);
        const Temps plain = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 2 } }));
        const Temps v     = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { plus10, 2 } }));
        CHECK(only_temp(v.first_layer, B, 225));
        CHECK(only_temp(v.other_layers, B, 220));
        CHECK(only_temp(v.other_layers, A, 210));
        CHECK(v.lines.size() == plain.lines.size());
        CHECK(v.waits_after_start == plain.waits_after_start);
    }
    SECTION("kept inside the filament's range")
    {
        const Temps v = read_temps(slice_parts(temperature_config(2, false),
                                               { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_nozzle_temperature_delta", "40" } }), 2 } }));
        CHECK(only_temp(v.first_layer, B, 240));
        CHECK(only_temp(v.other_layers, B, 240));
    }
}

TEST_CASE("PR 5: a delta on a shared filament by layer is ignored without the opt-in", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = temperature_config(1, false);
    const std::string plain = slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } });
    const std::string v     = slice_parts(config, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_nozzle_temperature_delta", "10" } }), 1 } });
    CHECK(gm_lines(plain) == gm_lines(v));
    CHECK(v.find("OBJ_TEMPERATURE_WAIT") == std::string::npos);
}

TEST_CASE("PR 5: with the opt-in, a shared filament changes temperature inside layers without waits (case C)", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig plus10_in_layers = object_config({ { "obj_nozzle_temperature_delta", "10" },
                                                                { "obj_temperature_change_in_layers", "1" } });
    SECTION("one filament")
    {
        const DynamicPrintConfig config = temperature_config(1, false);
        const Temps plain = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }));
        const Temps v     = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { plus10_in_layers, 1 } }));
        CHECK(only_temp(v.first_layer, B, 225));
        CHECK(only_temp(v.other_layers, B, 220));
        CHECK(only_temp(v.first_layer, A, 215));
        CHECK(only_temp(v.other_layers, A, 210));
        // No wait inside the layers (that is PR 7), no estimate tag.
        CHECK(v.waits_after_start == plain.waits_after_start);
        CHECK(v.wait_tags.empty());
        // Outside the visits only the filament's own temperatures are written.
        for (int t : v.outside_values) {
            INFO("outside value " << t);
            CHECK((t == 215 || t == 210));
        }
    }
    SECTION("two filaments and a prime tower: the tower and the tool changes keep the filament's temperatures (D13)")
    {
        const DynamicPrintConfig config = temperature_config(2, true);
        const std::vector<std::pair<DynamicPrintConfig, int>> parts = { { DynamicPrintConfig(), 1 }, { plus10_in_layers, 1 },
                                                                         { DynamicPrintConfig(), 2 } };
        const Temps v = read_temps(slice_parts(config, parts));
        CHECK(only_temp(v.other_layers, B, 220));
        CHECK(only_temp(v.other_layers, A, 210));
        CHECK(only_temp(v.other_layers, C, 210));
        for (int t : v.outside_values) {
            INFO("outside value " << t);
            CHECK((t == 215 || t == 210));
        }
        for (int t : v.outside_at_extrusion) {
            INFO("tower / outside extrusion at " << t);
            CHECK((t == 215 || t == 210));
        }
        CHECK(v.wait_tags.empty());
    }
}

TEST_CASE("PR 5: print by object waits for each copy's temperature (case B)", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = temperature_config(1, false);
    config.set_deserialize_strict({ { "print_sequence", "by object" } });
    double      plain_time = 0.;
    const Temps plain      = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }, &plain_time));
    CHECK(plain.wait_tags.empty());
    SECTION("the second copy")
    {
        double      time = 0.;
        const Temps v    = read_temps(slice_parts(config, { { DynamicPrintConfig(), 1 },
                                                            { object_config({ { "obj_nozzle_temperature_delta", "10" } }), 1 } }, &time));
        CHECK(only_temp(v.first_layer, A, 215));
        CHECK(only_temp(v.other_layers, A, 210));
        CHECK(only_temp(v.first_layer, B, 225));
        CHECK(only_temp(v.other_layers, B, 220));
        // One wait, from ofo_a's 210 to ofo_b's first layer 225 at the default 2 degC/s: 7.5 s, booked as 8 s.
        REQUIRE(v.wait_tags == std::vector<int>{ 8 });
        CHECK(v.waits_after_start == plain.waits_after_start + 1);
        CHECK(time - plain_time > 7.5);
    }
    SECTION("the first copy, then back to the filament's for the second")
    {
        const Temps v = read_temps(slice_parts(config, { { object_config({ { "obj_nozzle_temperature_delta", "10" } }), 1 },
                                                         { DynamicPrintConfig(), 1 } }));
        CHECK(only_temp(v.first_layer, A, 225));
        CHECK(only_temp(v.other_layers, A, 220));
        CHECK(only_temp(v.first_layer, B, 215));
        CHECK(only_temp(v.other_layers, B, 210));
        // From the start G-code's 215 to 225 (5 s), then from 220 down to 215 (2.5 s at the default cooling rate).
        CHECK(v.wait_tags == std::vector<int>{ 5, 3 });
    }
    SECTION("two copies with the same delta: no wait between them")
    {
        const DynamicPrintConfig plus10 = object_config({ { "obj_nozzle_temperature_delta", "10" } });
        const Temps v = read_temps(slice_parts(config, { { plus10, 1 }, { plus10, 1 }, { DynamicPrintConfig(), 1 } }));
        CHECK(only_temp(v.other_layers, B, 220));
        CHECK(only_temp(v.other_layers, C, 210));
        CHECK(v.wait_tags.size() == 2);
    }
}

TEST_CASE("PR 5: a zero delta leaves the G-code as it was", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = temperature_config(2, true);
    const std::string plain = slice_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 2 } });
    config.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "0" }, { "obj_temperature_change_in_layers", "1" } });
    const std::string zero = slice_parts(config, { { object_config({ { "obj_nozzle_temperature_delta", "0" } }), 1 }, { DynamicPrintConfig(), 2 } });
    CHECK(gm_lines(plain) == gm_lines(zero));
    CHECK(zero.find("_OBJ_") == std::string::npos);
    CHECK(zero.find("OBJ_TEMPERATURE_WAIT") == std::string::npos);
    // Negative control: a delta does change it.
    const std::string set = slice_parts(config, { { object_config({ { "obj_nozzle_temperature_delta", "5" } }), 1 }, { DynamicPrintConfig(), 2 } });
    CHECK(gm_lines(plain) != gm_lines(set));
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 6: the slice notice (PrintStateBase::SlicingObjectFilamentOverrides). Each trigger is checked where it fires and
// where it must not (negative controls), first through collect_object_filament_override_notices(), then through the
// export, which raises the notice and must not change the G-code.

namespace {

using NoticeKind = ObjectFilamentOverrideNotices::Kind;

ObjectFilamentOverrideNotices collect_parts(const DynamicPrintConfig &config, const std::vector<std::pair<DynamicPrintConfig, int>> &parts,
                                            bool consistent_layer_time_acts = false)
{
    Print print;
    Model model;
    build_model(model, parts);
    print.apply(model, config);
    return collect_object_filament_override_notices(print, consistent_layer_time_acts);
}

struct NoticeSlice
{
    std::string gcode;
    bool        has_notice = false;
    std::string notice;
};

NoticeSlice notice_slice(const DynamicPrintConfig &config, const std::vector<std::pair<DynamicPrintConfig, int>> &parts)
{
    Print print;
    Model model;
    build_model(model, parts);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    NoticeSlice out;
    out.gcode = Slic3r::Test::gcode(print);
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
        if (w.message_id == int(PrintStateBase::SlicingObjectFilamentOverrides)) {
            out.has_notice = true;
            out.notice     = w.message;
        }
    return out;
}

bool has_text(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

// Every print speed `speed` mm/s, no slowdown, no flow cap in the way: the object visits take about as long as the speed
// says. A printer with an auxiliary fan.
DynamicPrintConfig aux_visit_config(const char *speed)
{
    DynamicPrintConfig config = fan_config(1, false);
    config.set_deserialize_strict({ { "auxiliary_fan", "1" }, { "filament_max_volumetric_speed", "100" },
                                    { "outer_wall_speed", speed }, { "inner_wall_speed", speed }, { "sparse_infill_speed", speed },
                                    { "internal_solid_infill_speed", speed }, { "top_surface_speed", speed },
                                    { "initial_layer_speed", speed }, { "initial_layer_infill_speed", speed },
                                    { "gap_infill_speed", speed } });
    // Accelerations high enough that the short moves of a 10 mm cube reach the speed.
    for (const char *key : { "default_acceleration", "outer_wall_acceleration", "inner_wall_acceleration", "initial_layer_acceleration",
                             "top_surface_acceleration", "travel_acceleration", "sparse_infill_acceleration",
                             "internal_solid_infill_acceleration", "bridge_acceleration" })
        config.set_deserialize_strict({ { key, "20000" } });
    for (const char *key : { "machine_max_acceleration_x", "machine_max_acceleration_y", "machine_max_acceleration_extruding",
                             "machine_max_acceleration_travel" })
        config.set_deserialize_strict({ { key, "20000,20000" } });
    for (const char *key : { "machine_max_speed_x", "machine_max_speed_y" })
        config.set_deserialize_strict({ { key, "1000,1000" } });
    return config;
}

} // namespace

TEST_CASE("PR 6: no notice on a plate without overrides", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = temperature_config(1, false);
    CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }).empty());
    const NoticeSlice plain = notice_slice(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } });
    CHECK_FALSE(plain.has_notice);
    // Every key at its follow value: still nothing.
    const DynamicPrintConfig follow = object_config({ { "obj_z_hop", "-1" }, { "obj_wipe", "follow" },
                                                      { "obj_pressure_advance", "-1" }, { "obj_nozzle_temperature_delta", "0" },
                                                      { "obj_override_filament", "1" } });
    CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { follow, 1 } }).empty());
    CHECK_FALSE(notice_slice(config, { { DynamicPrintConfig(), 1 }, { follow, 1 } }).has_notice);
}

TEST_CASE("PR 6: the notice counts the objects that use overrides", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = temperature_config(1, false);
    SECTION("one object of two")
    {
        const NoticeSlice s = notice_slice(config, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_z_hop", "0" } }), 1 } });
        REQUIRE(s.has_notice);
        CHECK(has_text(s.notice, "1 object uses filament overrides: \"ofo_b\"."));
        // The notice changes no G-code: the same plate's G-code as before PR 6 is checked by the gate; here at least
        // the notice text is not in it.
        CHECK_FALSE(has_text(s.gcode, "filament overrides"));
    }
    SECTION("a Process-tab value counts every object")
    {
        config.set_deserialize_strict({ { "obj_z_hop", "0" } });
        const ObjectFilamentOverrideNotices n = collect_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } });
        CHECK(n.objects == std::vector<std::string>{ A, B });
        CHECK(n.entries.empty());
        CHECK(has_text(notice_slice(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }).notice,
                       "2 objects use filament overrides"));
    }
}

TEST_CASE("PR 6: an object's pressure advance on a filament that keeps it off is reported", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig pa = object_config({ { "obj_pressure_advance", "0.05" } });
    SECTION("pressure advance off: reported")
    {
        DynamicPrintConfig config = pa_config(1, false);
        config.option<ConfigOptionBools>("enable_pressure_advance")->values = { 0 };
        const ObjectFilamentOverrideNotices n = collect_parts(config, { { DynamicPrintConfig(), 1 }, { pa, 1 } });
        REQUIRE(n.count(NoticeKind::PressureAdvanceOff) == 1);
        CHECK(n.entries.front().object == B);
        CHECK(n.entries.front().filament == 0);
        CHECK_THAT(n.entries.front().value, WithinAbs(0.05, 1e-9));
        CHECK(has_text(notice_slice(config, { { DynamicPrintConfig(), 1 }, { pa, 1 } }).notice, "pressure advance 0.05 is not used"));
    }
    SECTION("pressure advance on: not reported")
    {
        CHECK(collect_parts(pa_config(1, false), { { DynamicPrintConfig(), 1 }, { pa, 1 } }).count(NoticeKind::PressureAdvanceOff) == 0);
    }
    SECTION("no object pressure advance: not reported")
    {
        DynamicPrintConfig config = pa_config(1, false);
        config.option<ConfigOptionBools>("enable_pressure_advance")->values = { 0 };
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_z_hop", "0" } }), 1 } })
                  .count(NoticeKind::PressureAdvanceOff) == 0);
    }
    SECTION("the filament selector leaves out a filament the value does not apply to")
    {
        DynamicPrintConfig config = pa_config(2, false);
        config.option<ConfigOptionBools>("enable_pressure_advance")->values = { 1, 0 };
        // ofo_b prints with filament 2 (PA off), the value applies to filament 1 only.
        const DynamicPrintConfig pa_f1 = object_config({ { "obj_pressure_advance", "0.05" }, { "obj_override_filament", "1" } });
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { pa_f1, 2 } }).count(NoticeKind::PressureAdvanceOff) == 0);
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { pa, 2 } }).count(NoticeKind::PressureAdvanceOff) == 1);
    }
}

TEST_CASE("PR 6: retraction overrides under firmware retraction are reported (D12)", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig fw = base_config(1, false);
    fw.set_deserialize_strict({ { "use_firmware_retraction", "1" }, { "gcode_flavor", "marlin2" } });
    const DynamicPrintConfig length = object_config({ { "obj_retraction_length", "2" } });
    CHECK(collect_parts(fw, { { DynamicPrintConfig(), 1 }, { length, 1 } }).count(NoticeKind::FirmwareRetraction) == 1);
    CHECK(collect_parts(fw, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_deretraction_speed", "20" } }), 1 } })
              .count(NoticeKind::FirmwareRetraction) == 1);
    // Negative controls: no firmware retraction; or only a z-hop override (it still acts).
    CHECK(collect_parts(base_config(1, false), { { DynamicPrintConfig(), 1 }, { length, 1 } }).count(NoticeKind::FirmwareRetraction) == 0);
    CHECK(collect_parts(fw, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_z_hop", "0" } }), 1 } })
              .count(NoticeKind::FirmwareRetraction) == 0);
}

TEST_CASE("PR 6: slowdown values under consistent layer time are reported", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig slow = object_config({ { "obj_slow_down_layer_time", "60" } });
    SECTION("the trigger")
    {
        const DynamicPrintConfig config = slowdown_config();
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { slow, 1 } }, true).count(NoticeKind::SlowdownConsistentLayerTime) == 1);
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { slow, 1 } }, false).count(NoticeKind::SlowdownConsistentLayerTime) == 0);
        CHECK(collect_parts(config, { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_fan_max_speed", "50" } }), 1 } }, true)
                  .count(NoticeKind::SlowdownConsistentLayerTime) == 0);
    }
    SECTION("the export passes whether the mode acts")
    {
        DynamicPrintConfig config = slowdown_config();
        const NoticeSlice off = notice_slice(config, { { DynamicPrintConfig(), 1 }, { slow, 1 } });
        REQUIRE(off.has_notice);
        CHECK_FALSE(has_text(off.notice, "consistent layer time"));
        config.set_deserialize_strict({ { "consistent_layer_time", "1" }, { "consistent_layer_time_target", "15" },
                                        { "consistent_layer_time_tolerance", "1" },
                                        { "consistent_layer_time_max_speedup", "300%" }, { "consistent_layer_time_wait", "off" } });
        const NoticeSlice on = notice_slice(config, { { DynamicPrintConfig(), 1 }, { slow, 1 } });
        REQUIRE(on.has_notice);
        CHECK(has_text(on.notice, "slowdown values are not used while consistent layer time is on"));
    }
}

TEST_CASE("PR 6: ignored and clamped temperature changes are reported", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig plus10 = object_config({ { "obj_nozzle_temperature_delta", "10" } });
    SECTION("shared by layer: ignored, with the reason")
    {
        const DynamicPrintConfig config = temperature_config(1, false);
        const ObjectFilamentOverrideNotices n = collect_parts(config, { { DynamicPrintConfig(), 1 }, { plus10, 1 } });
        REQUIRE(n.count(NoticeKind::TemperatureIgnored) == 1);
        CHECK(n.entries.front().reason == int(ObjectTemperatureDeltas::Ignored::SharedByLayer));
        CHECK(n.entries.front().object == B);
        const NoticeSlice s = notice_slice(config, { { DynamicPrintConfig(), 1 }, { plus10, 1 } });
        CHECK(has_text(s.notice, "nozzle temperature change +10"));
        CHECK(has_text(s.notice, "is not used: the filament also prints objects with another change"));
    }
    SECTION("the in-layers opt-in under consistent layer time: ignored, with that reason")
    {
        DynamicPrintConfig config = temperature_config(1, false);
        config.set_deserialize_strict({ { "consistent_layer_time", "1" } });
        const ObjectFilamentOverrideNotices n = collect_parts(
            config, { { DynamicPrintConfig(), 1 },
                      { object_config({ { "obj_nozzle_temperature_delta", "10" }, { "obj_temperature_change_in_layers", "1" } }), 1 } });
        REQUIRE(n.count(NoticeKind::TemperatureIgnored) == 1);
        CHECK(n.entries.front().reason == int(ObjectTemperatureDeltas::Ignored::ConsistentLayerTime));
    }
    SECTION("a support interface temperature on the filament: it wins, reported with that reason")
    {
        // Model and support body in filament 1, interface in filament 2, which prints no model. Object B's change also
        // applies to its interface filament (D5), where the interface temperature wins.
        auto iface = [](int interface_temperature) {
            DynamicPrintConfig config = temperature_config(2, false);
            config.set_deserialize_strict({ { "enable_support", "1" },
                                            { "support_filament", "1" },
                                            { "support_interface_filament", "2" },
                                            { "support_interface_nozzle_temperature", std::to_string(interface_temperature) } });
            return config;
        };
        auto interface_entries = [](const ObjectFilamentOverrideNotices &n) {
            std::vector<ObjectFilamentOverrideNotices::Entry> out;
            for (const ObjectFilamentOverrideNotices::Entry &e : n.entries)
                if (e.kind == NoticeKind::TemperatureIgnored && e.reason == int(ObjectTemperatureDeltas::Ignored::InterfaceTemperature))
                    out.push_back(e);
            return out;
        };
        const std::vector<ObjectFilamentOverrideNotices::Entry> set = interface_entries(
            collect_parts(iface(235), { { DynamicPrintConfig(), 1 }, { plus10, 1 } }));
        REQUIRE(set.size() == 1);
        CHECK(set.front().filament == 1);
        CHECK(set.front().object == B);
        // No interface temperature: not reported for that reason.
        CHECK(interface_entries(collect_parts(iface(0), { { DynamicPrintConfig(), 1 }, { plus10, 1 } })).empty());
    }
    SECTION("its own filament (case A): used, not reported")
    {
        const ObjectFilamentOverrideNotices n = collect_parts(temperature_config(2, false), { { DynamicPrintConfig(), 1 }, { plus10, 2 } });
        CHECK(n.count(NoticeKind::TemperatureIgnored) == 0);
        CHECK(n.count(NoticeKind::TemperatureClamped) == 0);
        CHECK(n.objects == std::vector<std::string>{ B });
    }
    SECTION("cut at the filament's range (210 + 40 > 240): reported with the change made")
    {
        const ObjectFilamentOverrideNotices n = collect_parts(
            temperature_config(2, false), { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_nozzle_temperature_delta", "40" } }), 2 } });
        REQUIRE(n.count(NoticeKind::TemperatureClamped) == 1);
        CHECK(n.entries.front().filament == 1);
        CHECK(n.entries.front().got == 30);
        // Inside the range: not reported.
        CHECK(collect_parts(temperature_config(2, false),
                            { { DynamicPrintConfig(), 1 }, { object_config({ { "obj_nozzle_temperature_delta", "20" } }), 2 } })
                  .count(NoticeKind::TemperatureClamped) == 0);
    }
    SECTION("a Process-tab value on every object gives one merged line")
    {
        DynamicPrintConfig config = temperature_config(1, false);
        config.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "40" } });
        const ObjectFilamentOverrideNotices n = collect_parts(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } });
        REQUIRE(n.count(NoticeKind::TemperatureClamped) == 1);
        CHECK(n.entries.front().objects == 2);
        CHECK(has_text(object_filament_override_notice_text(Print(), n), "2 objects: the nozzle temperature change +40"));
    }
}

TEST_CASE("PR 6: auxiliary fan overrides on short object visits are reported (D9)", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig aux_off = object_config({ { "obj_additional_cooling_fan_speed", "0" } });
    SECTION("fast visits on a printer with an auxiliary fan: reported")
    {
        const NoticeSlice s = notice_slice(aux_visit_config("300"), { { DynamicPrintConfig(), 1 }, { aux_off, 1 } });
        REQUIRE(s.has_notice);
        CHECK(has_text(s.notice, "Auxiliary fan overrides change the fan for object visits of"));
    }
    SECTION("slow visits: not reported")
    {
        const NoticeSlice s = notice_slice(aux_visit_config("5"), { { DynamicPrintConfig(), 1 }, { aux_off, 1 } });
        REQUIRE(s.has_notice); // the object count
        CHECK_FALSE(has_text(s.notice, "Auxiliary fan"));
    }
    SECTION("no auxiliary fan on the printer: not reported")
    {
        DynamicPrintConfig config = aux_visit_config("300");
        config.set_deserialize_strict({ { "auxiliary_fan", "0" } });
        CHECK_FALSE(has_text(notice_slice(config, { { DynamicPrintConfig(), 1 }, { aux_off, 1 } }).notice, "Auxiliary fan"));
    }
    SECTION("a Process-tab value: the fan is set once for the whole print, not reported")
    {
        DynamicPrintConfig config = aux_visit_config("300");
        config.set_deserialize_strict({ { "obj_additional_cooling_fan_speed", "0" } });
        CHECK_FALSE(has_text(notice_slice(config, { { DynamicPrintConfig(), 1 }, { DynamicPrintConfig(), 1 } }).notice, "Auxiliary fan"));
    }
}
