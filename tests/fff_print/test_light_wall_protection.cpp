// Light wall protection (flush_light_wall_*, LightWallProtection.hpp): behind walls printed in a light filament a solid
// band in the walls' filament takes the place of the sparse infill, and it never takes a flush. Most cases slice the same
// plate with the setting on and off and read the G-code: what the "on" slice has to show, a slicer without the feature
// cannot print. The flush volumes are checked in test_wipe_tower_data.cpp.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/LightWallProtection.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

struct LightWallAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    LightWallAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~LightWallAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

constexpr double DEPTH = 0.8;

// White, black and yellow on one nozzle, a prime tower, flushing into the infill, the protection on.
DynamicPrintConfig protect_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4" },
        { "filament_diameter", "1.75,1.75,1.75" },
        { "filament_colour", "#FFFFFF;#000000;#FFFF00" },
        { "single_extruder_multi_material", "1" },
        { "purge_in_prime_tower", "1" },
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", "120" },
        { "wipe_tower_y", "85" },
        { "prime_tower_width", "35" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "top_shell_thickness", "0" },
        { "bottom_shell_thickness", "0" },
        { "sparse_infill_density", "20%" },
        { "sparse_infill_pattern", "grid" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "layer_change_gcode", "G92 E0" },
        { "flush_into_support", "0" },
        { "flush_into_infill", "1" },
        { "flush_light_wall_protection", "1" },
    });
    return config;
}

ModelObject &add_box(Model &model, const Vec3d &size, const Vec2d &center, int filament)
{
    ModelObject *object = model.add_object();
    object->name        = "box" + std::to_string(model.objects.size());
    object->add_volume(make_cube(size.x(), size.y(), size.z()));
    object->add_instance();
    object->center_around_origin();
    object->instances.front()->set_offset(Vec3d(center.x(), center.y(), 0.));
    object->ensure_on_bed();
    object->config.set("extruder", filament);
    return *object;
}

// A 20 x 20 x 5 mm box around (50, 50) in filament 1 and a smaller one in filament 2 beside it: every layer changes
// filament twice.
constexpr double HEIGHT = 5.;
void add_plate(Model &model, int filament = 1, const Vec2d &size = Vec2d(20., 20.))
{
    add_box(model, Vec3d(size.x(), size.y(), HEIGHT), Vec2d(50., 50.), filament);
    add_box(model, Vec3d(10., 10., HEIGHT), Vec2d(90., 50.), 2);
}

struct Segment
{
    Vec2d       a, b;
    double      z;
    double      e;
    int         tool; // 0-based
    std::string type;
};

struct Sliced
{
    std::vector<Segment> lines; // of the first box, on the layers between its shells
    std::set<int>        layers; // their Z in um
    double               inner_edge = 0.; // from the outside of the box to the inside of its walls

    // How far a line's centre keeps from the outside of the box, a rectangle: the closest point is an end.
    double inset(const Segment &s) const
    {
        const auto of = [this](const Vec2d &p) {
            return std::min(std::min(p.x() - box.min.x(), box.max.x() - p.x()), std::min(p.y() - box.min.y(), box.max.y() - p.y()));
        };
        return std::min(of(s.a), of(s.b));
    }
    std::vector<Segment> of(const std::string &type) const
    {
        std::vector<Segment> out;
        for (const Segment &s : lines)
            if (s.type == type)
                out.push_back(s);
        return out;
    }
    std::vector<Segment> band() const { return this->of("Internal solid infill"); }
    std::vector<Segment> sparse() const { return this->of("Sparse infill"); }

    BoundingBoxf box;
};

std::set<int> tools(const std::vector<Segment> &lines)
{
    std::set<int> out;
    for (const Segment &s : lines)
        out.insert(s.tool);
    return out;
}
std::set<int> layers(const std::vector<Segment> &lines)
{
    std::set<int> out;
    for (const Segment &s : lines)
        out.insert(int(std::lround(s.z * 1000.)));
    return out;
}
double filament_length(const std::vector<Segment> &lines)
{
    double out = 0.;
    for (const Segment &s : lines)
        out += s.e;
    return out;
}

void process(Print &print, Model &model, const DynamicPrintConfig &config)
{
    print.apply(model, config);
    const StringObjectException error = print.validate();
    INFO(error.string);
    REQUIRE(error.string.empty());
    print.set_status_silent();
    print.process();
}

Sliced slice(Print &print, Model &model, const DynamicPrintConfig &config, double height = HEIGHT)
{
    process(print, model, config);
    const std::string gcode = Test::gcode(print);
    Sliced            out;
    std::string       type;
    int               tool = 0;
    GCodeReader       reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (! raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = raw.substr(6);
        else if (raw.size() > 1 && raw[0] == 'T' && std::isdigit(static_cast<unsigned char>(raw[1])))
            tool = std::atoi(raw.c_str() + 1);
        else if (line.extruding(self) && line.dist_XY(self) > 0. && self.x() < 75.f && type != "Custom")
            out.lines.push_back({ Vec2d(self.x(), self.y()), Vec2d(line.new_X(self), line.new_Y(self)), self.z(), line.dist_E(self), tool, type });
    });
    // The outside of the box, by the centre lines of the outer walls and the width they are printed with.
    for (const Segment &s : out.lines)
        if (s.type == "Outer wall") {
            out.box.merge(s.a);
            out.box.merge(s.b);
        }
    REQUIRE(out.box.defined);
    const LayerRegion *layerm = nullptr;
    for (const PrintObject *object : print.objects())
        if (object->instances().front().shift.x() < scaled(75.)) {
            layerm = object->get_layer(int(object->layer_count() / 2))->regions().front();
            break;
        }
    REQUIRE(layerm != nullptr);
    const double half = 0.5 * layerm->flow(frExternalPerimeter).width();
    out.box.min -= Vec2d(half, half);
    out.box.max += Vec2d(half, half);
    // Clear of the three shell layers at each end.
    out.lines.erase(std::remove_if(out.lines.begin(), out.lines.end(), [height](const Segment &s) { return s.z < 0.7 || s.z > height - 0.7; }),
                    out.lines.end());
    out.layers = layers(out.lines);
    REQUIRE(out.layers.size() > 10);
    // Between the innermost wall line and the infill: half a line more.
    double innermost = 0.;
    for (const Segment &s : out.of("Inner wall"))
        innermost = std::max(innermost, out.inset(s));
    out.inner_edge = innermost + 0.5 * layerm->flow(frPerimeter).spacing();
    return out;
}

Sliced slice_plate(const DynamicPrintConfig &config, int filament = 1, const Vec2d &size = Vec2d(20., 20.))
{
    Print print;
    Model model;
    add_plate(model, filament, size);
    return slice(print, model, config);
}

DynamicPrintConfig with(DynamicPrintConfig config, std::initializer_list<ConfigBase::SetDeserializeItem> items)
{
    config.set_deserialize_strict(items);
    return config;
}

// The infill reaches into the band as it reaches into walls, by a part of a line.
constexpr double OVERLAP = 0.12;

// A band on every layer between the shells, in `tool` (0-based) and within its depth, and no sparse infill in it.
void check_band(const Sliced &s, const std::set<int> &tool, double depth = DEPTH)
{
    const std::vector<Segment> band = s.band();
    CHECK(layers(band) == s.layers);
    CHECK(tools(band) == tool);
    double deepest = 0., nearest = 100.;
    for (const Segment &line : band) {
        deepest = std::max(deepest, s.inset(line));
        nearest = std::min(nearest, s.inset(line));
    }
    CHECK(nearest > s.inner_edge);
    CHECK(nearest < s.inner_edge + 0.4);
    CHECK(deepest < s.inner_edge + depth);
    CHECK(deepest > s.inner_edge + depth - 0.4);
    size_t in_band = 0;
    for (const Segment &line : s.sparse())
        in_band += s.inset(line) < s.inner_edge + depth - OVERLAP;
    CHECK(in_band == 0);
}

// Of the first object: the layers with a band, and the area it covers.
struct Bands
{
    size_t layers      = 0;
    size_t collections = 0;
    double area        = 0.;
};
Bands bands(const Print &print, size_t object_idx = 0)
{
    Bands out;
    for (const Layer *layer : print.objects().vector()[object_idx]->layers()) {
        bool any = false;
        for (const LayerRegion *layerm : layer->regions()) {
            out.area += area(layerm->light_wall_band) * SCALING_FACTOR * SCALING_FACTOR;
            for (const ExtrusionEntity *entity : layerm->fills.entities)
                if (const auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity); fill != nullptr && fill->light_wall_band) {
                    any = true;
                    ++ out.collections;
                }
        }
        out.layers += any;
    }
    return out;
}

} // namespace

TEST_CASE("Brightness of a filament colour", "[LightWallProtection]")
{
    CHECK_THAT(filament_color_brightness("#FFFFFF"), WithinAbs(1., 1e-3));
    CHECK_THAT(filament_color_brightness("#000000"), WithinAbs(0., 1e-3));
    CHECK_THAT(filament_color_brightness("#FFFF00"), WithinAbs(0.9278, 1e-3));
    CHECK_THAT(filament_color_brightness("#CCCCCC"), WithinAbs(0.8, 1e-3));
    CHECK_THAT(filament_color_brightness("#FFFFFF80"), WithinAbs(1., 1e-3)); // see-through white is light
    for (const char *none : { "", "white", "#FFF" }) {
        INFO(none);
        CHECK(filament_color_brightness(none) < 0.);
    }
}

TEST_CASE("Light wall protection settings", "[LightWallProtection][Config]")
{
    const DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    CHECK_FALSE(config.opt_bool("flush_light_wall_protection"));
    CHECK_THAT(config.opt_float("flush_light_wall_depth"), WithinAbs(0.8, 1e-9));
    CHECK_THAT(config.option<ConfigOptionPercent>("flush_light_wall_brightness")->value, WithinAbs(85., 1e-9));
    const PrintObjectConfig per_object;
    const std::vector<std::string> &options = Preset::print_options();
    for (const char *key : { "flush_light_wall_protection", "flush_light_wall_depth", "flush_light_wall_brightness" }) {
        INFO(key);
        CHECK(std::find(options.begin(), options.end(), key) != options.end());
        CHECK(per_object.has(key)); // as flush_into_infill
    }
}

TEST_CASE("A light wall gets a solid band in its own filament that takes no flush", "[LightWallProtection][FlushInto][slow]")
{
    const Sliced on  = slice_plate(protect_config());
    const Sliced off = slice_plate(with(protect_config(), { { "flush_light_wall_protection", "0" } }));

    // Without the protection black is flushed into the infill right behind the white walls.
    CHECK(off.band().empty());
    size_t black_behind_walls = 0;
    for (const Segment &line : off.sparse())
        black_behind_walls += line.tool == 1 && off.inset(line) < off.inner_edge + DEPTH - OVERLAP;
    CHECK(black_behind_walls > 0);

    check_band(on, { 0 });
    CHECK(tools(on.of("Outer wall")) == std::set<int>{ 0 });
    CHECK(tools(on.of("Inner wall")) == std::set<int>{ 0 });
    // The infill further in still takes the black.
    CHECK(tools(on.sparse()).count(1) == 1);
    // About two lines around the box on each layer.
    const double solid = filament_length(on.band()) * PI * 1.75 * 1.75 / 4. / (0.2 * double(on.layers.size()));
    const double side  = 20. - 2. * on.inner_edge;
    CHECK_THAT(solid, WithinRel(4. * DEPTH * (side - DEPTH), 0.12));

    // Another depth.
    check_band(slice_plate(with(protect_config(), { { "flush_light_wall_depth", "2" } })), { 0 }, 2.);
}

TEST_CASE("The band is made behind every sparse infill pattern", "[LightWallProtection][slow]")
{
    for (const auto &[name, value] : ConfigOptionEnum<InfillPattern>::get_enum_values()) {
        const std::vector<std::string> &offered = print_config_def.get("sparse_infill_pattern")->enum_values;
        if (std::find(offered.begin(), offered.end(), name) == offered.end())
            continue;
        INFO(name);
        const Sliced on = slice_plate(with(protect_config(), { { "sparse_infill_pattern", name } }));
        check_band(on, { 0 });
    }
}

TEST_CASE("Where there is no band", "[LightWallProtection]")
{
    const auto none = [](const DynamicPrintConfig &config, int filament = 1) {
        Print print;
        Model model;
        add_plate(model, filament);
        process(print, model, config);
        return bands(print).collections == 0 && bands(print).area == 0. && bands(print, 1).collections == 0;
    };
    const DynamicPrintConfig config = protect_config();
    CHECK_FALSE(none(config));
    CHECK_FALSE(none(config, 3)); // yellow
    {
        INFO("dark walls");
        CHECK(none(config, 2));
        CHECK(none(with(config, { { "filament_colour", "#808080;#000000;#FFFF00" } })));
    }
    {
        INFO("a filament without a colour");
        CHECK(none(with(config, { { "filament_colour", ";#000000;#FFFF00" } })));
    }
    {
        INFO("the brightness setting");
        CHECK(none(with(config, { { "flush_light_wall_brightness", "95%" } }), 3));
        CHECK_FALSE(none(with(config, { { "filament_colour", "#808080;#000000;#FFFF00" }, { "flush_light_wall_brightness", "50%" } })));
    }
    {
        INFO("nothing is flushed into the infill");
        CHECK(none(with(config, { { "flush_into_infill", "0" } })));
        CHECK(none(with(config, { { "enable_prime_tower", "0" } })));
        CHECK(none(with(config, { { "purge_in_prime_tower", "0" } })));
        CHECK(none(with(config, { { "sparse_infill_density", "0%" } })));
        CHECK(none(with(config, { { "print_sequence", "by object" }, { "extruder_clearance_radius", "10" } }))); // two copies: no plate tower
    }
    {
        INFO("a dark outer or inner wall");
        // Set on the object: its own filament goes before the process's outer wall filament.
        for (const auto &[outer, inner] : { std::pair(2, 1), std::pair(1, 2) }) {
            INFO("outer " << outer << ", inner " << inner);
            Print print;
            Model model;
            add_plate(model);
            model.objects.front()->config.set("wall_filament", inner);
            model.objects.front()->config.set("outer_wall_filament", outer);
            process(print, model, config);
            CHECK(bands(print).collections == 0);
        }
    }
    {
        INFO("one filament on the plate");
        Print print;
        Model model;
        add_box(model, Vec3d(20., 20., HEIGHT), Vec2d(50., 50.), 1);
        process(print, model, config);
        CHECK(bands(print).collections == 0);
    }
}

TEST_CASE("A Bambu Lab plate sliced from the command line gets its band", "[LightWallProtection]")
{
    // Such a printer flushes in its own change template, not on the tower. The CLI tells the print about the vendor only
    // after apply().
    const DynamicPrintConfig config = with(protect_config(), { { "purge_in_prime_tower", "0" }, { "printer_model", "Bambu Lab X1 Carbon" } });
    Print print;
    Model model;
    add_plate(model);
    REQUIRE_FALSE(print.is_BBL_printer());
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.set_status_silent();
    print.process();
    CHECK(bands(print).layers > 10);
}

TEST_CASE("The band follows changes between two slices", "[LightWallProtection]")
{
    Print print;
    Model model;
    add_plate(model);
    const DynamicPrintConfig config = protect_config();
    process(print, model, config);
    const Bands first = bands(print);
    CHECK(first.layers > 10);

    // Only the colour changes, which re-slices nothing by itself.
    process(print, model, with(config, { { "filament_colour", "#303030;#000000;#FFFF00" } }));
    CHECK(bands(print).collections == 0);
    CHECK(bands(print).area == 0.);
    process(print, model, config);
    CHECK(bands(print).layers == first.layers);
    CHECK_THAT(bands(print).area, WithinRel(first.area, 1e-6));

    process(print, model, with(config, { { "flush_light_wall_depth", "1.6" } }));
    CHECK(bands(print).area > 1.7 * first.area);
    process(print, model, with(config, { { "flush_into_infill", "0" } }));
    CHECK(bands(print).collections == 0);

    // Per object, as the flushing itself.
    model.objects.front()->config.set("flush_light_wall_protection", false);
    process(print, model, config);
    CHECK(bands(print).collections == 0);
}

TEST_CASE("The band prints with the walls' filament, whatever prints the infill", "[LightWallProtection][slow]")
{
    // Sparse infill, solid infill and the skins in black; the band stays white.
    for (const char *key : { "sparse_infill_filament", "solid_infill_filament", "top_surface_filament" }) {
        INFO(key);
        Print print;
        Model model;
        add_plate(model);
        model.objects.front()->config.set(key, 2);
        const Sliced on = slice(print, model, protect_config());
        check_band(on, { 0 });
    }
    // The outer wall in another light filament: the band continues the inner walls.
    Print print;
    Model model;
    add_plate(model);
    model.objects.front()->config.set("outer_wall_filament", 3);
    const Sliced on = slice(print, model, protect_config());
    check_band(on, { 0 });
    CHECK(tools(on.of("Outer wall")) == std::set<int>{ 2 });
}

TEST_CASE("A thin part is all band and takes no flush", "[LightWallProtection][FlushInto][slow]")
{
    // 3.2 mm: less than 1.6 mm between the walls.
    const Sliced off = slice_plate(with(protect_config(), { { "flush_light_wall_protection", "0" } }), 1, Vec2d(20., 3.2));
    REQUIRE_FALSE(off.sparse().empty());
    const Sliced on = slice_plate(protect_config(), 1, Vec2d(20., 3.2));
    CHECK(on.sparse().empty());
    CHECK(layers(on.band()) == on.layers);
    for (const Segment &line : on.lines)
        CHECK(line.tool == 0);
}

TEST_CASE("Infill combination leaves the band at every layer", "[LightWallProtection][slow]")
{
    const DynamicPrintConfig config = with(protect_config(), { { "layer_height", "0.1" }, { "initial_layer_print_height", "0.1" },
                                                               { "bottom_shell_layers", "6" }, { "top_shell_layers", "6" }, { "infill_combination", "1" } });
    const Sliced on = slice_plate(config);
    check_band(on, { 0 });
    // The infill further in is still combined: not on every layer.
    CHECK_FALSE(on.sparse().empty());
    CHECK(layers(on.sparse()).size() < on.layers.size());
    // The same amount of band on each of them.
    std::map<int, double> per_layer;
    for (const Segment &line : on.band())
        per_layer[int(std::lround(line.z * 1000.))] += line.e;
    const double mean = filament_length(on.band()) / double(per_layer.size());
    for (const auto &[z, e] : per_layer) {
        INFO("z " << z);
        CHECK_THAT(e, WithinRel(mean, 0.03));
    }
}

TEST_CASE("Denser infill under a top stays beside the band", "[LightWallProtection][UnderTopInfill][slow]")
{
    const DynamicPrintConfig config = with(protect_config(), { { "under_top_infill_layers", "4" }, { "under_top_infill_density", "60%" },
                                                               { "sparse_infill_pattern", "rectilinear" } });
    const Sliced on = slice_plate(config);
    check_band(on, { 0 });
    double low = 0., high = 0.; // one layer of plain infill, one under the top shell (4.4 mm and up)
    for (const Segment &line : on.sparse()) {
        if (std::abs(line.z - 2.) < 0.01)
            low += line.e;
        if (std::abs(line.z - 4.2) < 0.01)
            high += line.e;
    }
    CHECK(low > 0.);
    CHECK(high > 2. * low);
}

TEST_CASE("Flushing into the whole object leaves the band alone", "[LightWallProtection][FlushInto][slow]")
{
    Print print;
    Model model;
    add_plate(model);
    model.objects.front()->config.set("flush_into_objects", true);
    const Sliced on = slice(print, model, protect_config());
    // Something of the object does take black...
    std::set<int> others;
    for (const Segment &line : on.lines)
        if (line.type != "Internal solid infill")
            others.insert(line.tool);
    CHECK(others.count(1) == 1);
    // ... the band does not.
    CHECK(tools(on.band()) == std::set<int>{ 0 });
    CHECK(layers(on.band()) == on.layers);
}

TEST_CASE("One copy printed by object keeps its band", "[LightWallProtection][slow]")
{
    // White walls and black infill in one copy: the only by-object plate with a plate tower.
    Print print;
    Model model;
    add_box(model, Vec3d(20., 20., HEIGHT), Vec2d(50., 50.), 1);
    model.objects.front()->config.set("sparse_infill_filament", 2);
    const Sliced on = slice(print, model, with(protect_config(), { { "print_sequence", "by object" } }));
    REQUIRE(print.has_wipe_tower());
    check_band(on, { 0 });
}

TEST_CASE("A light painted side gets a band, the dark rest does not", "[LightWallProtection][slow]")
{
    // Black box, +X side painted white, with the default paint depth: the paint reaches in behind its walls.
    Print        print;
    Model        model;
    ModelObject &object = add_box(model, Vec3d(20., 20., HEIGHT), Vec2d(50., 50.), 2);
    ModelVolume &volume = *object.volumes.front();
    const indexed_triangle_set &its = volume.mesh().its;
    TriangleSelector            selector(volume.mesh());
    for (int f = 0; f < int(its.indices.size()); ++ f) {
        const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
        if ((b - a).cross(c - a).normalized().x() > 0.99f)
            selector.set_facet(f, EnforcerBlockerType(1));
    }
    REQUIRE(volume.mmu_segmentation_facets.set(selector));
    process(print, model, protect_config());
    REQUIRE(print.objects().size() == 1);
    size_t with_band = 0;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *layerm : layer->regions())
            if (! layerm->light_wall_band.empty()) {
                ++ with_band;
                CHECK(layerm->region().config().wall_filament.value == 1);
                CHECK(get_extents(layerm->light_wall_band).min.x() > 0);
                // Inside the painted region's own infill area.
                CHECK(diff_ex(layerm->light_wall_band, offset_ex(layerm->fill_expolygons, float(scale_(0.01)))).empty());
            }
    size_t with_fill = 0;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *layerm : layer->regions())
            with_fill += layerm->region().config().wall_filament.value == 1 && ! layerm->fill_expolygons.empty();
    REQUIRE(with_fill > 10);
    CHECK(with_band == with_fill);
}

TEST_CASE("The band of a mixed filament prints with the component its walls print with", "[LightWallProtection][slow]")
{
    const LightWallAutoGenerateOff auto_generate_off;
    const std::vector<std::string> colours{ "#FFFFFF", "#000000", "#FFFF00" };
    // Filament 4 mixes white and yellow: light. White and black: too dark.
    for (const int second : { 3, 2 }) {
        INFO("mixed with filament " << second);
        MixedFilamentManager mgr;
        mgr.add_custom_filament(1, second, 50, colours);
        mgr.mixed_filaments().back().enabled = true;
        const DynamicPrintConfig config = with(protect_config(), { { "mixed_filament_definitions", mgr.serialize_custom_entries() } });
        Print  print;
        Model  model;
        add_plate(model, 4);
        const Sliced on = slice(print, model, config);
        if (second == 2) {
            CHECK(bands(print).collections == 0);
            continue;
        }
        check_band(on, { 0, 2 });
        std::map<int, std::set<int>> walls, band;
        for (const Segment &line : on.of("Inner wall"))
            walls[int(std::lround(line.z * 1000.))].insert(line.tool);
        for (const Segment &line : on.band())
            band[int(std::lround(line.z * 1000.))].insert(line.tool);
        CHECK(walls == band);
    }
}

TEST_CASE("The band is printed at the walls' nozzle and line width", "[LightWallProtection][slow]")
{
    // Two nozzles, walls on the 0.4 and infill on the 0.6, on a tower that plans flushes for them (Type 1).
    DynamicPrintConfig config = protect_config();
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.6,0.4" }, { "single_extruder_multi_material", "0" }, { "wipe_tower_type", "type1" },
                                    { "filament_map_mode", "Manual" }, { "filament_map", "1,2,1" } });
    Print print;
    Model model;
    add_box(model, Vec3d(20., 20., HEIGHT), Vec2d(50., 50.), 1);
    model.objects.front()->config.set("sparse_infill_filament", 2);
    model.objects.front()->config.set("solid_infill_filament", 2);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(bands(print).layers > 10);
    size_t paths = 0;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *layerm : layer->regions())
            for (const ExtrusionEntity *entity : layerm->fills.entities) {
                const auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                if (fill == nullptr || ! fill->light_wall_band)
                    continue;
                CHECK(fill_filament_source_1based(layerm->region().config(), fill_filament_source(layerm->region().config(), *fill)) == 1);
                for (const ExtrusionEntity *line : fill->flatten(false).entities) {
                    ++ paths;
                    CHECK(line->role() == erSolidInfill);
                    if (const auto *path = dynamic_cast<const ExtrusionPath *>(line))
                        CHECK(path->width < 0.6f);
                }
            }
    CHECK(paths > 0);
}
