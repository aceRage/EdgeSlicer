// Colour paint wins over "Outer wall" (outer_wall_filament), as it wins over the other feature filaments (owner,
// 2026-12-23), wherever the filament was set: the process, the object, a part, a modifier or a height range. Faces
// without paint keep the outer wall filament.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/ImageFill.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

const std::vector<std::string> k_colours { "#FF0000", "#00FF00", "#0000FF" };

struct PaintOuterWallAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    PaintOuterWallAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~PaintOuterWallAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

// Three filaments on one nozzle.
DynamicPrintConfig three_filaments()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4" },
        { "filament_diameter", "1.75,1.75,1.75" },
        { "filament_colour", "#FF0000;#00FF00;#0000FF" },
        { "single_extruder_multi_material", "1" },
        { "enable_prime_tower", "0" },
        { "layer_height", "0.4" },
        { "initial_layer_print_height", "0.4" },
        { "wall_loops", "2" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "gcode_comments", "1" },
        { "layer_change_gcode", "G92 E0" },
    });
    return config;
}

// A 20 mm cube on filament 1 (left at Default, so the process's outer wall filament reaches it), its +X side painted
// with filament `paint` (0 = no paint).
ModelVolume &side_painted_cube(Model &model, int paint)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    ModelVolume *volume = object->add_volume(make_cube(20., 20., 20.));
    volume->name        = "part";
    object->add_instance();
    object->instances.front()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    if (paint > 0) {
        const indexed_triangle_set &its = volume->mesh().its;
        TriangleSelector            selector(volume->mesh());
        int                         painted = 0;
        for (int f = 0; f < int(its.indices.size()); ++ f) {
            const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
            if ((b - a).cross(c - a).normalized().x() > 0.99f) {
                selector.set_facet(f, EnforcerBlockerType(paint));
                ++ painted;
            }
        }
        REQUIRE(painted == 2);
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
    }
    return *volume;
}

// The 0-based tools of the outer wall on the cube's +X face and on its three other faces, up to and above z = 10. The
// first and the topmost layer are left out: they belong to the unpainted bottom and top face, whichever filaments are set.
struct FaceTools
{
    std::set<int> painted_low, painted_high, others_low, others_high;
    std::set<int> painted() const { std::set<int> s = painted_low; s.insert(painted_high.begin(), painted_high.end()); return s; }
    std::set<int> others() const { std::set<int> s = others_low; s.insert(others_high.begin(), others_high.end()); return s; }
};

FaceTools outer_wall_tools(const std::string &gcode, const DynamicPrintConfig &config)
{
    struct Segment { Vec2d a, b; double z; int tool; };
    std::vector<Segment> walls;
    std::string          type;
    int                  tool = 0;
    GCodeReader          reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (! raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = raw.substr(6);
        else if (raw.size() > 1 && raw[0] == 'T' && std::isdigit(static_cast<unsigned char>(raw[1])))
            tool = std::atoi(raw.c_str() + 1);
        else if (type == "Outer wall" && line.extruding(self) && line.dist_XY(self) > 1.)
            walls.push_back({ Vec2d(self.x(), self.y()), Vec2d(line.new_X(self), line.new_Y(self)), self.z(), tool });
    });
    REQUIRE(! walls.empty());
    BoundingBoxf box;
    for (const Segment &s : walls) {
        box.merge(s.a);
        box.merge(s.b);
    }
    double top = 0.;
    for (const Segment &s : walls)
        top = std::max(top, s.z);
    FaceTools  out;
    const auto on = [](double a, double b, double at) { return std::abs(a - at) < 0.05 && std::abs(b - at) < 0.05; };
    for (const Segment &s : walls) {
        if (s.z < 0.5 || s.z > top - 0.1)
            continue;
        const bool low = s.z < 10.1;
        if (on(s.a.x(), s.b.x(), box.max.x()))
            (low ? out.painted_low : out.painted_high).insert(s.tool);
        else if (on(s.a.x(), s.b.x(), box.min.x()) || on(s.a.y(), s.b.y(), box.min.y()) || on(s.a.y(), s.b.y(), box.max.y()))
            (low ? out.others_low : out.others_high).insert(s.tool);
    }
    return out;
}

// The largest area (mm^2) two regions of one layer both claim: 0 unless an area is printed twice.
double region_overlap(const Print &print)
{
    double worst = 0.;
    for (const PrintObject *object : print.objects())
        for (const Layer *layer : object->layers())
            for (size_t i = 0; i < layer->regions().size(); ++ i)
                for (size_t j = i + 1; j < layer->regions().size(); ++ j)
                    worst = std::max(worst, area(intersection_ex(to_expolygons(layer->regions()[i]->slices.surfaces),
                                                                 to_expolygons(layer->regions()[j]->slices.surfaces))) *
                                                SCALING_FACTOR * SCALING_FACTOR);
    return worst;
}

std::vector<const PrintRegionConfig *> painted_region_configs(const Print &print)
{
    std::vector<const PrintRegionConfig *> out;
    for (const PrintObjectRegions::LayerRangeRegions &range : print.objects().front()->shared_regions()->layer_ranges)
        for (const PrintObjectRegions::PaintedRegion &painted : range.painted_regions)
            out.push_back(&painted.region->config());
    REQUIRE(! out.empty());
    return out;
}

std::string slice(Print &print, const Model &model, const DynamicPrintConfig &config)
{
    print.set_status_silent();
    print.apply(model, config);
    const std::string error = print.validate().string;
    INFO(error);
    REQUIRE(error.empty());
    return Test::gcode(print);
}

// Without the lines that differ between two slices of one process (object ids, time stamp).
std::string stable_lines(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        out, line;
    while (std::getline(in, line))
        if (line.find("; generated by") == std::string::npos && line.find("label id") == std::string::npos &&
            line.find("printing object") == std::string::npos)
            out += line + '\n';
    return out;
}

} // namespace

TEST_CASE("Painted colour wins over the outer wall filament wherever it is set", "[PaintOuterWall]")
{
    struct Source { const char *name; std::function<void(ModelVolume &, DynamicPrintConfig &)> set; };
    const std::vector<Source> sources {
        { "process", [](ModelVolume &, DynamicPrintConfig &config) { config.set_deserialize_strict({ { "outer_wall_filament", "2" } }); } },
        { "object",  [](ModelVolume &volume, DynamicPrintConfig &) { volume.get_object()->config.set("outer_wall_filament", 2); } },
        { "part",    [](ModelVolume &volume, DynamicPrintConfig &) { volume.config.set("outer_wall_filament", 2); } },
    };
    // Filament 3, the part's own filament 1 (the base colour painted back) and the outer wall filament itself.
    const int paint = GENERATE(3, 1, 2);
    for (const Source &source : sources) {
        DYNAMIC_SECTION(source.name << ", painted with filament " << paint)
        {
            DynamicPrintConfig config = three_filaments();
            Model              model;
            source.set(side_painted_cube(model, paint), config);
            Print           print;
            const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
            CHECK(tools.painted() == std::set<int>{ paint - 1 });
            CHECK(tools.others() == std::set<int>{ 1 });
            CHECK(region_overlap(print) < 0.01);
        }
    }
}

TEST_CASE("Without paint the outer wall filament prints every side", "[PaintOuterWall]")
{
    DynamicPrintConfig config = three_filaments();
    config.set_deserialize_strict({ { "outer_wall_filament", "2" } });
    Model model;
    side_painted_cube(model, 0);
    Print           print;
    const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
    CHECK(tools.painted() == std::set<int>{ 1 });
    CHECK(tools.others() == std::set<int>{ 1 });
}

TEST_CASE("Painted colour wins over the outer wall filament of a modifier and of a height range", "[PaintOuterWall]")
{
    DynamicPrintConfig config = three_filaments();
    Model              model;
    ModelVolume       &part   = side_painted_cube(model, 3);
    ModelObject       &object = *part.get_object();
    const auto add_modifier = [&object, &part](bool override_paint) {
        // The lower half of the cube.
        ModelVolume *modifier = object.add_volume(make_cube(40., 40., 10.));
        modifier->name        = "modifier";
        modifier->set_type(ModelVolumeType::PARAMETER_MODIFIER);
        modifier->set_offset(part.get_offset() - Vec3d(0., 0., 5.));
        modifier->config.set("outer_wall_filament", 2);
        if (override_paint)
            modifier->config.set_key_value("override_paint", new ConfigOptionBool(true));
    };
    const auto overridden_notice = [](const Print &print) {
        const auto warnings = print.objects().front()->step_state_with_warnings(posSlice).warnings;
        return std::any_of(warnings.begin(), warnings.end(), [](const PrintStateBase::Warning &w) {
            return w.current && w.message_id == PrintStateBase::SlicingModifierOverriddenByPaint;
        });
    };
    Print print;

    SECTION("modifier") {
        add_modifier(false);
        const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
        CHECK(tools.painted() == std::set<int>{ 2 });
        CHECK(tools.others_low == std::set<int>{ 1 });
        CHECK(tools.others_high == std::set<int>{ 0 });
        CHECK(overridden_notice(print));
    }
    SECTION("modifier with Override paint") {
        add_modifier(true);
        const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
        CHECK(tools.painted_low == std::set<int>{ 1 });
        CHECK(tools.painted_high == std::set<int>{ 2 });
        CHECK(tools.others_low == std::set<int>{ 1 });
        CHECK_FALSE(overridden_notice(print));
    }
    SECTION("height range") {
        object.layer_config_ranges[{ 0., 10. }].set("layer_height", 0.4);
        object.layer_config_ranges[{ 0., 10. }].set("outer_wall_filament", 2);
        const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
        CHECK(tools.painted() == std::set<int>{ 2 });
        CHECK(tools.others_low == std::set<int>{ 1 });
        CHECK(tools.others_high == std::set<int>{ 0 });
    }
}

TEST_CASE("A painted mixed slot prints the outer wall with its components", "[PaintOuterWall]")
{
    const PaintOuterWallAutoGenerateOff auto_generate_off;
    DynamicPrintConfig config = three_filaments();
    MixedFilamentManager mgr;
    mgr.add_custom_filament(2, 3, 50, k_colours);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.set_deserialize_strict({ { "outer_wall_filament", "1" }, { "wall_filament", "1" } });
    Model model;
    side_painted_cube(model, 4);
    Print           print;
    const FaceTools tools = outer_wall_tools(slice(print, model, config), config);
    CHECK(tools.painted() == std::set<int>{ 1, 2 });
    CHECK(tools.others() == std::set<int>{ 0 });
}

TEST_CASE("Changing the outer wall filament of a painted part matches a fresh slice", "[PaintOuterWall]")
{
    // verify_update_print_object_regions() patches the regions in place; it has to paint them as the full build does.
    const int paint = GENERATE(3, 1);
    CAPTURE(paint);
    DynamicPrintConfig config = three_filaments();
    Model              model;
    side_painted_cube(model, paint);
    Print print;
    slice(print, model, config);
    for (const char *outer : { "2", "3", "0" }) {
        CAPTURE(outer);
        config.set_deserialize_strict({ { "outer_wall_filament", outer } });
        const std::string updated = slice(print, model, config);
        for (const PrintRegionConfig *painted : painted_region_configs(print)) {
            CHECK(painted->wall_filament.value == paint);
            CHECK(painted->outer_wall_filament.value == 0);
        }
        Print fresh;
        CHECK(stable_lines(updated) == stable_lines(slice(fresh, model, config)));
    }
}

TEST_CASE("Fuzzy skin painted over colour paint keeps the painted outer wall", "[PaintOuterWall]")
{
    DynamicPrintConfig config = three_filaments();
    config.set_deserialize_strict({ { "outer_wall_filament", "2" } });
    Model        model;
    ModelVolume &volume = side_painted_cube(model, 3);
    TriangleSelector fuzzy(volume.mesh());
    for (int f = 0; f < int(volume.mesh().its.indices.size()); ++ f)
        fuzzy.set_facet(f, EnforcerBlockerType::FUZZY_SKIN);
    REQUIRE(volume.fuzzy_skin_facets.set(fuzzy));
    Print print;
    print.apply(model, config);
    size_t from_paint = 0;
    for (const PrintObjectRegions::LayerRangeRegions &range : print.objects().front()->shared_regions()->layer_ranges)
        for (const PrintObjectRegions::FuzzySkinPaintedRegion &region : range.fuzzy_skin_painted_regions) {
            const bool painted = region.parent_type == PrintObjectRegions::FuzzySkinPaintedRegion::ParentType::PaintedRegion;
            from_paint += painted;
            CHECK(region.region->config().outer_wall_filament.value == (painted ? 0 : 2));
        }
    CHECK(from_paint > 0);
}

TEST_CASE("An Image Row on the outer wall outranks the paint it comes with", "[PaintOuterWall][ImageRow]")
{
    const PaintOuterWallAutoGenerateOff auto_generate_off;
    DynamicPrintConfig config = three_filaments();
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, k_colours);
    MixedFilament &row         = mgr.mixed_filaments().back();
    row.enabled                = true;
    row.distribution_mode      = int(MixedFilament::ImageWeighted);
    row.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids({ 1, 2, 3 });
    ImageFillParams params;
    params.asset   = "0123456789abcdef";
    params.allowed = { 1, 2, 3 };
    row.image_fill_ref = MixedFilamentManager::encode_image_fill_ref(params.to_string());
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    Model        model;
    ModelVolume &volume = side_painted_cube(model, 3);
    Print        print;

    SECTION("the row is the outer wall filament: kept") {
        volume.config.set("outer_wall_filament", 4);
        print.apply(model, config);
        REQUIRE(print.mixed_filament_manager().is_mixed(4, 3));
        for (const PrintRegionConfig *painted : painted_region_configs(print)) {
            CHECK(painted->outer_wall_filament.value == 4);
            CHECK(painted->wall_filament.value == 3);
        }
    }
    SECTION("the row is the wall filament: the painted outer wall follows it") {
        volume.config.set("wall_filament", 4);
        volume.config.set("outer_wall_filament", 2);
        print.apply(model, config);
        for (const PrintRegionConfig *painted : painted_region_configs(print)) {
            CHECK(painted->wall_filament.value == 4);
            CHECK(painted->outer_wall_filament.value == 0);
        }
    }
}

// Layers where a flush went into the infill (or into another object) printed the outer walls in the inner walls' filament.
TEST_CASE("The outer wall filament stays on layers that take a flush", "[PaintOuterWall][FlushInto]")
{
    DynamicPrintConfig config = three_filaments();
    config.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "purge_in_prime_tower", "1" },
        { "wipe_tower_x", "140" },
        { "wipe_tower_y", "140" },
        { "prime_tower_width", "35" },
        { "flush_into_support", "0" },
        { "wall_filament", "1" },
        { "outer_wall_filament", "2" },
    });
    Model model;
    side_painted_cube(model, 0);
    bool painted = false;
    SECTION("into the infill") { config.set_deserialize_strict({ { "flush_into_infill", "1" } }); }
    SECTION("into the infill, a painted side") {
        config.set_deserialize_strict({ { "flush_into_infill", "1" } });
        model.clear_objects();
        side_painted_cube(model, 3);
        painted = true;
    }
    SECTION("into another object") {
        ModelObject *other = model.add_object(*model.objects.front());
        other->name        = "takes the flush";
        other->instances.front()->set_offset(other->instances.front()->get_offset() - Vec3d(60., 60., 0.));
        other->config.set("flush_into_objects", true);
    }
    Print             print;
    const std::string gcode   = slice(print, model, config);
    size_t            flushed = 0;
    for (const LayerTools &layer : print.get_tool_ordering())
        flushed += const_cast<LayerTools &>(layer).wiping_extrusions().is_anything_overridden();
    REQUIRE(flushed > 10);
    if (print.objects().size() == 1) {
        const FaceTools tools = outer_wall_tools(gcode, config);
        CHECK(tools.painted() == std::set<int>{ painted ? 2 : 1 });
        CHECK(tools.others() == std::set<int>{ 1 });
    } else {
        // The outer walls of the first cube (its centre is at 100, 100).
        std::set<int> tools;
        std::string   type;
        int           tool = 0;
        GCodeReader   reader;
        reader.apply_config(config);
        reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
            const std::string raw(line.raw());
            if (raw.rfind(";TYPE:", 0) == 0)
                type = raw.substr(6);
            else if (raw.size() > 1 && raw[0] == 'T' && std::isdigit(static_cast<unsigned char>(raw[1])))
                tool = std::atoi(raw.c_str() + 1);
            else if (type.rfind("Outer wall", 0) == 0 && line.extruding(self) && line.dist_XY(self) > 1. && self.x() > 80.f)
                tools.insert(tool);
        });
        CHECK(tools == std::set<int>{ 1 });
    }
}

// The walls of a mixed filament with a pattern per wall ("1,2": one filament per loop) are cut up under the same guard.
TEST_CASE("A wall pattern stays on layers whose infill takes a flush", "[PaintOuterWall][FlushInto]")
{
    const PaintOuterWallAutoGenerateOff auto_generate_off;
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, k_colours);
    MixedFilament &row = mgr.mixed_filaments().back();
    row.enabled        = true;
    row.manual_pattern = MixedFilamentManager::normalize_manual_pattern("1,2");
    REQUIRE(row.manual_pattern.find(',') != std::string::npos);
    DynamicPrintConfig config = three_filaments();
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "purge_in_prime_tower", "1" },
        { "wipe_tower_x", "140" },
        { "wipe_tower_y", "140" },
        { "prime_tower_width", "35" },
        { "flush_into_support", "0" },
        { "wall_filament", "4" },
        // Walls first, the infill never takes a flush beside such a row.
        { "is_infill_first", "1" },
    });
    // Per layer (Z in um), the tools of the outer and of the inner walls.
    using Walls = std::map<int, std::pair<std::set<int>, std::set<int>>>;
    Walls  walls[2];
    size_t flushed[2] = { 0, 0 };
    for (const bool flush : { false, true }) {
        config.set_deserialize_strict({ { "flush_into_infill", flush ? "1" : "0" } });
        Model model;
        side_painted_cube(model, 0);
        Print       print;
        std::string type;
        int         tool = 0;
        GCodeReader reader;
        reader.apply_config(config);
        reader.parse_buffer(slice(print, model, config), [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
            const std::string raw(line.raw());
            if (raw.rfind(";TYPE:", 0) == 0)
                type = raw.substr(6);
            else if (raw.size() > 1 && raw[0] == 'T' && std::isdigit(static_cast<unsigned char>(raw[1])))
                tool = std::atoi(raw.c_str() + 1);
            else if (line.extruding(self) && line.dist_XY(self) > 1.) {
                const int z = int(std::lround(self.z() * 1000.));
                if (type.rfind("Outer wall", 0) == 0)
                    walls[flush][z].first.insert(tool);
                else if (type.rfind("Inner wall", 0) == 0)
                    walls[flush][z].second.insert(tool);
            }
        });
        for (const LayerTools &layer : print.get_tool_ordering())
            flushed[flush] += const_cast<LayerTools &>(layer).wiping_extrusions().is_anything_overridden();
    }
    REQUIRE(flushed[0] == 0);
    REQUIRE(flushed[1] > 10);
    // The pattern gives the two loops of a layer a filament each.
    CHECK(std::count_if(walls[0].begin(), walls[0].end(), [](const Walls::value_type &layer) {
              return layer.second.first.size() == 1 && layer.second.second.size() == 1 && layer.second.first != layer.second.second;
          }) > 20);
    CHECK(walls[1] == walls[0]);
}
