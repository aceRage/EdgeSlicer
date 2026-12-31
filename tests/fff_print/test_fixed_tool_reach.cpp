// A printer whose filaments keep their own tool and whose tools reach different parts of the bed (Sovol M1D: tool 0, the left
// head, X 0-300; tools 1-6, the right head, X 60-360). A print the tools cannot reach is refused, a skirt and a brim are
// kept within reach. In Copy and Mirror the part of the bed the mode keeps free for the copy counts as out of reach.
#include <catch2/catch.hpp>

#include "libslic3r/GCode/ExtruderReachCheck.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PrintMode.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::Contains;

namespace {

using Settings = std::vector<std::pair<std::string, std::string>>;

const std::string LEFT  = "0x0,300x0,300x300,0x300";
const std::string RIGHT = "60x0,360x0,360x300,60x300";

DynamicPrintConfig fr_config(const Settings &settings = {})
{
    constexpr size_t   tools  = 7;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(unsigned(tools));
    config.set_num_filaments(unsigned(tools));
    config.option<ConfigOptionFloats>("filament_diameter")->values           = std::vector<double>(tools, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values             = std::vector<double>(tools, 0.4);
    config.option<ConfigOptionStrings>("filament_colour")->values            = std::vector<std::string>(tools, "#FF0000");
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionStrings>("tool_part_fan_name")->values         = { "fan0", "fan1", "fan1", "fan1", "fan1", "fan1", "fan1" };
    config.set_deserialize_strict({
        { "gcode_flavor", "klipper" },
        { "printable_area", "0x0,360x0,360x300,0x300" },
        { "printable_height", "350" },
        { "bed_exclude_area", "0x0" },
        { "extruder_printable_area", LEFT + "#" + RIGHT + "#" + RIGHT + "#" + RIGHT + "#" + RIGHT + "#" + RIGHT + "#" + RIGHT },
        { "print_mode_support", "1" },
        { "print_mode_copy_exclude_area", "178x0,360x0,360x300,178x300,178x0" },
        { "print_mode_mirror_exclude_area", "138x0,360x0,360x300,138x300,138x0" },
        { "enable_prime_tower", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "1" },
        { "top_shell_layers", "0" },
        { "bottom_shell_layers", "0" },
        { "sparse_infill_density", "0%" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    for (const auto &[key, value] : settings)
        config.set_deserialize_strict(key, value);
    return config;
}

struct Box
{
    double x, y;
    int    filament; // 1-based
    double size = 20.;
};

ModelObject *add_box(Model &model, const Box &box)
{
    ModelObject *object = model.add_object();
    object->name        = "box" + std::to_string(model.objects.size());
    object->add_volume(TriangleMesh(its_make_cube(box.size, box.size, 2.)))->config.set("extruder", box.filament);
    object->add_instance()->set_offset(Vec3d(box.x, box.y, 0.));
    return object;
}

// One object of two boxes 20 mm wide at `left` and `right`, each with its filament.
void add_two_part_object(Model &model, double left, int left_filament, double right, int right_filament)
{
    ModelObject *object = model.add_object();
    object->name        = "two parts";
    for (const auto &[x, filament] : { std::make_pair(left, left_filament), std::make_pair(right, right_filament) }) {
        TriangleMesh mesh(its_make_cube(20., 20., 2.));
        mesh.translate(float(x), 100.f, 0.f);
        object->add_volume(std::move(mesh))->config.set("extruder", filament);
    }
    object->add_instance();
}

struct Sliced
{
    std::string              refused; // before slicing
    std::string              error;   // while slicing or exporting
    std::vector<std::string> notices;
    GCodeProcessorResult     result;
    bool                     checked = false; // extruder_reach_check_applies()

    bool noticed(const std::string &text) const
    {
        return std::any_of(notices.begin(), notices.end(), [&](const std::string &n) { return n.find(text) != std::string::npos; });
    }
    // X extent of the lines of one role by 0-based filament.
    std::map<int, std::pair<double, double>> extent(ExtrusionRole role) const
    {
        std::map<int, std::pair<double, double>> out;
        for (size_t i = 1; i < result.moves.size(); ++i) {
            const auto &move = result.moves[i];
            if (move.type != EMoveType::Extrude || move.extrusion_role != role)
                continue;
            auto &range = out.try_emplace(int(move.extruder_id), std::numeric_limits<double>::max(), std::numeric_limits<double>::lowest()).first->second;
            for (const double x : { double(result.moves[i - 1].position.x()), double(move.position.x()) }) {
                range.first  = std::min(range.first, x);
                range.second = std::max(range.second, x);
            }
        }
        return out;
    }
    double travel_max_x() const
    {
        double x = std::numeric_limits<double>::lowest();
        for (const auto &move : result.moves)
            if (move.type == EMoveType::Travel && !move.custom_gcode)
                x = std::max(x, double(move.position.x()));
        return x;
    }
};

void slice(Sliced &out, Model &model, const DynamicPrintConfig &config, const Vec3d &origin = Vec3d::Zero())
{
    Print      print;
    std::mutex mutex;
    for (ModelObject *object : model.objects)
        for (ModelInstance *instance : object->instances)
            instance->set_offset(instance->get_offset() + origin);
    print.set_plate_origin(origin);
    print.apply(model, config);
    out.checked = extruder_reach_check_applies(print);
    out.refused = print.validate().string;
    if (!out.refused.empty())
        return;
    print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        std::scoped_lock lock(mutex);
        if (!status.text.empty())
            out.notices.push_back(status.text);
    });
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("fixed_tool_%%%%-%%%%.gcode");
    try {
        print.process();
        print.export_gcode(path.string(), &out.result, nullptr);
    } catch (const SlicingError &ex) {
        out.error = ex.what();
    }
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
}

void slice(Sliced &out, const std::vector<Box> &boxes, const DynamicPrintConfig &config, const Vec3d &origin = Vec3d::Zero())
{
    Model model;
    for (const Box &box : boxes)
        add_box(model, box);
    slice(out, model, config, origin);
}

} // namespace

TEST_CASE("Fixed tools: an object its tool cannot reach is refused before slicing", "[FixedToolReach]")
{
    SECTION("the right head left of X 60") {
        for (const Vec3d &origin : { Vec3d(0., 0., 0.), Vec3d(432., -360., 0.) }) {
            Sliced s;
            slice(s, { { 30., 100., 4 } }, fr_config(), origin);
            CHECK_THAT(s.refused, Contains("box1 is outside what the tool of filament 4 can reach (X:60-360, Y:0-300, Z:0-350)."));
            CHECK_THAT(s.refused, Contains("print it with a filament whose tool reaches it"));
        }
    }
    SECTION("the left head right of X 300") {
        Sliced s;
        slice(s, { { 100., 100., 1 }, { 330., 100., 1 } }, fr_config());
        CHECK_THAT(s.refused, Contains("box2 is outside what the tool of filament 1 can reach (X:0-300"));
        CHECK_THAT(s.refused, !Contains("box1"));
    }
    SECTION("Single mode, whatever the object's filament") {
        Sliced right, left;
        slice(right, { { 30., 100., 1 } }, fr_config({ { "print_mode", "single" }, { "print_mode_tool", "2" } }));
        CHECK_THAT(right.refused, Contains("the tool of filament 3 can reach"));
        slice(left, { { 330., 100., 4 } }, fr_config({ { "print_mode", "single" }, { "print_mode_tool", "0" } }));
        CHECK_THAT(left.refused, Contains("the tool of filament 1 can reach"));
    }
    SECTION("printing by object, and a second copy") {
        Sliced by_object;
        slice(by_object, { { 200., 100., 1 }, { 30., 250., 4 } }, fr_config({ { "print_sequence", "by object" } }));
        CHECK_THAT(by_object.refused, Contains("box2 is outside what the tool of filament 4 can reach"));

        Sliced copies;
        Model  model;
        add_box(model, { 200., 100., 4 })->add_instance()->set_offset(Vec3d(20., 100., 0.));
        slice(copies, model, fr_config());
        CHECK_THAT(copies.refused, Contains("box1 is outside what the tool of filament 4 can reach"));
    }
    SECTION("two filaments of the right head") {
        Sliced s;
        Model  model;
        add_two_part_object(model, 30., 2, 200., 3);
        slice(s, model, fr_config());
        CHECK_THAT(s.refused, Contains("two parts is outside what the tool of filament 2, 3 can reach (X:60-360"));
    }
}

TEST_CASE("Fixed tools: what each tool reaches is sliced", "[FixedToolReach]")
{
    SECTION("each head on its own side") {
        Sliced s;
        slice(s, { { 5., 100., 1 }, { 330., 100., 4 } }, fr_config());
        CHECK(s.refused == "");
        CHECK(s.error == "");
        CHECK(s.checked);
        CHECK(s.extent(erExternalPerimeter).size() == 2);
    }
    SECTION("right up to the edge") {
        Sliced s;
        slice(s, { { 60., 100., 4 }, { 280., 200., 1 } }, fr_config());
        CHECK(s.refused == "");
        CHECK(s.error == "");
    }
    SECTION("one object, each part on its tool's side") {
        Sliced s;
        Model  model;
        add_two_part_object(model, 5., 1, 330., 4);
        slice(s, model, fr_config());
        CHECK(s.refused == "");
        CHECK(s.error == "");
    }
    SECTION("a filament put on another tool prints where that tool reaches") {
        Sliced left, right;
        const DynamicPrintConfig config = fr_config({ { "filament_nozzle_assignment", "4,0,0,1" } });
        slice(left, { { 5., 100., 4 } }, config);
        CHECK(left.refused == "");
        CHECK(left.error == "");
        slice(right, { { 5., 100., 1 } }, config);
        CHECK_THAT(right.refused, Contains("the tool of filament 1 can reach (X:60-360"));
    }
    SECTION("tools that all reach the whole bed are not checked") {
        for (const char *areas : { "", "0x0,360x0,360x300,0x300#0x0,360x0,360x300,0x300" }) {
            Sliced s;
            slice(s, { { 5., 100., 4 }, { 330., 100., 1 } }, fr_config({ { "extruder_printable_area", areas }, { "skirt_loops", "1" } }));
            CHECK(s.refused == "");
            CHECK(s.error == "");
            CHECK_FALSE(s.checked);
            CHECK_FALSE(s.noticed("Skirt shortened"));
            CHECK_FALSE(s.noticed("Skirt laid per object"));
        }
    }
}

TEST_CASE("Fixed tools: a part of an object on the wrong side stops the export", "[FixedToolReach]")
{
    Sliced s;
    Model  model;
    add_two_part_object(model, 5., 4, 200., 1);
    slice(s, model, fr_config());
    CHECK(s.refused == "");
    CHECK_THAT(s.error, Contains("The tool of filament 4 can reach only X:60-360, Y:0-300, Z:0-350, but part of the walls of two parts is outside that"));
    CHECK_THAT(s.error, !Contains("filament 1"));
}

TEST_CASE("Fixed tools: skirt and brim stay within the reach of the tool that lays them", "[FixedToolReach]")
{
    const Settings skirt{ { "skirt_loops", "2" }, { "skirt_distance", "3" } };
    SECTION("a skirt past the edge is cut, and said so") {
        Sliced s;
        slice(s, { { 62., 100., 4 } }, fr_config(skirt));
        CHECK(s.error == "");
        const auto extent = s.extent(erSkirt);
        REQUIRE(extent.count(3) == 1);
        CHECK(extent.at(3).first >= 60.);
        CHECK(extent.at(3).second > 84.);
        CHECK(s.noticed("Skirt shortened at the edge of its tool's reach."));
    }
    SECTION("a skirt no tool reaches round is laid per object") {
        Sliced s;
        slice(s, { { 10., 100., 1 }, { 320., 100., 4 } }, fr_config(skirt));
        CHECK(s.error == "");
        const auto extent = s.extent(erSkirt);
        REQUIRE(extent.size() == 2);
        CHECK(extent.at(0).second < 60.);
        CHECK(extent.at(3).first > 300.);
        CHECK(s.noticed("Skirt laid per object"));
    }
    SECTION("the tool that reaches it lays it") {
        Sliced s;
        slice(s, { { 62., 100., 4 }, { 150., 100., 1 } }, fr_config(skirt));
        CHECK(s.error == "");
        const auto extent = s.extent(erSkirt);
        REQUIRE(extent.size() == 1);
        CHECK(extent.begin()->first == 0);
        CHECK(extent.begin()->second.first < 60.);
        CHECK_FALSE(s.noticed("Skirt shortened"));
        CHECK_FALSE(s.noticed("Skirt laid per object"));
    }
    SECTION("a brim past the edge is cut, and said so") {
        Sliced s;
        slice(s, { { 62., 100., 4 } }, fr_config({ { "brim_type", "outer_only" }, { "brim_width", "6" }, { "brim_object_gap", "0" } }));
        CHECK(s.error == "");
        const auto extent = s.extent(erBrim);
        REQUIRE(extent.count(3) == 1);
        CHECK(extent.at(3).first >= 60.);
        CHECK(extent.at(3).second > 85.);
        CHECK(s.noticed("Brim of box1 shortened at the edge of its tool's reach."));
    }
}

TEST_CASE("Fixed tools: the prime tower stands where every tool that prints on it reaches", "[FixedToolReach]")
{
    const auto refused = [](const char *x, int first, int second) {
        Model model;
        add_box(model, { 150., 50., first });
        add_box(model, { 200., 50., second });
        Print print;
        print.apply(model, fr_config({ { "enable_prime_tower", "1" }, { "wipe_tower_x", x }, { "wipe_tower_y", "150" }, { "prime_tower_width", "30" } }));
        REQUIRE(print.has_wipe_tower());
        return print.validate().string;
    };
    CHECK_THAT(refused("10", 2, 3), Contains("The prime tower is outside what the tool of filament 2, 3 can reach (X:60-360"));
    CHECK_THAT(refused("10", 1, 4), Contains("The prime tower is outside what the tool of filament 4 can reach (X:60-360"));
    CHECK_THAT(refused("315", 1, 4), Contains("The prime tower is outside what the tool of filament 1 can reach (X:0-300"));
    CHECK(refused("150", 1, 4) == "");
    // Only the right head prints on it.
    CHECK(refused("315", 2, 3) == "");
}

TEST_CASE("Copy and Mirror: nothing is laid in the part of the bed the mode keeps free", "[FixedToolReach][PrintModes]")
{
    const bool        mirror = GENERATE(false, true);
    const double      limit  = mirror ? 138. : 178.;
    const std::string mode   = mirror ? "mirror" : "copy";
    // With and without areas of the printer's own.
    const bool own_areas = GENERATE(true, false);
    DYNAMIC_SECTION(mode << (own_areas ? "" : ", no tool areas"))
    {
        Settings settings{ { "print_mode", mode } };
        if (!own_areas)
            settings.emplace_back("extruder_printable_area", "");
        const auto with = [&settings](const Settings &more) {
            Settings all = settings;
            all.insert(all.end(), more.begin(), more.end());
            return fr_config(all);
        };
        const Box at_the_edge{ limit - 21., 100., 1 };

        Sliced plain;
        slice(plain, { at_the_edge }, fr_config(settings));
        CHECK(plain.refused == "");
        CHECK(plain.error == "");
        CHECK(plain.checked);

        for (const char *shield : { "disabled", "enabled" }) {
            Sliced s;
            slice(s, { at_the_edge }, with({ { "skirt_loops", "2" }, { "skirt_distance", "2" }, { "draft_shield", shield } }));
            INFO("draft shield " << shield);
            CHECK(s.error == "");
            const auto extent = s.extent(erSkirt);
            REQUIRE(extent.count(0) == 1);
            CHECK(extent.at(0).second <= limit);
            CHECK(extent.at(0).first < limit - 22.);
            CHECK(s.noticed("Skirt shortened at the edge of the area Copy and Mirror modes keep free."));
        }

        // The raft reaches 6.3 mm past the boxes. Away from the edge the spiral lifts of the same print swing out further than
        // the 0.2 mm left here.
        const DynamicPrintConfig lift = with({ { "raft_layers", "2" }, { "z_hop", "0.6" }, { "z_hop_types", "Spiral Lift" }, { "retraction_minimum_travel", "0.5" } });
        Sliced                   lifts, free;
        slice(lifts, { { limit - 26.5, 100., 1 }, { limit - 26.5, 40., 1 } }, lift);
        CHECK(lifts.refused == "");
        CHECK(lifts.error == "");
        CHECK(lifts.travel_max_x() <= limit + 0.1);
        slice(free, { { limit - 66.5, 100., 1 }, { limit - 66.5, 40., 1 } }, lift);
        CHECK(free.travel_max_x() + 40. > limit + 0.5);

        Sliced raft;
        slice(raft, { at_the_edge }, lift);
        CHECK_THAT(raft.error, Contains("part of the support of box1 is outside that"));

        Sliced inside;
        slice(inside, { { limit + 5., 100., 1 } }, fr_config(settings));
        CHECK_THAT(inside.refused, Contains("too close to exclusion area"));
    }
}

TEST_CASE("Copy and Mirror do not move a project on a bed of the same size", "[FixedToolReach][PrintModes]")
{
    const Pointfs none{ Vec2d(0., 0.) };
    const Pointfs corner{ Vec2d(0., 0.), Vec2d(18., 0.), Vec2d(18., 28.), Vec2d(0., 28.) };
    for (const char *mode : { "copy", "mirror" }) {
        INFO(mode);
        const DynamicPrintConfig config = fr_config({ { "print_mode", mode } });
        CHECK_FALSE(bed_exclude_area_moves_project(config, none));
        CHECK_FALSE(bed_exclude_area_moves_project(config, {}));
        // A sliced project carries the mode's area as the bed's.
        CHECK_FALSE(bed_exclude_area_moves_project(config, print_mode_exclude_area(resolve_print_mode(config), config)->values));
    }
    // Any other printer as before: a project made without the printer's own excluded corner moves off it.
    DynamicPrintConfig config = fr_config();
    CHECK_FALSE(bed_exclude_area_moves_project(config, none));
    config.option<ConfigOptionPoints>("bed_exclude_area")->values = corner;
    CHECK(bed_exclude_area_moves_project(config, none));
    CHECK_FALSE(bed_exclude_area_moves_project(config, corner));
}
