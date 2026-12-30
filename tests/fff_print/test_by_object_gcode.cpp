// Print by object, the G-code of a whole plate: what is set at a height in the preview (pauses, custom G-code, filament
// changes), the way from one copy to the next, and the tools that only later objects print with.
#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

struct Box
{
    double             size   = 10.;
    double             height = 2.;
    std::vector<Vec2d> corners;       // one copy at each (its front left corner)
    int                filament = 1;
    int                beside   = 0;  // the filament of a second box, joined to the right of the first (0: none)
};

struct Sliced
{
    std::vector<std::string> lines;             // the commands and comments before the config block
    std::string              refused;           // Print::validate()
    std::vector<std::string> warnings;          // Print::validate()
    std::vector<std::string> slicing_warnings;  // raised by the G-code export
};

Sliced slice_boxes(const DynamicPrintConfig &config, const std::vector<Box> &boxes, const CustomGCode::Info &at_height = {})
{
    Model model;
    model.plates_custom_gcodes[model.curr_plate_index] = at_height;
    for (const Box &box : boxes) {
        ModelObject *object = model.add_object();
        object->name        = "box" + std::to_string(model.objects.size());
        object->add_volume(make_cube(box.size, box.size, box.height));
        object->config.set("extruder", box.filament);
        if (box.beside > 0) {
            TriangleMesh mesh = make_cube(box.size, box.size, box.height);
            mesh.translate(float(box.size), 0.f, 0.f);
            object->add_volume(std::move(mesh))->config.set("extruder", box.beside);
        }
        for (const Vec2d &corner : box.corners)
            object->add_instance()->set_offset(Vec3d(corner.x(), corner.y(), 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    Sliced                             out;
    std::vector<StringObjectException> warnings;
    out.refused = print.validate(&warnings).string;
    for (const StringObjectException &warning : warnings)
        out.warnings.push_back(warning.string);
    std::istringstream in(Test::gcode(print));
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find("CONFIG_BLOCK_START") != std::string::npos)
            break;
        out.lines.push_back(line);
    }
    for (const PrintStateBase::Warning &warning : print.step_state_with_warnings(psGCodeExport).warnings)
        if (warning.current)
            out.slicing_warnings.push_back(warning.message);
    return out;
}

// The value of a word ("X", "Z", "S") of a command.
bool word(const std::string &line, char letter, double &value)
{
    const std::string code = line.substr(0, line.find(';'));
    const size_t      at   = code.find(std::string(" ") + letter);
    if (at == std::string::npos)
        return false;
    value = std::atof(code.c_str() + at + 2);
    return true;
}

bool is_move(const std::string &line)
{
    return line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0;
}

bool prints(const std::string &line)
{
    double xy = 0., e = 0.;
    return is_move(line) && (word(line, 'X', xy) || word(line, 'Y', xy)) && word(line, 'E', e) && e > 0.;
}

// "T1", also with more words after it; -1 for any other line.
int selected_tool(const std::string &line)
{
    const size_t at = line.find_first_not_of(' ');
    if (at == std::string::npos || line[at] != 'T' || at + 1 >= line.size() || !isdigit((unsigned char) line[at + 1]))
        return -1;
    return std::atoi(line.c_str() + at + 1);
}

DynamicPrintConfig two_filaments(const char *sequence)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.set_deserialize_strict({ { "print_sequence", sequence }, { "nozzle_diameter", "0.4,0.4" }, { "single_extruder_multi_material", "0" },
                                    { "filament_diameter", "1.75,1.75" }, { "enable_prime_tower", "0" }, { "layer_height", 0.2 },
                                    { "initial_layer_print_height", 0.2 }, { "skirt_loops", 0 }, { "brim_type", "no_brim" }, { "gcode_comments", 1 },
                                    { "use_relative_e_distances", 1 }, { "layer_change_gcode", "G92 E0" }, { "extruder_clearance_radius", 20 },
                                    { "extruder_clearance_height_to_rod", 100 }, { "extruder_clearance_height_to_lid", 100 },
                                    { "machine_start_gcode", "" }, { "machine_end_gcode", "" } });
    return config;
}

// ---- What is set at a height ----

CustomGCode::Info pause_custom_and_filament_change()
{
    CustomGCode::Info info;
    info.mode   = CustomGCode::MultiAsSingle;
    info.gcodes = { { 2., CustomGCode::PausePrint, 1, "", "" }, { 3., CustomGCode::Custom, 1, "", "TEST_CUSTOM" }, { 4., CustomGCode::ToolChange, 2, "", "" } };
    return info;
}

// Each pause, custom G-code and change to filament 2, with the height the print goes on at.
using Events = std::vector<std::pair<std::string, double>>;

Events events_at_height(const Sliced &sliced)
{
    Events                   events;
    std::vector<std::string> waiting;
    double                   z = 0.;
    for (const std::string &line : sliced.lines) {
        if (line == "TEST_PAUSE" || line == "TEST_CUSTOM")
            waiting.push_back(line);
        else if (selected_tool(line) == 1 && (waiting.empty() || waiting.back() != "T1"))
            waiting.push_back("T1");
        if (is_move(line))
            word(line, 'Z', z);
        if (prints(line)) {
            for (std::string &event : waiting)
                events.emplace_back(std::move(event), std::round(z * 100.) / 100.);
            waiting.clear();
        }
    }
    return events;
}

const std::string LEFT_OUT = "the pauses, filament changes and custom G-code set at a height are left out";

size_t left_out_notices(const std::vector<std::string> &texts)
{
    return size_t(std::count_if(texts.begin(), texts.end(), [](const std::string &text) { return text.find(LEFT_OUT) != std::string::npos; }));
}

} // namespace

TEST_CASE("The only copy printed by object keeps its pauses, custom G-code and filament changes", "[GCode][ByObjectGcode]")
{
    const bool tower = GENERATE(false, true);
    CAPTURE(tower);
    const Box    box{ 20., 6., { { 100., 100. } } };
    const Events expected{ { "TEST_PAUSE", 2. }, { "TEST_CUSTOM", 3. }, { "T1", 4. } };
    for (const char *sequence : { "by layer", "by object" }) {
        CAPTURE(sequence);
        DynamicPrintConfig config = two_filaments(sequence);
        config.set_deserialize_strict({ { "machine_pause_gcode", "TEST_PAUSE" }, { "enable_prime_tower", tower }, { "wipe_tower_x", 20. }, { "wipe_tower_y", 20. } });
        const Sliced sliced = slice_boxes(config, { box }, pause_custom_and_filament_change());
        CHECK(sliced.refused == "");
        CHECK(events_at_height(sliced) == expected);
        CHECK(left_out_notices(sliced.warnings) == 0);
        CHECK(left_out_notices(sliced.slicing_warnings) == 0);
    }
}

TEST_CASE("Several copies printed by object: what is set at a height is left out, and the user is told", "[GCode][ByObjectGcode]")
{
    const bool one_object = GENERATE(true, false);
    CAPTURE(one_object);
    const std::vector<Box> boxes = one_object ? std::vector<Box>{ { 10., 6., { { 60., 100. }, { 140., 100. } } } } :
                                                std::vector<Box>{ { 10., 6., { { 60., 100. } } }, { 10., 6., { { 140., 100. } } } };
    DynamicPrintConfig config = two_filaments("by object");
    config.set_deserialize_strict("machine_pause_gcode", "TEST_PAUSE");

    const Sliced sliced = slice_boxes(config, boxes, pause_custom_and_filament_change());
    CHECK(sliced.refused == "");
    CHECK(events_at_height(sliced).empty());
    CHECK(left_out_notices(sliced.warnings) == 1);
    CHECK(left_out_notices(sliced.slicing_warnings) == 1);

    // Nothing set at a height: nothing to tell.
    const Sliced plain = slice_boxes(config, boxes);
    CHECK(left_out_notices(plain.warnings) == 0);
    CHECK(left_out_notices(plain.slicing_warnings) == 0);

    // By layer they all come, once.
    config.set_deserialize_strict("print_sequence", "by layer");
    const Sliced by_layer = slice_boxes(config, boxes, pause_custom_and_filament_change());
    CHECK(events_at_height(by_layer) == Events{ { "TEST_PAUSE", 2. }, { "TEST_CUSTOM", 3. }, { "T1", 4. } });
    CHECK(left_out_notices(by_layer.warnings) == 0);
}

// ---- From one copy to the next ----

// The tall box is printed first and stands between the second box and the third. Without a Z hop the head went from the
// second box to the third in one move that also came down to the second box's top: through the tall one.
TEST_CASE("By object the head never comes down on the way to the next copy", "[GCode][ByObjectGcode]")
{
    struct Variant { const char *name; std::vector<std::pair<std::string, std::string>> settings; };
    const Variant variant = GENERATE(values<Variant>({
        { "no z hop",                         { { "z_hop", "0,0" } } },
        { "no z hop, avoid crossing walls",   { { "z_hop", "0,0" }, { "reduce_crossing_wall", "1" } } },
        { "no z hop, z offset",               { { "z_hop", "0,0" }, { "z_offset", "0.3" } } },
        { "z hop",                            { { "z_hop", "0.4,0.4" } } },
    }));
    CAPTURE(variant.name);
    const bool filament_change = GENERATE(false, true);
    CAPTURE(filament_change);
    DynamicPrintConfig config = two_filaments("by object");
    for (const auto &[key, value] : variant.settings)
        config.set_deserialize_strict(key, value);

    const double tall = 12.;
    const Sliced sliced = slice_boxes(config, { { 10., tall, { { 100., 100. } } }, { 10., 2., { { 40., 100. } } }, { 10., 2., { { 160., 100. } }, filament_change ? 2 : 1 } });
    REQUIRE(sliced.refused == "");
    const double top = tall + config.opt_float("z_offset");

    // Every move, cut into short pieces: what of it is over the tall box after that was printed.
    Vec3d  at        = Vec3d::Zero();
    bool   finished  = false; // the tall box is
    int    crossings = 0;
    double lowest    = DBL_MAX;
    for (const std::string &line : sliced.lines) {
        if (!is_move(line))
            continue;
        Vec3d to = at;
        word(line, 'X', to.x());
        word(line, 'Y', to.y());
        word(line, 'Z', to.z());
        // The second box.
        if (prints(line) && to.x() < 60.)
            finished = true;
        if (finished) {
            const int pieces = std::max(1, int(std::ceil((to - at).norm())));
            bool      over   = false;
            for (int i = 0; i <= pieces; ++i) {
                const Vec3d p = at + (to - at) * (double(i) / pieces);
                if (p.x() < 100. || p.x() > 110. || p.y() < 100. || p.y() > 110.)
                    continue;
                over   = true;
                lowest = std::min(lowest, p.z());
            }
            crossings += over;
        }
        at = to;
    }
    // The way to the third box does lead over the tall one.
    REQUIRE(crossings >= 1);
    CHECK(lowest >= top - 0.001);
}

// ---- The skirt round the plate ----

// The first object's filament order was made again from its last filament, though the start G-code had loaded its first.
// The skirt was kept for the filament that order began with, and the layer began with the loaded one: no skirt.
TEST_CASE("By object the skirt round the plate is laid whatever filament the first object ends with", "[GCode][ByObjectGcode]")
{
    // An odd or even number of layers: the first object ends in the other filament, or in the one it starts with.
    const double height = GENERATE(1.8, 2.);
    CAPTURE(height);
    DynamicPrintConfig config = two_filaments("by object");
    config.set_deserialize_strict({ { "skirt_loops", 2 }, { "skirt_distance", 3 }, { "skirt_height", 1 } });
    const Sliced sliced = slice_boxes(config, { { 10., height, { { 60., 100. } }, 1, 2 }, { 10., 2., { { 140., 100. } } } });
    REQUIRE(sliced.refused == "");
    double skirt = 0.;
    bool   on    = false;
    Vec2d  at    = Vec2d::Zero();
    for (const std::string &line : sliced.lines) {
        if (line.rfind(";TYPE:", 0) == 0)
            on = line == ";TYPE:Skirt";
        if (!is_move(line))
            continue;
        Vec2d to = at;
        word(line, 'X', to.x());
        word(line, 'Y', to.y());
        if (on && prints(line))
            skirt += (to - at).norm();
        at = to;
    }
    // Two loops round a plate of 90 x 10 mm.
    CHECK(skirt > 2. * 2. * (90. + 10.));
}
