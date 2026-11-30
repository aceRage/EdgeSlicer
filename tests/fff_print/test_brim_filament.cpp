// Orca #17655: Brim filament for features. brim_filament_id (Multimaterial > Filament for Features, and per
// object) names the physical filament of the brim; 0 (Default) keeps the brim with the first filament that
// prints the object on the first layer. The chosen filament is scheduled on the first layer even when it
// prints nothing else, and Combine brims only merges brims chosen the same.
//
// Ported from upstream's tests/fff_print/test_multifilament.cpp and test_skirt_brim.cpp. Edge has no
// multifilament_config() / tools_for_role() helpers, so the configs and the G-code reading are built here
// the way test_surface_filaments.cpp does it, and upstream's outer_wall_filament_id / inner_wall_filament_id
// become Edge's wall_filament.

#include <catch2/catch.hpp>

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// `n` filaments on one 0.4 nozzle (an AMS-style single tool), no prime tower, no skirt, a 5 mm outer brim.
DynamicPrintConfig brim_filaments_config(int n)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(n);
    config.set_num_filaments(n);
    static const char *palette[] = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(size_t(n), 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(size_t(n), 0.4);
    std::vector<std::string> colours;
    for (int i = 0; i < n; ++i)
        colours.emplace_back(palette[i % 4]);
    config.option<ConfigOptionStrings>("filament_colour")->values = colours;
    config.set_deserialize_strict({
        { "single_extruder_multi_material", 1 },
        { "enable_prime_tower",             0 },
        { "enable_support",                 0 },
        { "skirt_loops",                    0 },
        { "brim_type",                      "outer_only" },
        { "brim_width",                     5 },
        { "gcode_comments",                 1 },
        { "machine_start_gcode",            "" },
    });
    return config;
}

// One extruding XY move: its ";TYPE:" / "; FEATURE:" and the 0-based tool in force (before any T: tool 0).
struct Extrusion
{
    std::string type;
    int         tool;
    double      length;
};

std::vector<Extrusion> extrusions_of(const std::string &gcode, const DynamicPrintConfig &config)
{
    std::vector<Extrusion> out;
    std::string            type;
    int                    tool = 0;
    GCodeReader            reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        const std::string_view cmd = line.cmd();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = raw.substr(6);
        else if (raw.rfind("; FEATURE: ", 0) == 0)
            type = raw.substr(11);
        else if (cmd.size() > 1 && cmd[0] == 'T' && std::isdigit(static_cast<unsigned char>(cmd[1])))
            tool = std::atoi(cmd.data() + 1);
        else if (line.extruding(self) && line.dist_XY(self) > 0)
            out.push_back({ type, tool, line.dist_XY(self) });
    });
    return out;
}

std::set<int> tools_of(const std::vector<Extrusion> &extrusions, const std::string &type)
{
    std::set<int> out;
    for (const Extrusion &e : extrusions)
        if (e.type == type)
            out.insert(e.tool);
    return out;
}

// Extruded XY length of `type`, of one tool only when `tool` >= 0.
double length_of(const std::vector<Extrusion> &extrusions, const std::string &type, int tool = -1)
{
    double len = 0.;
    for (const Extrusion &e : extrusions)
        if (e.type == type && (tool < 0 || e.tool == tool))
            len += e.length;
    return len;
}

const std::string BRIM       = "Brim";
const std::string OUTER_WALL = "Outer wall";

// Two 20 mm cubes `gap` mm apart edge to edge, placed by hand (init_print() arranges). Object i gets the
// object override brim_filament_id = brim_filaments[i] and, when wall_filaments[i] > 0, the part filament
// ("extruder") wall_filaments[i].
void place_two_cubes(double gap, const DynamicPrintConfig &config_in, const std::vector<int> &brim_filaments,
                     const std::vector<int> &wall_filaments, Print &print, Model &model)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.apply(config_in);
    const Vec3d offsets[] = { Vec3d(80., 80., 0.), Vec3d(80. + 20. + gap, 80., 0.) };
    for (size_t i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name = "cube.stl";
        object->add_volume(make_cube(20., 20., 20.));
        object->add_instance()->set_offset(offsets[i]);
        if (i < brim_filaments.size())
            object->config.set("brim_filament_id", brim_filaments[i]);
        if (i < wall_filaments.size() && wall_filaments[i] > 0)
            object->volumes.front()->config.set("extruder", wall_filaments[i]);
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
}

} // namespace

// Filament 3 prints nothing but the brim, so the brim still needs a pass of its own.
TEST_CASE("Brim prints with its assigned filament", "[BrimFilament]")
{
    const int  brim_filament = GENERATE(2, 3);
    const bool by_object     = GENERATE(false, true);
    DYNAMIC_SECTION("brim filament " << brim_filament << (by_object ? ", by object" : ", by layer")) {
        DynamicPrintConfig config = brim_filaments_config(3);
        config.set_deserialize_strict({
            { "wall_filament",          2 },
            { "sparse_infill_filament", 2 },
            { "solid_infill_filament",  2 },
            { "brim_filament_id",       brim_filament },
            { "print_sequence",         by_object ? "by object" : "by layer" },
        });
        const std::vector<Extrusion> ex = extrusions_of(slice({ TestMesh::cube_20x20x20 }, config), config);
        CHECK(tools_of(ex, BRIM) == std::set<int>{ brim_filament - 1 });
        CHECK(tools_of(ex, OUTER_WALL) == std::set<int>{ 1 });
    }
}

// Only the brim and the tool ordering depend on the brim filament.
TEST_CASE("Changing the brim filament keeps the sliced object", "[BrimFilament]")
{
    DynamicPrintConfig config = brim_filaments_config(3);
    config.set_deserialize_strict({
        { "wall_filament",          2 },
        { "sparse_infill_filament", 2 },
        { "solid_infill_filament",  2 },
        { "brim_filament_id",       2 },
    });

    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    REQUIRE(tools_of(extrusions_of(gcode(print), config), BRIM) == std::set<int>{ 1 });

    config.set_deserialize_strict({ { "brim_filament_id", 3 } });
    DynamicPrintConfig changed = DynamicPrintConfig::full_print_config();
    changed.apply(config);
    print.apply(model, changed);
    CHECK(print.is_step_done(posPerimeters));
    CHECK(print.is_step_done(posSupportMaterial));
    CHECK_FALSE(print.is_step_done(psSkirtBrim));
    CHECK(tools_of(extrusions_of(gcode(print), config), BRIM) == std::set<int>{ 2 });
}

// The wall filament prints the first layer first; a brim left on Default goes with it, a brim assigned
// to the infill filament waits for that filament's pass.
TEST_CASE("Brim waits for its assigned filament when another prints first", "[BrimFilament]")
{
    const int brim_filament = GENERATE(0, 2);
    DYNAMIC_SECTION("brim filament " << brim_filament) {
        DynamicPrintConfig config = brim_filaments_config(2);
        config.set_deserialize_strict({
            { "wall_filament",           1 },
            { "sparse_infill_filament",  2 },
            { "solid_infill_filament",   2 },
            { "top_surface_filament",    2 },
            { "bottom_surface_filament", 2 },
            { "brim_filament_id",        brim_filament },
        });
        const std::vector<Extrusion> ex = extrusions_of(slice({ TestMesh::cube_20x20x20 }, config), config);
        CHECK(tools_of(ex, BRIM) == std::set<int>{ brim_filament == 0 ? 0 : 1 });
    }
}

TEST_CASE("Combine brims keeps brims of different chosen filaments apart", "[BrimFilament][SkirtBrim]")
{
    const int first_filament  = GENERATE(0, 1, 2);
    const int second_filament = 2;
    // Different chosen filaments, or Default beside a chosen one: separate. The same choice: merged.
    const int expected_brims = first_filament == second_filament ? 1 : 2;
    DYNAMIC_SECTION("brim filaments " << first_filament << " and " << second_filament) {
        DynamicPrintConfig config = brim_filaments_config(2);
        config.set_deserialize_strict({ { "combine_brims", 1 } });
        Print print;
        Model model;
        place_two_cubes(5., config, { first_filament, second_filament }, {}, print, model); // 5 mm apart: the 5 mm brims touch
        print.process();
        int brims = 0;
        for (const Print::SkirtBrimGroup &group : print.skirt_brim_groups())
            brims += int(group.brims.size());
        CHECK(brims == expected_brims);
    }
}
