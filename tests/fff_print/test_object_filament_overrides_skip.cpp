// Object filament overrides, review 2026-12-21 (#1573 (a), #1574 (a), #1576 (a)): a Bambu printer drops every line
// of a skipped object's label block (M624 ... M625). An object's own values (pressure advance, fans, the case C
// temperature) must be written inside that object's block, and the filament's own values again outside every block,
// so that skipping any object leaves the other objects and the shared G-code (tower, layer changes) as sliced.
//
// Each test slices a Bambu-flavoured plate with exclude-object on, checks on which side of M624 / M625 the lines sit,
// then simulates the printer skipping each object in turn (its blocks deleted) and checks what is in force at every
// extrusion that is left.

#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

const std::string OBJ_P = "ofo_p";
const std::string OBJ_A = "ofo_a";
const std::string OBJ_B = "ofo_b";

struct PlateObject
{
    std::string        name;
    DynamicPrintConfig object_config;
    int                filament = 1; // 1-based
};

// `filaments` filaments on one 0.4 nozzle each, relative E, no skirt or brim, labels and exclude-object on, pressure
// advance on (filament 1: 0.02, filament 2: 0.03).
DynamicPrintConfig skip_config(int filaments, bool tower)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(filaments);
    config.set_num_filaments(filaments);
    const size_t n = size_t(filaments);
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(n, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(n, 0.4);
    config.option<ConfigOptionStrings>("filament_colour")->values  = std::vector<std::string>(n, "#FF0000");
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = tower;
    config.option<ConfigOptionBools>("enable_pressure_advance")->values      = std::vector<unsigned char>(n, 1);
    std::vector<double> pa;
    for (size_t i = 0; i < n; ++i)
        pa.push_back(0.02 + 0.01 * double(i));
    config.option<ConfigOptionFloats>("pressure_advance")->values = pa;
    config.set_deserialize_strict({
        { "printable_area",             "0x0,200x0,200x200,0x200" },
        { "use_relative_e_distances",   "1" },
        { "gcode_label_objects",        "1" },
        { "exclude_object",             "1" },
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
        config.option<ConfigOptionFloats>("wipe_tower_x")->values = { 150. };
        config.option<ConfigOptionFloats>("wipe_tower_y")->values = { 150. };
        config.option<ConfigOptionFloat>("prime_tower_width")->value = 20.;
    }
    return config;
}

// 10 x 10 x 2 mm cubes 30 mm apart, sliced as a Bambu printer (M624 / M625 labels).
std::string slice_bbl(const DynamicPrintConfig &config, const std::vector<PlateObject> &objects)
{
    Print print;
    Model model;
    for (size_t i = 0; i < objects.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = objects[i].name;
        object->add_volume(make_cube(10., 10., 2.));
        object->add_instance()->set_offset(Vec3d(30. + 30. * double(i), 60., 0.));
        object->config.apply(objects[i].object_config);
        if (objects[i].filament > 1)
            object->volumes.front()->config.set("extruder", objects[i].filament);
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.validate();
    print.set_status_silent();
    return Slic3r::Test::gcode(print);
}

DynamicPrintConfig object_config(std::initializer_list<DynamicPrintConfig::SetDeserializeItem> items)
{
    DynamicPrintConfig config;
    config.set_deserialize_strict(items);
    return config;
}

std::vector<std::string> lines_of(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        out.push_back(line);
    }
    return out;
}

bool starts_with(const std::string &line, const char *prefix) { return line.rfind(prefix, 0) == 0; }

// A G-code line with the object whose label block (M624 ... M625) holds it ("" = outside every block) and the object
// visit ("; printing object X" ... "; stop printing object X") it belongs to.
struct Labelled
{
    std::string text;
    std::string block;
    std::string visit;
};

std::vector<Labelled> label_lines(const std::string &gcode)
{
    std::vector<Labelled> out;
    std::string           block, visit, last_named;
    for (const std::string &line : lines_of(gcode)) {
        if (starts_with(line, "; printing object ")) {
            visit = last_named = line.substr(18, line.find(' ', 18) - 18);
        } else if (starts_with(line, "; stop printing object ")) {
            out.push_back({ line, block, visit });
            visit.clear();
            continue;
        } else if (starts_with(line, "M624 ")) {
            block = last_named;
        }
        out.push_back({ line, block, visit });
        if (starts_with(line, "M625"))
            block.clear();
    }
    return out;
}

// The G-code as a Bambu printer runs it with `skipped`'s blocks dropped. The visit comments stay, so the reader below
// still knows which object a line belongs to.
std::string skip_object(const std::string &gcode, const std::string &skipped)
{
    std::string out;
    for (const Labelled &l : label_lines(gcode))
        if (l.block != skipped || starts_with(l.text, "; printing object ") || starts_with(l.text, "; stop printing object "))
            out += l.text + '\n';
    return out;
}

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

std::string code_part(const std::string &line, size_t from)
{
    const size_t semicolon = line.find(';');
    return line.substr(from, semicolon == std::string::npos ? std::string::npos : semicolon - from);
}

// Pressure advance written by an "M900 K<v>" line, or -1.
double pa_of(const std::string &line)
{
    if (!starts_with(line, "M900 "))
        return -1.;
    bool         found;
    const double k = word_value(code_part(line, 5), 'K', found);
    return found ? k : -1.;
}

// An extrusion move (XY with positive E)?
bool is_extrusion(const std::string &line)
{
    if (!starts_with(line, "G1 ") && !starts_with(line, "G2 ") && !starts_with(line, "G3 "))
        return false;
    const std::string code = code_part(line, 3);
    bool has_x, has_y, has_e;
    word_value(code, 'X', has_x);
    word_value(code, 'Y', has_y);
    const double e = word_value(code, 'E', has_e);
    return has_e && e > 0. && (has_x || has_y);
}

void add_distinct(std::vector<double> &values, double v)
{
    if (std::none_of(values.begin(), values.end(), [v](double x) { return std::abs(x - v) < 1e-6; }))
        values.push_back(v);
}

// The distinct values of a quantity in force at the extrusion moves of each object visit ("" = outside every visit).
// `value_of` reads a line that sets the quantity (-1 = the line does not).
// Only extrusions above `min_z` count.
template<class ValueOf>
std::map<std::string, std::vector<double>> in_force_at_extrusions(const std::string &gcode, ValueOf value_of, double min_z = -1.)
{
    std::map<std::string, std::vector<double>> out;
    double                                     current = -1., z = 0.;
    for (const Labelled &l : label_lines(gcode)) {
        if (const double v = value_of(l.text); v >= 0.) {
            current = v;
            continue;
        }
        if (starts_with(l.text, "G1 ") || starts_with(l.text, "G0 ")) {
            bool         has_z;
            const double nz = word_value(code_part(l.text, 3), 'Z', has_z);
            if (has_z)
                z = nz;
        }
        if (is_extrusion(l.text) && current >= 0. && z > min_z)
            add_distinct(out[l.visit], current);
    }
    return out;
}

// Auxiliary fan speed (0-255) written by an "M106 P2 S<v>" line, or -1.
double aux_fan_of(const std::string &line)
{
    if (!starts_with(line, "M106 "))
        return -1.;
    bool         has_p, has_s;
    const std::string code = code_part(line, 5);
    const double p = word_value(code, 'P', has_p);
    const double s = word_value(code, 'S', has_s);
    return has_p && has_s && int(p) == 2 ? s : -1.;
}

bool only_value(const std::map<std::string, std::vector<double>> &values, const std::string &visit, double v)
{
    const auto it = values.find(visit);
    return it != values.end() && it->second.size() == 1 && std::abs(it->second.front() - v) < 1e-6;
}

bool has_value(const std::map<std::string, std::vector<double>> &values, const std::string &visit, double v)
{
    const auto it = values.find(visit);
    return it != values.end() &&
           std::any_of(it->second.begin(), it->second.end(), [v](double x) { return std::abs(x - v) < 1e-6; });
}

// The G and M lines only (the header's time stamp and the config block left out).
std::string commands(const std::string &gcode)
{
    std::string out;
    for (const std::string &line : lines_of(gcode))
        if (starts_with(line, "G") || starts_with(line, "M"))
            out += line + '\n';
    return out;
}

} // namespace

TEST_CASE("Skipped objects on a Bambu printer: an object's pressure advance stays inside its own block", "[ObjectFilamentOverrides]")
{
    // P, A and B on one filament (PA 0.02); A sets 0.05.
    const DynamicPrintConfig config = skip_config(1, false);
    const std::string gcode = slice_bbl(config, { { OBJ_P, {} }, { OBJ_A, object_config({ { "obj_pressure_advance", "0.05" } }) }, { OBJ_B, {} } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);

    // Where the lines are: A's value only inside A's blocks, the filament's again only outside every block.
    int n_set = 0, n_restore = 0;
    for (const Labelled &l : label_lines(gcode)) {
        const double k = pa_of(l.text);
        if (k < 0.)
            continue;
        INFO(l.text << " in block '" << l.block << "'");
        if (std::abs(k - 0.05) < 1e-6) {
            ++n_set;
            CHECK(l.block == OBJ_A);
        } else {
            ++n_restore;
            CHECK(l.block.empty());
        }
    }
    CHECK(n_set >= 1);
    CHECK(n_restore >= 2);

    // Whichever object the printer skips, every object left prints with its own value and nothing else does.
    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto pa = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), pa_of);
            for (const std::string &name : { OBJ_P, OBJ_A, OBJ_B }) {
                INFO(name);
                if (name == skipped)
                    CHECK(pa.count(name) == 0);
                else
                    CHECK(only_value(pa, name, name == OBJ_A ? 0.05 : 0.02));
            }
            CHECK_FALSE(has_value(pa, "", 0.05));
        }
    }
}

TEST_CASE("Skipped objects on a Bambu printer: the tower keeps the filament's pressure advance", "[ObjectFilamentOverrides]")
{
    // P on filament 1 (0.02), A and B on filament 2 (0.03); A sets 0.05. A tower changes tools on every layer.
    const DynamicPrintConfig config = skip_config(2, true);
    const std::string gcode = slice_bbl(config, { { OBJ_P, {}, 1 }, { OBJ_A, object_config({ { "obj_pressure_advance", "0.05" } }), 2 }, { OBJ_B, {}, 2 } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);

    for (const Labelled &l : label_lines(gcode)) {
        const double k = pa_of(l.text);
        if (k < 0.)
            continue;
        INFO(l.text << " in block '" << l.block << "'");
        if (std::abs(k - 0.05) < 1e-6)
            CHECK(l.block == OBJ_A);
        else
            CHECK(l.block.empty());
    }

    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto pa = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), pa_of);
            if (skipped != OBJ_P)
                CHECK(only_value(pa, OBJ_P, 0.02));
            if (skipped != OBJ_A)
                CHECK(only_value(pa, OBJ_A, 0.05));
            if (skipped != OBJ_B)
                CHECK(only_value(pa, OBJ_B, 0.03));
            // The tower prints outside every visit.
            REQUIRE(pa.count("") == 1);
            CHECK_FALSE(has_value(pa, "", 0.05));
        }
    }
}

TEST_CASE("Skipped objects on a Bambu printer: tool changes without a tower keep the filament's pressure advance", "[ObjectFilamentOverrides]")
{
    // P and B on filament 1 (0.02), A alone on filament 2 (0.03) and sets 0.05. No tower: on every other layer the tool
    // change comes right after A, while A's label block is still open (review follow-up to #1573 (a)). The filament's
    // own value and the tool change then follow A's M625, so skipping A keeps P and B at 0.02. A tool change after a plain
    // object is outside the blocks too (#1580).
    const DynamicPrintConfig config = skip_config(2, false);
    const std::string gcode = slice_bbl(config, { { OBJ_P, {}, 1 }, { OBJ_A, object_config({ { "obj_pressure_advance", "0.05" } }), 2 }, { OBJ_B, {}, 1 } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);

    // Inside A's blocks only A's value: no restore, no tool change's value.
    int n_set = 0;
    for (const Labelled &l : label_lines(gcode)) {
        const double k = pa_of(l.text);
        if (k < 0.)
            continue;
        INFO(l.text << " in block '" << l.block << "'");
        if (std::abs(k - 0.05) < 1e-6) {
            ++n_set;
            CHECK(l.block == OBJ_A);
        } else
            CHECK(l.block != OBJ_A);
    }
    CHECK(n_set >= 1);

    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto pa = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), pa_of);
            if (skipped != OBJ_P)
                CHECK(only_value(pa, OBJ_P, 0.02));
            if (skipped != OBJ_B)
                CHECK(only_value(pa, OBJ_B, 0.02));
            if (skipped != OBJ_A)
                CHECK(only_value(pa, OBJ_A, 0.05));
            CHECK_FALSE(has_value(pa, "", 0.05));
        }
    }
}

TEST_CASE("Skipped objects on a Bambu printer: a plate without overrides is unchanged", "[ObjectFilamentOverrides]")
{
    const DynamicPrintConfig config = skip_config(1, false);
    const std::string plain    = slice_bbl(config, { { OBJ_P, {} }, { OBJ_A, {} }, { OBJ_B, {} } });
    const std::string followed = slice_bbl(config, { { OBJ_P, {} }, { OBJ_A, object_config({ { "obj_pressure_advance", "-1" } }) }, { OBJ_B, {} } });
    REQUIRE(plain.find("M624 ") != std::string::npos);
    CHECK(commands(plain) == commands(followed));
}

TEST_CASE("Skipped objects on a Bambu printer: the tower keeps the filament's auxiliary fan", "[ObjectFilamentOverrides]")
{
    // P on filament 1, A and B on filament 2; the auxiliary fan at 60 % from layer 3, A turns it off. A tower changes
    // tools on every layer. Review #1574 (a): the "filament's fans again" tag before the tower sits after the end label.
    DynamicPrintConfig config = skip_config(2, true);
    config.set_deserialize_strict({ { "enable_arc_fitting", "0" },
                                    { "fan_max_speed", "40,40" },
                                    { "fan_min_speed", "20,20" },
                                    { "slow_down_layer_time", "100,100" },
                                    { "fan_cooling_layer_time", "200,200" },
                                    { "slow_down_for_layer_cooling", "0,0" },
                                    { "close_fan_the_first_x_layers", "3,3" },
                                    { "full_fan_speed_layer", "0,0" },
                                    { "reduce_fan_stop_start_freq", "0,0" },
                                    { "enable_overhang_bridge_fan", "0,0" },
                                    { "fan_speedup_time", "0" },
                                    { "auxiliary_fan", "1" },
                                    { "additional_cooling_fan_speed", "60,60" },
                                    { "close_additional_fan_first_x_layers", "3,3" } });
    const std::string gcode = slice_bbl(config, { { OBJ_P, {}, 1 }, { OBJ_A, object_config({ { "obj_additional_cooling_fan_speed", "0" } }), 2 }, { OBJ_B, {}, 2 } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);
    CHECK(gcode.find("_OBJ_") == std::string::npos);

    const double on = double(int(255.0 * 60. / 100.));
    // From layer 4 on (z > 0.7 mm), whichever object is skipped.
    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto aux = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), aux_fan_of, 0.7);
            if (skipped != OBJ_P)
                CHECK(only_value(aux, OBJ_P, on));
            if (skipped != OBJ_A)
                CHECK(only_value(aux, OBJ_A, 0.));
            if (skipped != OBJ_B)
                CHECK(only_value(aux, OBJ_B, on));
            REQUIRE(aux.count("") == 1);
            CHECK(only_value(aux, "", on));
        }
    }
}

namespace {

// Nozzle temperature written by an "M104 S<v>" line, or -1.
double nozzle_temperature_of(const std::string &line)
{
    if (!starts_with(line, "M104 "))
        return -1.;
    bool         has_s;
    const double s = word_value(code_part(line, 5), 'S', has_s);
    return has_s ? s : -1.;
}

} // namespace

TEST_CASE("Skipped objects on a Bambu printer: a case C temperature stays inside its own block", "[ObjectFilamentOverrides]")
{
    // P, A and B share one filament (first layer 215, then 210); A is 10 degC hotter inside the layers (case C).
    DynamicPrintConfig config = skip_config(1, false);
    config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values = { 215 };
    config.option<ConfigOptionInts>("nozzle_temperature")->values               = { 210 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_low")->values     = { 190 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_high")->values    = { 240 };
    config.set_deserialize_strict({ { "enable_arc_fitting", "0" } });
    const DynamicPrintConfig plus10_in_layers = object_config({ { "obj_nozzle_temperature_delta", "10" },
                                                                { "obj_temperature_change_in_layers", "1" } });
    const std::string gcode = slice_bbl(config, { { OBJ_P, {} }, { OBJ_A, plus10_in_layers }, { OBJ_B, {} } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);

    // A's temperatures only inside A's blocks, the filament's own only outside every block.
    int n_set = 0;
    for (const Labelled &l : label_lines(gcode)) {
        const double t = nozzle_temperature_of(l.text);
        if (t < 0.)
            continue;
        INFO(l.text << " in block '" << l.block << "'");
        if (t == 225. || t == 220.) {
            ++n_set;
            CHECK(l.block == OBJ_A);
        } else
            CHECK(l.block.empty());
    }
    CHECK(n_set >= 1);

    // From the second layer on (z > 0.3 mm), whichever object is skipped.
    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto t = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), nozzle_temperature_of, 0.3);
            for (const std::string &name : { OBJ_P, OBJ_A, OBJ_B }) {
                INFO(name);
                if (name == skipped)
                    CHECK(t.count(name) == 0);
                else
                    CHECK(only_value(t, name, name == OBJ_A ? 220. : 210.));
            }
        }
    }
}

TEST_CASE("Skipped objects on a Bambu printer: tool changes without a tower keep the filament's temperature", "[ObjectFilamentOverrides]")
{
    // P on filament 1, A and B share filament 2 (first layer 215, then 210 for both filaments); A is 10 degC hotter inside
    // the layers (case C). No tower: the tool changes come between the objects (review follow-up to #1576 (a)).
    DynamicPrintConfig config = skip_config(2, false);
    config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values = { 215, 215 };
    config.option<ConfigOptionInts>("nozzle_temperature")->values               = { 210, 210 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_low")->values     = { 190, 190 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_high")->values    = { 240, 240 };
    config.set_deserialize_strict({ { "enable_arc_fitting", "0" } });
    const DynamicPrintConfig plus10_in_layers = object_config({ { "obj_nozzle_temperature_delta", "10" },
                                                                { "obj_temperature_change_in_layers", "1" } });
    const std::string gcode = slice_bbl(config, { { OBJ_P, {}, 1 }, { OBJ_A, plus10_in_layers, 2 }, { OBJ_B, {}, 2 } });
    REQUIRE(gcode.find("M624 ") != std::string::npos);

    // Inside A's blocks only A's temperatures: no restore, no tool change's temperature.
    int n_set = 0;
    for (const Labelled &l : label_lines(gcode)) {
        const double t = nozzle_temperature_of(l.text);
        if (t < 0.)
            continue;
        INFO(l.text << " in block '" << l.block << "'");
        if (t == 225. || t == 220.) {
            ++n_set;
            CHECK(l.block == OBJ_A);
        } else
            CHECK(l.block != OBJ_A);
    }
    CHECK(n_set >= 1);

    // From the second layer on (z > 0.3 mm), whichever object is skipped.
    for (const std::string &skipped : { std::string(), OBJ_P, OBJ_A, OBJ_B }) {
        DYNAMIC_SECTION("skipping '" << skipped << "'")
        {
            const auto t = in_force_at_extrusions(skipped.empty() ? gcode : skip_object(gcode, skipped), nozzle_temperature_of, 0.3);
            if (skipped != OBJ_P)
                CHECK(only_value(t, OBJ_P, 210.));
            if (skipped != OBJ_B)
                CHECK(only_value(t, OBJ_B, 210.));
            if (skipped != OBJ_A)
                CHECK(only_value(t, OBJ_A, 220.));
        }
    }
}
