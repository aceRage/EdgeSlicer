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

#include "libslic3r/BrimEarsPoint.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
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

// Two 20 mm cubes (or lower boxes) `gap` mm apart edge to edge, placed by hand (init_print() arranges). Object i gets the
// object override brim_filament_id = brim_filaments[i] and, when wall_filaments[i] > 0, the part filament
// ("extruder") wall_filaments[i].
void place_two_cubes(double gap, const DynamicPrintConfig &config_in, const std::vector<int> &brim_filaments,
                     const std::vector<int> &wall_filaments, Print &print, Model &model, double height = 20.)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.apply(config_in);
    const Vec3d offsets[] = { Vec3d(80., 80., 0.), Vec3d(80. + 20. + gap, 80., 0.) };
    for (size_t i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name = "cube.stl";
        object->add_volume(make_cube(20., 20., height));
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

// ---- Edge: brim_filament_id beside Edge's own Brim filament (brim_filament_source, "Nearest wall") ----
// Precedence (owner decision): an object with a chosen brim filament is left out of the nearest-wall pass
// and its whole brim prints with that filament; with Default, brim_filament_source behaves as before.

namespace {

// What one slice of two arranged cubes gives: object 0 prints with filament 1, object 1 with filament 2.
struct TwoCubeSlice
{
    std::string            gcode;        // without the volatile "; generated by" line
    std::vector<Extrusion> extrusions;
    size_t                 partitioned { 0 }; // objects whose brim the nearest-wall pass split by filament
    bool                   first_partitioned { false };
    bool                   second_partitioned { false };
    int                    brims { 0 };
};

// `brim_filaments[i]` < 0 leaves object i without a brim_filament_id override.
TwoCubeSlice slice_two_cubes(int num_filaments, const char *source, const std::vector<int> &brim_filaments)
{
    DynamicPrintConfig config = brim_filaments_config(num_filaments);
    config.set_deserialize_strict({ { "brim_width", 3 }, { "brim_filament_source", source } });
    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20, TestMesh::cube_20x20x20 }, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[1]->volumes.front()->config.set("extruder", 2);
    for (size_t i = 0; i < brim_filaments.size() && i < model.objects.size(); ++i)
        if (brim_filaments[i] >= 0)
            model.objects[i]->config.set("brim_filament_id", brim_filaments[i]);
    print.apply(model, config);

    TwoCubeSlice out;
    const std::string g = gcode(print);
    out.extrusions = extrusions_of(g, config);
    std::string line;
    for (size_t begin = 0; begin < g.size();) {
        size_t end = g.find('\n', begin);
        if (end == std::string::npos)
            end = g.size();
        line = g.substr(begin, end - begin);
        if (line.find("; generated by") == std::string::npos)
            out.gcode += line + "\n";
        begin = end + 1;
    }
    const auto &by_extruder = print.get_brimMapByExtruder();
    out.partitioned        = by_extruder.size();
    out.first_partitioned  = by_extruder.count(print.objects()[0]->id()) > 0;
    out.second_partitioned = by_extruder.count(print.objects()[1]->id()) > 0;
    for (const Print::SkirtBrimGroup &group : print.skirt_brim_groups())
        out.brims += int(group.brims.size());
    return out;
}

} // namespace

// Guard: Default (0), set or not, leaves the nearest-wall brim as it was before the port.
TEST_CASE("Default brim filament keeps the nearest-wall brim", "[EdgeBrimFilament]")
{
    const TwoCubeSlice unset = slice_two_cubes(2, "nearest_wall", {});
    const TwoCubeSlice zero  = slice_two_cubes(2, "nearest_wall", { 0, 0 });
    // The nearest-wall pass ran for both objects, and their brims print with both filaments (that the
    // brim keeps its length is "Nearest-wall brim is not printed twice by the instance brims").
    CHECK(unset.partitioned == 2);
    CHECK(tools_of(unset.extrusions, BRIM) == std::set<int>{ 0, 1 });
    // An explicit Default is the same G-code as no key at all.
    CHECK(zero.gcode == unset.gcode);
}

// A chosen brim filament wins over Nearest wall: the object's whole brim prints with it, once.
TEST_CASE("A chosen brim filament wins over nearest wall and prints once", "[EdgeBrimFilament]")
{
    const TwoCubeSlice plain  = slice_two_cubes(3, "object", {});
    const TwoCubeSlice chosen = slice_two_cubes(3, "nearest_wall", { 3, -1 });
    CHECK_FALSE(chosen.first_partitioned);
    CHECK(chosen.second_partitioned);
    CHECK(tools_of(chosen.extrusions, BRIM).count(2) == 1);
    // With the choice, object 0's whole brim is filament 3: half the plate's brim (two equal cubes). In object
    // mode each Default brim prints with its own object's filament.
    const double own_brim = length_of(plain.extrusions, BRIM) / 2.;
    REQUIRE(own_brim > 0.);
    // Roughly half: the two arranged cubes trim their brims against each other, not evenly (job 2416: 405 of 763 mm).
    CHECK(length_of(chosen.extrusions, BRIM, 2) == Approx(own_brim).epsilon(0.10));
    // Nothing is printed twice: the plate's brim is as long as without the choice.
    CHECK(length_of(chosen.extrusions, BRIM) == Approx(length_of(plain.extrusions, BRIM)).epsilon(0.15));
}

// One object on a chosen brim filament, one on Default, on the same plate.
TEST_CASE("A chosen brim filament beside a Default brim", "[EdgeBrimFilament]")
{
    const TwoCubeSlice plain = slice_two_cubes(3, "object", {});
    const TwoCubeSlice mixed = slice_two_cubes(3, "object", { 3, 0 });
    CHECK(mixed.brims == 2);
    // Object 0 (walls on filament 1) has its brim on filament 3. Object 1 (walls on filament 2) stays on
    // Default: its own filament lays its brim, as without the choice.
    CHECK(tools_of(plain.extrusions, BRIM) == std::set<int>{ 0, 1 });
    CHECK(tools_of(mixed.extrusions, BRIM) == std::set<int>{ 1, 2 });
    // Roughly half, see above; the exact check is the plate total on the next line.
    CHECK(length_of(mixed.extrusions, BRIM, 2) == Approx(length_of(plain.extrusions, BRIM) / 2.).epsilon(0.10));
    CHECK(length_of(mixed.extrusions, BRIM) == Approx(length_of(plain.extrusions, BRIM)).epsilon(0.02));
}

// By object, a filament that only prints one object's brim is loaded for that object's first layer.
TEST_CASE("By object prints a brim-only filament", "[EdgeBrimFilament]")
{
    auto by_object = [](const std::vector<int> &brim_filaments) {
        DynamicPrintConfig config = brim_filaments_config(3);
        config.set_deserialize_strict({ { "print_sequence", "by object" } });
        Print print;
        Model model;
        place_two_cubes(60., config, brim_filaments, {}, print, model); // past the extruder clearance
        return extrusions_of(gcode(print), config);
    };
    const std::vector<Extrusion> plain  = by_object({ 0, 0 });
    const std::vector<Extrusion> chosen = by_object({ 3, 0 });
    CHECK(tools_of(plain, BRIM) == std::set<int>{ 0 });
    CHECK(tools_of(chosen, BRIM) == std::set<int>{ 0, 2 });
    CHECK(tools_of(chosen, OUTER_WALL) == std::set<int>{ 0 });
    CHECK(length_of(chosen, BRIM, 2) == Approx(length_of(plain, BRIM) / 2.).epsilon(0.02));
    CHECK(length_of(chosen, BRIM) == Approx(length_of(plain, BRIM)).epsilon(0.02));
}

// ---- Default: each object's brim and skirt with a filament of that object's own first layer ----

namespace {

const std::string SKIRT = "Skirt";

// One extruding move: what it is, the tool, the side of the plate (0: object 0, 1: object 1) and the height.
struct Laid
{
    std::string type;
    int         tool;
    int         side;
    double      z;
    double      length;
};

struct Plate
{
    std::vector<Laid> laid;
    int               tool_changes { 0 };

    double length(const std::string &type, int tool, int side) const
    {
        double len = 0.;
        for (const Laid &l : laid)
            if (l.type == type && l.tool == tool && l.side == side)
                len += l.length;
        return len;
    }
    std::set<int> tools(const std::string &type, int side) const
    {
        std::set<int> out;
        for (const Laid &l : laid)
            if (l.type == type && l.side == side)
                out.insert(l.tool);
        return out;
    }
    std::set<int> layers(const std::string &type, int side) const
    {
        std::set<int> out;
        for (const Laid &l : laid)
            if (l.type == type && l.side == side)
                out.insert(int(std::lround(l.z * 100.)));
        return out;
    }
    // Nothing of `type` on this side comes after the first wall there.
    bool before_walls(const std::string &type, int side) const
    {
        bool wall = false, found = false;
        for (const Laid &l : laid)
            if (l.side == side) {
                wall |= l.type.find("wall") != std::string::npos;
                if (l.type == type) {
                    if (wall)
                        return false;
                    found = true;
                }
            }
        return found;
    }
};

// The two boxes of place_two_cubes(), 1 mm high and `gap` mm apart; object i prints with filament wall_filaments[i].
Plate slice_plate(double gap, const DynamicPrintConfig &config, const std::vector<int> &wall_filaments, const std::vector<int> &brim_filaments = {},
                  const std::vector<BrimPoint> &ears = {})
{
    Print print;
    Model model;
    place_two_cubes(gap, config, brim_filaments, wall_filaments, print, model, 1.);
    if (!ears.empty()) {
        for (ModelObject *object : model.objects)
            object->brim_points = ears;
        DynamicPrintConfig full = DynamicPrintConfig::full_print_config();
        full.apply(config);
        print.apply(model, full);
    }
    Plate             out;
    const std::string g      = gcode(print);
    const double      middle = 100. + gap / 2.;
    std::string       type;
    int               tool = 0;
    GCodeReader       reader;
    reader.apply_config(config);
    reader.parse_buffer(g, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        const std::string_view cmd = line.cmd();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = raw.substr(6);
        else if (raw.rfind("; FEATURE: ", 0) == 0)
            type = raw.substr(11);
        else if (cmd.size() > 1 && cmd[0] == 'T' && std::isdigit(static_cast<unsigned char>(cmd[1]))) {
            const int next = std::atoi(cmd.data() + 1);
            out.tool_changes += next != tool;
            tool = next;
        } else if (line.extruding(self) && line.dist_XY(self) > 0)
            out.laid.push_back({ type, tool, line.new_X(self) < middle ? 0 : 1, double(line.new_Z(self)), line.dist_XY(self) });
    });
    return out;
}

} // namespace

// Without a prime tower every pass visits every object, and the first one laid all brims in its own filament.
TEST_CASE("Each object's brim is laid by its own filament, with and without a prime tower", "[EdgeBrimFilament][Regression]")
{
    struct Case
    {
        const char *name;
        const char *tower;
        const char *order;
    };
    const Case             c     = GENERATE(Case{ "no tower", "0", "default" }, Case{ "no tower, as object list", "0", "as_obj_list" },
                                            Case{ "tower", "1", "default" }, Case{ "tower, as object list", "1", "as_obj_list" });
    const std::vector<int> walls = GENERATE(std::vector<int>{ 1, 2 }, std::vector<int>{ 2, 1 });
    const std::string      brim  = GENERATE(as<std::string>{}, "outer_only", "brim_ears", "painted");
    DYNAMIC_SECTION(c.name << ", filaments " << walls[0] << " and " << walls[1] << ", " << brim) {
        DynamicPrintConfig config = brim_filaments_config(2);
        config.set_deserialize_strict({ { "enable_prime_tower", c.tower }, { "print_order", c.order }, { "brim_type", brim },
                                        { "wipe_tower_x", "90" }, { "wipe_tower_y", "140" } });
        const std::vector<BrimPoint> ears = brim == "painted" ? std::vector<BrimPoint>{ BrimPoint(0.f, 10.f, -0.01f, 6.f) } :
                                                                             std::vector<BrimPoint>{};
        const Plate plate = slice_plate(60., config, walls, {}, ears);
        for (int side = 0; side < 2; ++side) {
            CAPTURE(side);
            CHECK(plate.tools(OUTER_WALL, side) == std::set<int>{ walls[side] - 1 });
            CHECK(plate.tools(BRIM, side) == std::set<int>{ walls[side] - 1 });
            CHECK(plate.before_walls(BRIM, side));
        }
        // No filament is loaded for a brim.
        config.set_deserialize_strict({ { "brim_type", "no_brim" } });
        CHECK(plate.tool_changes == slice_plate(60., config, walls).tool_changes);
    }
}

// Both objects' filaments, and a third for a chosen brim: a chosen brim keeps its filament, one on Default its object's.
TEST_CASE("A chosen brim filament prints beside a Default brim without a prime tower", "[EdgeBrimFilament]")
{
    const int          chosen = GENERATE(1, 2, 3);
    DynamicPrintConfig config = brim_filaments_config(3);
    DYNAMIC_SECTION("chosen " << chosen) {
        const Plate plate = slice_plate(60., config, { 1, 2 }, { 0, chosen });
        CHECK(plate.tools(BRIM, 0) == std::set<int>{ 0 });
        CHECK(plate.tools(BRIM, 1) == std::set<int>{ chosen - 1 });
    }
}

// Object 1 has its walls in filament 2 and its bottom in filament 3: the first of them lays the brim, never filament 1.
TEST_CASE("An object of two filaments gets its brim from its first one", "[EdgeBrimFilament][Regression]")
{
    DynamicPrintConfig config = brim_filaments_config(3);
    config.set_deserialize_strict({ { "wall_filament", 2 }, { "sparse_infill_filament", 3 }, { "solid_infill_filament", 3 },
                                    { "bottom_surface_filament", 3 } });
    const Plate plate = slice_plate(60., config, { 1, 0 });
    REQUIRE(plate.tools(OUTER_WALL, 0) == std::set<int>{ 0 });
    REQUIRE(plate.tools(OUTER_WALL, 1) == std::set<int>{ 1 });
    REQUIRE(plate.tools("Bottom surface", 1) == std::set<int>{ 2 });
    CHECK(plate.tools(BRIM, 0) == std::set<int>{ 0 });
    REQUIRE(plate.tools(BRIM, 1).size() == 1);
    CHECK(plate.tools(BRIM, 1).count(0) == 0);
    CHECK(plate.before_walls(BRIM, 0));
    CHECK(plate.before_walls(BRIM, 1));
}

// Two brims combined into one print with one filament of the two objects', before either object's walls.
TEST_CASE("A brim combined over two filaments prints once, before both objects", "[EdgeBrimFilament]")
{
    DynamicPrintConfig config = brim_filaments_config(3);
    config.set_deserialize_strict({ { "combine_brims", 1 } });
    // Filament 1 prints neither object.
    const Plate plate = slice_plate(5., config, { 3, 2 });
    const std::set<int> left = plate.tools(BRIM, 0), right = plate.tools(BRIM, 1);
    REQUIRE(left.size() == 1);
    CHECK(left == right);
    CHECK(left.count(0) == 0);
    CHECK(plate.before_walls(BRIM, 0));
    CHECK(plate.before_walls(BRIM, 1));
}

// The skirt round each object has the same rule, on every layer of a draft shield.
TEST_CASE("Each object's own skirt is laid by its own filament without a prime tower", "[EdgeBrimFilament][SkirtBrim][Regression]")
{
    const bool         shield = GENERATE(false, true);
    DynamicPrintConfig config = brim_filaments_config(2);
    DYNAMIC_SECTION((shield ? "draft shield" : "one layer")) {
        config.set_deserialize_strict({ { "skirt_type", "perobject" }, { "skirt_loops", 2 }, { "skirt_distance", 2 }, { "skirt_height", 1 },
                                        { "draft_shield", shield ? "enabled" : "disabled" } });
        const Plate plate = slice_plate(60., config, { 1, 2 });
        for (int side = 0; side < 2; ++side) {
            CAPTURE(side);
            CHECK(plate.tools(SKIRT, side) == std::set<int>{ side });
            CHECK(plate.before_walls(SKIRT, side) == !shield);
            if (shield)
                CHECK(plate.layers(SKIRT, side) == plate.layers(OUTER_WALL, side));
            else
                CHECK(plate.layers(SKIRT, side).size() == 1);
        }
    }
}
