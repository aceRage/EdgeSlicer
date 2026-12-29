// Painted inset (libslic3r/PaintedInset.hpp): painted areas are sunk into the part by a depth in mm.

#include <catch2/catch.hpp>

#include "libslic3r/Airbrush/AirbrushBake.hpp"
#include "libslic3r/Airbrush/AirbrushField.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PaintedInset.hpp"
#include "libslic3r/PaintedInsetGhost.hpp"
#include "libslic3r/PaintedInsetPermanent.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/ResinWells.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

// Where in the object's own coordinates to paint: centre and unit normal of a model triangle.
using FaceAt = std::function<bool(const Vec3d &centre, const Vec3d &normal)>;

DynamicPrintConfig pi_config(double depth = 0.6, bool edge_wall = false)
{
    auto config = DynamicPrintConfig::full_print_config();
    REQUIRE_THAT(config.opt_float("inset_depth"), Catch::WithinAbs(0.6, 1e-9));
    REQUIRE(config.opt_bool("inset_edge_wall"));
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"wall_generator", "arachne"},
                                   {"wall_loops", 2},
                                   {"top_shell_layers", 4},
                                   {"top_shell_thickness", 0.0},
                                   {"bottom_shell_layers", 3},
                                   {"sparse_infill_density", "15%"},
                                   {"elefant_foot_compensation", 0},
                                   {"skirt_loops", 0}});
    config.set_key_value("inset_depth", new ConfigOptionFloat(depth));
    config.set_key_value("inset_edge_wall", new ConfigOptionBool(edge_wall));
    return config;
}

TriangleMesh pi_box(double x0, double y0, double z0, double x1, double y1, double z1)
{
    TriangleMesh mesh = make_cube(x1 - x0, y1 - y0, z1 - z0);
    mesh.translate(float(x0), float(y0), float(z0));
    return mesh;
}

// The 30 x 20 x 3 mm plate, layers 0 to 14.
TriangleMesh pi_plate() { return pi_box(0, 0, 0, 30, 20, 3); }

FaceAt pi_top(double z)
{
    return [z](const Vec3d &c, const Vec3d &n) { return n.z() > 0.99 && std::abs(c.z() - z) < 0.01; };
}

void pi_paint(ModelVolume &volume, const FaceAt &where, FacetsAnnotation ModelVolume::*layer = &ModelVolume::inset_facets,
              EnforcerBlockerType state = EnforcerBlockerType::INSET)
{
    const indexed_triangle_set &its = volume.mesh().its;
    const Transform3d           m   = volume.get_matrix();
    TriangleSelector            selector(volume.mesh());
    selector.deserialize((volume.*layer).get_data(), false);
    for (int f = 0; f < int(its.indices.size()); ++f) {
        const Vec3d a = m * its.vertices[its.indices[f](0)].cast<double>(), b = m * its.vertices[its.indices[f](1)].cast<double>(),
                    c = m * its.vertices[its.indices[f](2)].cast<double>();
        if (where((a + b + c) / 3., (b - a).cross(c - a).normalized()))
            selector.set_facet(f, state);
    }
    (volume.*layer).set(selector);
}

// A round brush, held still or drawn along to `to`, as fine as the tool's brush.
void pi_stroke(ModelVolume &volume, const Vec3d &centre, const Vec3d &to, float radius, EnforcerBlockerType state,
               FacetsAnnotation ModelVolume::*layer = &ModelVolume::inset_facets)
{
    const indexed_triangle_set &its = volume.mesh().its;
    const Vec3f                 p   = (volume.get_matrix().inverse() * centre).cast<float>();
    const Vec3f                 q   = (volume.get_matrix().inverse() * to).cast<float>();
    int                         facet = -1;
    for (int f = 0; f < int(its.indices.size()) && facet < 0; ++f) {
        const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
        if ((b - a).cross(c - a).normalized().z() < 0.99f || std::abs(a.z() - p.z()) > 0.01f)
            continue;
        const auto side = [&p](const Vec3f &u, const Vec3f &v) { return (v.x() - u.x()) * (p.y() - u.y()) - (v.y() - u.y()) * (p.x() - u.x()); };
        if (side(a, b) >= -1e-4f && side(b, c) >= -1e-4f && side(c, a) >= -1e-4f)
            facet = f;
    }
    REQUIRE(facet >= 0);
    TriangleSelector selector(volume.mesh(), 0.05f);
    selector.deserialize((volume.*layer).get_data(), false);
    const Vec3f                               eye = p + Vec3f(0.f, 0.f, 50.f);
    const TriangleSelector::ClippingPlane     no_clip;
    std::unique_ptr<TriangleSelector::Cursor> brush;
    if (p == q)
        brush = std::make_unique<TriangleSelector::Circle>(p, eye, radius, Transform3d::Identity(), no_clip);
    else
        brush = std::make_unique<TriangleSelector::Capsule2D>(p, q, eye, radius, Transform3d::Identity(), no_clip);
    selector.select_patch(facet, std::move(brush), state, Transform3d::Identity(), true, 0.f);
    (volume.*layer).set(selector);
}

void pi_disc(ModelVolume &volume, const Vec3d &centre, float radius, FacetsAnnotation ModelVolume::*layer = &ModelVolume::inset_facets,
             EnforcerBlockerType state = EnforcerBlockerType::INSET)
{
    pi_stroke(volume, centre, centre, radius, state, layer);
}

struct PiSliced
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;

    PiSliced(const DynamicPrintConfig &c, const std::vector<TriangleMesh> &meshes, const std::function<void(Model &)> &prepare) : config(c)
    {
        std::vector<TriangleMesh> copy = meshes;
        // One object needs no arranging, which cannot take a triangular outline.
        Test::init_print(std::move(copy), print, model, config, false, meshes.size() > 1);
        if (prepare)
            prepare(model);
        print.apply(model, config);
    }
    void               process() { print.process(); }
    const PrintObject &object(size_t i = 0) const { return *print.objects()[i]; }
    int                count() const { return int(object().layer_count()); }
    const Layer       &layer(int i) const { return *object().get_layer(i); }
};

double pi_mm2(const ExPolygons &expolygons)
{
    double a = 0;
    for (const ExPolygon &e : expolygons)
        a += e.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

ExPolygons pi_outline(const Layer &layer)
{
    ExPolygons all;
    for (const LayerRegion *region : layer.regions())
        append(all, to_expolygons(region->slices.surfaces));
    return union_ex(all);
}

// What is missing on the layer inside the outline of the plate's first layer.
ExPolygons pi_missing(const PiSliced &s, int i) { return opening_ex(diff_ex(pi_outline(s.layer(0)), pi_outline(s.layer(i))), scaled<float>(0.01)); }

std::string pi_notice(const PrintObject &object)
{
    for (const PrintStateBase::Warning &w : object.step_state_with_warnings(posEstimateCurledExtrusions).warnings)
        if (w.message_id == int(PrintStateBase::SlicingPaintedInsets))
            return w.message;
    return {};
}

// How many layers from the top have a pocket of more than half a mm2.
int pi_deep(const PiSliced &s)
{
    int deep = 0;
    for (int i = s.count(); i-- > 0 && pi_mm2(pi_missing(s, i)) > 0.5;)
        ++deep;
    return deep;
}

double pi_two_lines(const Layer &layer)
{
    const LayerRegion &region = *layer.get_region(0);
    return unscale<double>(ResinWells::wall_width(region.flow(frExternalPerimeter), region.flow(frPerimeter), 2));
}

std::function<void(Model &)> pi_paint_first(const FaceAt &where)
{
    return [where](Model &model) { pi_paint(*model.objects.front()->volumes.front(), where); };
}

} // namespace

TEST_CASE("Painted inset: the depth in whole layers", "[PaintedInset]")
{
    const std::vector<std::pair<double, int>> table{{0.05, 1}, {0.1, 1}, {0.25, 1}, {0.3, 2}, {0.5, 3}, {0.6, 3}, {0.7, 4}, {1.0, 5}};
    for (const auto &[depth, layers] : table) {
        CAPTURE(depth);
        CHECK(PaintedInset::round_depth(depth, 0.2).layers == layers);
        CHECK_THAT(PaintedInset::round_depth(depth, 0.2).mm, Catch::WithinAbs(0.2 * layers, 1e-9));
        // Layers that happen to have one height give the same.
        CHECK(PaintedInset::round_depth(depth, std::vector<double>(40, 0.2)).layers == layers);
    }
    CHECK(PaintedInset::round_depth(0.6, 0.).layers == 0);
    // The nearest total, from the top down.
    CHECK(PaintedInset::round_depth(0.5, std::vector<double>{0.1, 0.1, 0.2, 0.3}).layers == 3);
    CHECK(PaintedInset::round_depth(0.6, std::vector<double>{0.1, 0.1, 0.2, 0.3}).layers == 4);
    CHECK_THAT(PaintedInset::round_depth(0.6, std::vector<double>{0.1, 0.1, 0.2, 0.3}).mm, Catch::WithinAbs(0.7, 1e-9));
    CHECK(PaintedInset::round_depth(0.05, std::vector<double>{0.3, 0.3}).layers == 1);
    CHECK(PaintedInset::round_depth(5., std::vector<double>{0.3, 0.3}).layers == 2);
    CHECK(PaintedInset::round_depth(5., std::vector<double>{}).layers == 0);
}

TEST_CASE("Painted inset: the line about an object", "[PaintedInset]")
{
    PaintedInsetSummary s;
    CHECK(s.notice().empty());
    s.enabled = true;
    // Only specks of paint, or a small dot that found no room: nothing to say.
    CHECK(s.notice().empty());
    s.made    = 5;
    CHECK(s.notice().empty());
    s.shallower   = 1;
    s.shallow_min = s.shallow_max = 0.4;
    s.too_thin    = 1;
    s.underside   = 1;
    CHECK(s.notice() == "Painted insets: 5 made, 1 shallower (0.4 mm), 2 left out (1 where the part is too thin, 1 on an underside).");
    s.shallower   = 2;
    s.shallow_min = 0.2;
    s.too_thin = s.underside = 0;
    CHECK(s.notice() == "Painted insets: 5 made, 2 shallower (0.2-0.4 mm).");
    s.shallower = 0;
    s.zaa_off   = true;
    CHECK(s.notice() == "Off for this object because it has painted insets: Z contouring.");
    s.vase = true;
    CHECK(s.notice() == "Spiral vase: painted insets are not made.");
}

TEST_CASE("Painted inset: a disc on a plate is a pocket with straight walls", "[PaintedInset]")
{
    const double depth  = GENERATE(0.1, 0.3, 0.5, 0.6, 1.0);
    const int    layers = PaintedInset::round_depth(depth, 0.2).layers;
    CAPTURE(depth);
    PiSliced s(pi_config(depth), {pi_plate()}, [](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 3), 6.f); });
    const ModelVolume         &volume  = *s.model.objects.front()->volumes.front();
    const indexed_triangle_set painted = volume.inset_facets.get_facets_strict(volume, EnforcerBlockerType::INSET);
    double                     area    = 0.;
    for (const Vec3i32 &f : painted.indices)
        area += 0.5 * double((painted.vertices[f[1]] - painted.vertices[f[0]]).cross(painted.vertices[f[2]] - painted.vertices[f[0]]).norm());
    CHECK_THAT(area, Catch::WithinRel(36. * PI, 0.02));
    s.process();
    REQUIRE(s.count() == 15);
    CHECK(s.object().painted_insets().made == 1);
    CHECK(pi_notice(s.object()).empty());
    for (int i = 0; i < 15; ++i) {
        CAPTURE(i);
        const ExPolygons missing = pi_missing(s, i);
        if (i < 15 - layers) {
            CHECK(missing.empty());
            continue;
        }
        CHECK_THAT(pi_mm2(missing), Catch::WithinRel(area, 0.01));
        // The same outline on every layer, in the slices and in what later steps read.
        CHECK(pi_mm2(xor_ex(missing, pi_missing(s, 14))) < 0.001);
        CHECK(pi_mm2(xor_ex(s.layer(i).lslices, pi_outline(s.layer(i)))) < 0.01);
        Polygon circle;
        for (int k = 0; k < 256; ++k)
            circle.points.emplace_back(Point::new_scale(15. + 6. * std::cos(2. * PI * k / 256.), 10. + 6. * std::sin(2. * PI * k / 256.)));
        circle.translate(-s.object().center_offset());
        CHECK(diff_ex(missing, offset(circle, scaled<float>(0.08))).empty());
        CHECK(diff_ex(offset_ex(ExPolygon(circle), -scaled<float>(0.08)), missing).empty());
    }
    // The floor is a top surface.
    double top = 0.;
    for (const Surface &surface : s.layer(14 - layers).get_region(0)->slices.surfaces)
        if (surface.surface_type == stTop)
            top += pi_mm2({surface.expolygon});
    CHECK_THAT(top, Catch::WithinRel(area, 0.02));
}

// The triangles of a slanted stroke end in sharp notches all along its edge.
TEST_CASE("Painted inset: the edge of a slanted brush stroke is smooth", "[PaintedInset]")
{
    const bool  erase = GENERATE(false, true);
    const float turn  = GENERATE(0.f, 0.05f, 0.3f, 0.7f, 1.2f);
    CAPTURE(erase, turn);
    const Vec3d along(6. * std::cos(turn), 6. * std::sin(turn), 0.);
    const Vec3d from = Vec3d(15, 10, 3) - along, to = Vec3d(15, 10, 3) + along;
    PiSliced    s(pi_config(0.6), {pi_plate()}, [&](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        if (erase)
            pi_paint(volume, pi_top(3.));
        pi_stroke(volume, from, to, 1.f, erase ? EnforcerBlockerType::NONE : EnforcerBlockerType::INSET);
    });
    s.process();
    REQUIRE(s.count() == 15);
    Polyline line({Point::new_scale(from.x(), from.y()), Point::new_scale(to.x(), to.y())});
    line.translate(-s.object().center_offset());
    ExPolygons made = pi_missing(s, 14);
    if (erase) {
        // The strip left standing.
        const ExPolygons inner = offset_ex(pi_outline(s.layer(0)), -scaled<float>(1.));
        made                   = intersection_ex(diff_ex(inner, made), inner);
    }
    REQUIRE(made.size() == 1);
    CHECK(diff_ex(made, offset(line, scaled<float>(1.08), jtRound, scaled<double>(0.002), etOpenRound)).empty());
    CHECK(diff_ex(union_ex(offset(line, scaled<float>(0.92), jtRound, scaled<double>(0.002), etOpenRound)), made).empty());
    // No teeth: the edge is about as long as that of the stroke.
    CHECK_THAT(unscale<double>(made.front().contour.length()), Catch::WithinRel(24. + 2. * PI, 0.02));
}

TEST_CASE("Painted inset: a floor of three layers stays", "[PaintedInset]")
{
    SECTION("shallower, and said")
    {
        // Five layers: two can go.
        PiSliced s(pi_config(1.), {pi_box(0, 0, 0, 30, 20, 1.)}, pi_paint_first(pi_top(1.)));
        s.process();
        CHECK(pi_deep(s) == 2);
        CHECK(pi_notice(s.object()) == "Painted insets: 1 made, 1 shallower (0.4 mm).");
    }
    SECTION("too thin for any pocket")
    {
        PiSliced s(pi_config(), {pi_box(0, 0, 0, 30, 20, 0.6)}, pi_paint_first(pi_top(0.6)));
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 where the part is too thin"));
        CHECK(pi_notice(s.object()).empty());
    }
    SECTION("a cavity close below makes it shallower")
    {
        PiSliced s(pi_config(1.), {pi_plate()}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
            m.objects.front()->add_volume(pi_box(10, 5, 1., 20, 15, 2.), ModelVolumeType::NEGATIVE_VOLUME);
        });
        s.process();
        CHECK(pi_deep(s) == 2);
        CHECK(pi_notice(s.object()) == "Painted insets: 1 made, 1 shallower (0.4 mm).");
    }
    SECTION("a cavity right below: sunk everywhere else")
    {
        PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
            m.objects.front()->add_volume(pi_box(10, 5, 1., 20, 15, 2.4), ModelVolumeType::NEGATIVE_VOLUME);
        });
        s.process();
        CHECK(pi_notice(s.object()) == "Painted insets: 1 made, 1 cut only where the part is thick enough.");
        CHECK_THAT(pi_mm2(pi_missing(s, 14)), Catch::WithinAbs(500., 1.));
        CHECK_THAT(pi_mm2(pi_missing(s, 12)), Catch::WithinAbs(500., 1.));
        CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(500., 1.));
    }
}

TEST_CASE("Painted inset: the wall at the edge", "[PaintedInset]")
{
    const TriangleMesh plate = pi_plate();
    SECTION("off: the whole top is just lower")
    {
        PiSliced s(pi_config(), {plate}, pi_paint_first(pi_top(3.)));
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        for (int i = 12; i < 15; ++i)
            CHECK(pi_outline(s.layer(i)).empty());
        CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(600., 0.1));
    }
    SECTION("on: a rim of two lines, also around a through-hole")
    {
        PiSliced s(pi_config(0.6, true), {plate}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
            m.objects.front()->add_volume(pi_box(13, 8, -1, 17, 12, 4), ModelVolumeType::NEGATIVE_VOLUME);
        });
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        CHECK(pi_notice(s.object()).empty());
        const double wall = pi_two_lines(s.layer(14));
        const double want = (30. - 2. * wall) * (20. - 2. * wall) - (4. + 2. * wall) * (4. + 2. * wall);
        for (int i = 12; i < 15; ++i) {
            CAPTURE(i);
            const ExPolygons outline = pi_outline(s.layer(i));
            CHECK_THAT(600. - 16. - pi_mm2(outline), Catch::WithinAbs(want, 0.5));
            // The rim outside and the one around the hole.
            CHECK(outline.size() == 2);
            size_t loops = 0;
            for (const ExtrusionEntity *e : s.layer(i).get_region(0)->perimeters.flatten().entities)
                loops += e->is_loop() ? 1 : 0;
            CHECK(loops >= 4);
        }
        CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(584., 0.1));
    }
    SECTION("off: a hair-thin strip beside the paint goes too, a wide one stays")
    {
        for (double strip : {0.25, 1.}) {
            CAPTURE(strip);
            // Three boxes flush with each other: the middle one is painted up to `strip` from the edge.
            PiSliced s(pi_config(), {plate}, [strip](Model &m) {
                ModelVolume &v = *m.objects.front()->volumes.front();
                TriangleSelector selector(v.mesh(), 0.02f);
                const Transform3f to_object = v.get_matrix().cast<float>();
                selector.resample([strip, to_object](const Vec3f &local) {
                    const Vec3f                    p = to_object * local;
                    TriangleSelector::SampledState state;
                    state.state = p.z() > 2.99f && p.x() > strip ? EnforcerBlockerType::INSET : EnforcerBlockerType::NONE;
                    return state;
                }, 0.02f);
                v.inset_facets.set(selector);
            });
            s.process();
            CHECK_THAT(pi_mm2(pi_outline(s.layer(14))), Catch::WithinAbs(strip < 0.4 ? 0. : 20. * strip, 0.6));
        }
    }
}

namespace {

// The plate with a chamfer of 0.6 mm at 45 degrees around its top, or the other way up: a top that overhangs by 0.6 mm.
TriangleMesh pi_chamfered(bool overhanging = false)
{
    std::vector<Vec3f> points;
    for (int k = 0; k < 4; ++k) {
        const float x = k & 1 ? 1.f : 0.f, y = k & 2 ? 1.f : 0.f;
        const auto  at = [&](float in, float z) { points.emplace_back(x > 0.f ? 30.f - in : in, y > 0.f ? 20.f - in : in, z); };
        at(overhanging ? 0.6f : 0.f, 0.f);
        at(overhanging ? 0.6f : 0.f, 2.4f);
        at(overhanging ? 0.f : 0.6f, 3.f);
    }
    if (!overhanging)
        return TriangleMesh(its_convex_hull(points));
    // Not convex: a box, and the widening piece on it.
    std::vector<Vec3f> upper;
    for (const Vec3f &p : points)
        if (p.z() > 1.f)
            upper.push_back(p);
    TriangleMesh mesh = pi_box(0.6, 0.6, 0, 29.4, 19.4, 2.4);
    mesh.merge(TriangleMesh(its_convex_hull(upper)));
    return mesh;
}

// What of the layer is thinner than a line.
double pi_thin(const Layer &layer)
{
    const ExPolygons outline = pi_outline(layer);
    return pi_mm2(diff_ex(outline, opening_ex(outline, 0.49f * float(layer.get_region(0)->flow(frExternalPerimeter).scaled_width()))));
}

} // namespace

TEST_CASE("Painted inset: a top that is narrower or wider than the layers below", "[PaintedInset]")
{
    SECTION("chamfered, no wall: no thin rings on the lower layers")
    {
        PiSliced s(pi_config(0.6, false), {pi_chamfered()}, pi_paint_first(pi_top(3.)));
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        CHECK(pi_notice(s.object()).empty());
        // The part gets 0.2 mm wider all around from layer to layer: up to 0.4 mm beside the pocket, less than a line.
        for (int i = 12; i < 15; ++i)
            CHECK(pi_outline(s.layer(i)).empty());
        CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(600., 0.1));
    }
    SECTION("chamfered, no wall, deeper: a ring wide enough to print stays")
    {
        PiSliced s(pi_config(1., false), {pi_chamfered()}, pi_paint_first(pi_top(3.)));
        s.process();
        REQUIRE(s.layer(10).get_region(0)->flow(frExternalPerimeter).width() < 0.5f);
        for (int i = 12; i < 15; ++i)
            CHECK(pi_outline(s.layer(i)).empty());
        for (int i = 10; i < 12; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(pi_outline(s.layer(i))), Catch::WithinAbs(600. - 29. * 19., 0.5));
            CHECK(pi_thin(s.layer(i)) < 0.1);
        }
        CHECK_THAT(pi_mm2(pi_outline(s.layer(9))), Catch::WithinAbs(600., 0.1));
    }
    SECTION("chamfered, with the wall: one rim, nothing thin")
    {
        PiSliced s(pi_config(0.6, true), {pi_chamfered()}, pi_paint_first(pi_top(3.)));
        s.process();
        CHECK(pi_deep(s) >= 3);
        for (int i = 12; i < 15; ++i) {
            CAPTURE(i);
            CHECK(pi_outline(s.layer(i)).size() == 1);
            CHECK(pi_thin(s.layer(i)) < 0.1);
        }
        // The same pocket on all of them.
        const auto hole = [&s](int i) { return pi_outline(s.layer(i)).front().holes.front(); };
        CHECK_THAT(hole(12).area(), Catch::WithinRel(hole(14).area(), 1e-6));
    }
    SECTION("overhanging: a strip that stays is not undercut")
    {
        PiSliced s(pi_config(0.6, false), {pi_chamfered(true)}, [](Model &m) {
            ModelVolume      &v = *m.objects.front()->volumes.front();
            TriangleSelector  selector(v.mesh(), 0.02f);
            const Transform3f to_object = v.get_matrix().cast<float>();
            selector.resample([to_object](const Vec3f &local) {
                const Vec3f                    p = to_object * local;
                TriangleSelector::SampledState state;
                state.state = p.z() > 2.99f && p.x() > 0.8f && p.x() < 29.2f && p.y() > 0.8f && p.y() < 19.2f ? EnforcerBlockerType::INSET :
                                                                                                             EnforcerBlockerType::NONE;
                return state;
            }, 0.02f);
            v.inset_facets.set(selector);
        });
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        // 0.7 mm of the top stay all around, and all of the 0.5 mm and 0.3 mm that lie below it.
        const double hole = 28.4 * 18.4;
        CHECK_THAT(pi_mm2(pi_outline(s.layer(14))), Catch::WithinAbs(29.8 * 19.8 - hole, 1.5));
        CHECK_THAT(pi_mm2(pi_outline(s.layer(13))), Catch::WithinAbs(29.4 * 19.4 - hole, 1.5));
        CHECK_THAT(pi_mm2(pi_outline(s.layer(12))), Catch::WithinAbs(29.0 * 19.0 - hole, 1.5));
    }
}

TEST_CASE("Painted inset: letters on a painted backdrop", "[PaintedInset]")
{
    const bool one_mesh = GENERATE(true, false);
    const bool wall     = GENERATE(true, false);
    CAPTURE(one_mesh, wall);
    // Letters of 3 x 14 mm, 0.8 mm high, on the plate. Only the plate's top is painted.
    const TriangleMesh letters[2] = {pi_box(6, 3, 3, 9, 17, 3.8), pi_box(20, 3, 3, 23, 17, 3.8)};
    TriangleMesh       base       = pi_plate();
    if (one_mesh)
        for (const TriangleMesh &letter : letters)
            base.merge(letter);
    PiSliced s(pi_config(0.6, wall), {base}, [&](Model &m) {
        if (!one_mesh)
            for (const TriangleMesh &letter : letters)
                m.objects.front()->add_volume(letter);
        pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
    });
    s.process();
    CHECK(s.object().painted_insets().made == 1);
    CHECK(pi_notice(s.object()).empty());
    Polygons standing;
    for (double x : {6., 20.}) {
        Polygon p{Point::new_scale(x, 3), Point::new_scale(x + 3, 3), Point::new_scale(x + 3, 17), Point::new_scale(x, 17)};
        p.translate(-s.object().center_offset());
        standing.push_back(p);
    }
    const double rim = wall ? 600. - (30. - 2. * pi_two_lines(s.layer(14))) * (20. - 2. * pi_two_lines(s.layer(14))) : 0.;
    for (int i = 12; i < 19; ++i) {
        CAPTURE(i);
        const ExPolygons outline = pi_outline(s.layer(i));
        // The letters are whole from the bed up: not undercut, not lowered.
        CHECK(pi_mm2(diff_ex(union_ex(standing), outline)) < 0.05);
        CHECK_THAT(pi_mm2(outline), Catch::WithinAbs(84. + (i < 15 ? rim : 0.), 0.5));
    }
    CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(600., 0.1));
}

TEST_CASE("Painted inset: painted letter tops, one pocket each", "[PaintedInset]")
{
    // A 5 mm stroke takes a pocket inside its walls, a 1.5 mm one does not.
    TriangleMesh mesh = pi_plate();
    mesh.merge(pi_box(2, 3, 3, 7, 17, 4.6));
    mesh.merge(pi_box(10, 3, 3, 15, 17, 4.6));
    mesh.merge(pi_box(20, 3, 3, 21.5, 17, 4.6));
    PiSliced s(pi_config(0.6, true), {mesh}, pi_paint_first(pi_top(4.6)));
    s.process();
    CHECK(s.object().painted_insets().made == 2);
    CHECK(pi_notice(s.object()) == "Painted insets: 2 made, 1 left out (1 too narrow).");
    const double wall = pi_two_lines(s.layer(22));
    for (int i = 20; i < 23; ++i)
        CHECK_THAT(pi_mm2(pi_outline(s.layer(i))), Catch::WithinAbs(161. - 2. * (5. - 2. * wall) * (14. - 2. * wall), 0.3));
    CHECK_THAT(pi_mm2(pi_outline(s.layer(19))), Catch::WithinAbs(161., 0.1));
}

TEST_CASE("Painted inset: paint narrower than a line", "[PaintedInset]")
{
    PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
        ModelVolume     &v = *m.objects.front()->volumes.front();
        TriangleSelector selector(v.mesh(), 0.02f);
        const Transform3f to_object = v.get_matrix().cast<float>();
        selector.resample([to_object](const Vec3f &local) {
            const Vec3f                    p = to_object * local;
            TriangleSelector::SampledState state;
            const auto in = [&p](float x, float w) { return p.x() > x && p.x() < x + w; };
            state.state   = p.z() > 2.99f && p.y() > 5.f && p.y() < 15.f && (in(5.f, 0.15f) || in(10.f, 0.3f) || in(15.f, 0.6f)) ?
                                EnforcerBlockerType::INSET :
                                EnforcerBlockerType::NONE;
            // Look closely around the strips, or the samples miss them.
            state.leaf_area = p.x() > 4.f && p.x() < 17.f && p.y() > 4.f && p.y() < 16.f ? 0.01f : 0.f;
            return state;
        }, 0.02f);
        v.inset_facets.set(selector);
    });
    s.process();
    CHECK(s.object().painted_insets().made == 1);
    CHECK(pi_notice(s.object()) == "Painted insets: 1 made, 2 left out (2 too narrow).");
    CHECK_THAT(pi_mm2(pi_missing(s, 14)), Catch::WithinAbs(6., 0.6));
}

TEST_CASE("Painted inset: specks of paint are no request", "[PaintedInset]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    auto config = pi_config(0.6, wall);
    config.set_deserialize_strict({{"zaa_enabled", 1}, {"offset_layers", 1}, {"curved_tops_enabled", 1}});
    const auto sliver = [](Model &m) {
        // A brush stroke, taken back with an eraser that is a little off.
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_stroke(v, Vec3d(12, 10, 3), Vec3d(18, 11, 3), 1.f, EnforcerBlockerType::INSET);
        pi_stroke(v, Vec3d(12, 9.97, 3), Vec3d(18, 10.97, 3), 1.f, EnforcerBlockerType::NONE);
    };
    // A dot the size of what the round brush spills over an edge.
    const auto spill = [](Model &m) {
        ModelVolume      &v = *m.objects.front()->volumes.front();
        TriangleSelector  selector(v.mesh(), 0.02f);
        const Transform3f to_object = v.get_matrix().cast<float>();
        selector.resample([to_object](const Vec3f &local) {
            const Vec3f                    p = to_object * local;
            TriangleSelector::SampledState state;
            state.state     = p.x() > 29.99f && std::abs(p.y() - 10.f) < 0.5f && p.z() > 2.6f ? EnforcerBlockerType::INSET : EnforcerBlockerType::NONE;
            state.leaf_area = p.x() > 29.9f ? 0.01f : 0.f;
            return state;
        }, 0.02f);
        v.inset_facets.set(selector);
    };
    PiSliced plain(config, {pi_plate()}, {});
    plain.process();
    REQUIRE(plain.object().need_z_contouring());

    for (const std::function<void(Model &)> &paint : {std::function<void(Model &)>(sliver), std::function<void(Model &)>(spill)}) {
        PiSliced s(config, {pi_plate()}, paint);
        const ModelVolume &v = *s.model.objects.front()->volumes.front();
        REQUIRE(v.is_inset_painted());
        const indexed_triangle_set painted = v.inset_facets.get_facets_strict(v, EnforcerBlockerType::INSET);
        double                     area    = 0.;
        for (const Vec3i32 &f : painted.indices)
            area += 0.5 * double((painted.vertices[f[1]] - painted.vertices[f[0]]).cross(painted.vertices[f[2]] - painted.vertices[f[0]]).norm());
        CAPTURE(area);
        CHECK(area > 0.05);
        // No error, no line, and the object is what it would be without that paint.
        REQUIRE_NOTHROW(s.process());
        CHECK(pi_notice(s.object()).empty());
        CHECK_FALSE(s.object().painted_insets().enabled);
        CHECK_FALSE(s.object().has_painted_insets());
        CHECK(s.object().need_z_contouring());
        REQUIRE(s.count() == plain.count());
        for (int i = 0; i < s.count(); ++i) {
            CHECK(s.layer(i).slice_z == plain.layer(i).slice_z);
            CHECK(pi_outline(s.layer(i)) == pi_outline(plain.layer(i)));
        }
    }

    // A dot of the same size that a pocket can follow is still made.
    PiSliced dot(pi_config(0.6, wall), {pi_plate()}, [](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 3), 0.4f); });
    dot.process();
    CHECK(dot.object().painted_insets().made == 1);
    CHECK(pi_deep(dot) == 0); // under half a mm2
    CHECK_THAT(pi_mm2(diff_ex(pi_outline(dot.layer(0)), pi_outline(dot.layer(14)))), Catch::WithinAbs(0.16 * PI, 0.1));
}

TEST_CASE("Painted inset: damaged paint in a project does not stop the slicing", "[PaintedInset]")
{
    PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
        // Triangle trees that end too early, and characters that are no paint.
        FacetsAnnotation &paint = m.objects.front()->volumes.front()->inset_facets;
        int               face  = 0;
        for (const char *text : {"3", "4443", "FFFFFFFF", "xyz", "7"})
            paint.set_triangle_from_string(face++, text);
    });
    REQUIRE_NOTHROW(s.process());
    CHECK(pi_notice(s.object()).empty());
    CHECK(pi_deep(s) == 0);
}

TEST_CASE("Painted inset: two copies share their layers and both say what was left out", "[PaintedInset]")
{
    PiSliced s(pi_config(1.), {pi_box(0, 0, 0, 30, 20, 1.)}, [](Model &m) {
        pi_paint(*m.objects.front()->volumes.front(), pi_top(1.));
        // add_object() gives the copy extruder 1, and only objects with the same settings share.
        m.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
        ModelObject *copy = m.add_object(*m.objects.front());
        copy->instances.front()->set_offset(m.objects.front()->instances.front()->get_offset() + Vec3d(60., 0., 0.));
    });
    REQUIRE(s.print.objects().size() == 2);
    s.process();
    REQUIRE(s.object(1).get_shared_object() == &s.object(0));
    for (size_t i = 0; i < 2; ++i) {
        CAPTURE(i);
        CHECK(s.object(i).has_painted_insets());
        CHECK(s.object(i).painted_insets().made == 1);
        CHECK(pi_notice(s.object(i)) == "Painted insets: 1 made, 1 shallower (0.4 mm).");
        CHECK(pi_outline(*s.object(i).get_layer(4)).empty());
        CHECK_THAT(pi_mm2(pi_outline(*s.object(i).get_layer(2))), Catch::WithinAbs(600., 0.1));
    }
}

TEST_CASE("Painted inset: compensated circles beside a pocket keep their flags", "[PaintedInset][CircleCompensation]")
{
    const char *generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    auto config = pi_config();
    config.set_deserialize_strict({{"enable_circle_compensation", 1}, {"wall_generator", generator}});
    const auto drill = [](Model &m) {
        TriangleMesh mesh = make_cylinder(3., 5.);
        mesh.translate(7.f, 10.f, -1.f);
        m.objects.front()->add_volume(std::move(mesh), ModelVolumeType::NEGATIVE_VOLUME);
    };
    PiSliced plain(config, {pi_plate()}, drill);
    PiSliced painted(config, {pi_plate()}, [&drill](Model &m) {
        drill(m);
        pi_disc(*m.objects.front()->volumes.front(), Vec3d(21, 10, 3), 4.f);
    });
    plain.process();
    painted.process();
    REQUIRE(painted.object().painted_insets().made == 1);
    // The walls that print at the compensation speed.
    const auto flagged = [](const PiSliced &s, int i) {
        size_t count = 0;
        for (const ExtrusionEntity *e : s.layer(i).get_region(0)->perimeters.flatten().entities)
            if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(e); loop != nullptr && loop->circle_compensation)
                ++count;
        return count;
    };
    REQUIRE(plain.count() == painted.count());
    for (int i = 0; i < plain.count(); ++i) {
        CAPTURE(i);
        CHECK(flagged(plain, i) > 0);
        CHECK(flagged(painted, i) == flagged(plain, i));
    }
}

TEST_CASE("Painted inset: paint that is not on an open flat top", "[PaintedInset]")
{
    const auto side  = [](const Vec3d &, const Vec3d &n) { return n.x() > 0.99; };
    const auto below = [](const Vec3d &, const Vec3d &n) { return n.z() < -0.99; };
    SECTION("a side goes with the top, undersides are counted")
    {
        PiSliced s(pi_config(), {pi_plate()}, [&](Model &m) {
            for (const FaceAt &where : {pi_top(3.), FaceAt(side), FaceAt(below)})
                pi_paint(*m.objects.front()->volumes.front(), where);
        });
        s.process();
        CHECK(pi_notice(s.object()) == "Painted insets: 1 made, 1 left out (1 on an underside).");
    }
    SECTION("an error when that is all there is")
    {
        PiSliced s(pi_config(), {pi_plate()}, pi_paint_first(below));
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 on an underside"));
    }
    SECTION("under another part")
    {
        PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
            m.objects.front()->add_volume(pi_box(0, 0, 3, 30, 20, 5));
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
        });
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 covered by another part"));
    }
    SECTION("cut away by a negative part")
    {
        PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
            m.objects.front()->add_volume(pi_box(15, -1, 2, 31, 21, 4), ModelVolumeType::NEGATIVE_VOLUME);
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
        });
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        // Only what is left of the top is sunk; the floor the negative part made stays.
        CHECK(pi_outline(s.layer(14)).empty());
        CHECK(pi_outline(s.layer(12)).empty());
        CHECK_THAT(pi_mm2(pi_outline(s.layer(11))), Catch::WithinAbs(300., 0.1));
        CHECK_THAT(pi_mm2(pi_outline(s.layer(9))), Catch::WithinAbs(600., 0.1));
    }
}

TEST_CASE("Painted inset: scaled, turned and mirrored parts keep the depth in mm", "[PaintedInset]")
{
    PiSliced s(pi_config(), {pi_plate()}, [](Model &m) {
        ModelInstance &instance = *m.objects.front()->instances.front();
        instance.set_scaling_factor(Vec3d(2., 2., 2.));
        instance.set_rotation(Vec3d(0., 0., 0.4));
        instance.set_mirror(Vec3d(-1., 1., 1.));
        pi_disc(*m.objects.front()->volumes.front(), Vec3d(8, 10, 3), 4.f);
    });
    s.process();
    CHECK(s.count() == 30);
    CHECK(s.object().painted_insets().made == 1);
    CHECK(pi_deep(s) == 3);
    CHECK_THAT(pi_mm2(pi_missing(s, 29)), Catch::WithinRel(4. * 16. * PI, 0.02));
}

TEST_CASE("Painted inset: variable layer heights, raft and elephant foot compensation", "[PaintedInset]")
{
    SECTION("the nearest total of the local heights")
    {
        PiSliced s(pi_config(0.5, true), {pi_plate()}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
            m.objects.front()->layer_height_profile.set({0., 0.2, 1.6, 0.2, 2.2, 0.1, 3., 0.1});
        });
        s.process();
        REQUIRE(s.count() > 16);
        const int deep = pi_deep(s);
        double    mm   = 0.;
        for (int i = s.count() - deep; i < s.count(); ++i)
            mm += s.layer(i).height;
        CHECK_THAT(mm, Catch::WithinAbs(0.5, 0.051));
    }
    SECTION("raft")
    {
        auto config = pi_config(0.6, true);
        config.set_deserialize_strict({{"raft_layers", 2}});
        PiSliced s(config, {pi_plate()}, pi_paint_first(pi_top(3.)));
        s.process();
        CHECK(pi_deep(s) == 3);
    }
    SECTION("elephant foot compensation reaches the pocket")
    {
        auto config = pi_config(0.6, true);
        config.set_deserialize_strict({{"elefant_foot_compensation", 0.2}, {"elefant_foot_compensation_layers", 6}});
        PiSliced s(config, {pi_box(0, 0, 0, 30, 20, 1.2)}, pi_paint_first(pi_top(1.2)));
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        for (int i = 3; i < 6; ++i) {
            CHECK(pi_mm2(pi_missing(s, i)) > 400.);
            CHECK(pi_mm2(intersection_ex(s.layer(i).lslices, pi_missing(s, i))) < 0.01);
        }
        CHECK(pi_mm2(pi_missing(s, 2)) < 0.01);
    }
}

TEST_CASE("Painted inset: nothing painted, or painted and erased, slices the same", "[PaintedInset]")
{
    const auto other_paint = [](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_paint(v, [](const Vec3d &, const Vec3d &n) { return n.x() > 0.99; }, &ModelVolume::fuzzy_skin_facets);
        pi_paint(v, [](const Vec3d &, const Vec3d &n) { return n.y() > 0.99; }, &ModelVolume::seam_facets);
    };
    PiSliced plain(pi_config(0.6, true), {pi_plate()}, other_paint);
    PiSliced erased(pi_config(2., false), {pi_plate()}, [&](Model &m) {
        other_paint(m);
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_disc(v, Vec3d(15, 10, 3), 6.f);
        TriangleSelector selector(v.mesh());
        selector.deserialize(v.inset_facets.get_data(), false);
        selector.reset();
        v.inset_facets.set(selector);
    });
    plain.process();
    erased.process();
    CHECK_FALSE(erased.object().painted_insets().enabled);
    REQUIRE(plain.count() == erased.count());
    for (int i = 0; i < plain.count(); ++i) {
        CAPTURE(i);
        CHECK(pi_outline(plain.layer(i)) == pi_outline(erased.layer(i)));
        const auto length = [](const ExtrusionEntityCollection &c) {
            double sum = 0.;
            for (const ExtrusionEntity *e : c.flatten().entities)
                sum += e->length();
            return sum;
        };
        CHECK(length(plain.layer(i).get_region(0)->fills) == length(erased.layer(i).get_region(0)->fills));
    }
}

TEST_CASE("Painted inset: slicing again after a change", "[PaintedInset]")
{
    PiSliced s(pi_config(0.6, true), {pi_plate()}, {});
    s.process();
    // Without paint the settings do nothing.
    s.config.set_key_value("inset_depth", new ConfigOptionFloat(1.));
    s.print.apply(s.model, s.config);
    CHECK(s.object().is_step_done(posSlice));

    pi_paint(*s.model.objects.front()->volumes.front(), pi_top(3.));
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    CHECK(pi_deep(s) == 5);
    // The object's own settings win.
    s.model.objects.front()->config.set_key_value("inset_depth", new ConfigOptionFloat(0.4));
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    CHECK(pi_deep(s) == 2);
    s.model.objects.front()->config.set_key_value("inset_edge_wall", new ConfigOptionBool(false));
    s.print.apply(s.model, s.config);
    s.process();
    CHECK(pi_outline(s.layer(14)).empty());
    // Wider lines make a wider wall at the edge, the same as slicing with them from the start.
    s.model.objects.front()->config.set_key_value("inset_edge_wall", new ConfigOptionBool(true));
    s.print.apply(s.model, s.config);
    s.process();
    const double before = pi_mm2(pi_outline(s.layer(14)));
    s.config.set_deserialize_strict({{"outer_wall_line_width", "0.6"}});
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    CHECK(pi_mm2(pi_outline(s.layer(14))) > before + 5.);
    auto wide = pi_config(0.4, true);
    wide.set_deserialize_strict({{"outer_wall_line_width", "0.6"}});
    PiSliced fresh(wide, {pi_plate()}, pi_paint_first(pi_top(3.)));
    fresh.process();
    for (int i = 12; i < 15; ++i)
        CHECK(pi_outline(s.layer(i)) == pi_outline(fresh.layer(i)));

    s.model.objects.front()->volumes.front()->inset_facets.reset();
    s.print.apply(s.model, s.config);
    s.process();
    CHECK(pi_deep(s) == 0);
}

TEST_CASE("Painted inset: what gives way", "[PaintedInset]")
{
    SECTION("Spiral vase wins")
    {
        auto config = pi_config();
        config.set_deserialize_strict({{"spiral_mode", 1}, {"wall_loops", 1}, {"top_shell_layers", 0}, {"sparse_infill_density", "0%"}});
        PiSliced s(config, {make_cube(20, 20, 6)}, pi_paint_first(pi_top(6.)));
        REQUIRE_NOTHROW(s.process());
        CHECK(pi_notice(s.object()) == "Spiral vase: painted insets are not made.");
    }
    SECTION("Z contouring, curved tops and offset layers are off")
    {
        auto config = pi_config();
        config.set_deserialize_strict({{"zaa_enabled", 1}, {"offset_layers", 1}, {"curved_tops_enabled", 1}});
        PiSliced s(config, {pi_plate()}, [](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 3), 6.f); });
        s.process();
        CHECK_FALSE(s.object().need_z_contouring());
        CHECK(pi_notice(s.object()) == "Off for this object because it has painted insets: Z contouring, Curved tops, Offset layers.");
        // Cut on mid-layer planes, as without Z contouring.
        for (const Layer *layer : s.object().layers())
            CHECK_THAT(layer->slice_z, Catch::WithinAbs(layer->print_z - 0.5 * layer->height, 1e-6));
        CHECK(pi_deep(s) == 3);
        for (const Layer *layer : s.object().layers()) {
            const ExtrusionEntityCollection flat = layer->get_region(0)->perimeters.flatten();
            for (const ExtrusionEntity *e : flat.entities)
                if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(e))
                    for (const ExtrusionPath &path : loop->paths) {
                        CHECK(path.z_offset == 0.);
                        CHECK_FALSE(path.z_contoured());
                    }
        }
    }
}

TEST_CASE("Painted inset: resin wells see a pocket as a recess of the model", "[PaintedInset][ResinWells]")
{
    using Mode      = ResinWellMode;
    const auto disc = [](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 3), 6.f); };
    const auto with = [](Mode mode, bool wall = false) {
        auto config = pi_config(0.6, wall);
        config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(mode));
        // Shells that would not close the floor by themselves.
        config.set_deserialize_strict({{"top_shell_layers", 1}, {"wall_loops", 1}});
        return config;
    };
    SECTION("Seal recesses closes it: two loops all around, a solid floor three layers thick")
    {
        const char *generator = GENERATE("classic", "arachne");
        CAPTURE(generator);
        auto config = with(Mode::Seal);
        config.set_deserialize_strict({{"wall_generator", generator}});
        PiSliced s(config, {pi_plate()}, disc);
        s.process();
        CHECK(s.object().resin_wells().made == 1);
        CHECK(s.object().resin_wells().left_out() == 0);
        const ExPolygons pocket = pi_missing(s, 14);
        for (int i = 12; i < 15; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(s.layer(i).resin_wells), Catch::WithinRel(36. * PI, 0.02));
            // Two closed loops around the pocket.
            size_t around = 0;
            for (const ExtrusionEntity *e : s.layer(i).get_region(0)->perimeters.flatten().entities)
                if (e->is_loop() && get_extents(e->as_polylines()).inflated(scaled(-3.)).size().x() < scaled(12.))
                    ++around;
            CHECK(around == 2);
        }
        for (int i = 9; i < 12; ++i) {
            CAPTURE(i);
            double solid = 0.;
            const ExPolygons inner = offset_ex(pocket, -scaled<float>(1.));
            for (const Surface &surface : s.layer(i).get_region(0)->fill_surfaces.surfaces)
                if (surface.is_solid())
                    solid += pi_mm2(intersection_ex(ExPolygons{surface.expolygon}, inner));
            CHECK_THAT(solid, Catch::WithinRel(pi_mm2(inner), 0.01));
        }
    }
    SECTION("the Lower modes do not cut it deeper")
    {
        // A backdrop pocket below a letter: LowerBackdrop would take three layers of any top that is no recess.
        TriangleMesh mesh = pi_plate();
        mesh.merge(pi_box(1, 1, 3, 4, 19, 3.8));
        PiSliced s(with(Mode::LowerBackdrop), {mesh}, disc);
        s.process();
        Polygon middle{Point::new_scale(13, 8), Point::new_scale(17, 8), Point::new_scale(17, 12), Point::new_scale(13, 12)};
        middle.translate(-s.object().center_offset());
        for (int i = 0; i < 15; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(diff_ex(ExPolygons{ExPolygon(middle)}, pi_outline(s.layer(i)))), Catch::WithinAbs(i < 12 ? 0. : 16., 0.01));
        }
    }
    SECTION("a painted pocket with a drilled floor is one with a hole in its floor")
    {
        PiSliced s(with(Mode::Seal), {pi_plate()}, [&disc](Model &m) {
            disc(m);
            m.objects.front()->add_volume(pi_box(14, 9, -1, 16, 11, 4), ModelVolumeType::NEGATIVE_VOLUME);
        });
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 with a hole in the floor"));
    }
}

TEST_CASE("Painted inset: colour and fuzzy skin on the same area", "[PaintedInset]")
{
    SECTION("colour: the floor has that of the painted surface, however deep")
    {
        const bool deep   = GENERATE(false, true);
        auto       config = pi_config(deep ? 1.6 : 0.4);
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4"},
                                       {"filament_diameter", "1.75,1.75"},
                                       {"filament_colour", "#FF0000;#00FF00"},
                                       {"single_extruder_multi_material", 1},
                                       {"enable_prime_tower", 0}});
        PiSliced s(config, {pi_plate()}, [](Model &m) {
            ModelVolume &v = *m.objects.front()->volumes.front();
            pi_disc(v, Vec3d(15, 10, 3), 6.f);
            pi_disc(v, Vec3d(15, 10, 3), 6.f, &ModelVolume::mmu_segmentation_facets, EnforcerBlockerType::Extruder2);
        });
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        const int        layers = deep ? 8 : 2;
        const ExPolygons inner  = offset_ex(pi_missing(s, 14), -scaled<float>(0.5));
        REQUIRE_FALSE(inner.empty());
        const Layer &floor    = s.layer(14 - layers);
        double       coloured = 0.;
        for (const LayerRegion *region : floor.regions())
            if (region->region().config().wall_filament.value == 2)
                coloured += pi_mm2(intersection_ex(to_expolygons(region->slices.surfaces), inner));
        CAPTURE(deep, coloured, pi_mm2(inner));
        CHECK_THAT(coloured, Catch::WithinAbs(pi_mm2(inner), 0.5));
    }
    SECTION("fuzzy skin: only where the setting or the paint asks for the walls inside")
    {
        // How much the radius of a wall loop around the pocket varies, at most.
        const auto spread = [](FuzzySkinType type, const std::function<void(ModelVolume &)> &paint) {
            auto config = pi_config();
            config.set_key_value("fuzzy_skin", new ConfigOptionEnum<FuzzySkinType>(type));
            PiSliced s(config, {pi_plate()}, [&paint](Model &m) {
                ModelVolume &v = *m.objects.front()->volumes.front();
                pi_disc(v, Vec3d(15, 10, 3), 6.f);
                if (paint)
                    paint(v);
            });
            s.process();
            CHECK(pi_deep(s) == 3);
            const Vec2d centre = Vec2d(15., 10.) - unscale(s.object().center_offset());
            double      most   = -1.;
            for (const ExtrusionEntity *e : s.layer(13).get_region(0)->perimeters.flatten().entities) {
                if (!e->is_loop() || get_extents(e->as_polylines()).size().x() > scaled(15.))
                    continue;
                double lo = 1e9, hi = 0.;
                for (const Polyline &line : e->as_polylines())
                    for (const Point &p : line.points) {
                        const double r = (unscale(p) - centre).norm();
                        lo             = std::min(lo, r);
                        hi             = std::max(hi, r);
                    }
                most = std::max(most, hi - lo);
            }
            return most;
        };
        const double plain = spread(FuzzySkinType::None, nullptr);
        const double top   = spread(FuzzySkinType::None, [](ModelVolume &v) {
            pi_disc(v, Vec3d(15, 10, 3), 8.f, &ModelVolume::fuzzy_skin_facets, EnforcerBlockerType::FUZZY_SKIN);
        });
        const double sides = spread(FuzzySkinType::None, [](ModelVolume &v) {
            pi_paint(v, [](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01; }, &ModelVolume::fuzzy_skin_facets, EnforcerBlockerType::FUZZY_SKIN);
        });
        const double outside = spread(FuzzySkinType::External, nullptr);
        const double all     = spread(FuzzySkinType::All, nullptr);
        CAPTURE(plain, top, sides, outside, all);
        CHECK(plain >= 0.);
        CHECK_THAT(top, Catch::WithinAbs(plain, 0.01));
        CHECK_THAT(sides, Catch::WithinAbs(plain, 0.01));
        CHECK_THAT(outside, Catch::WithinAbs(plain, 0.01));
        CHECK(all > plain + 0.05);
    }
}

namespace {

// Paint by position, as fine as `step`: for shapes that whole triangles do not give.
// Paint smaller than the model's triangles needs `piece`, an area in mm2 above which a triangle is cut up to look for it.
void pi_sample(ModelVolume &volume, const std::function<bool(const Vec3d &)> &where, float step = 0.05f, float piece = 0.f)
{
    TriangleSelector  selector(volume.mesh(), step);
    const Transform3d to_object = volume.get_matrix();
    selector.resample([&where, to_object, piece](const Vec3f &local) {
        TriangleSelector::SampledState state;
        state.leaf_area = piece;
        state.state = where(to_object * local.cast<double>()) ? EnforcerBlockerType::INSET : EnforcerBlockerType::NONE;
        return state;
    }, step);
    volume.inset_facets.set(selector);
}

FaceAt pi_facing(const Vec3d &direction)
{
    return [direction](const Vec3d &, const Vec3d &n) { return n.dot(direction.normalized()) > 0.999; };
}

// A block 20 mm deep in y, 4 mm high, with a slope that rises to 12 mm at `degrees` and 12 mm more of level top behind it.
TriangleMesh pi_wedge(double degrees)
{
    const double       run = 8. / std::tan(degrees * PI / 180.);
    std::vector<Vec3f> points;
    for (float y : {0.f, 20.f})
        for (const Vec2d &p : {Vec2d(0, 0), Vec2d(0, 4), Vec2d(run, 12), Vec2d(run + 12., 12), Vec2d(run + 12., 0)})
            points.emplace_back(float(p.x()), y, float(p.y()));
    return TriangleMesh(its_convex_hull(points));
}

Vec3d pi_uphill(double degrees) { return Vec3d(-std::sin(degrees * PI / 180.), 0., std::cos(degrees * PI / 180.)); }

// A tube, radius 8 mm inside unless told otherwise and 15 mm outside, of `n` flat sides.
TriangleMesh pi_tube(int n, float height, float inner = 8.f)
{
    indexed_triangle_set its;
    for (int k = 0; k < n; ++k) {
        const float c = float(std::cos(2. * PI * k / n)), s = float(std::sin(2. * PI * k / n));
        for (float r : {inner, 15.f})
            for (float z : {0.f, height})
                its.vertices.emplace_back(r * c, r * s, z);
    }
    for (int k = 0; k < n; ++k) {
        const int a = 4 * k, b = 4 * ((k + 1) % n); // +0 inner low, +1 inner high, +2 outer low, +3 outer high
        const auto quad = [&its](int p, int q, int r, int t) {
            its.indices.emplace_back(p, q, r);
            its.indices.emplace_back(p, r, t);
        };
        quad(a + 2, b + 2, b + 3, a + 3);
        quad(b, a, a + 1, b + 1);
        quad(a + 1, a + 3, b + 3, b + 1);
        quad(a, b, b + 2, a + 2);
    }
    return TriangleMesh(its);
}

// What the paint took out of a layer: the same object sliced without paint.
struct PiPair
{
    PiSliced plain, painted;

    PiPair(const DynamicPrintConfig &config, const std::vector<TriangleMesh> &meshes, const std::function<void(Model &)> &paint,
           const std::function<void(Model &)> &both = {})
        : plain(config, meshes, both)
        , painted(config, meshes, [&](Model &m) {
            if (both)
                both(m);
            paint(m);
        })
    {
        plain.process();
        painted.process();
        REQUIRE(plain.count() == painted.count());
    }
    ExPolygons cut(int i) const
    {
        return opening_ex(diff_ex(pi_outline(plain.layer(i)), pi_outline(painted.layer(i))), scaled<float>(0.01));
    }
    // Nothing is ever added.
    bool only_less(int i) const
    {
        return opening_ex(diff_ex(pi_outline(painted.layer(i)), pi_outline(plain.layer(i))), scaled<float>(0.005)).empty();
    }
    std::string notice() const { return pi_notice(painted.object()); }
    int         made() const { return painted.object().painted_insets().made; }
    int         count() const { return plain.count(); }
};

// The size of each island and hole, mm2.
std::string pi_pieces(const ExPolygons &expolygons)
{
    std::string out;
    for (const ExPolygon &e : expolygons) {
        out += " [" + std::to_string(e.contour.area() * SCALING_FACTOR * SCALING_FACTOR);
        for (const Polygon &hole : e.holes)
            out += " -" + std::to_string(-hole.area() * SCALING_FACTOR * SCALING_FACTOR);
        out += "]";
    }
    return out;
}

double pi_width(const ExPolygons &expolygons) { return expolygons.empty() ? 0. : unscale<double>(get_extents(expolygons).size().x()); }

// A prism of `height` mm over a convex outline, counter-clockwise.
TriangleMesh pi_prism(const std::vector<Vec2d> &outline, double height)
{
    indexed_triangle_set its;
    for (const Vec2d &p : outline)
        for (double z : {0., height})
            its.vertices.emplace_back(float(p.x()), float(p.y()), float(z));
    const int n = int(outline.size());
    for (int k = 0; k < n; ++k) {
        const int a = 2 * k, b = 2 * ((k + 1) % n);
        its.indices.emplace_back(a, b, b + 1);
        its.indices.emplace_back(a, b + 1, a + 1);
        if (k > 0 && k + 1 < n) {
            its.indices.emplace_back(0, b, a);
            its.indices.emplace_back(1, a + 1, b + 1);
        }
    }
    return TriangleMesh(its);
}

std::vector<Vec2d> pi_polygon(int sides, double inside_radius)
{
    std::vector<Vec2d> out;
    for (int k = 0; k < sides; ++k)
        out.emplace_back(inside_radius / std::cos(PI / sides) * std::cos(2. * PI * k / sides),
                         inside_radius / std::cos(PI / sides) * std::sin(2. * PI * k / sides));
    return out;
}

// Never through the part: on every layer it has as many pieces and holes as without paint, and two lines between any two pockets
// (less the tolerance of the outlines, on both sides).
void pi_check_solid(const PiPair &s, double corner = 0.)
{
    const double wall  = pi_two_lines(s.plain.layer(5));
    // Without specks from rounding.
    const auto   count = [](const ExPolygons &e) {
        size_t pieces = 0, holes = 0;
        for (const ExPolygon &one : e) {
            pieces += pi_mm2({one}) > 1e-3 ? 1 : 0;
            holes += one.holes.size();
        }
        return std::make_pair(pieces, holes);
    };
    for (int i = 0; i < s.count(); ++i) {
        const ExPolygons was = pi_outline(s.plain.layer(i)), rest = pi_outline(s.painted.layer(i)), cut = s.cut(i);
        CAPTURE(i, pi_pieces(was), pi_pieces(rest), pi_pieces(cut));
        CHECK(count(rest).first == count(was).first);
        CHECK(count(rest).second == count(was).second);
        CHECK(s.only_less(i));
        for (const ExPolygon &piece : rest)
            CHECK((pi_mm2({piece}) < 1e-3 || !offset_ex(piece, -scaled<float>(0.5 * wall - 0.03 - corner)).empty()));
        for (size_t a = 0; a < cut.size(); ++a)
            for (size_t b = 0; b < a; ++b)
                // Two that touch at a corner are one.
                if (intersection_ex(offset_ex(cut[a], scaled<float>(0.05)), ExPolygons{cut[b]}).empty())
                    CHECK(pi_mm2(intersection_ex(offset_ex(cut[a], scaled<float>(wall - 0.07)), ExPolygons{cut[b]})) < 0.001);
    }
}

} // namespace

TEST_CASE("Painted inset: outlines as simple as those of a model", "[PaintedInset][PaintedInsetOutline]")
{
    // A dot on a flat top, one on a gentle slope, half a round top with the paint running out at the edge, and a filled top. Two
    // pockets two lines apart, one with an island in it, and one in a side down to the layers with elephant foot compensation.
    const int  shape = GENERATE(0, 1, 2, 3, 4, 5, 6);
    const bool wall  = GENERATE(false, true);
    CAPTURE(shape, wall);
    const TriangleMesh mesh = shape == 1 ? pi_wedge(15.) : shape == 2 ? pi_prism(pi_polygon(48, 10.), 3.) : pi_plate();
    const auto         paint = [shape](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        if (shape == 0)
            pi_disc(volume, Vec3d(15, 10, 3), 6.f);
        else if (shape == 1) {
            const Vec3d up = pi_uphill(15.);
            BoundingBoxf3 slope;
            for (const auto &t : volume.mesh().its.indices) {
                const Vec3d a = volume.mesh().its.vertices[t[0]].cast<double>(), b = volume.mesh().its.vertices[t[1]].cast<double>(),
                            c = volume.mesh().its.vertices[t[2]].cast<double>();
                if ((b - a).cross(c - a).normalized().dot(up) > 0.999)
                    for (const Vec3d &v : {a, b, c})
                        slope.merge(volume.get_matrix() * v);
            }
            const Vec3d middle = slope.center();
            // On the slope, not on the bed below it.
            pi_sample(volume, [middle, up](const Vec3d &p) { return std::abs((p - middle).dot(up)) < 0.01 && (p - middle).norm() < 5.; }, 0.05f, 0.3f);
        } else if (shape == 2)
            pi_sample(volume, [](const Vec3d &p) { return p.z() > 2.99 && p.x() + 0.3 * std::sin(2. * p.y()) > 0.; }, 0.05f, 0.3f);
        else if (shape == 4)
            pi_sample(volume, [](const Vec3d &p) {
                const double across = p.x() - 15. + 0.4 * (p.y() - 10.);
                return p.z() > 2.99 && std::abs(p.y() - 10.) < 7. && std::abs(across) > 0.5 && std::abs(across) < 5.;
            }, 0.05f, 0.3f);
        else if (shape == 5)
            pi_sample(volume, [](const Vec3d &p) {
                const double r = std::hypot(p.x() - 15., p.y() - 10.);
                return p.z() > 2.99 && r < 7. && r > 2.;
            }, 0.05f, 0.3f);
        else if (shape == 6)
            pi_sample(volume, [](const Vec3d &p) { return p.y() < 0.01 && std::abs(p.x() - 15. + 0.5 * std::sin(3. * p.z())) < 5.; }, 0.05f, 0.3f);
        else
            pi_paint(volume, pi_top(3.));
    };
    // Without a resolution the slicer takes no points off, here neither.
    DynamicPrintConfig fine_config = pi_config(0.6, wall), config = pi_config(0.6, wall);
    fine_config.set_key_value("resolution", new ConfigOptionFloat(0.));
    if (shape == 6)
        for (DynamicPrintConfig *c : {&fine_config, &config})
            c->set_deserialize_strict({{"elefant_foot_compensation", 0.15}, {"elefant_foot_compensation_layers", 2}});
    PiSliced fine(fine_config, {mesh}, paint), s(config, {mesh}, paint);
    fine.process();
    s.process();
    CHECK(s.object().painted_insets().made == (shape == 4 ? 2 : 1));
    CHECK(pi_notice(s.object()) == pi_notice(fine.object()));
    REQUIRE(s.count() == fine.count());

    // The most a corner of one lies off the outline of the other, mm.
    const auto off = [](const ExPolygons &from, const ExPolygons &to) {
        double      most  = 0.;
        const Lines lines = to_lines(to);
        for (const Point &p : to_points(from)) {
            double least = std::numeric_limits<double>::max();
            for (const Line &line : lines)
                least = std::min(least, line.distance_to(p));
            most = std::max(most, least);
        }
        return most * SCALING_FACTOR;
    };
    size_t points = 0, fine_points = 0;
    double shift = 0.;
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        // As the layer was sliced: put together again from its tops, bottoms and insides it would have seams.
        const ExPolygons &now = s.layer(i).lslices, &before = fine.layer(i).lslices;
        points += count_points(now);
        fine_points += count_points(before);
        REQUIRE(now.size() == before.size());
        for (size_t e = 0; e < now.size(); ++e) {
            // The outline as painted can have specks beside it, of less than a thousandth of a mm2.
            CHECK(now[e].holes.size() == size_t(std::count_if(before[e].holes.begin(), before[e].holes.end(),
                                                              [](const Polygon &hole) { return std::abs(hole.area()) * SCALING_FACTOR * SCALING_FACTOR > 1e-3; })));
            CHECK(now[e].is_valid());
        }
        shift = std::max({ shift, off(now, before), off(before, now) });
        // No hairs: they would go here, and rounded corners cost next to nothing.
        CHECK(pi_mm2(now) - pi_mm2(opening_ex(now, scaled<float>(0.02))) < 0.005);
        if (shape == 3)
            // Straight edges and corners stay as they are.
            CHECK(now == before);
    }
    CAPTURE(points, fine_points, shift);
    CHECK(shift < 0.0025 + 1e-4);
    if (shape == 6 && !wall)
        // Nor does the outline without the elephant foot compensation keep what was in front of the pocket. (With the edge wall the
        // first layers are not cut.)
        for (int i = 0; i < 3; ++i) {
            CAPTURE(i);
            // The object is around the origin.
            const Polygons mouth{ Polygon{ { scaled(-4.), scaled(-11.) }, { scaled(4.), scaled(-11.) }, { scaled(4.), scaled(-9.5) }, { scaled(-4.), scaled(-9.5) } } };
            CHECK(pi_mm2(intersection_ex(s.layer(i).lslices, union_ex(mouth))) < 0.001);
        }
    if (shape < 2 || shape == 4 || shape == 5)
        CHECK(2 * points < fine_points);
    if (shape == 2)
        // Most of its corners are the model's own.
        CHECK(points < fine_points);
    if (shape != 3)
        WARN("outline: shape " << shape << ", " << points << " points, " << fine_points << " as painted, largest shift " << shift << " mm");
}

TEST_CASE("Painted inset: a slope is sunk square to its surface", "[PaintedInset][PaintedInsetSlope]")
{
    const double degrees = GENERATE(15., 30., 45., 60., 80.);
    const double depth   = GENERATE(0.1, 0.6, 1.0);
    CAPTURE(degrees, depth);
    PiPair s(pi_config(depth), {pi_wedge(degrees)}, pi_paint_first(pi_facing(pi_uphill(degrees))));
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    const double width = depth / std::sin(degrees * PI / 180.);
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        CHECK(s.only_less(i));
        const double     z   = s.plain.layer(i).slice_z;
        const ExPolygons cut = s.cut(i);
        // Away from the ends of the slope.
        if (z > 5.3 && z < 10.7) {
            CHECK_THAT(pi_mm2(cut), Catch::WithinAbs(20. * width, 20. * 0.03));
            CHECK(cut.size() == 1);
        }
        if (z < 2.9)
            CHECK(cut.empty());
    }
}

namespace {

// A block of 60 x 20 mm whose top rises from `low` mm at its left end by `degrees`. The layers are sliced at 0.1, 0.3, 0.5 mm and so on.
TriangleMesh pi_tilted(double degrees, double low = 4.)
{
    const double       high = low + 60. * std::tan(degrees * PI / 180.);
    std::vector<Vec3f> points;
    for (float y : {0.f, 20.f})
        for (const Vec2d &p : {Vec2d(0, 0), Vec2d(60, 0), Vec2d(0, low), Vec2d(60, high)})
            points.emplace_back(float(p.x()), y, float(p.y()));
    return TriangleMesh(its_convex_hull(points));
}

// How many layers were taken out at a spot, given in the coordinates of the block, and whether the topmost one it had is among them.
std::pair<int, bool> pi_depth_at(const PiPair &pair, double x, double y)
{
    const Point at    = Point::new_scale(x, y) - pair.plain.object().center_offset();
    int         gone  = 0;
    bool        first = true, open = false;
    for (int i = pair.count(); i-- > 0;) {
        ExPolygons plain = pi_outline(pair.plain.layer(i)), painted = pi_outline(pair.painted.layer(i));
        if (!expolygons_contain(plain, at))
            continue;
        const bool cut = !expolygons_contain(painted, at);
        gone += cut ? 1 : 0;
        if (first)
            open = cut;
        first = false;
    }
    return { gone, open };
}

} // namespace

TEST_CASE("Painted inset: a top a little off level is as deep as asked on every layer it crosses", "[PaintedInset][PaintedInsetTilted]")
{
    // Up to half a degree is level, and more is a slope. From 28.6 mm on, 0.2 degrees are a layer higher.
    const double degrees = GENERATE(0.2, 0.49, 0.51, 1., 2.);
    const bool   wall    = GENERATE(false, true);
    const bool   whole   = GENERATE(true, false);
    CAPTURE(degrees, wall, whole);
    PiPair     pair(pi_config(0.6, wall), {pi_tilted(degrees)}, [whole](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        if (whole)
            pi_paint(volume, [](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; });
        else
            pi_sample(volume, [](const Vec3d &q) { return q.z() > 3.9 && std::hypot(q.x() - 30., q.y() - 10.) < 8.; }, 0.1f, 0.3f);
    });
    CHECK(pair.made() == 1);
    CHECK(pair.notice().empty());
    double mm3 = 0.;
    for (int i = 0; i < pair.count(); ++i) {
        CHECK(pair.only_less(i));
        mm3 += 0.2 * pi_mm2(pair.cut(i));
    }
    const double rim  = wall ? pi_two_lines(pair.plain.layer(10)) : 0.;
    const double area = whole ? (60. - 2. * rim) * (20. - 2. * rim) : PI * 64.;
    // On a slope the wall at the edge is a little narrower.
    CHECK_THAT(mm3, Catch::WithinRel(0.6 * area, wall && degrees > 0.5 ? 0.04 : 0.02));
    // Not one spot higher or lower than the rest, nor a ridge where the top drops by a layer.
    std::string wrong;
    for (double x = whole ? 1.5 : 23.; x < (whole ? 59. : 37.5); x += 0.23) {
        const auto [gone, open] = pi_depth_at(pair, x, 10.);
        // Right where a slope drops by a layer, a spot can be a layer deeper.
        const double steps = (3.9 + x * std::tan(degrees * PI / 180.)) / 0.2;
        if (open && gone == 4 && degrees > 0.5 && std::abs(steps - std::round(steps)) * 0.2 / std::tan(degrees * PI / 180.) < 0.1)
            continue;
        if (!open || gone != 3)
            wrong += " " + std::to_string(x) + ":" + std::to_string(gone);
    }
    CHECK(wrong == "");
}

TEST_CASE("Painted inset: behind an edge wall every layer of a slope opens to the one above", "[PaintedInset][PaintedInsetTilted]")
{
    // The wall closes the lowest layers of the pocket off to the side. They are no hole in the part: the pocket goes on above them.
    // (Steeper ones end in so sharp an edge here that no depth fits.)
    const double degrees = GENERATE(0.51, 0.7, 1., 2., 5., 15., 30.);
    const double depth   = GENERATE(0.65, 0.8, 1.);
    const double low     = GENERATE(3.88, 3.95, 4.);
    CAPTURE(degrees, depth, low);
    PiPair pair(pi_config(depth, true), {pi_tilted(degrees, low)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.7 && n.z() < 0.99999; }));
    CHECK(pair.made() == 1);
    CHECK(pair.notice().empty());
    std::vector<ExPolygons> before, after;
    for (int i = 0; i < pair.count(); ++i) {
        before.push_back(pi_outline(pair.plain.layer(i)));
        after.push_back(pi_outline(pair.painted.layer(i)));
    }
    // Below the lower end of the slope there is a whole wall to every side.
    const double rim = pi_two_lines(pair.plain.layer(10));
    for (int i = 0; i < pair.count(); ++i)
        if (pair.plain.layer(i).slice_z < low) {
            CAPTURE(i);
            CHECK(pi_mm2(diff_ex(offset_ex(pair.cut(i), scaled<float>(rim - 0.05)), before[size_t(i)])) < 0.01);
        }
    // No layer in between stays.
    std::string wrong;
    for (double x = 1.2; x < 58.; x += 0.7) {
        const Point at    = Point::new_scale(x, 10.) - pair.plain.object().center_offset();
        int         state = 0, gone = 0;
        for (int i = pair.count(); i-- > 0;) {
            if (!expolygons_contain(before[size_t(i)], at))
                continue;
            const bool cut = !expolygons_contain(after[size_t(i)], at);
            if (state == 0 && !cut)
                wrong += " solid on top at " + std::to_string(x);
            if (state == 2 && cut)
                wrong += " solid within at " + std::to_string(x);
            state = cut ? 1 : 2;
            gone += cut ? 1 : 0;
        }
        const double straight_down = depth / std::cos(degrees * PI / 180.);
        if (x > 3. && std::abs(0.2 * gone - straight_down) > 0.21)
            wrong += " " + std::to_string(gone) + " layers at " + std::to_string(x);
    }
    CHECK(wrong == "");
}

TEST_CASE("Painted inset: the wall at the foot of a steep slope is never thin", "[PaintedInset][PaintedInsetSlope]")
{
    const double angle = GENERATE(30., 45., 60.);
    const double depth = GENERATE(0.6, 1., 1.6);
    CAPTURE(angle, depth);
    // The foot is 4 mm up, on top of a straight side.
    PiPair pair(pi_config(depth, true), {pi_wedge(angle)}, pi_paint_first([angle](const Vec3d &, const Vec3d &n) { return n.dot(pi_uphill(angle)) > 0.99; }));
    CHECK(pair.made() == 1);
    const double rim = pi_two_lines(pair.plain.layer(10));
    for (int i = 0; i < pair.count(); ++i)
        if (pair.plain.layer(i).slice_z < 4.) {
            CAPTURE(i);
            CHECK(pi_mm2(diff_ex(offset_ex(pair.cut(i), scaled<float>(rim - 0.05)), pi_outline(pair.plain.layer(i)))) < 0.01);
        }
}

TEST_CASE("Painted inset: a tilted top that barely reaches a layer more", "[PaintedInset][PaintedInsetTilted]")
{
    // 0.2 degrees: over the last or the first 0.1 to 0.6 mm the top is one layer higher or lower than everywhere else.
    const bool   high  = GENERATE(true, false);
    const double strip = GENERATE(0.1, 0.3, 0.6);
    CAPTURE(high, strip);
    const double slope = std::tan(0.2 * PI / 180.);
    PiPair       pair(pi_config(0.6), {pi_tilted(0.2, high ? 4.1 - (60. - strip) * slope : 4.1 - strip * slope)},
                      pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; }));
    CHECK(pair.made() == 1);
    CHECK(pair.notice().empty());
    // No fin stays there, and no pocket has a rim.
    for (double x : { 0.05, 0.2, 0.5, 1., 30., 59., 59.5, 59.8, 59.95 }) {
        CAPTURE(x);
        const auto [gone, open] = pi_depth_at(pair, x, 10.);
        CHECK(open);
        CHECK(gone >= 2);
        CHECK(gone <= 4);
    }
}

TEST_CASE("Painted inset: what stands on a tilted top stays", "[PaintedInset][PaintedInsetTilted]")
{
    // A letter one layer high, right where the top gets a layer higher itself.
    TriangleMesh mesh = pi_tilted(0.2);
    mesh.merge(pi_box(20, 8, 3, 26, 12, 4.3));
    PiPair pair(pi_config(0.6), {mesh}, pi_paint_first([](const Vec3d &c, const Vec3d &n) { return n.z() > 0.99 && c.z() < 4.25; }));
    CHECK(pair.made() == 1);
    CHECK(pi_depth_at(pair, 23., 10.).first == 0);
    for (double x : { 10., 18., 28., 32., 50. }) {
        CAPTURE(x);
        CHECK(pi_depth_at(pair, x, 10.).first == 3);
    }
}

TEST_CASE("Painted inset: a pocket in a tilted top is sealed on every layer", "[PaintedInset][PaintedInsetTilted][ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    auto config = pi_config(0.6);
    config.set_deserialize_strict({{"top_shell_layers", 1}, {"wall_loops", 1}, {"wall_generator", generator}});
    const auto disc = [](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) { return q.z() > 3.9 && std::hypot(q.x() - 30., q.y() - 10.) < 7.; }, 0.1f, 0.3f);
    };
    PiPair pair(config, {pi_tilted(0.2)}, disc);
    config.set_deserialize_strict({{"resin_well_mode", "seal"}});
    PiSliced s(config, {pi_tilted(0.2)}, disc);
    s.process();
    CHECK(s.object().painted_insets().made == 1);
    CHECK(s.object().painted_insets().unsealed == 0);
    CHECK(s.object().resin_wells().made == 1);
    std::vector<int> wells, cut;
    for (int i = 0; i < pair.count(); ++i)
        if (const double area = pi_mm2(pair.cut(i)); area > 1.) {
            CAPTURE(i);
            cut.push_back(i);
            if (s.layer(i).resin_wells.empty())
                continue;
            wells.push_back(i);
            CHECK_THAT(pi_mm2(s.layer(i).resin_wells), Catch::WithinRel(area, 0.03));
        }
    CHECK(cut == std::vector<int>({17, 18, 19, 20}));
    // The topmost layer is there on one side only: resin would run off over the lower one.
    CHECK(wells == std::vector<int>({17, 18, 19}));
}

TEST_CASE("Painted inset: a slope with the wall at its edge is as deep as asked", "[PaintedInset][PaintedInsetSlope]")
{
    // At its foot the wall closes off a bit of the pocket in one layer. The rest is not less deep for that.
    const double degrees  = GENERATE(30., 45., 60.);
    const double depth    = GENERATE(0.4, 0.8, 1.2);
    const bool   with_top = GENERATE(false, true);
    CAPTURE(degrees, depth, with_top);
    PiPair s(pi_config(depth, true), {pi_wedge(degrees)}, pi_paint_first([degrees, with_top](const Vec3d &c, const Vec3d &n) {
        return pi_facing(pi_uphill(degrees))(c, n) || (with_top && n.z() > 0.99);
    }));
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    const double wall = pi_two_lines(s.plain.layer(20)), width = depth / std::sin(degrees * PI / 180.);
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        CHECK(s.only_less(i));
        if (const double z = s.plain.layer(i).slice_z; z > 6. && z < 9.)
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs((20. - 2. * wall) * width, 20. * 0.03));
    }
}

TEST_CASE("Painted inset: a low strip along the foot of a slope is sunk behind its wall", "[PaintedInset][PaintedInsetSlope]")
{
    // Its lowest layer is closed off by the wall, and open to the air above.
    PiPair pair(pi_config(0.6, true), {pi_wedge(45.)}, [](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) { return q.z() > 4.01 && q.z() < 5.5 && q.x() < 7.99 && q.y() > 0.01 && q.y() < 19.99; }, 0.1f, 0.5f);
    });
    CHECK(pair.made() == 1);
    CHECK(pair.notice().empty());
    double mm3 = 0.;
    for (int i = 0; i < pair.count(); ++i)
        mm3 += 0.2 * pi_mm2(pair.cut(i));
    const double rim = pi_two_lines(pair.plain.layer(10));
    INFO(mm3);
    // Below the foot itself the wall leaves nothing of it.
    CHECK_THAT(mm3, Catch::WithinRel((0.6 * 1.5 * std::sqrt(2.) - 0.5 * 0.6 * 0.6) * (20. - 2. * rim), 0.1));
}

TEST_CASE("Painted inset: a disc on a side is a pocket of its depth", "[PaintedInset][PaintedInsetSlope]")
{
    const bool   wall  = GENERATE(false, true);
    const double depth = GENERATE(0.3, 0.6, 1.5);
    CAPTURE(wall, depth);
    // The plate of the first cases, standing up. In the middle of a face the edge wall changes nothing.
    PiPair s(pi_config(depth, wall), {pi_box(0, 0, 0, 30, 4, 20)}, [](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &p) { return p.y() < 0.01 && std::hypot(p.x() - 15., p.z() - 10.) < 5.; });
    });
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        const double     z     = s.plain.layer(i).slice_z;
        const double     chord = std::abs(z - 10.) < 5. ? 2. * std::sqrt(25. - (z - 10.) * (z - 10.)) : 0.;
        const ExPolygons cut   = s.cut(i);
        if (chord == 0.)
            CHECK(cut.empty());
        else if (chord > 1.5) {
            REQUIRE(cut.size() == 1);
            const Vec2d size = unscale(get_extents(cut).size());
            CHECK_THAT(size.x(), Catch::WithinAbs(chord, 0.12));
            CHECK_THAT(size.y(), Catch::WithinAbs(depth, 0.02));
        }
    }
}

TEST_CASE("Painted inset: round sides, outside and inside", "[PaintedInset][PaintedInsetSlope]")
{
    const bool inside = GENERATE(false, true);
    const int  sides  = GENERATE(12, 64);
    CAPTURE(inside, sides);
    PiPair s(pi_config(0.6), {pi_tube(sides, 6.f)}, pi_paint_first([inside](const Vec3d &c, const Vec3d &n) {
        return std::abs(n.z()) < 0.01 && (n.x() * c.x() + n.y() * c.y() < 0.) == inside;
    }));
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    // The hole grows, or the outside shrinks, by the depth everywhere: no gaps between the sides, no ribs left.
    const double flat = std::cos(PI / sides);
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        const ExPolygons outline = pi_outline(s.painted.layer(i));
        CAPTURE(pi_pieces(outline));
        REQUIRE(outline.size() == 1);
        REQUIRE(outline.front().holes.size() == 1);
        Polygon loop = inside ? outline.front().holes.front() : outline.front().contour;
        const Point centre = get_extents(pi_outline(s.plain.layer(i))).center();
        double nearest = 1e9, farthest = 0.;
        for (const Point &p : loop.equally_spaced_points(scaled<double>(0.1))) {
            nearest  = std::min(nearest, unscale<double>((p - centre).cast<double>().norm()));
            farthest = std::max(farthest, unscale<double>((p - centre).cast<double>().norm()));
        }
        CHECK(nearest > (inside ? 8. * flat + 0.6 : 15. * flat - 0.6) - 0.03);
        CHECK(farthest < (inside ? (8. * flat + 0.6) / flat : (15. * flat - 0.6) / flat) + 0.03);
    }
}

TEST_CASE("Painted inset: a stroke over an edge is one inset", "[PaintedInset][PaintedInsetSlope]")
{
    const auto over_edge = pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.x() > 0.99 || n.z() > 0.99; });
    SECTION("no wall: the edge moves in and down")
    {
        PiPair s(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 10)}, over_edge);
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        for (int i = 0; i < 50; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(pi_outline(s.painted.layer(i))), Catch::WithinAbs(i < 47 ? 29.4 * 20. : 0., 0.3));
        }
    }
    SECTION("with the wall: the edge stays, two lines wide")
    {
        PiPair s(pi_config(0.6, true), {pi_box(0, 0, 0, 30, 20, 10)}, over_edge);
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        const double wall = pi_two_lines(s.plain.layer(20));
        // The pocket in the top has its rim.
        for (int i = 47; i < 50; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs((30. - 2. * wall) * (20. - 2. * wall), 1.));
            CHECK(pi_outline(s.painted.layer(i)).size() == 1);
        }
        // The one in the side has it at both ends, above and below.
        for (int i = 5; i < 40; ++i) {
            CAPTURE(i);
            const ExPolygons cut = s.cut(i);
            REQUIRE(cut.size() == 1);
            CHECK_THAT(pi_mm2(cut), Catch::WithinAbs(0.6 * (20. - 2. * wall), 0.1));
            CHECK_THAT(unscale<double>(get_extents(cut).size().y()), Catch::WithinAbs(20. - 2. * wall, 0.1));
        }
        CHECK(s.cut(0).empty());
        CHECK(s.cut(2).empty());
    }
}

TEST_CASE("Painted inset: a thin wall is never cut through", "[PaintedInset][PaintedInsetSlope]")
{
    SECTION("painted all around: both sides give the same")
    {
        const double thick = GENERATE(1.4, 1.6, 2.);
        const bool   turned = GENERATE(false, true);
        CAPTURE(thick, turned);
        const auto around = pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01; });
        PiPair s(pi_config(0.6), {pi_box(0, 0, 0, 30, thick, 12)}, around, [turned](Model &m) {
            if (turned)
                m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., 0.35));
        });
        CHECK(s.made() == 1);
        const double lines = pi_two_lines(s.plain.layer(20));
        CHECK(s.notice().find(" shallower (") != std::string::npos);
        for (int i = 0; i < s.count(); ++i) {
            CAPTURE(i);
            const ExPolygons rest = pi_outline(s.painted.layer(i));
            REQUIRE(rest.size() == 1);
            CHECK(pi_mm2(rest) > 28.8 * (lines - 0.03));
            CHECK(pi_mm2(rest) < 30. * (thick - 0.1));
            CHECK(pi_mm2(opening_ex(rest, scaled<float>(0.5 * lines - 0.03))) > 28. * lines);
        }
    }
    SECTION("two separate areas back to back: the second gets what the first left")
    {
        const double thick = GENERATE(1.2, 1.6, 2.2);
        CAPTURE(thick);
        PiPair s(pi_config(0.6), {pi_box(0, 0, 0, 30, thick, 12)},
                 pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.y()) > 0.99; }));
        CHECK(s.notice().empty() == (thick > 2.1));
        const double lines = pi_two_lines(s.plain.layer(20));
        for (int i = 0; i < s.count(); ++i) {
            CAPTURE(i);
            const ExPolygons rest = pi_outline(s.painted.layer(i));
            REQUIRE(rest.size() == 1);
            CHECK(pi_mm2(rest) > 30. * (lines - 0.03));
        }
    }
    SECTION("painted on one side")
    {
        PiPair s(pi_config(1.5), {pi_box(0, 0, 0, 30, 1.6, 12)}, pi_paint_first(pi_facing(Vec3d(0, -1, 0))));
        CHECK(s.made() == 1);
        CHECK(s.notice().find("Painted insets: 1 made, 1 shallower (0.") == 0);
        const double lines = pi_two_lines(s.plain.layer(20));
        for (int i = 0; i < s.count(); ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(pi_outline(s.painted.layer(i))), Catch::WithinAbs(30. * (lines + 0.04), 30. * 0.05));
        }
    }
    SECTION("no thicker than two lines")
    {
        PiSliced s(pi_config(), {pi_box(0, 0, 0, 30, 0.8, 12)}, pi_paint_first(pi_facing(Vec3d(0, -1, 0))));
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 where the part is too thin"));
    }
    SECTION("thick enough in one half only")
    {
        TriangleMesh mesh = pi_box(0, 0, 0, 15, 0.8, 12);
        mesh.merge(pi_box(15, 0, 0, 30, 6, 12));
        // Joined at the corners they share, so the paint on both is one area.
        indexed_triangle_set its = mesh.its;
        its_merge_vertices(its);
        PiPair s(pi_config(), {TriangleMesh(its)}, pi_paint_first(pi_facing(Vec3d(0, -1, 0))));
        CHECK(s.made() == 1);
        CHECK(s.notice() == "Painted insets: 1 made, 1 cut only where the part is thick enough.");
        for (int i = 5; i < 55; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(0.6 * 14.5, 0.6));
            CHECK(pi_outline(s.painted.layer(i)).size() == 1);
        }
    }
}

TEST_CASE("Painted inset: a slope near the bed keeps a floor", "[PaintedInset][PaintedInsetSlope]")
{
    // A shallow slope that runs out on the bed: below it the part ends.
    std::vector<Vec3f> points;
    for (float y : {0.f, 20.f})
        for (const Vec2f &p : {Vec2f(0, 0), Vec2f(40, 8), Vec2f(50, 8), Vec2f(50, 0)})
            points.emplace_back(p.x(), y, p.y());
    PiPair s(pi_config(1.), {TriangleMesh(its_convex_hull(points))}, pi_paint_first(pi_facing(Vec3d(-8, 0, 40))));
    CHECK(s.made() == 1);
    CHECK(s.notice() == "Painted insets: 1 made, 1 cut only where the part is thick enough.");
    // Three layers stay everywhere.
    for (int i = 0; i < 3; ++i)
        CHECK(s.cut(i).empty());
    CHECK_THAT(pi_width(s.cut(25)), Catch::WithinAbs(1. / std::sin(std::atan(0.2)), 0.05));
}

TEST_CASE("Painted inset: what is in the way of a painted side", "[PaintedInset][PaintedInsetSlope]")
{
    const auto front = pi_facing(Vec3d(0, -1, 0));
    SECTION("another part against half of it")
    {
        PiPair s(pi_config(), {pi_box(0, 0, 0, 30, 20, 10)}, pi_paint_first(front),
                 [](Model &m) { m.objects.front()->add_volume(pi_box(15, -5, 0, 30, 0, 10)); });
        CHECK(s.made() == 1);
        for (int i = 1; i < 49; ++i) {
            CAPTURE(i);
            const ExPolygons cut = s.cut(i);
            REQUIRE(cut.size() == 1);
            CHECK_THAT(pi_mm2(cut), Catch::WithinAbs(0.6 * 15., 0.3));
            CHECK_THAT(unscale<double>(get_extents(cut).size().y()), Catch::WithinAbs(0.6, 0.02));
        }
    }
    SECTION("all of it covered")
    {
        PiSliced s(pi_config(), {pi_box(0, 0, 0, 30, 20, 10)}, [&](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), front);
            m.objects.front()->add_volume(pi_box(-1, -5, 0, 31, 0, 10));
        });
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 covered by another part"));
    }
    SECTION("cut away by a negative part")
    {
        PiPair s(pi_config(), {pi_box(0, 0, 0, 30, 20, 10)}, pi_paint_first(front), [](Model &m) {
            m.objects.front()->add_volume(pi_box(15, -1, -1, 31, 5, 11), ModelVolumeType::NEGATIVE_VOLUME);
        });
        CHECK(s.made() == 1);
        for (int i = 1; i < 49; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(0.6 * 15., 0.6));
        }
    }
    SECTION("letters that stand on it stay")
    {
        PiPair s(pi_config(), {pi_box(0, 0, 0, 30, 20, 10)}, pi_paint_first(front),
                 [](Model &m) { m.objects.front()->add_volume(pi_box(10, -1, 3, 14, 0.5, 7)); });
        CHECK(s.made() == 1);
        for (int i = 1; i < 49; ++i) {
            CAPTURE(i);
            const double z      = s.plain.layer(i).slice_z;
            const bool   letter = z > 3. && z < 7.;
            if (std::abs(z - 3.) > 0.3 && std::abs(z - 7.) > 0.3)
                CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(0.6 * (letter ? 26. : 30.), 0.4));
            // The letter is still joined to the part.
            CHECK(pi_outline(s.painted.layer(i)).size() == 1);
        }
    }
}

TEST_CASE("Painted inset: a dome is sunk all over", "[PaintedInset][PaintedInsetSlope]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    TriangleMesh dome = make_sphere(10., PI / 36.);
    PiPair s(pi_config(0.6, wall), {dome}, pi_paint_first([](const Vec3d &c, const Vec3d &n) { return c.z() > 2. && n.z() > 0.; }));
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    // The top is lower by the depth, within a layer, and the sides are in by it.
    const auto top = [](const PiSliced &p) {
        double z = 0.;
        for (const Layer *layer : p.object().layers())
            if (!pi_outline(*layer).empty())
                z = layer->print_z;
        return z;
    };
    CHECK_THAT(top(s.plain) - top(s.painted), Catch::WithinAbs(0.6, 0.21));
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        CHECK(s.only_less(i));
        const double high = s.plain.layer(i).slice_z - 10.;
        if (high < 3.5 || high > 8.)
            continue;
        const double radius = std::sqrt(pi_mm2(pi_outline(s.painted.layer(i))) / PI);
        CHECK_THAT(radius, Catch::WithinAbs(std::sqrt(9.4 * 9.4 - high * high), 0.12));
        // As the step left them: the later steps split a layer into its top and the rest.
        const ExPolygons &islands = s.painted.layer(i).lslices;
        CAPTURE(pi_pieces(islands));
        REQUIRE(islands.size() == 1);
        CHECK(islands.front().holes.empty());
    }
}

TEST_CASE("Painted inset: painted sides and the other steps", "[PaintedInset][PaintedInsetSlope]")
{
    const auto side_and_top = [](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_sample(v, [](const Vec3d &p) {
            return (p.y() < 0.01 && std::hypot(p.x() - 8., p.z() - 5.) < 3.) || (p.z() > 9.99 && std::hypot(p.x() - 20., p.y() - 10.) < 5.);
        });
    };
    SECTION("Seal recesses closes the pocket in the top and leaves the one in the side open")
    {
        auto config = pi_config(0.6);
        config.set_key_value("resin_well_mode", new ConfigOptionEnum<ResinWellMode>(ResinWellMode::Seal));
        PiSliced s(config, {pi_box(0, 0, 0, 30, 20, 10)}, side_and_top);
        REQUIRE_NOTHROW(s.process());
        CHECK(s.object().painted_insets().made == 2);
        CHECK(s.object().resin_wells().made == 1);
        CHECK(pi_mm2(s.layer(25).resin_wells) < 0.01);
    }
    SECTION("the elephant foot and size compensation do not change the depth")
    {
        auto config = pi_config(0.6);
        config.set_deserialize_strict({{"elefant_foot_compensation", 0.2}, {"xy_contour_compensation", -0.1}});
        PiPair s(config, {pi_box(0, 0, 0, 30, 20, 10)}, side_and_top);
        CHECK(s.made() == 2);
        CHECK(s.notice().empty());
        // From the face of the model.
        CHECK_THAT(unscale<double>(get_extents(s.cut(25)).size().y()), Catch::WithinAbs(0.5, 0.02));
    }
}

TEST_CASE("Painted inset: pockets in faces that are not parallel never meet", "[PaintedInset][PaintedInsetSlope]")
{
    const double depth  = GENERATE(0.6, 1., 2.);
    const double turned = GENERATE(0., 20., 37.);
    CAPTURE(depth, turned);
    const auto turn = [turned](Model &m) { m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., turned * PI / 180.)); };
    const auto sides = [](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01; };
    SECTION("a wall that gets thinner, painted along both sides and around its thin end")
    {
        const double taper = GENERATE(3., 10., 30.);
        const double thin  = GENERATE(0.9, 1.6);
        CAPTURE(taper, thin);
        const double thick = thin + 2. * 20. * std::tan(0.5 * taper * PI / 180.);
        PiPair s(pi_config(depth), {pi_prism({Vec2d(0, -0.5 * thick), Vec2d(20, -0.5 * thin), Vec2d(20, 0.5 * thin), Vec2d(0, 0.5 * thick)}, 4)},
                 pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01 && n.x() > -0.9; }), turn);
        CHECK(s.made() == 1);
        pi_check_solid(s);
        CHECK(pi_mm2(s.cut(10)) > 0.3);
    }
    SECTION("the same wall with its thin end not painted")
    {
        const double thin = GENERATE(1.2, 1.9);
        CAPTURE(thin);
        const double thick = thin + 2. * 20. * std::tan(5. * PI / 180.);
        // One stroke: joined over the thick end.
        PiPair s(pi_config(depth), {pi_prism({Vec2d(0, -0.5 * thick), Vec2d(20, -0.5 * thin), Vec2d(20, 0.5 * thin), Vec2d(0, 0.5 * thick)}, 4)},
                 pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01 && n.x() < 0.9; }), turn);
        CHECK(s.made() == 1);
        pi_check_solid(s);
    }
    SECTION("sharp wedges")
    {
        const double angle = GENERATE(15., 30., 45., 60.);
        CAPTURE(angle);
        const double half = 12. * std::tan(0.5 * angle * PI / 180.);
        PiPair s(pi_config(depth), {pi_prism({Vec2d(0, 0), Vec2d(12, -half), Vec2d(12, half)}, 4)},
                 pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01 && n.x() < 0.9; }), turn);
        CHECK(s.made() == 1);
        pi_check_solid(s);
    }
    SECTION("posts painted all around")
    {
        const int    n      = GENERATE(3, 4, 5, 6, 7);
        const double radius = GENERATE(1.5, 2.5, 6.);
        CAPTURE(n, radius);
        PiPair s(pi_config(depth), {pi_prism(pi_polygon(n, radius), 4)}, pi_paint_first(sides), turn);
        CHECK(s.made() == 1);
        // Across the corners the middle can be a little thinner than between two flat sides.
        pi_check_solid(s, 0.05);
        // A large post with blunt corners just gets smaller.
        if (n > 3 && radius > 5.)
            CHECK_THAT(pi_mm2(pi_outline(s.painted.layer(10))), Catch::WithinRel(pi_mm2(pi_outline(s.plain.layer(10))) * std::pow((radius - depth) / radius, 2), 0.01));
    }
    SECTION("a tube whose sides do not face each other")
    {
        const double thick = GENERATE(1.6, 2.4, 3.2);
        CAPTURE(thick);
        // A hole of seven sides in a post of twelve, joined over the top.
        indexed_triangle_set tube;
        const auto           ring = [&tube](const std::vector<Vec2d> &loop) {
            const int first = int(tube.vertices.size());
            for (const Vec2d &p : loop)
                for (double z : {0., 4.})
                    tube.vertices.emplace_back(float(p.x()), float(p.y()), float(z));
            return first;
        };
        // 84 corners each, so the ends can be closed by strips, while the outlines keep their 12 and 7 sides.
        const auto around = [](int n, double r) {
            const std::vector<Vec2d> corners = pi_polygon(n, r);
            std::vector<Vec2d>       loop;
            for (int k = 0; k < 84; ++k) {
                const double at = double(k) * n / 84.;
                const int    c  = int(at);
                loop.push_back(corners[size_t(c)] + (at - c) * (corners[size_t((c + 1) % n)] - corners[size_t(c)]));
            }
            return loop;
        };
        const int a = ring(around(7, 6.)), b = ring(around(12, 7. / std::cos(PI / 7.) + thick - 0.5));
        for (int k = 0; k < 84; ++k) {
            const int  i = a + 2 * k, j = a + 2 * ((k + 1) % 84), p = b + 2 * k, q = b + 2 * ((k + 1) % 84);
            const auto quad = [&tube](int t, int u, int v, int w) {
                tube.indices.emplace_back(t, u, v);
                tube.indices.emplace_back(t, v, w);
            };
            quad(p, q, q + 1, p + 1);
            quad(j, i, i + 1, j + 1);
            quad(i + 1, p + 1, q + 1, j + 1);
            quad(i, j, q, p);
        }
        PiPair s(pi_config(depth), {TriangleMesh(tube)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > -0.5; }), turn);
        CHECK(s.made() == 1);
        const double wall = pi_two_lines(s.plain.layer(5));
        for (int i = 0; i < 6; ++i) {
            CAPTURE(i);
            const ExPolygons rest = pi_outline(s.painted.layer(i));
            CAPTURE(pi_pieces(rest));
            REQUIRE(rest.size() == 1);
            CHECK(rest.front().holes.size() == 1);
            // The ring is closed also where it is thinnest.
            double thinnest = 0.;
            while (thinnest < 3.) {
                const ExPolygons inner = offset_ex(rest, -scaled<float>(0.5 * thinnest + 0.005));
                if (inner.size() != 1 || inner.front().holes.size() != 1)
                    break;
                thinnest += 0.01;
            }
            CAPTURE(wall, thinnest);
            const ExPolygons core = offset_ex(rest, -scaled<float>(0.5 * wall - 0.06));
            REQUIRE(core.size() == 1);
            CHECK(core.front().holes.size() == 1);
        }
    }
}

TEST_CASE("Painted inset: an edge that is not painted is not cut off", "[PaintedInset][PaintedInsetSlope]")
{
    // Two sides and the level top around a chamfer of 1.5 mm that keeps its own face, sunk by more than the chamfer is wide.
    PiPair s(pi_config(2.), {pi_prism({Vec2d(1.5, 0), Vec2d(20, 0), Vec2d(20, 20), Vec2d(0, 20), Vec2d(0, 1.5)}, 10)},
             pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.x() < -0.99 || n.y() < -0.99 || n.z() > 0.99; }));
    CHECK(s.made() == 1);
    for (int i = 0; i < 35; ++i) {
        CAPTURE(i);
        const ExPolygons rest = pi_outline(s.painted.layer(i));
        CAPTURE(pi_pieces(rest));
        CHECK(rest.size() == 1);
    }
}

TEST_CASE("Painted inset: a sharp edge between a level top and a side that leans out", "[PaintedInset][PaintedInsetSlope]")
{
    // Seen from the side: a roof edge of 55 degrees.
    std::vector<Vec3f> points;
    for (float y : {0.f, 20.f})
        for (const Vec2d &p : {Vec2d(7, 0), Vec2d(0, 10), Vec2d(25, 10), Vec2d(25, 0)})
            points.emplace_back(float(p.x()), y, float(p.y()));
    const double depth = GENERATE(0.6, 1.5);
    CAPTURE(depth);
    PiPair s(pi_config(depth), {TriangleMesh(its_convex_hull(points))}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.x() < -0.5 || n.z() > 0.99; }));
    CHECK(s.made() == 1);
    // Three layers stay between the pocket in the top and what is cut below it.
    int deep = s.count();
    while (deep > 0 && pi_mm2(s.cut(deep - 1)) > 300.)
        --deep;
    REQUIRE(deep < s.count());
    for (int i = deep - 3; i < deep; ++i) {
        CAPTURE(i);
        CHECK(pi_mm2(intersection_ex(s.cut(i), s.cut(deep))) < 0.05);
    }
    CHECK(pi_mm2(s.cut(20)) > 20. * depth);
}

TEST_CASE("Painted inset: faces that lean out", "[PaintedInset][PaintedInsetSlope]")
{
    // 4 mm straight, 6 mm leaning out by 40 degrees, 8 mm straight above.
    const double lean = 40. * PI / 180., out = 6. * std::tan(lean);
    const double depth = GENERATE(0.6, 3.);
    CAPTURE(depth);
    std::vector<Vec3f> lower, upper;
    for (float x : {0.f, 30.f}) {
        for (const Vec2d &p : {Vec2d(8, 4), Vec2d(8 - out, 10), Vec2d(30, 10), Vec2d(30, 4)})
            lower.emplace_back(x, float(p.x()), float(p.y()));
        for (const Vec2d &p : {Vec2d(8 - out, 10), Vec2d(8 - out, 18), Vec2d(30, 18), Vec2d(30, 10)})
            upper.emplace_back(x, float(p.x()), float(p.y()));
    }
    // Three parts that touch.
    PiPair s(pi_config(depth), {pi_box(0, 8, 0, 30, 30, 4)},
             [&](Model &m) {
                 // Not to the ends, or what hangs in front of the pocket would be cut off.
                 pi_sample(*m.objects.front()->volumes[1], [&](const Vec3d &p) {
                     return std::abs(p.y() - (8. - (p.z() - 4.) * std::tan(lean))) < 0.01 && std::abs(p.x() - 15.) < 10.;
                 }, 0.05f, 0.3f);
             },
             [&](Model &m) {
                 m.objects.front()->add_volume(TriangleMesh(its_convex_hull(lower)));
                 m.objects.front()->add_volume(TriangleMesh(its_convex_hull(upper)));
             });
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i);
        const double z     = s.plain.layer(i).slice_z;
        const double width = pi_mm2(s.cut(i)) / 20.;
        if (z > 4.3 + depth * std::sin(lean) && z < 9.7)
            CHECK_THAT(width, Catch::WithinAbs(depth / std::cos(lean), 0.05));
        // Above the paint the pocket ends square to the face, not at a ceiling somewhere on the way.
        const double top = 10. + depth * std::sin(lean);
        if (z > 10.3 && z < top - 0.4)
            CHECK_THAT(width, Catch::WithinAbs((top - z) * (std::tan(lean) + 1. / std::tan(lean)), 0.12));
        if (z > top + 0.2)
            CHECK(width < 0.01);
    }
}

TEST_CASE("Painted inset: turned, scaled and mirrored parts", "[PaintedInset][PaintedInsetSlope]")
{
    const bool mirrored = GENERATE(false, true);
    const bool on_part  = GENERATE(false, true);
    CAPTURE(mirrored, on_part);
    const auto shape = [mirrored, on_part](Model &m) {
        const Vec3d scale(1.5, 0.7, 1.2), mirror(mirrored ? -1. : 1., 1., 1.);
        if (on_part) {
            m.objects.front()->volumes.front()->set_scaling_factor(scale);
            m.objects.front()->volumes.front()->set_mirror(mirror);
        } else {
            m.objects.front()->instances.front()->set_scaling_factor(scale);
            m.objects.front()->instances.front()->set_mirror(mirror);
        }
    };
    PiPair s(pi_config(0.8), {pi_box(0, 0, 0, 20, 20, 10)}, [](Model &m) {
        // A quarter of a face, so a mirrored result can be told.
        ModelVolume &v = *m.objects.front()->volumes.front();
        TriangleSelector selector(v.mesh(), 0.05f);
        selector.resample([](const Vec3f &p) {
            TriangleSelector::SampledState state;
            state.leaf_area = 0.3f;
            state.state = p.y() < -9.99f && p.x() < 0.f && std::abs(p.z()) < 3.f ? EnforcerBlockerType::INSET : EnforcerBlockerType::NONE;
            return state;
        }, 0.05f);
        v.inset_facets.set(selector);
    }, shape);
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    const ExPolygons cut = s.cut(s.count() / 2);
    REQUIRE(cut.size() == 1);
    // The depth is in mm of the print, whatever the scale.
    CHECK_THAT(unscale<double>(get_extents(cut).size().y()), Catch::WithinAbs(0.8, 0.02));
    CHECK_THAT(unscale<double>(get_extents(cut).size().x()), Catch::WithinAbs(15., 0.15));
    const coord_t middle = get_extents(pi_outline(s.plain.layer(s.count() / 2))).center().x();
    CHECK((get_extents(cut).center().x() > middle) == mirrored);
}

TEST_CASE("Painted inset: a slope with layers of different heights", "[PaintedInset][PaintedInsetSlope]")
{
    PiPair s(pi_config(0.6), {pi_wedge(45.)}, pi_paint_first(pi_facing(pi_uphill(45.))),
             [](Model &m) { m.objects.front()->layer_height_profile.set({0., 0.2, 5., 0.2, 6., 0.1, 9., 0.1, 10., 0.28, 12., 0.28}); });
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    double low = 1., high = 0.;
    for (int i = 0; i < s.count(); ++i) {
        const Layer &layer = s.plain.layer(i);
        low                = std::min(low, layer.height);
        high               = std::max(high, layer.height);
        CAPTURE(i, layer.height);
        if (layer.slice_z > 5.3 && layer.slice_z < 10.7)
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(20. * 0.6 * std::sqrt(2.), 0.6));
    }
    CHECK(high - low > 0.1);
}

TEST_CASE("Painted inset: many separate dots on a side", "[PaintedInset][PaintedInsetSlope]")
{
    PiPair s(pi_config(0.6), {pi_box(0, 0, 0, 40, 6, 20)}, [](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &p) {
            return p.y() < 0.01 && p.x() > 1. && p.x() < 39. && p.z() > 1. && p.z() < 19. &&
                std::hypot(std::fmod(p.x() - 1., 3.) - 1.5, std::fmod(p.z() - 1., 3.) - 1.5) < 1.;
        }, 0.05f, 0.3f);
    });
    // 12 whole ones in a row and a piece of the next, 6 rows.
    CHECK(s.made() == 78);
    CHECK(s.notice().empty());
    for (int row = 0; row < 6; ++row) {
        const ExPolygons cut = s.cut(int((2.5 + 3. * row) / 0.2));
        CAPTURE(row, pi_pieces(cut));
        CHECK(cut.size() == 13);
        for (const ExPolygon &dot : cut)
            CHECK_THAT(unscale<double>(get_extents(dot).size().y()), Catch::WithinAbs(0.6, 0.02));
    }
}

TEST_CASE("Painted inset: a narrow stripe on a round wall, wherever it is", "[PaintedInset][PaintedInsetSlope]")
{
    const double at = GENERATE(0., 7.5, 22.5, 45., 100., 112.5);
    CAPTURE(at);
    const double a = at * PI / 180.;
    PiPair s(pi_config(0.6), {pi_tube(64, 6.f)}, [a](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [a](const Vec3d &p) {
            // 0.6 mm wide, along the height.
            return std::hypot(p.x(), p.y()) > 14. && p.z() > 1. && p.z() < 5. && p.x() * std::cos(a) + p.y() * std::sin(a) > 0. &&
                std::abs(p.y() * std::cos(a) - p.x() * std::sin(a)) < 0.3;
        });
    });
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    CHECK_THAT(pi_mm2(s.cut(15)), Catch::WithinAbs(0.36, 0.08));
}

TEST_CASE("Painted inset: the smallest depth that is left", "[PaintedInset][PaintedInsetSlope]")
{
    PiSliced probe(pi_config(), {pi_box(0, 0, 0, 30, 5, 4)}, {});
    probe.process();
    const double lines = std::max(pi_two_lines(probe.layer(0)), pi_two_lines(probe.layer(5)));
    CAPTURE(pi_two_lines(probe.layer(0)), pi_two_lines(probe.layer(5)));
    PiPair s(pi_config(0.6), {pi_box(0, 0, 0, 30, lines + 0.08, 4)}, pi_paint_first(pi_facing(Vec3d(0, -1, 0))));
    CHECK(s.made() == 1);
    CHECK(s.notice() == "Painted insets: 1 made, 1 shallower (0.05 mm).");
}

TEST_CASE("Painted inset: supports are built for a pocket in a side", "[PaintedInset][PaintedInsetSlope]")
{
    auto config = pi_config(2.);
    const auto pocket = [](Model &m) {
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &p) { return p.y() < 0.01 && std::abs(p.x() - 15.) < 8. && std::abs(p.z() - 10.) < 5.; });
    };
    PiSliced plain(config, {pi_box(0, 0, 0, 30, 20, 20)}, pocket);
    plain.process();
    config.set_deserialize_strict({{"enable_support", 1}, {"support_type", "normal(auto)"}, {"support_threshold_angle", 45}, {"bridge_no_support", 0}});
    PiSliced s(config, {pi_box(0, 0, 0, 30, 20, 20)}, pocket);
    REQUIRE_NOTHROW(s.process());
    CHECK(s.object().painted_insets().made == 1);
    REQUIRE(s.count() == plain.count());
    for (int i = 0; i < s.count(); i += 7) {
        CAPTURE(i);
        CHECK(pi_mm2(diff_ex(pi_outline(plain.layer(i)), pi_outline(s.layer(i)))) < 0.01);
    }
    CHECK_FALSE(s.object().support_layers().empty());
}

TEST_CASE("Painted inset: pockets that seal for resin cannot close are told", "[PaintedInset][PaintedInsetSlope]")
{
    const auto paint = [](Model &m) {
        // One in the top, one in a side, one that goes over the edge between them.
        pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &p) {
            return (p.z() > 9.99 && std::hypot(p.x() - 6., p.y() - 10.) < 3.) || (p.y() < 0.01 && std::hypot(p.x() - 6., p.z() - 5.) < 2.) ||
                (((p.z() > 9.99 && p.y() < 5.) || (p.y() < 0.01 && p.z() > 6.)) && std::abs(p.x() - 20.) < 3.);
        }, 0.05f, 0.5f);
    };
    const auto notice = [&paint](const char *wells, bool on_object) {
        auto config = pi_config(0.6);
        if (!on_object)
            config.set_deserialize_strict("resin_well_mode", wells);
        PiSliced s(config, {pi_box(0, 0, 0, 30, 20, 10)}, [&](Model &m) {
            paint(m);
            if (on_object)
                m.objects.front()->config.set_key_value("resin_well_mode", new ConfigOptionEnum<ResinWellMode>(std::string(wells) == "seal" ? ResinWellMode::Seal : ResinWellMode::Off));
        });
        s.process();
        CHECK(s.object().painted_insets().made == 3);
        return pi_notice(s.object());
    };
    CHECK(notice("off", true).empty());
    CHECK(notice("seal", true) == "Painted insets: 3 made, 2 not sealed for resin (on a slope or side).");
    CHECK(notice("seal", false) == "Painted insets: 3 made, 2 not sealed for resin (on a slope or side).");
}

TEST_CASE("Painted inset: pockets are sealed or not by the setting of their part", "[PaintedInset][PaintedInsetSlope]")
{
    using Mode = ResinWellMode;
    // A pocket in a side of each of two parts, which stand apart.
    const auto unsealed = [](Mode process, std::optional<Mode> object, std::optional<Mode> first, std::optional<Mode> second) {
        auto config = pi_config(0.6);
        config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(process));
        PiSliced s(config, {pi_box(0, 0, 0, 12, 12, 6)}, [&](Model &m) {
            ModelObject &o    = *m.objects.front();
            ModelVolume &part = *o.add_volume(pi_box(20, 0, 0, 32, 12, 6));
            if (object)
                o.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(*object));
            const std::optional<Mode> own[2] = { first, second };
            for (int i = 0; i < 2; ++i) {
                pi_paint(*o.volumes[size_t(i)], [](const Vec3d &, const Vec3d &n) { return n.y() < -0.9; });
                if (own[i])
                    o.volumes[size_t(i)]->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(*own[i]));
            }
            CHECK(part.is_inset_painted());
            // A pocket in a top, which can be sealed: a plate that asks for wells and gets none does not slice.
            ModelVolume &third = *o.add_volume(pi_box(40, 0, 0, 52, 12, 6));
            pi_disc(third, Vec3d(46, 6, 6), 3.f);
            third.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Seal));
        });
        s.process();
        CHECK(s.object().painted_insets().made == 3);
        return s.object().painted_insets().unsealed;
    };
    const Mode on = GENERATE(Mode::Seal, Mode::LowerHighest, Mode::LowerBackdrop, Mode::LowerAll, Mode::Border);
    CAPTURE(int(on));
    CHECK(unsealed(Mode::Off, {}, {}, {}) == 0);
    CHECK(unsealed(on, {}, {}, {}) == 2);
    CHECK(unsealed(on, Mode::Off, {}, {}) == 0);
    CHECK(unsealed(Mode::Off, on, {}, {}) == 2);
    // The object is off, one part is not; and the other way around.
    CHECK(unsealed(Mode::Off, Mode::Off, on, {}) == 1);
    CHECK(unsealed(Mode::Off, {}, {}, on) == 1);
    CHECK(unsealed(Mode::Off, on, Mode::Off, {}) == 1);
    CHECK(unsealed(on, {}, Mode::Off, Mode::Off) == 0);
}

TEST_CASE("Painted inset: the tick box Seal for resin", "[PaintedInset][ResinWells]")
{
    using Mode    = ResinWellMode;
    using Own     = std::optional<Mode>;
    const Own none;
    // Process, object, painted parts; ticked, a part decides, something else decides.
    struct Row
    {
        Mode             process;
        Own              object;
        std::vector<Own> parts;
        bool             ticked, by_part, by_other;
    };
    const std::vector<Row> rows{
        { Mode::Off, none, {}, false, false, false },
        { Mode::Off, none, { none }, false, false, false },
        { Mode::Off, Mode::Off, { none }, false, false, false },
        { Mode::Off, Mode::Seal, { none, none }, true, false, false },
        { Mode::Off, Mode::Border, { none }, true, false, true },
        { Mode::Seal, none, { none }, true, false, true },
        { Mode::LowerAll, none, { none }, true, false, true },
        { Mode::LowerAll, Mode::Seal, { none }, true, false, false },
        { Mode::Seal, Mode::Off, { none }, false, false, false },
        { Mode::Off, Mode::Off, { Mode::Seal }, true, true, false },
        { Mode::Off, Mode::Seal, { Mode::Off }, false, true, false },
        { Mode::Off, Mode::Seal, { Mode::Off, none }, false, true, false },
        { Mode::Off, Mode::Seal, { Mode::Border, none }, true, true, false },
        { Mode::Off, none, { Mode::Seal, none }, false, true, false },
        { Mode::Seal, none, { Mode::Seal, none }, true, true, false },
    };
    for (size_t i = 0; i < rows.size(); ++i) {
        CAPTURE(i);
        const ResinWells::SealBox box = ResinWells::seal_box(rows[i].process, rows[i].object, rows[i].parts);
        CHECK(box.ticked == rows[i].ticked);
        CHECK(box.by_part == rows[i].by_part);
        CHECK(box.by_other == rows[i].by_other);
    }
    // Ticked and unticked again, the object has what it had, or an Off that keeps the process out.
    for (Mode process : { Mode::Off, Mode::Seal, Mode::LowerAll })
        for (const Own &object : { none, Own(Mode::Off) }) {
            CAPTURE(int(process), object.has_value());
            if (ResinWells::seal_box(process, object, {}).by_other)
                continue;
            const Own ticked = ResinWells::seal_box_clicked(true, process, object);
            CHECK(ticked == Mode::Seal);
            CHECK(ResinWells::seal_box(process, ticked, {}).ticked);
            CHECK(ResinWells::seal_box_clicked(false, process, object) == object);
        }
    // Ticked in an earlier session: what it replaced is not known.
    CHECK(ResinWells::seal_box_clicked(false, Mode::Off, none) == none);
    CHECK(ResinWells::seal_box_clicked(false, Mode::Seal, none) == Mode::Off);
}

TEST_CASE("Painted inset: the sketch in the Inset tool matches the slices", "[PaintedInset][PaintedInsetSlope][InsetGhost]")
{
    const double degrees = GENERATE(20., 45., 70.);
    CAPTURE(degrees);
    const auto paint = pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.1; });
    PiPair     s(pi_config(0.6), {pi_wedge(degrees)}, paint);
    const ModelVolume &v = *s.painted.model.objects.front()->volumes.front();
    TriangleSelector   selector(v.mesh());
    selector.deserialize(v.inset_facets.get_data(), false);
    PaintedInset::Ghost ghost;
    ghost.add(selector, v.mesh().its, s.painted.object().trafo_centered() * v.get_matrix());
    ghost.set_depth(0.6, 0.6);
    for (int i = 22; i < s.count(); i += 3) {
        CAPTURE(i);
        Transform3d level = Transform3d::Identity();
        level.pretranslate(Vec3d(0., 0., -s.plain.layer(i).slice_z));
        const ExPolygons sketch = union_ex(ghost.section(level)), cut = s.cut(i);
        CHECK(pi_mm2(diff_ex(sketch, cut)) < 0.05 * pi_mm2(cut) + 0.5);
        CHECK(pi_mm2(diff_ex(cut, sketch)) < 0.05 * pi_mm2(cut) + 0.5);
    }
}

TEST_CASE("Painted inset: a gentle run-in and the sharp lip at its end", "[PaintedInset][PaintedInsetSlope][PaintedInsetEdges]")
{
    // A kicker ramp with an upright back, painted in one stroke. The run-in looks almost straight up, only the lip looks away from
    // the back.
    const bool   wall  = GENERATE(false, true);
    const double run   = GENERATE(3., 12.);
    const double lip   = GENERATE(30., 45.);
    const double depth = GENERATE(0.6, 1.);
    const double turn  = GENERATE(0., 37.);
    CAPTURE(wall, run, lip, depth, turn);
    const auto           rad = [](double degrees) { return degrees * PI / 180.; };
    const double         x   = 60. + 8. * std::cos(rad(lip)), rise = 3. + 60. * std::tan(rad(run));
    const double         top = rise + 8. * std::sin(rad(lip));
    indexed_triangle_set its;
    for (float y : {0.f, 20.f})
        // The fan starts at the foot of the back, which sees all of the outline.
        for (const Vec2d &p : {Vec2d(x, 0), Vec2d(x, top), Vec2d(60., rise), Vec2d(0, 3), Vec2d(0, 0)})
            its.vertices.emplace_back(float(p.x()), y, float(p.y()));
    for (int k = 1; k < 4; ++k) {
        its.indices.emplace_back(0, k, k + 1);
        its.indices.emplace_back(5, 5 + k + 1, 5 + k);
    }
    for (int k = 0; k < 5; ++k) {
        const int next = (k + 1) % 5;
        its.indices.emplace_back(next, k, 5 + k);
        its.indices.emplace_back(next, 5 + k, 5 + next);
    }
    TriangleMesh mesh(its);
    REQUIRE(mesh.volume() > 0.);
    PiPair s(pi_config(depth, wall), {mesh}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.y()) < 0.01 && (n.z() > 0.5 || n.x() > 0.99); }),
             [turn, rad](Model &m) { m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., rad(turn))); });
    CHECK(s.made() == 1);
    size_t top_layer = 0;
    for (int i = 0; i < s.count(); ++i) {
        // Put together again from its tops, bottoms and insides a layer would have seams.
        const ExPolygons &rest = s.painted.layer(i).lslices;
        CAPTURE(i, pi_pieces(s.plain.layer(i).lslices), pi_pieces(rest));
        CHECK(s.only_less(i));
        for (const ExPolygon &piece : rest) {
            if (pi_mm2({ piece }) < 0.5)
                continue;
            top_layer = size_t(i);
            // It stands on the layer below, with most of what it stood on before.
            if (i > 0)
                CHECK(pi_mm2(intersection_ex(ExPolygons{ piece }, s.painted.layer(i - 1).lslices)) > 0.5 * pi_mm2({ piece }));
        }
    }
    // Only the top of the lip goes down.
    CHECK(s.painted.layer(int(top_layer)).slice_z > rise);
}

TEST_CASE("Painted inset: two painted sides move an edge in", "[PaintedInset][PaintedInsetSlope][PaintedInsetEdges]")
{
    // Two faces of a skewed box, on both sides of its sharp edge, and nothing near behind them.
    const double degrees = GENERATE(75., 80., 85., 90.);
    const double depth   = GENERATE(0.6, 2.);
    const double turn    = GENERATE(0., 20.);
    CAPTURE(degrees, depth, turn);
    const double a = degrees * PI / 180.;
    const Vec2d  along(20. * std::cos(a), 20. * std::sin(a));
    const auto   turned = [turn](Model &m) { m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., turn * PI / 180.)); };
    PiPair       s(pi_config(depth), {pi_prism({Vec2d(0, 0), Vec2d(20, 0), Vec2d(20. + along.x(), along.y()), along}, 6)},
                   pi_paint_first([a](const Vec3d &, const Vec3d &n) { return n.y() < -0.99 || n.dot(Vec3d(-std::sin(a), std::cos(a), 0.)) > 0.99; }), turned);
    CHECK(s.made() == 1);
    CHECK(s.notice().empty());
    const double side = 20. - depth / std::sin(a);
    for (int i = 0; i < s.count(); ++i) {
        CAPTURE(i, pi_pieces(pi_outline(s.painted.layer(i))));
        CHECK(pi_outline(s.painted.layer(i)).size() == 1);
        CHECK_THAT(pi_mm2(pi_outline(s.painted.layer(i))), Catch::WithinAbs(side * side * std::sin(a), 0.6));
    }
}

// ---- Depth slots: areas painted with different depths.

namespace {

// Paint by position with a slot for each spot, 0 for none.
void pi_sample_slots(ModelVolume &volume, const std::function<int(const Vec3d &)> &slot, float step = 0.05f, float piece = 0.3f)
{
    TriangleSelector  selector(volume.mesh(), step);
    const Transform3d to_object = volume.get_matrix();
    selector.resample([&slot, to_object, piece](const Vec3f &local) {
        TriangleSelector::SampledState state;
        state.leaf_area = piece;
        state.state     = EnforcerBlockerType(slot(to_object * local.cast<double>()));
        return state;
    }, step);
    volume.inset_facets.set(selector);
}

DynamicPrintConfig pi_depths(double first, double second, bool edge_wall, double third = 0., double fourth = 0.)
{
    DynamicPrintConfig config = pi_config(first, edge_wall);
    config.set_key_value("inset_depth_2", new ConfigOptionFloat(second));
    config.set_key_value("inset_depth_3", new ConfigOptionFloat(third));
    config.set_key_value("inset_depth_4", new ConfigOptionFloat(fourth));
    return config;
}

// Only on model triangles that pass.
std::function<void(Model &)> pi_slots_on(const FaceAt &where, const std::function<int(const Vec3d &)> &slot)
{
    return [where, slot](Model &model) {
        ModelVolume &volume = *model.objects.front()->volumes.front();
        pi_sample_slots(volume, slot);
        // Off again on the other triangles.
        pi_paint(volume, [&where](const Vec3d &c, const Vec3d &n) { return !where(c, n); }, &ModelVolume::inset_facets, EnforcerBlockerType::NONE);
    };
}

} // namespace

TEST_CASE("Painted inset: two depths side by side leave nothing between them", "[PaintedInset][PaintedInsetSlots]")
{
    const int  shape   = GENERATE(0, 1, 2, 3, 4);
    const int  pattern = GENERATE(0, 1, 2, 3);
    const bool wall    = GENERATE(false, true);
    CAPTURE(shape, pattern, wall);
    constexpr double SHALLOW = 0.6, DEEP = 1.4;
    // A level top, a gentle and a steep slope, an upright side and a round top.
    const TriangleMesh mesh  = shape == 0 ? pi_box(0, 0, 0, 30, 20, 5) : shape == 1 ? pi_wedge(20.) : shape == 2 ? pi_wedge(60.) :
                               shape == 3 ? pi_box(0, 0, 0, 30, 20, 12) : make_sphere(9., PI / 36.);
    const FaceAt       where = shape == 0 ? pi_top(5.) : shape == 1 ? pi_facing(pi_uphill(20.)) : shape == 2 ? pi_facing(pi_uphill(60.)) :
                               shape == 3 ? pi_facing(Vec3d(0, -1, 0)) : FaceAt([](const Vec3d &, const Vec3d &n) { return n.z() > 0.3; });
    const auto slot = [pattern, shape](const Vec3d &p) {
        // Along the slope, or along the side and up.
        const double u = shape == 1 || shape == 2 ? p.y() - 10. : shape == 4 ? p.x() : p.x() - 15., v = shape == 0 || shape == 4 ? p.y() - 3. : p.z() - 6.;
        switch (pattern) {
        case 0: return u + 0.3 * v < 0. ? 1 : 2;                                // a slanted border
        case 1: return Vec2d(u, v).norm() < 1.2 ? 2 : 1;                        // a small spot in the middle
        case 2: return int(std::floor(u / 1.7 + 100.)) % 2 == 0 ? 1 : 2;        // stripes
        default: return std::abs(u + 0.5 * std::sin(3. * v)) < 0.12 ? 1 : 2;    // a hair of the shallow one
        }
    };
    PiPair mixed(pi_depths(SHALLOW, DEEP, wall), {mesh}, pi_slots_on(where, slot));
    PiPair shallow(pi_config(SHALLOW, wall), {mesh}, pi_slots_on(where, [](const Vec3d &) { return 1; }));
    PiPair deep(pi_config(DEEP, wall), {mesh}, pi_slots_on(where, [](const Vec3d &) { return 1; }));
    CHECK(shallow.notice().empty());
    CHECK(deep.notice().empty());
    CHECK(mixed.notice().empty());
    // One inset, however many depths.
    CHECK(mixed.made() == 1);
    double volume = 0., least = 0., most = 0.;
    for (int i = 0; i < mixed.count(); ++i) {
        const ExPolygons cut = mixed.cut(i), low = shallow.cut(i), high = deep.cut(i);
        CAPTURE(i, pi_pieces(cut), pi_pieces(low), pi_pieces(high));
        // All of it is gone to the lesser depth, border and all, and nothing beyond the greater one.
        CHECK(pi_mm2(opening_ex(diff_ex(low, cut), scaled<float>(0.02))) < 0.02);
        CHECK(pi_mm2(opening_ex(diff_ex(cut, high), scaled<float>(0.03))) < 0.02);
        CHECK(mixed.only_less(i));
        volume += pi_mm2(cut);
        least += pi_mm2(low);
        most += pi_mm2(high);
    }
    CAPTURE(volume, least, most);
    if (pattern == 0 || pattern == 2) {
        CHECK(volume > least + 0.3 * (most - least));
        CHECK(volume < least + 0.7 * (most - least));
    } else if (pattern == 1)
        CHECK(volume > least + 0.7 * PI * 1.2 * 1.2 * (DEEP - SHALLOW) / 0.2);
    else
        // Narrower than a line: it goes with what is around it.
        CHECK(volume > most - 0.02 * (most - least));
}

TEST_CASE("Painted inset: pockets of different depths in faces that look away from each other", "[PaintedInset][PaintedInsetSlots]")
{
    const std::pair<double, double> depths = GENERATE(std::make_pair(0.6, 1.2), std::make_pair(2., 0.3), std::make_pair(1., 1.));
    const double                    turned = GENERATE(0., 20., 37.);
    CAPTURE(depths.first, depths.second, turned);
    const auto config = pi_depths(depths.first, depths.second, false);
    const auto turn   = [turned](Model &m) { m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., turned * PI / 180.)); };
    // Every second side with the other depth, or by position.
    const auto by_side = [](const FaceAt &where, const std::function<int(const Vec3d &, const Vec3d &)> &slot) {
        return [where, slot](Model &m) {
            for (int s : {1, 2})
                pi_paint(*m.objects.front()->volumes.front(), [&](const Vec3d &c, const Vec3d &n) { return where(c, n) && slot(c, n) == s; },
                         &ModelVolume::inset_facets, EnforcerBlockerType(s));
        };
    };
    const auto upright = [](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01; };
    SECTION("a wall that gets thinner")
    {
        const double taper = GENERATE(0., 3., 10., 30.);
        const double thin  = GENERATE(1.2, 1.6, 2.6);
        CAPTURE(taper, thin);
        const double thick = thin + 2. * 20. * std::tan(0.5 * taper * PI / 180.);
        const bool   around = GENERATE(false, true); // joined around its thin end, or two separate areas
        CAPTURE(around);
        PiPair s(config, {pi_prism({Vec2d(0, -0.5 * thick), Vec2d(20, -0.5 * thin), Vec2d(20, 0.5 * thin), Vec2d(0, 0.5 * thick)}, 4)},
                 by_side([around](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01 && n.x() > -0.9 && (around || n.x() < 0.9); },
                         [](const Vec3d &, const Vec3d &n) { return n.y() > 0. ? 1 : 2; }), turn);
        CHECK(s.made() >= 1);
        pi_check_solid(s);
    }
    SECTION("sharp wedges")
    {
        const double angle = GENERATE(15., 30., 60.);
        CAPTURE(angle);
        const double half = 12. * std::tan(0.5 * angle * PI / 180.);
        PiPair s(config, {pi_prism({Vec2d(0, 0), Vec2d(12, -half), Vec2d(12, half)}, 4)},
                 by_side([](const Vec3d &, const Vec3d &n) { return std::abs(n.z()) < 0.01 && n.x() < 0.9; }, [](const Vec3d &, const Vec3d &n) { return n.y() > 0. ? 1 : 2; }),
                 turn);
        CHECK(s.made() == 1);
        pi_check_solid(s);
    }
    SECTION("posts painted all around")
    {
        const int    n      = GENERATE(3, 4, 5, 6);
        const double radius = GENERATE(1.5, 2.5, 6.);
        CAPTURE(n, radius);
        PiPair s(config, {pi_prism(pi_polygon(n, radius), 4)}, by_side(upright, [](const Vec3d &, const Vec3d &n) { return n.y() + 0.01 > 0. ? 1 : 2; }), turn);
        CHECK(s.made() == 1);
        pi_check_solid(s, 0.05);
    }
}

TEST_CASE("Painted inset: a depth that does not fit holds back only its own areas", "[PaintedInset][PaintedInsetSlots]")
{
    // A thin half and a thick one, one painted face over both.
    TriangleMesh mesh = pi_box(0, 0, 0, 15, 1.6, 12);
    mesh.merge(pi_box(15, 0, 0, 30, 8, 12));
    indexed_triangle_set its = mesh.its;
    its_merge_vertices(its);
    const auto front = pi_facing(Vec3d(0, -1, 0));
    const auto depth_at = [](const PiPair &s, double x) {
        const ExPolygons rest = pi_outline(s.painted.layer(30));
        const BoundingBox all = get_extents(pi_outline(s.plain.layer(30)));
        const coord_t    from = all.min.x() + scaled<coord_t>(x);
        ExPolygons       strip = intersection_ex(rest, ExPolygons{ExPolygon({Point(from, all.min.y()), Point(from + scaled<coord_t>(1.), all.min.y()),
                                                                             Point(from + scaled<coord_t>(1.), all.max.y()), Point(from, all.max.y())})});
        REQUIRE_FALSE(strip.empty());
        return unscale<double>(get_extents(strip).min.y() - all.min.y());
    };
    SECTION("the deep one has room")
    {
        // The deep pocket starts a wall and more past the thin half: next to it it would cut that off.
        PiPair s(pi_depths(1.2, 3., false), {TriangleMesh(its)}, pi_slots_on(front, [](const Vec3d &p) { return p.x() < 19. ? 1 : 2; }));
        CHECK(s.made() == 1);
        CHECK(s.notice().find("1 shallower (0.") != std::string::npos);
        CHECK(depth_at(s, 5.) < 0.85);
        CHECK_THAT(depth_at(s, 24.), Catch::WithinAbs(3., 0.05));
    }
    SECTION("the deep one has not")
    {
        PiPair s(pi_depths(0.4, 3., false), {TriangleMesh(its)}, pi_slots_on(front, [](const Vec3d &p) { return p.x() < 15. ? 2 : 1; }));
        CHECK(s.made() == 1);
        CHECK_THAT(depth_at(s, 24.), Catch::WithinAbs(0.4, 0.05));
        CHECK(depth_at(s, 5.) < 0.85);
        CHECK(depth_at(s, 5.) > 0.4);
    }
}

TEST_CASE("Painted inset: one stroke over an edge, the top and the side with depths of their own", "[PaintedInset][PaintedInsetSlots]")
{
    const std::pair<double, double> depths = GENERATE(std::make_pair(0.6, 1.4), std::make_pair(1.4, 0.6), std::make_pair(0.2, 2.));
    const auto [on_top, on_side]           = depths;
    CAPTURE(on_top, on_side);
    const auto paint = [](const FaceAt &side) {
        return [side](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), [](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; });
            pi_paint(*m.objects.front()->volumes.front(), side, &ModelVolume::inset_facets, EnforcerBlockerType(2));
        };
    };
    const int layers = int(std::lround(on_top / 0.2));
    SECTION("an upright side, no wall: the edge moves in by the one and down by the other")
    {
        PiPair s(pi_depths(on_top, on_side, false), {pi_box(0, 0, 0, 30, 20, 10)}, paint(pi_facing(Vec3d(1, 0, 0))));
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        for (int i = 0; i < 50; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(pi_outline(s.painted.layer(i))), Catch::WithinAbs(i < 50 - layers ? (30. - on_side) * 20. : 0., 0.3));
        }
    }
    SECTION("an upright side, with the wall")
    {
        PiPair s(pi_depths(on_top, on_side, true), {pi_box(0, 0, 0, 30, 20, 10)}, paint(pi_facing(Vec3d(1, 0, 0))));
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        const double wall = pi_two_lines(s.plain.layer(20));
        for (int i = 50 - layers; i < 50; ++i) {
            CAPTURE(i);
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs((30. - 2. * wall) * (20. - 2. * wall), 1.));
        }
        // Three layers of floor below the pocket in the top.
        for (int i = 5; i < 50 - layers - 3; ++i) {
            CAPTURE(i);
            // Near the top the side keeps its wall, and that of the pocket behind it.
            if (i < 38)
                CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(on_side * (20. - 2. * wall), 0.15));
            CHECK(pi_mm2(s.cut(i)) < on_side * (20. - 2. * wall) + 0.15);
        }
    }
    SECTION("a slope of 45 degrees")
    {
        PiPair s(pi_depths(on_top, on_side, false), {pi_wedge(45.)}, paint(pi_facing(pi_uphill(45.))));
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        REQUIRE(s.count() == 60);
        for (int i = 0; i < 60; ++i) {
            CAPTURE(i);
            if (i >= 60 - layers)
                CHECK(pi_outline(s.painted.layer(i)).empty());
            // From 4 mm up. The pocket ends at right angles to the slope, so below the edge it is only twice as wide as the layer is deep:
            // what lies further in is below the top, and goes down by the depth of that.
            else if (i >= 35)
                CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(20. * std::min(on_side * std::sqrt(2.), 2. * (11.9 - 0.2 * i)), 0.6));
        }
    }
}

TEST_CASE("Painted inset: a flat top where one depth has no room and the other has", "[PaintedInset][PaintedInsetSlots]")
{
    // The left half is hollow: 1 mm of plastic on a cavity, so a pocket there can go two layers down.
    const bool first_is_left = GENERATE(true, false);
    const bool wall          = GENERATE(true, false);
    CAPTURE(first_is_left, wall);
    constexpr double LEFT = 1.4, RIGHT = 1.;
    const auto       hollow = [](Model &m) { m.objects.front()->add_volume(pi_box(3, 3, -1, 12, 17, 2), ModelVolumeType::NEGATIVE_VOLUME); };
    PiPair s(first_is_left ? pi_depths(LEFT, RIGHT, wall) : pi_depths(RIGHT, LEFT, wall), {pi_plate()},
             pi_slots_on(pi_top(3.), [first_is_left](const Vec3d &p) { return (p.x() < 15.) == first_is_left ? 1 : 2; }), hollow);
    CHECK(s.made() == 1);
    CHECK(s.notice() == "Painted insets: 1 made, 1 shallower (0.4 mm).");
    const double rim = wall ? pi_two_lines(s.plain.layer(14)) : 0.;
    for (int i = 0; i < 15; ++i) {
        CAPTURE(i);
        CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs((i >= 13 ? 30. - 2. * rim : i >= 10 ? 15. - rim : 0.) * (20. - 2. * rim), 1.));
    }
}

TEST_CASE("Painted inset: two depths in layers of different heights", "[PaintedInset][PaintedInsetSlots]")
{
    const std::pair<double, double> depths = GENERATE(std::make_pair(0.5, 1.2), std::make_pair(1.2, 0.5));
    CAPTURE(depths.first, depths.second);
    // The top 0.8 mm in thin layers, a thick band further down.
    const auto profile = [](Model &m) { m.objects.front()->layer_height_profile.set({0., 0.2, 4., 0.2, 5., 0.28, 7., 0.28, 8., 0.2, 9.1, 0.2, 9.2, 0.1, 10., 0.1}); };
    const auto left    = [](const Vec3d &p) { return p.x() < 15. ? 1 : 2; };
    SECTION("in a top each goes to the nearest total")
    {
        PiPair s(pi_depths(depths.first, depths.second, false), {pi_box(0, 0, 0, 30, 20, 10)}, pi_slots_on(pi_top(10.), left), profile);
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        double mm[2] = {0., 0.}, thickest = 0., thinnest = 1.;
        for (int i = s.count(); i-- > 0;) {
            const ExPolygons cut = s.cut(i);
            if (cut.empty())
                break;
            thickest = std::max(thickest, s.plain.layer(i).height);
            thinnest = std::min(thinnest, s.plain.layer(i).height);
            // 300 mm2 for one half, 600 for both.
            for (int side = 0; side < 2; ++side)
                if (pi_mm2(cut) > 500. || (depths.first > depths.second) == (side == 0))
                    mm[side] += s.plain.layer(i).height;
        }
        CAPTURE(thinnest, thickest);
        CHECK(thickest - thinnest > 0.04);
        CHECK_THAT(mm[0], Catch::WithinAbs(depths.first, 0.5 * thickest + 1e-3));
        CHECK_THAT(mm[1], Catch::WithinAbs(depths.second, 0.5 * thickest + 1e-3));
    }
    SECTION("in a side each is exact in every layer")
    {
        PiPair s(pi_depths(depths.first, depths.second, false), {pi_box(0, 0, 0, 30, 20, 10)}, pi_slots_on(pi_facing(Vec3d(0, -1, 0)), left), profile);
        CHECK(s.made() == 1);
        CHECK(s.notice().empty());
        for (int i = 4; i + 1 < s.count(); ++i) {
            CAPTURE(i, s.plain.layer(i).height);
            CHECK_THAT(pi_mm2(s.cut(i)), Catch::WithinAbs(15. * (depths.first + depths.second), 0.4));
            CHECK_THAT(unscale<double>(get_extents(s.cut(i)).size().y()), Catch::WithinAbs(std::max(depths.first, depths.second), 0.03));
        }
    }
}

TEST_CASE("Painted inset: a pocket with two depths is sealed all around, on every layer", "[PaintedInset][PaintedInsetSlots][ResinWells]")
{
    const char *generator  = GENERATE("classic", "arachne");
    const bool  deep_first = GENERATE(false, true);
    CAPTURE(generator, deep_first);
    auto config = deep_first ? pi_depths(1.2, 0.6, false) : pi_depths(0.6, 1.2, false);
    // Shells that would not close it by themselves.
    config.set_deserialize_strict({{"resin_well_mode", "seal"}, {"top_shell_layers", 1}, {"wall_loops", 1}, {"wall_generator", generator}});
    PiSliced s(config, {pi_plate()}, pi_slots_on(pi_top(3.), [deep_first](const Vec3d &p) {
        // 4 mm off the edge of the plate; the right half is the deep one.
        return p.x() < 4. || p.x() > 26. || p.y() < 4. || p.y() > 16. ? 0 : (p.x() > 15.) == deep_first ? 1 : 2;
    }));
    s.process();
    CHECK(s.object().painted_insets().made == 1);
    CHECK(s.object().painted_insets().unsealed == 0);
    REQUIRE(s.object().resin_wells().made == 1);
    const ExPolygons both = pi_missing(s, 14), deep = pi_missing(s, 10);
    CHECK_THAT(pi_mm2(both), Catch::WithinAbs(22. * 12., 1.));
    CHECK_THAT(pi_mm2(deep), Catch::WithinAbs(11. * 12., 1.));
    for (int i = 9; i < 15; ++i) {
        CAPTURE(i);
        const ExPolygons pocket = pi_missing(s, i);
        CHECK_THAT(pi_mm2(s.layer(i).resin_wells), Catch::WithinRel(pi_mm2(pocket), 0.02));
        // Two lines all around, also where the wall is the edge of the shallow floor.
        const LayerRegion &region = *s.layer(i).get_region(0);
        Polygons           lines;
        size_t             around = 0;
        for (const ExtrusionEntity *e : region.perimeters.flatten().entities) {
            e->polygons_covered_by_width(lines, 0.f);
            around += e->is_loop() && get_extents(e->as_polylines()).size().x() < scaled(26.) ? 1 : 0;
        }
        CHECK(around == 2);
        const double     wall = pi_two_lines(s.layer(i));
        const ExPolygons ring = diff_ex(offset_ex(pocket, scaled<float>(wall - 0.05)), pocket);
        CHECK(pi_mm2(diff_ex(ring, union_ex(lines))) < 0.05 * pi_mm2(ring));
    }
    // Three solid layers below each half.
    const auto solid = [&s](int i, const ExPolygons &where) {
        double area = 0.;
        for (const Surface &surface : s.layer(i).get_region(0)->fill_surfaces.surfaces)
            if (surface.is_solid())
                area += pi_mm2(intersection_ex(ExPolygons{surface.expolygon}, where));
        return area;
    };
    const ExPolygons below_deep = offset_ex(deep, -scaled<float>(1.5)), below_shallow = offset_ex(diff_ex(both, deep), -scaled<float>(1.5));
    for (int k = 0; k < 3; ++k) {
        CAPTURE(k);
        CHECK_THAT(solid(6 + k, below_deep), Catch::WithinRel(pi_mm2(below_deep), 0.01));
        CHECK_THAT(solid(9 + k, below_shallow), Catch::WithinRel(pi_mm2(below_shallow), 0.01));
    }
}

TEST_CASE("Painted inset: a modifier that asks for wells over a painted side", "[PaintedInset][PaintedInsetSlope][ResinWells]")
{
    using Mode = ResinWellMode;
    // The part itself is off. The modifier covers some of the pocket in its side, or another corner of the part.
    const bool over_it = GENERATE(true, false);
    CAPTURE(over_it);
    PiSliced s(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 6)}, [over_it](Model &m) {
        ModelObject &o = *m.objects.front();
        pi_paint(*o.volumes.front(), [](const Vec3d &, const Vec3d &n) { return n.y() < -0.9; });
        ModelVolume &modifier = *o.add_volume(over_it ? pi_box(10, -1, 1, 20, 5, 5) : pi_box(10, 10, 1, 20, 21, 5), ModelVolumeType::PARAMETER_MODIFIER);
        modifier.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Seal));
        // A pocket that can be sealed: a plate that asks for wells and gets none does not slice.
        ModelVolume &other = *o.add_volume(pi_box(40, 0, 0, 52, 12, 6));
        pi_disc(other, Vec3d(46, 6, 6), 3.f);
        other.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Seal));
        // Or the modifier would share its region.
        other.config.set_key_value("wall_loops", new ConfigOptionInt(4));
    });
    s.process();
    CHECK(s.object().painted_insets().made == 2);
    CHECK(s.object().painted_insets().unsealed == (over_it ? 1 : 0));
}

TEST_CASE("Painted inset: slots without a depth of their own, and what counts", "[PaintedInset][PaintedInsetSlots]")
{
    const auto halves = [](int left, int right) {
        return pi_slots_on(pi_top(3.), [left, right](const Vec3d &p) { return p.x() < 15. ? left : right; });
    };
    SECTION("0 is the depth of the first")
    {
        const int other = GENERATE(2, 3, 4);
        CAPTURE(other);
        PiPair one(pi_config(0.6, true), {pi_plate()}, halves(1, 1)), two(pi_config(0.6, true), {pi_plate()}, halves(1, other)),
            alone(pi_config(0.6, true), {pi_plate()}, halves(other, other));
        CHECK(two.made() == 1);
        for (int i = 0; i < one.count(); ++i) {
            CAPTURE(i);
            const ExPolygons expected = pi_outline(one.painted.layer(i));
            CHECK(pi_outline(alone.painted.layer(i)) == expected);
            CHECK(pi_mm2(diff_ex(expected, pi_outline(two.painted.layer(i)))) < 0.05);
            CHECK(pi_mm2(diff_ex(pi_outline(two.painted.layer(i)), expected)) < 0.05);
        }
    }
    SECTION("all four")
    {
        PiSliced s(pi_depths(0.2, 0.4, false, 1., 1.4), {pi_plate()},
                   pi_slots_on(pi_top(3.), [](const Vec3d &p) { return 1 + std::min(3, int(p.x() / 7.5)); }));
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        const std::vector<std::pair<int, double>> left{{15, 0.}, {14, 0.}, {13, 7.5}, {12, 15.}, {11, 15.}, {10, 15.}, {9, 22.5}, {8, 22.5}, {7, 30.}, {6, 30.}};
        for (const auto &[layer, width] : left)
            if (layer < s.count()) {
                CAPTURE(layer);
                CHECK_THAT(pi_mm2(pi_outline(s.layer(layer))), Catch::WithinAbs(20. * width, 1.));
            }
    }
    SECTION("two areas that do not touch are two insets")
    {
        PiPair s(pi_depths(0.6, 1., false), {pi_plate()}, pi_slots_on(pi_top(3.), [](const Vec3d &p) { return p.x() < 10. ? 1 : p.x() > 20. ? 2 : 0; }));
        CHECK(s.made() == 2);
    }
    SECTION("an underside painted with two is one")
    {
        PiSliced s(pi_depths(0.6, 1., false), {pi_plate()}, [](Model &m) {
            pi_sample_slots(*m.objects.front()->volumes.front(), [](const Vec3d &p) { return p.z() > 2.99 ? 1 : p.z() < 0.01 ? (p.x() < 15. ? 1 : 2) : 0; });
        });
        s.process();
        CHECK(s.object().painted_insets().underside == 1);
    }
    SECTION("resin wells close a stepped pocket")
    {
        auto config = pi_depths(0.6, 1.2, true);
        config.set_deserialize_strict({{"resin_well_mode", "seal"}});
        PiSliced s(config, {pi_plate()}, halves(1, 2));
        s.process();
        CHECK(s.object().painted_insets().made == 1);
        CHECK(s.object().painted_insets().unsealed == 0);
        CHECK(s.object().resin_wells().made == 1);
        CHECK(s.object().resin_wells().drained == 0);
    }
}

TEST_CASE("Painted inset: changing one depth slices again", "[PaintedInset][PaintedInsetSlots]")
{
    PiSliced s(pi_depths(0.6, 1., false), {pi_plate()}, {});
    s.process();
    // Without paint they do nothing.
    s.config.set_key_value("inset_depth_2", new ConfigOptionFloat(1.2));
    s.print.apply(s.model, s.config);
    CHECK(s.object().is_step_done(posSlice));
    pi_slots_on(pi_top(3.), [](const Vec3d &p) { return p.x() < 15. ? 1 : 2; })(s.model);
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    CHECK(pi_deep(s) == 6);
    for (const char *key : {"inset_depth_2", "inset_depth_3", "inset_depth_4"}) {
        CAPTURE(key);
        s.model.objects.front()->config.set_key_value(key, new ConfigOptionFloat(0.8));
        s.print.apply(s.model, s.config);
        CHECK_FALSE(s.object().is_step_done(posSlice));
        s.process();
        CHECK(pi_deep(s) == 4);
    }
}

TEST_CASE("Painted inset: a new depth changes the areas painted with it, and only those", "[PaintedInset][PaintedInsetSlots]")
{
    // A quarter of the top for each.
    PiSliced s(pi_depths(0.4, 0.4, false, 0.4, 0.4), {pi_plate()}, pi_slots_on(pi_top(3.), [](const Vec3d &p) { return 1 + std::min(3, int(p.x() / 7.5)); }));
    s.process();
    const auto deep = [&s](int slot) {
        Polygon middle{Point::new_scale(7.5 * slot - 5., 8), Point::new_scale(7.5 * slot - 2.5, 8), Point::new_scale(7.5 * slot - 2.5, 12), Point::new_scale(7.5 * slot - 5., 12)};
        middle.translate(-s.object().center_offset());
        int layers = 0;
        for (int i = s.count(); i-- > 0 && intersection_ex(ExPolygons{ExPolygon(middle)}, pi_outline(s.layer(i))).empty();)
            ++layers;
        return layers;
    };
    std::array<int, 4> expected{2, 2, 2, 2};
    const auto         check = [&deep, &expected]() {
        for (int slot = 1; slot <= 4; ++slot) {
            CAPTURE(slot);
            CHECK(deep(slot) == expected[size_t(slot - 1)]);
        }
    };
    check();
    const std::array<const char *, 4> keys{"inset_depth", "inset_depth_2", "inset_depth_3", "inset_depth_4"};
    for (size_t k = keys.size(); k-- > 0;) {
        CAPTURE(keys[k]);
        s.model.objects.front()->config.set_key_value(keys[k], new ConfigOptionFloat(1. + 0.2 * double(k)));
        s.print.apply(s.model, s.config);
        CHECK_FALSE(s.object().is_step_done(posSlice));
        s.process();
        expected[k] = 5 + int(k);
        check();
    }
}


// How long the step takes on paint as fine as the brush leaves it: [PaintedInsetSpeed], run by hand.
TEST_CASE("Painted inset: speed on finely painted round faces", "[.][PaintedInsetSpeed]")
{
    const double radius = GENERATE(2., 6., 12.);
    const bool   wall   = GENERATE(false, true);
    TriangleMesh ball   = make_sphere(20., PI / 90.);
    const auto   timed  = [&](bool paint) {
        PiSliced s(pi_config(0.6, wall), {ball}, [&](Model &m) {
            if (paint)
                pi_sample(*m.objects.front()->volumes.front(), [radius](const Vec3d &p) { return p.x() > 0. && std::hypot(p.y(), p.z() - 5.) < radius; });
        });
        size_t triangles = 0;
        if (paint) {
            const ModelVolume &v = *s.model.objects.front()->volumes.front();
            triangles            = v.inset_facets.get_facets_strict(v, EnforcerBlockerType::INSET).indices.size();
        }
        const auto start = std::chrono::steady_clock::now();
        s.process();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        CHECK(s.object().painted_insets().made == (paint ? 1 : 0));
        return std::make_pair(seconds, triangles);
    };
    const auto plain = timed(false), painted = timed(true);
    WARN("radius " << radius << " mm, wall " << wall << ": " << painted.second << " painted triangles, " << painted.first << " s, " << plain.first << " s without paint");
}

TEST_CASE("Painted inset: thousands of dabs of a second depth", "[.][PaintedInsetSpeed][PaintedInsetDabs]")
{
    const bool deeper = GENERATE(true, false);
    PiSliced s(deeper ? pi_depths(0.6, 1.2, true) : pi_depths(1.2, 0.6, true), {pi_box(0, 0, 0, 100, 100, 6)},
               pi_slots_on(pi_top(6.), [](const Vec3d &p) { return std::hypot(std::remainder(p.x(), 2.2), std::remainder(p.y(), 2.2)) < 0.8 ? 2 : 1; }));
    const auto start = std::chrono::steady_clock::now();
    s.process();
    WARN("dabs " << (deeper ? "deeper" : "shallower") << " than what is around them: " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()
                 << " s, made " << s.object().painted_insets().made);
}

TEST_CASE("Painted inset: four depths around a part that is too thin for any", "[.][PaintedInsetSpeed][PaintedInsetHeld]")
{
    // A thin wall, or a thin tube with paint outside and inside.
    const int shape = GENERATE(0, 1);
    CAPTURE(shape);
    PiSliced s(pi_depths(1.6, 2., true, 2.6, 3.), {shape == 0 ? pi_box(0, 0, 0, 60, 1.6, 20) : pi_tube(90, 8.f, 12.f)}, [shape](Model &m) {
        pi_sample_slots(*m.objects.front()->volumes.front(), [shape](const Vec3d &p) {
            const double r = std::hypot(p.x(), p.y());
            if (shape == 0)
                return p.y() < 0.01 ? 1 + std::min(3, int(p.x() / 15.)) : 0;
            return p.z() < 1. || p.z() > 7. || (r > 12.2 && r < 14.8) ? 0 : 1 + std::min(3, int((std::atan2(p.y(), p.x()) + PI) / (0.5 * PI)));
        });
    });
    const auto start = std::chrono::steady_clock::now();
    s.process();
    WARN("shape " << shape << ": " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s, " << pi_notice(s.object()));
}

// For the memory it takes, run one at a time: [PaintedInsetLarge].
TEST_CASE("Painted inset: a large painted area", "[.][PaintedInsetSpeed][PaintedInsetLarge]")
{
    // None, half of the ball, all of it but the bottom.
    const int paint = GENERATE(0, 1, 2);
    TriangleMesh ball = make_sphere(20., PI / 400.);
    PiSliced s(pi_config(0.6, true), {ball}, [paint](Model &m) {
        if (paint == 2)
            pi_paint(*m.objects.front()->volumes.front(), [](const Vec3d &, const Vec3d &n) { return n.z() > -0.9; });
        else if (paint == 1)
            pi_paint(*m.objects.front()->volumes.front(), [](const Vec3d &c, const Vec3d &n) { return n.z() > -0.6 && n.z() < 0.9 && c.x() > 0.; });
    });
    const auto start = std::chrono::steady_clock::now();
    s.process();
    WARN("large area, paint " << paint << ": " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s, "
                              << (paint ? s.model.objects.front()->volumes.front()->inset_facets.get_facets_strict(*s.model.objects.front()->volumes.front(), EnforcerBlockerType::INSET).indices.size() : 0)
                              << " painted triangles, made " << s.object().painted_insets().made);
}

TEST_CASE("Painted inset: a thousand dots", "[.][PaintedInsetSpeed][PaintedInsetDots]")
{
    // None, on a side, on top, and for comparison no paint but a model that has the holes of the third itself.
    const int side = GENERATE(0, 1, 2, 3);
    if (side == 3) {
        ExPolygon plate(Polygon::new_scale({{0., 0.}, {100., 0.}, {100., 100.}, {0., 100.}}));
        for (double x = 1.5; x < 99.; x += 3.)
            for (double y = 1.5; y < 99.; y += 3.) {
                Polygon hole;
                for (int k = 0; k < 90; ++k)
                    hole.points.push_back(Point::new_scale(x + std::cos(k * PI / 45.), y - std::sin(k * PI / 45.)));
                plate.holes.push_back(std::move(hole));
            }
        std::vector<Vec3f> corners;
        const auto         add = [&corners](const std::vector<Vec3d> &points) {
            for (const Vec3d &p : points)
                corners.push_back(p.cast<float>());
        };
        add(triangulate_expolygon_3d(plate, 5.4, true));
        add(triangulate_expolygon_3d(plate, 6., false));
        for (const Line &line : to_lines(plate)) {
            const Vec2d a = unscale(line.a), b = unscale(line.b);
            add({Vec3d(a.x(), a.y(), 5.4), Vec3d(b.x(), b.y(), 5.4), Vec3d(b.x(), b.y(), 6.)});
            add({Vec3d(a.x(), a.y(), 5.4), Vec3d(b.x(), b.y(), 6.), Vec3d(a.x(), a.y(), 6.)});
        }
        indexed_triangle_set its;
        its.vertices = corners;
        for (int k = 0; k + 2 < int(corners.size()); k += 3)
            its.indices.emplace_back(k, k + 1, k + 2);
        its_merge_vertices(its);
        PiSliced s(pi_config(0.6, true), {pi_box(0, 0, 0, 100, 100, 5.4)}, [&its](Model &m) { m.objects.front()->add_volume(TriangleMesh(its)); });
        const auto start = std::chrono::steady_clock::now();
        s.process();
        WARN("dots in the model: " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s, " << pi_outline(s.layer(28)).front().holes.size() << " holes");
        return;
    }
    PiSliced s(pi_config(0.6, true), {pi_box(0, 0, 0, 100, side == 2 ? 100 : 6, side == 2 ? 6 : 100)}, [side](Model &m) {
        if (side > 0)
            pi_sample(*m.objects.front()->volumes.front(), [side](const Vec3d &p) {
                const double u = p.x(), v = side == 1 ? p.z() : p.y();
                return (side == 1 ? p.y() < 0.01 : p.z() > 5.99) && std::hypot(std::fmod(u, 3.) - 1.5, std::fmod(v, 3.) - 1.5) < 1.;
            }, 0.05f, 0.3f);
    });
    const auto start = std::chrono::steady_clock::now();
    s.process();
    WARN("dots " << side << ": " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s, made " << s.object().painted_insets().made);
}

// ---- Colour on painted insets.

namespace {

DynamicPrintConfig pi_two_filaments(double depth, bool edge_wall = false)
{
    auto config = pi_config(depth, edge_wall);
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4"},
                                   {"filament_diameter", "1.75,1.75"},
                                   {"filament_colour", "#FF0000;#00FF00"},
                                   {"single_extruder_multi_material", 1},
                                   {"enable_prime_tower", 0}});
    return config;
}

// The filament at a spot in the coordinates of the object, 0 where there is none.
int pi_filament_at(const PiSliced &s, const Vec3d &p)
{
    const Point at = Point::new_scale(p.x(), p.y()) - s.object().center_offset();
    for (const Layer *layer : s.object().layers())
        if (p.z() > layer->bottom_z() && p.z() <= layer->print_z)
            for (const LayerRegion *region : layer->regions())
                for (const Surface &surface : region->slices.surfaces)
                    if (surface.expolygon.contains(at))
                        return region->region().config().wall_filament.value;
    return 0;
}

// A painted spot on a top, a slope of 45 degrees and a side.
struct PiSpot
{
    const char  *name;
    TriangleMesh mesh;
    Vec3d        middle, u, v, normal;
    // Around the middle, on the surface.
    Vec3d        at(double a, double b, double deep) const { return middle + a * u + b * v - deep * normal; }
    std::function<void(ModelVolume &, FacetsAnnotation ModelVolume::*, const std::function<int(double, double)> &)> paint;
};

// Paints it by position: `state` by where that is from the middle.
void pi_paint_around(PiSpot &spot)
{
    spot.paint = [middle = spot.middle, u = spot.u, v = spot.v, n = spot.normal](ModelVolume &volume, FacetsAnnotation ModelVolume::*layer, const std::function<int(double, double)> &state) {
        TriangleSelector  selector(volume.mesh(), 0.05f);
        const Transform3d to_object = volume.get_matrix();
        selector.resample([&](const Vec3f &local) {
            const Vec3d                    q = to_object * local.cast<double>() - middle;
            TriangleSelector::SampledState out;
            out.leaf_area = 0.3f;
            out.state     = EnforcerBlockerType(std::abs(q.dot(n)) < 0.01 ? state(q.dot(u), q.dot(v)) : 0);
            return out;
        }, 0.05f);
        (volume.*layer).set(selector);
    };
}

std::vector<PiSpot> pi_spots()
{
    std::vector<PiSpot> out;
    out.push_back({ "top", pi_box(0, 0, 0, 30, 20, 6), Vec3d(15, 10, 6), Vec3d::UnitX(), Vec3d::UnitY(), Vec3d::UnitZ(), {} });
    out.push_back({ "slope", pi_wedge(45.), Vec3d(4, 10, 8), Vec3d::UnitY(), Vec3d(1., 0., 1.).normalized(), pi_uphill(45.), {} });
    out.push_back({ "side", pi_box(0, 0, 0, 30, 20, 12), Vec3d(15, 0, 6), Vec3d::UnitX(), Vec3d::UnitZ(), -Vec3d::UnitY(), {} });
    for (PiSpot &spot : out)
        pi_paint_around(spot);
    return out;
}

} // namespace

TEST_CASE("Painted inset: which filament floors and walls print in", "[.][PaintedInsetColourTable]")
{
    // The painted spot is sunk; its colour goes as far as the pocket, or 2 mm further.
    for (const PiSpot &spot : pi_spots())
        for (double depth : {0.4, 1., 2.})
            for (double beyond : {0., 2.}) {
                PiSliced s(pi_two_filaments(depth), {spot.mesh}, [&](Model &m) {
                    ModelVolume &volume = *m.objects.front()->volumes.front();
                    spot.paint(volume, &ModelVolume::inset_facets, [](double a, double b) { return std::hypot(a, b) < 3. ? 1 : 0; });
                    spot.paint(volume, &ModelVolume::mmu_segmentation_facets, [beyond](double a, double b) { return std::hypot(a, b) < 3. + beyond ? 2 : 0; });
                });
                s.process();
                std::string text = std::string(spot.name) + " " + std::to_string(depth) + " colour +" + std::to_string(beyond) + "; below the floor:";
                for (double below = 0.1; below < 2.6; below += 0.2)
                    text += " " + std::to_string(pi_filament_at(s, spot.at(0.3, 0.2, depth + below)));
                text += "; beside the pocket, from the surface down:";
                for (double deep = 0.1; deep < depth; deep += 0.2)
                    text += " " + std::to_string(pi_filament_at(s, spot.at(3.25, 0.1, deep)));
                WARN(text);
            }
}

namespace {

// The painted spot of 3 mm around the middle is sunk; `colour` gives the filament around it.
std::function<void(Model &)> pi_sunk_spot(const PiSpot &spot, const std::function<int(double, double)> &colour, const std::function<int(double, double)> &slot = {})
{
    return [&spot, colour, slot](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        spot.paint(volume, &ModelVolume::inset_facets, [slot](double a, double b) { return std::hypot(a, b) >= 3. ? 0 : slot ? slot(a, b) : 1; });
        if (colour)
            spot.paint(volume, &ModelVolume::mmu_segmentation_facets, colour);
    };
}

// Both kinds of paint as given.
std::function<void(Model &)> pi_spot_paint(const PiSpot &spot, const std::function<int(double, double)> &slot, const std::function<int(double, double)> &colour)
{
    return [&spot, slot, colour](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        spot.paint(volume, &ModelVolume::inset_facets, slot);
        if (colour)
            spot.paint(volume, &ModelVolume::mmu_segmentation_facets, colour);
    };
}

DynamicPrintConfig pi_three_filaments(double depth, bool edge_wall = false)
{
    auto config = pi_two_filaments(depth, edge_wall);
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4,0.4"}, {"filament_diameter", "1.75,1.75,1.75"}, {"filament_colour", "#FF0000;#00FF00;#0000FF"}});
    return config;
}

const std::function<int(double, double)> pi_as_large = [](double a, double b) { return std::hypot(a, b) < 3. ? 2 : 0; };

// Both have the same outline on every layer.
void pi_check_same_outline(const PiSliced &a, const PiSliced &b)
{
    REQUIRE(a.count() == b.count());
    for (int i = 0; i < a.count(); ++i) {
        CAPTURE(i);
        CHECK(pi_mm2(opening_ex(xor_ex(pi_outline(a.layer(i)), pi_outline(b.layer(i))), scaled<float>(0.005))) < 0.01);
    }
}

} // namespace

TEST_CASE("Painted inset colour: the floor prints in what is painted above it", "[PaintedInset][PaintedInsetColour]")
{
    const std::vector<PiSpot> spots   = pi_spots();
    const PiSpot             &spot    = spots[size_t(GENERATE(0, 1, 2))];
    const double              depth   = GENERATE(0.4, 1., 2.);
    const bool                bounded = GENERATE(false, true);
    CAPTURE(spot.name, depth, bounded);
    auto config = pi_two_filaments(depth);
    if (bounded)
        config.set_deserialize_strict({{"paint_depth_mode", "millimeters"}, {"paint_depth_mm", "1"}});
    PiSliced s(config, {spot.mesh}, pi_sunk_spot(spot, pi_as_large));
    s.process();
    for (const auto &[a, b] : {std::pair(0.3, 0.2), std::pair(-1.5, 1.), std::pair(1.2, -1.4)}) {
        CAPTURE(a, b);
        // The pocket is there, and its floor painted.
        CHECK(pi_filament_at(s, spot.at(a, b, depth - 0.15)) == 0);
        for (double below : {0.15, 0.3, 0.45, 0.6}) {
            CAPTURE(below);
            CHECK(pi_filament_at(s, spot.at(a, b, depth + below)) == 2);
        }
    }
    if (bounded)
        CHECK(pi_filament_at(s, spot.at(0.3, 0.2, depth + 1.6)) == 1);
    // The walls keep the filament of the part. On a slope the layers make steps as wide as they are high, and right above and below the
    // pocket they run into the painted face itself.
    const bool                on_slope = spot.name == std::string("slope");
    const double              beside   = on_slope ? 3.4 : 3.15;
    const std::vector<double> turns    = on_slope ? std::vector<double>{-0.3, 0., 0.3, PI - 0.3, PI, PI + 0.3} : std::vector<double>{0.1, 0.6, 1.1, 1.6, 2.1, 2.6, 3.1, 3.6, 4.1, 4.6, 5.1, 5.6};
    for (double turn : turns)
        for (double deep = 0.1; deep < depth - (on_slope ? 0.15 : 0.); deep += 0.2) {
            CAPTURE(turn, deep);
            CHECK(pi_filament_at(s, spot.at(beside * std::cos(turn), beside * std::sin(turn), deep)) != 2);
        }
    // The pocket itself is the one without colour.
    PiSliced bare(config, {spot.mesh}, pi_sunk_spot(spot, {}));
    bare.process();
    pi_check_same_outline(s, bare);
    CHECK(s.object().painted_insets().made == 1);
    CHECK(pi_notice(s.object()).empty());
}

TEST_CASE("Painted inset colour: a border goes straight down", "[PaintedInset][PaintedInsetColour]")
{
    const std::vector<PiSpot> spots = pi_spots();
    const PiSpot             &spot  = spots[size_t(GENERATE(0, 1, 2))];
    // Two depths as well, across the border.
    const bool   two   = GENERATE(false, true);
    const double depth = 1.;
    CAPTURE(spot.name, two);
    auto config = pi_three_filaments(depth);
    config.set_key_value("inset_depth_2", new ConfigOptionFloat(1.6));
    PiSliced s(config, {spot.mesh}, pi_sunk_spot(spot, [](double a, double b) { return std::hypot(a, b) >= 4. ? 0 : a < 0.5 ? 2 : 3; },
                                                 two ? std::function<int(double, double)>([](double, double b) { return b < 0. ? 1 : 2; }) : nullptr));
    s.process();
    for (double b : {-1.5, -0.7, 0.7, 1.5})
        for (double a : {-1.5, 0.3, 0.7, 1.8}) {
            const double deep = two && b > 0. ? 1.6 : depth;
            CAPTURE(a, b, deep);
            CHECK(pi_filament_at(s, spot.at(a, b, deep - 0.15)) == 0);
            CHECK(pi_filament_at(s, spot.at(a, b, deep + 0.15)) == (a < 0.5 ? 2 : 3));
            // Close to a step only the top layer, as on any painted step: the case below compares them.
            if (std::abs(b) > 1.)
                CHECK(pi_filament_at(s, spot.at(a, b, deep + 0.35)) == (a < 0.5 ? 2 : 3));
        }
}

TEST_CASE("Painted inset colour: a floor is printed like the painted surface", "[PaintedInset][PaintedInsetColour]")
{
    // The same spot, sunk by 1 mm, and on a part that is 1 mm lower.
    const std::string with = GENERATE("nothing", "step", "bounded", "shells", "surface", "mixed", "gradient", "classic");
    CAPTURE(with);
    auto config = pi_three_filaments(1.);
    int  state  = 2;
    if (with == "bounded")
        config.set_deserialize_strict({{"paint_depth_mode", "walls"}});
    else if (with == "shells")
        config.set_deserialize_strict({{"interface_shells", 1}});
    else if (with == "surface")
        config.set_deserialize_strict({{"top_surface_filament", 3}});
    else if (with == "classic")
        config.set_deserialize_strict({{"wall_generator", "classic"}});
    else if (with == "step")
        config.set_key_value("inset_depth_2", new ConfigOptionFloat(1.6));
    else if (with != "nothing") {
        MixedFilamentManager mgr;
        mgr.add_custom_filament(2, 3, 50, {"#FF0000", "#00FF00", "#0000FF"});
        mgr.mixed_filaments().back().gradient_enabled = with == "gradient";
        config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
        state = 4;
    }
    const auto spot = [state](double top) {
        return [state, top](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, top), 6.f, &ModelVolume::mmu_segmentation_facets, EnforcerBlockerType(state)); };
    };
    TriangleMesh lower = pi_box(0, 0, 0, 30, 20, 5);
    if (with == "step") {
        // Half of the whole top is 0.6 mm lower still.
        lower = pi_box(0, 0, 0, 30, 10, 5);
        lower.merge(pi_box(0, 10, 0, 30, 20, 4.4));
    }
    const auto tops = [state](double z) {
        return [state, z](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), [z](const Vec3d &c, const Vec3d &n) { return n.z() > 0.99 && c.z() > z; }, &ModelVolume::mmu_segmentation_facets, EnforcerBlockerType(state));
        };
    };
    PiSliced low(config, {lower}, with == "step" ? std::function<void(Model &)>(tops(4.)) : spot(5.));
    PiSliced sunk(config, {pi_box(0, 0, 0, 30, 20, 6)}, [&](Model &m) {
        if (with == "step") {
            tops(5.)(m);
            pi_sample_slots(*m.objects.front()->volumes.front(), [](const Vec3d &p) { return p.z() < 5.99 ? 0 : p.y() < 10. ? 1 : 2; });
        } else {
            spot(6.)(m);
            pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 6), 6.f);
        }
    });
    low.process();
    sunk.process();
    REQUIRE(low.count() == 25);
    REQUIRE(sunk.count() == 30);
    const auto what = [](const PiSliced &s, int i, const Vec2d &p) {
        const Point at = Point::new_scale(p.x(), p.y()) - s.object().center_offset();
        std::string out;
        for (const LayerRegion *region : s.layer(i).regions())
            for (const Surface &surface : region->slices.surfaces)
                if (surface.expolygon.contains(at)) {
                    const PrintRegionConfig &c = region->region().config();
                    out += std::to_string(c.wall_filament.value) + " " + std::to_string(c.solid_infill_filament.value) + " " + std::to_string(c.sparse_infill_filament.value) + " " +
                           std::to_string(c.top_surface_filament.value) + " " + std::to_string(int(surface.surface_type)) + "; ";
                }
        return out;
    };
    bool any = false;
    for (int i = 0; i < 25; ++i)
        for (const Vec2d &p : {Vec2d(15.3, 10.2), Vec2d(15.3, 10.7), Vec2d(14., 9.3), Vec2d(14., 8.9), Vec2d(11.5, 12.), Vec2d(18., 7.), Vec2d(15., 4.7)}) {
            CAPTURE(i, p.x(), p.y());
            CHECK(what(sunk, i, p) == what(low, i, p));
            // A mix goes by layers through the filaments it is made of.
            any |= !what(low, i, p).empty() && what(low, i, p)[0] != '1';
        }
    CHECK(any);
}

TEST_CASE("Painted inset colour: only where it lies on what sinks", "[PaintedInset][PaintedInsetColour]")
{
    // Colour elsewhere on the part, right beside the pocket, leaves the layers as they were: what is painted goes as far as without
    // the pocket, and the pocket takes its part of it.
    const std::vector<PiSpot> spots = pi_spots();
    const PiSpot             &spot  = spots[size_t(GENERATE(0, 1, 2))];
    CAPTURE(spot.name);
    const auto beside = [](double a, double b) { return std::hypot(a, b) > 3.05 && std::hypot(a, b) < 4.5 ? 2 : 0; };
    PiSliced   sunk(pi_two_filaments(1.), {spot.mesh}, pi_sunk_spot(spot, beside));
    PiSliced   plain(pi_two_filaments(1.), {spot.mesh}, [&](Model &m) { spot.paint(*m.objects.front()->volumes.front(), &ModelVolume::mmu_segmentation_facets, beside); });
    sunk.process();
    plain.process();
    REQUIRE(sunk.count() == plain.count());
    for (int i = 0; i < sunk.count(); ++i)
        for (int filament : {1, 2}) {
            CAPTURE(i, filament);
            const auto of = [filament, i](const PiSliced &s) {
                ExPolygons out;
                for (const LayerRegion *region : s.layer(i).regions())
                    if (region->region().config().wall_filament.value == filament)
                        append(out, to_expolygons(region->slices.surfaces));
                return union_ex(out);
            };
            CHECK(pi_mm2(opening_ex(xor_ex(of(sunk), intersection_ex(of(plain), pi_outline(sunk.layer(i)))), scaled<float>(0.01))) < 0.01);
        }
}

TEST_CASE("Painted inset colour: a curved surface", "[PaintedInset][PaintedInsetColour]")
{
    // A round spot on the shoulder of a ball of 12 mm.
    const Vec3d  middle = Vec3d(0., -1., 0.6).normalized();
    const double depth  = GENERATE(0.6, 1.2);
    CAPTURE(depth);
    TriangleMesh ball = make_sphere(12., PI / 45.);
    ball.translate(0.f, 0.f, 12.f);
    const auto on = [&middle](const Vec3d &p) { return (p - Vec3d(0., 0., 12.)).normalized().dot(middle); };
    PiSliced   s(pi_two_filaments(depth), {ball}, [&](Model &m) {
        ModelVolume &volume = *m.objects.front()->volumes.front();
        pi_sample(volume, [&](const Vec3d &p) { return on(p) > std::cos(0.45); }, 0.05f, 0.3f);
        volume.mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(volume.inset_facets.get_data()));
        TriangleSelector          selector(volume.mesh(), 0.05f);
        const Transform3d         to_object = volume.get_matrix();
        selector.resample([&](const Vec3f &local) {
            TriangleSelector::SampledState out;
            out.leaf_area = 0.3f;
            out.state     = EnforcerBlockerType(on(to_object * local.cast<double>()) > std::cos(0.45) ? 2 : 0);
            return out;
        }, 0.05f);
        volume.mmu_segmentation_facets.set(selector);
    });
    s.process();
    int floor = 0, painted = 0;
    const Vec3d side = Vec3d::UnitX(), up = middle.cross(side);
    for (double turn = 0.; turn < 6.2; turn += 0.2)
        for (double away : {0.05, 0.15, 0.25, 0.35}) {
            const Vec3d dir = std::cos(away) * middle + std::sin(away) * (std::cos(turn) * side + std::sin(turn) * up);
            const Vec3d at  = Vec3d(0., 0., 12.) + (12. - depth - 0.25) * dir;
            CAPTURE(turn, away);
            CHECK(pi_filament_at(s, Vec3d(0., 0., 12.) + (12. - depth + 0.25) * dir) == 0);
            ++floor;
            painted += pi_filament_at(s, at) == 2 ? 1 : 0;
        }
    CAPTURE(floor, painted);
    CHECK(painted == floor);
}

TEST_CASE("Painted inset colour: a sealed pocket and its floor", "[PaintedInset][PaintedInsetColour][ResinWells]")
{
    auto config = pi_two_filaments(1.);
    config.set_deserialize_strict({{"resin_well_mode", "seal"}});
    const auto spots = pi_spots();
    PiSliced   bare(config, {spots[0].mesh}, pi_sunk_spot(spots[0], {}));
    PiSliced   s(config, {spots[0].mesh}, pi_sunk_spot(spots[0], pi_as_large));
    bare.process();
    s.process();
    CHECK(s.object().resin_wells().made == bare.object().resin_wells().made);
    CHECK(s.object().resin_wells().made == 1);
    pi_check_same_outline(s, bare);
    CHECK(pi_filament_at(s, spots[0].at(0.3, 0.2, 1.15)) == 2);
    CHECK(pi_filament_at(s, spots[0].at(3.2, 0.2, 0.5)) == 1);
}

TEST_CASE("Painted inset colour: the prime tower knows the colour of the floor", "[PaintedInset][PaintedInsetColour]")
{
    auto config = pi_two_filaments(2.);
    config.set_deserialize_strict({{"enable_prime_tower", 1}, {"prime_tower_width", 30}, {"wipe_tower_x", 10}, {"wipe_tower_y", 10}});
    const auto spots = pi_spots();
    PiSliced   s(config, {spots[0].mesh}, pi_sunk_spot(spots[0], pi_as_large));
    s.process();
    // The top is at 6 mm and only the pocket is painted: four layers under its floor at 4 mm have the second filament, no other one.
    int seen = 0;
    for (const LayerTools &tools : s.print.get_tool_ordering()) {
        const bool second = std::find(tools.extruders.begin(), tools.extruders.end(), 1u) != tools.extruders.end();
        const bool floor  = tools.print_z > 3.3 && tools.print_z < 4.1;
        CAPTURE(tools.print_z);
        if (tools.print_z > 0.3 && !tools.extruders.empty()) {
            CHECK(second == floor);
            seen += second ? 1 : 0;
        }
    }
    CHECK(seen == 4);
}

namespace {

// The first thing below the painted surface at a spot: how deep it is and which filament it prints in, 0 if there is nothing.
std::pair<double, int> pi_floor_at(const PiSliced &s, const PiSpot &spot, double a, double b, double down_to)
{
    for (double deep = 0.01; deep < down_to; deep += 0.02)
        if (const int filament = pi_filament_at(s, spot.at(a, b, deep)); filament != 0)
            return {deep, filament};
    return {down_to, 0};
}

// A plate standing on its edge, painted on the front, that gets thicker from one end to the other: along its length or upwards. Leaning
// back by `lean` degrees.
PiSpot pi_taper(double thin, double thick, bool upwards, double lean)
{
    const Matrix3d     back = Eigen::AngleAxisd(-lean * PI / 180., Vec3d::UnitX()).toRotationMatrix();
    std::vector<Vec3f> points;
    double             low = 0.;
    for (double x : {0., 30.})
        for (double z : {0., 12.}) {
            const double t = thin + (thick - thin) * (upwards ? 1. - z / 12. : x / 30.);
            for (double y : {0., t})
                points.push_back(Vec3d(back * Vec3d(x, y, z)).cast<float>());
        }
    for (const Vec3f &p : points)
        low = std::min(low, double(p.z()));
    for (Vec3f &p : points)
        p.z() -= float(low);
    TriangleMesh mesh(its_convex_hull(points));
    if (lean > 0.)
        // It would stand on an edge.
        mesh.merge(pi_box(0, 0, 0, 30, 7, 2));
    PiSpot spot{ "taper", mesh, Vec3d(back * Vec3d(15, 0, 6) - Vec3d(0, 0, low)), Vec3d::UnitX(), Vec3d(back * Vec3d(0, 0, 1)), Vec3d(back * Vec3d(0, -1, 0)), {} };
    pi_paint_around(spot);
    return spot;
}

} // namespace

TEST_CASE("Painted inset colour: a stroke that is cut only where the part is thick enough", "[PaintedInset][PaintedInsetColour]")
{
    const bool   upwards = GENERATE(false, true);
    const double lean    = GENERATE(0., 40.);
    CAPTURE(upwards, lean);
    constexpr double THIN = 0.2, THICK = 5.;
    const PiSpot     spot = pi_taper(THIN, THICK, upwards, lean);
    const auto       half = [upwards](double a, double b) { return std::abs(a) < (upwards ? 5. : 13.) && std::abs(b) < (upwards ? 5.5 : 3.); };
    PiSliced         s(pi_two_filaments(2.), {spot.mesh}, pi_spot_paint(spot, [half](double a, double b) { return half(a, b) ? 1 : 0; }, [half](double a, double b) { return half(a, b) ? 2 : 0; }));
    s.process();
    REQUIRE(s.object().painted_insets().made == 1);
    REQUIRE(s.object().painted_insets().trimmed == 1);
    int floors = 0, shallow = 0;
    for (double along = -0.95; along < 0.96; along += 0.05) {
        const double a = upwards ? 0.3 : 13. * along, b = upwards ? 5. * along : 0.2;
        const double t = THIN + (THICK - THIN) * (upwards ? 0.5 - b / 12. : 0.5 + a / 30.);
        CAPTURE(a, b, t);
        const auto [deep, filament] = pi_floor_at(s, spot, a, b, 2.5);
        CAPTURE(deep);
        // Leaning, the layers are steps of up to a layer.
        if (deep > 0.25 && !(upwards && std::abs(b) > 4.6)) {
            CHECK(filament == 2);
            ++floors;
            shallow += deep < 1.1 ? 1 : 0;
        }
        // The far side of the part is not painted. (Leaning, the solid layers under the floor reach it.)
        if (deep > 0.25 && lean == 0.)
            CHECK(pi_filament_at(s, spot.at(a, b, t - 0.12)) == 1);
    }
    CHECK(floors > 10);
    CHECK(shallow > 3);
    // Nor are the walls. (Leaning, the layer right above the pocket runs into the painted face itself.)
    for (double deep = 0.1; deep < 1.8; deep += 0.2) {
        CAPTURE(deep);
        CHECK(pi_filament_at(s, upwards ? spot.at(5.15, -4., deep) : spot.at(13.15, 0.2, deep)) == 1);
        if (upwards || lean == 0.)
            CHECK(pi_filament_at(s, upwards ? spot.at(-5.15, -4., deep) : spot.at(11., 3.3, deep)) == 1);
    }
    PiSliced bare(pi_two_filaments(2.), {spot.mesh}, pi_spot_paint(spot, [half](double a, double b) { return half(a, b) ? 1 : 0; }, {}));
    bare.process();
    pi_check_same_outline(s, bare);
}

TEST_CASE("Painted inset colour: elephant foot compensation and a pocket down to the bed", "[PaintedInset][PaintedInsetColour]")
{
    auto config = pi_two_filaments(1.);
    config.set_deserialize_strict({{"elefant_foot_compensation", 0.2}, {"elefant_foot_compensation_layers", 3}});
    PiSliced probe(config, {pi_box(0, 0, 0, 30, 5, 4)}, {});
    probe.process();
    const double lines = std::max(pi_two_lines(probe.layer(0)), pi_two_lines(probe.layer(5)));
    // With room to spare, and with just enough: the compensated layers have not.
    const double spare = GENERATE(3., 0.08);
    CAPTURE(spare, lines);
    PiSpot spot = pi_spots()[2];
    spot.mesh   = pi_box(0, 0, 0, 30, 1. + lines + spare, 12);
    const auto where = [](double a, double b) { return std::abs(a) < 7. && b < -3.6; };
    PiSliced   s(config, {spot.mesh}, pi_spot_paint(spot, [where](double a, double b) { return where(a, b) ? 1 : 0; }, [where](double a, double b) { return where(a, b) ? 2 : 0; }));
    s.process();
    REQUIRE(s.object().painted_insets().made == 1);
    for (int i = 0; i < 12; ++i)
        for (double a : {-6., -2.1, 0.3, 4., 6.5}) {
            const double b = 0.2 * i + 0.1 - 6.;
            CAPTURE(i, a);
            const auto [deep, filament] = pi_floor_at(s, spot, a, b, 2.5);
            CAPTURE(deep);
            CHECK(deep > 0.7);
            CHECK(deep < 1.05);
            // The bottom of the part is not painted, and can have the first layer for itself. Then all of it.
            CHECK(filament == (i > 0 ? 2 : pi_filament_at(s, spot.at(a, b, deep + 0.3))));
        }
    // As deep as asked where the outline is that of the part.
    CHECK_THAT(pi_floor_at(s, spot, 0.3, -4.1, 2.5).first, Catch::WithinAbs(1., 0.04));
    for (int i = 0; i < 11; ++i)
        for (double deep : {0.35, 0.6, 0.8}) {
            CAPTURE(i, deep);
            CHECK(pi_filament_at(s, spot.at(7.15, 0.2 * i + 0.1 - 6., deep)) == 1);
            CHECK(pi_filament_at(s, spot.at(-7.15, 0.2 * i + 0.1 - 6., deep)) == 1);
        }
}

TEST_CASE("Painted inset colour: elephant foot compensation under a pocket in a top", "[PaintedInset][PaintedInsetColour]")
{
    auto config = pi_two_filaments(0.6, GENERATE(false, true));
    config.set_deserialize_strict({{"elefant_foot_compensation", 0.2}, {"elefant_foot_compensation_layers", 6}});
    PiSpot spot = pi_spots()[0];
    spot.mesh   = pi_box(0, 0, 0, 30, 20, 1.2);
    spot.middle.z() = 1.2;
    spot.paint  = [](ModelVolume &volume, FacetsAnnotation ModelVolume::*layer, const std::function<int(double, double)> &state) {
        pi_disc(volume, Vec3d(15, 10, 1.2), 3.f, layer, EnforcerBlockerType(state(0., 0.)));
    };
    PiSliced s(config, {spot.mesh}, pi_spot_paint(spot, [](double, double) { return 1; }, [](double, double) { return 2; }));
    s.process();
    REQUIRE(s.object().painted_insets().made == 1);
    CHECK(pi_notice(s.object()).empty());
    for (const auto &[a, b] : {std::pair(0.3, 0.2), std::pair(-1.5, 1.), std::pair(1.2, -1.4)}) {
        CAPTURE(a, b);
        const auto [deep, filament] = pi_floor_at(s, spot, a, b, 1.2);
        CHECK_THAT(deep, Catch::WithinAbs(0.6, 0.03));
        CHECK(filament == 2);
    }
    CHECK(pi_filament_at(s, spot.at(3.2, 0.1, 0.3)) == 1);
}

TEST_CASE("Painted inset colour: variable layer heights", "[PaintedInset][PaintedInsetColour]")
{
    const std::vector<PiSpot> spots = pi_spots();
    const PiSpot             &spot  = spots[size_t(GENERATE(0, 1, 2))];
    const double              depth = GENERATE(0.5, 1.4);
    CAPTURE(spot.name, depth);
    const double h       = spot.name == std::string("top") ? 6. : 12.;
    const auto   heights = [h](Model &m) { m.objects.front()->layer_height_profile.set({0., 0.2, 0.3 * h, 0.2, 0.4 * h, 0.1, 0.55 * h, 0.1, 0.7 * h, 0.28, 0.9 * h, 0.28, h, 0.12}); };
    const auto   sliced  = [&](const std::function<int(double, double)> &colour) {
        auto out = std::make_unique<PiSliced>(pi_two_filaments(depth), std::vector<TriangleMesh>{spot.mesh}, [&](Model &m) {
            pi_sunk_spot(spot, colour)(m);
            heights(m);
        });
        out->process();
        return out;
    };
    const auto s = sliced(pi_as_large), bare = sliced({});
    double thinnest = 1., thickest = 0.;
    for (int i = 1; i < s->count(); ++i) {
        thinnest = std::min(thinnest, s->layer(i).height);
        thickest = std::max(thickest, s->layer(i).height);
    }
    REQUIRE(thinnest < 0.13);
    REQUIRE(thickest > 0.24);
    CHECK(s->object().painted_insets().made == 1);
    for (const auto &[a, b] : {std::pair(0.3, 0.2), std::pair(-1.5, 1.), std::pair(1.2, -1.4), std::pair(-0.4, 2.), std::pair(0.6, -2.)}) {
        CAPTURE(a, b);
        const auto [deep, filament] = pi_floor_at(*s, spot, a, b, depth + 1.);
        CHECK_THAT(deep, Catch::WithinAbs(depth, 0.18));
        CHECK(filament == 2);
        CHECK(pi_filament_at(*s, spot.at(a, b, deep + 0.25)) == 2);
    }
    for (double turn : {-0.2, 0., 0.2, PI - 0.2, PI, PI + 0.2})
        for (double deep = 0.1; deep < depth - 0.2; deep += 0.2) {
            CAPTURE(turn, deep);
            CHECK(pi_filament_at(*s, spot.at(3.4 * std::cos(turn), 3.4 * std::sin(turn), deep)) != 2);
        }
    pi_check_same_outline(*s, *bare);
}

// ---- Apply Inset: the pockets cut into the mesh.

namespace {

// The painted object, and the same with its pockets cut into the mesh. Both sliced.
struct PiPermanent
{
    PiSliced                painted;
    PaintedInset::Permanent result;
    std::unique_ptr<PiSliced> made;
    std::string               took;

    PiPermanent(const DynamicPrintConfig &config, const std::vector<TriangleMesh> &meshes, const std::function<void(Model &)> &prepare,
                const std::function<std::vector<ObjectID>(const ModelObject &)> &which = {})
        : painted(config, meshes, prepare)
    {
        PaintedInset::PermanentOptions options;
        if (which)
            options.parts = which(object());
        const auto now   = [] { return std::chrono::steady_clock::now(); };
        const auto ms    = [](auto from, auto to) { return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count()) + " ms"; };
        const auto start = now();
        result = PaintedInset::make_permanent(object(), painted.config, options);
        const auto cut = now();
        if (!result.ok())
            return;
        made = std::make_unique<PiSliced>(config, meshes, [&](Model &m) {
            if (prepare)
                prepare(m);
            const auto before = now();
            PaintedInset::apply_permanent(*m.objects.front(), result);
            took = ", put in " + ms(before, now());
        });
        const auto first = now();
        painted.process();
        const auto second = now();
        made->process();
        took = "cut " + ms(start, cut) + took + ", sliced " + ms(first, second) + " and " + ms(second, now());
    }
    const ModelObject &object() const { return *painted.model.objects.front(); }
    const ModelVolume &volume(size_t i = 0) const { return *made->model.objects.front()->volumes[i]; }
    double             removed() const
    {
        double mm3 = 0.;
        for (const PaintedInset::Permanent::Part &part : result.parts)
            mm3 += part.removed;
        return mm3;
    }
    // What of layer i only one of the two has, wider than `width` mm.
    double differs(int i, double width) const
    {
        const ExPolygons a = pi_outline(painted.layer(i));
        // The pocket can take the whole top away, or an edge, and with it the middle.
        ExPolygons  b     = i < made->count() ? pi_outline(made->layer(i)) : ExPolygons();
        const Point moved = made->object().center_offset() - painted.object().center_offset();
        for (ExPolygon &e : b)
            e.translate(moved);
        const float      half = scaled<float>(0.5 * width);
        return pi_mm2(opening_ex(diff_ex(a, b), half)) + pi_mm2(opening_ex(diff_ex(b, a), half));
    }
};

// Closed, not running into itself, and with a layer outline within 0.15 mm of the painted object's on every layer.
void pi_check_permanent(const PiPermanent &p, double width = 0.15)
{
    CAPTURE(p.result.error);
    REQUIRE(p.result.ok());
    REQUIRE(p.made != nullptr);
    for (const PaintedInset::Permanent::Part &part : p.result.parts) {
        CAPTURE(part.volume);
        CHECK(its_num_open_edges(part.mesh.its) == 0);
        CHECK_FALSE(MeshBoolean::cgal::does_self_intersect(part.mesh));
        CHECK(part.removed > 0.);
    }
    CHECK(p.made->object().painted_insets().made == 0);
    REQUIRE(p.painted.count() >= p.made->count());
    for (int i = 0; i < p.painted.count(); ++i) {
        CAPTURE(i, p.made->count(), pi_pieces(pi_outline(p.painted.layer(i))));
        CHECK(p.differs(i, width) < 0.02);
    }
}

} // namespace

TEST_CASE("Painted inset, permanent: flat tops", "[PaintedInset][PaintedInsetPermanent]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    SECTION("a disc")
    {
        PiPermanent p(pi_config(0.6, wall), {pi_plate()}, [](Model &m) { pi_disc(*m.objects.front()->volumes.front(), Vec3d(15, 10, 3), 6.f); });
        pi_check_permanent(p);
        CHECK(p.result.made == 1);
        CHECK(p.result.differences.empty());
        CHECK_THAT(p.removed(), Catch::WithinRel(PI * 36. * 0.6, 0.01));
        // Gone with the paint: nothing needs them.
        CHECK_FALSE(p.made->model.objects.front()->is_inset_painted());
        CHECK_FALSE(p.made->model.objects.front()->config.has("inset_depth"));
    }
    SECTION("the whole top, with a hole through it")
    {
        PiPermanent p(pi_config(0.6, wall), {pi_plate()}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(3.));
            m.objects.front()->add_volume(pi_box(13, 8, -1, 17, 12, 4), ModelVolumeType::NEGATIVE_VOLUME);
        });
        pi_check_permanent(p);
        // The hole is not in the mesh: with a wall it stands there around it, and inside of it, as high as before.
        const double rim = wall ? pi_two_lines(p.painted.layer(14)) : 0.;
        CHECK_THAT(p.removed(), Catch::WithinRel(0.6 * ((30. - 2. * rim) * (20. - 2. * rim) - (4. + 2. * rim) * (4. + 2. * rim)), 0.01));
    }
    SECTION("exactly as deep as asked, whatever the layers")
    {
        const double depth = GENERATE(0.25, 0.7, 1.13);
        CAPTURE(depth);
        PiPermanent p(pi_config(depth, wall), {pi_plate()}, pi_paint_first(pi_top(3.)));
        REQUIRE(p.result.ok());
        const double rim = wall ? pi_two_lines(p.painted.layer(14)) : 0.;
        CHECK_THAT(p.removed(), Catch::WithinRel(depth * (30. - 2. * rim) * (20. - 2. * rim), 0.005));
    }
    SECTION("where the floor allows less than asked")
    {
        PiPermanent p(pi_config(5., wall), {pi_plate()}, pi_paint_first(pi_top(3.)));
        pi_check_permanent(p);
        const double rim = wall ? pi_two_lines(p.painted.layer(14)) : 0.;
        CHECK_THAT(p.removed(), Catch::WithinRel(2.4 * (30. - 2. * rim) * (20. - 2. * rim), 0.005));
    }
    SECTION("a chamfer around it")
    {
        PiPermanent p(pi_config(0.6, wall), {pi_chamfered()}, pi_paint_first(pi_top(3.)));
        pi_check_permanent(p);
    }
    SECTION("a top that is a little off level")
    {
        // 0.15 degrees: 0.08 mm over the plate.
        PiPermanent p(pi_config(0.6, wall), {pi_box(0, 0, 0, 30, 20, 4)}, [](Model &m) {
            m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0.15 * PI / 180., 0.));
            pi_paint(*m.objects.front()->volumes.front(), [](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; });
        });
        pi_check_permanent(p);
        const double rim = wall ? pi_two_lines(p.painted.layer(14)) : 0.;
        CHECK_THAT(p.removed(), Catch::WithinRel(0.6 * (30. - 2. * rim) * (20. - 2. * rim), 0.01));
    }
    SECTION("a top a little off level, over several layers")
    {
        const double degrees = GENERATE(0.2, 0.49, 0.51, 1., 2.);
        const double depth   = GENERATE(0.6, 0.7);
        CAPTURE(degrees, depth);
        PiPermanent p(pi_config(depth, wall), {pi_tilted(degrees)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; }));
        REQUIRE(p.result.ok());
        CHECK(p.result.made == 1);
        CHECK(p.result.warning.empty());
        const double rim = wall ? pi_two_lines(p.painted.layer(10)) : 0.;
        // On a slope the wall at the edge is a little narrower.
        CHECK_THAT(p.removed(), Catch::WithinRel(depth * (60. - 2. * rim) * (20. - 2. * rim), wall && degrees > 0.5 ? 0.04 : 0.01));
        // Depths in between are rounded to whole layers in the print, as everywhere.
        if (depth == 0.6 && degrees < 0.5)
            pi_check_permanent(p);
    }
}

TEST_CASE("Painted inset, permanent: slopes and sides", "[PaintedInset][PaintedInsetPermanent]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    SECTION("a whole slope")
    {
        const double degrees = GENERATE(5., 20., 45., 60., 85.);
        const double depth   = GENERATE(0.35, 1.);
        CAPTURE(degrees, depth);
        PiPermanent p(pi_config(depth, wall), {pi_wedge(degrees)}, pi_paint_first(pi_facing(pi_uphill(degrees))));
        pi_check_permanent(p);
        if (!wall)
            CHECK_THAT(p.removed(), Catch::WithinRel(depth * 20. * 8. / std::sin(degrees * PI / 180.), degrees < 10. ? 0.1 : 0.06));
    }
    SECTION("a disc on a side")
    {
        PiPermanent p(pi_config(1.1, wall), {pi_box(0, 0, 0, 30, 20, 12)},
                      [](Model &m) { pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) { return q.y() < 0.01 && std::hypot(q.x() - 15., q.z() - 6.) < 4.; }, 0.05f, 0.3f); });
        pi_check_permanent(p);
        CHECK_THAT(p.removed(), Catch::WithinRel(PI * 16. * 1.1, 0.01));
    }
    SECTION("a face that leans out")
    {
        // A box standing on a narrower foot: its side leans out by 30 degrees.
        std::vector<Vec3f> points;
        for (float y : {0.f, 20.f})
            for (const Vec2d &q : {Vec2d(5, 0), Vec2d(25, 0), Vec2d(0, 8.66), Vec2d(30, 8.66)})
                points.emplace_back(float(q.x()), y, float(q.y()));
        PiPermanent p(pi_config(0.8, wall), {TriangleMesh(its_convex_hull(points))}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.x() < -0.5; }));
        pi_check_permanent(p);
    }
    SECTION("over the edge between a top and a side")
    {
        PiPermanent p(pi_config(0.6, wall), {pi_box(0, 0, 0, 30, 20, 10)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.x() > 0.99 || n.z() > 0.99; }));
        pi_check_permanent(p);
        CHECK(p.result.made == 1);
        if (!wall)
            // Down by three layers, in by as much.
            CHECK_THAT(p.removed(), Catch::WithinRel(0.6 * 30. * 20. + 0.6 * 9.4 * 20., 0.01));
    }
    SECTION("a round wall, outside and inside")
    {
        const bool inside = GENERATE(false, true);
        CAPTURE(inside);
        PiPermanent p(pi_config(0.6, wall), {pi_tube(60, 12.f)}, pi_paint_first([inside](const Vec3d &c, const Vec3d &n) {
            return std::abs(n.z()) < 0.01 && (std::hypot(c.x(), c.y()) < 10.) == inside && c.y() > 0.;
        }));
        pi_check_permanent(p);
    }
    SECTION("a dome")
    {
        PiPermanent p(pi_config(0.6, wall), {make_sphere(9., PI / 36.)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.3; }));
        // Its cap is a few layers of flat steps, so an edge can lie half a layer further.
        pi_check_permanent(p, 0.3);
    }
    SECTION("a brush stroke on a ball")
    {
        PiPermanent p(pi_config(0.6, wall), {make_sphere(12., PI / 45.)}, [](Model &m) {
            pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) { return q.x() > 0. && std::hypot(q.y(), q.z() - 3.) < 3.; });
        });
        pi_check_permanent(p);
        CHECK_THAT(p.removed(), Catch::WithinRel(PI * 9. * 0.6, 0.04));
    }
    SECTION("an inside corner between a floor and a wall")
    {
        indexed_triangle_set its;
        REQUIRE(MeshBoolean::mfd::union_all({pi_box(0, 0, 0, 30, 20, 4).its, pi_box(0, 12, 2, 30, 20, 12).its}, its));
        PiPermanent p(pi_config(0.6, wall), {TriangleMesh(its)}, pi_paint_first([](const Vec3d &c, const Vec3d &n) {
            return (n.z() > 0.99 && c.z() < 5.) || (n.y() < -0.99 && c.z() > 4.);
        }));
        pi_check_permanent(p);
    }
}

namespace {

// A round bar that stands, with corners at the heights `rings` all around.
TriangleMesh pi_ringed_bar(float radius, int sides, const std::vector<float> &rings)
{
    indexed_triangle_set its;
    for (float z : rings)
        for (int k = 0; k < sides; ++k)
            its.vertices.emplace_back(radius * float(std::cos(2. * PI * k / sides)), radius * float(std::sin(2. * PI * k / sides)), z);
    const int low = int(its.vertices.size()), high = low + 1, top = sides * (int(rings.size()) - 1);
    its.vertices.emplace_back(0.f, 0.f, rings.front());
    its.vertices.emplace_back(0.f, 0.f, rings.back());
    for (int k = 0; k < sides; ++k) {
        const int next = (k + 1) % sides;
        for (int a = 0; a < top; a += sides) {
            its.indices.emplace_back(a + k, a + next, a + sides + next);
            its.indices.emplace_back(a + k, a + sides + next, a + sides + k);
        }
        its.indices.emplace_back(low, next, k);
        its.indices.emplace_back(high, top + k, top + next);
    }
    return TriangleMesh(its);
}

// A stroke of the tool's round brush, looked at from `out`.
void pi_brush(ModelVolume &volume, const Vec3d &from, const Vec3d &to, const Vec3d &out, float radius)
{
    const indexed_triangle_set &its     = volume.mesh().its;
    const Transform3f           to_mesh = volume.get_matrix().inverse().cast<float>();
    const Vec3f                 p = to_mesh * from.cast<float>(), q = to_mesh * to.cast<float>(), up = out.cast<float>();
    int                         facet = -1;
    float                       least = std::numeric_limits<float>::max();
    for (int f = 0; f < int(its.indices.size()); ++f) {
        const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
        const float away = (AABBTreeIndirect::detail::closest_point_to_triangle<Vec3f>(p, a, b, c) - p).norm();
        if ((b - a).cross(c - a).dot(up) > 0.f && away < least) {
            least = away;
            facet = f;
        }
    }
    REQUIRE(facet >= 0);
    TriangleSelector selector(volume.mesh(), 0.05f);
    selector.deserialize(volume.inset_facets.get_data(), false);
    const TriangleSelector::ClippingPlane no_clip;
    selector.select_patch(facet, std::make_unique<TriangleSelector::Capsule2D>(p, q, Vec3f(p + 100.f * up), radius, Transform3d::Identity(), no_clip),
                          EnforcerBlockerType::INSET, Transform3d::Identity(), true, 0.f);
    volume.inset_facets.set(selector);
}

} // namespace

TEST_CASE("Painted inset, permanent: fine paint on round parts is no burden", "[PaintedInset][PaintedInsetPermanent][PaintedInsetFinePaint]")
{
    // Paint cuts long narrow faces into tens of thousands of splinters. The solids of the pockets must not have them all: cutting them
    // out took minutes and up to 28 GB, and could not be stopped meanwhile.
    TriangleMesh                 mesh;
    std::function<void(Model &)> paint;
    size_t                       most = 0; // triangles of the pockets
    SECTION("a thin bar")
    {
        mesh = make_cylinder(1.5, 14., PI / 36.);
        mesh.rotate_x(float(PI / 2.));
        mesh.translate(0.f, 7.f, 1.5f);
        most  = 10000;
        paint = [](Model &m) {
            pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) {
                const Vec3d out(q.x(), 0., q.z() - 1.5);
                return out.norm() > 0.98 * 1.5 && out.normalized().dot(Vec3d(0.8, 0., 0.6)) > 0.6 && std::abs(q.y()) < 4.;
            }, 0.05f, 0.3f);
        };
    }
    SECTION("inside of a tube")
    {
        mesh  = pi_tube(60, 12.f);
        most  = 30000;
        paint = [](Model &m) {
            pi_sample(*m.objects.front()->volumes.front(), [](const Vec3d &q) {
                return std::hypot(q.x(), q.y()) < 8.01 && q.y() > 0. && std::hypot(q.x(), q.z() - 6.) < 3.;
            }, 0.05f, 0.3f);
        };
    }
    SECTION("brush strokes on a cylinder")
    {
        mesh = make_cylinder(20., 40., 2. * PI / 216.);
        mesh.rotate_x(float(PI / 2.));
        mesh.translate(0.f, 20.f, 20.f);
        most  = 70000;
        paint = [](Model &m) {
            for (int s = 0; s < 4; ++s) {
                const double a = 0.25 * s, b = a + 0.2;
                pi_brush(*m.objects.front()->volumes.front(), Vec3d(20. * std::cos(a), -8. + 2. * s, 20. + 20. * std::sin(a)),
                         Vec3d(20. * std::cos(b), 8. - s, 20. + 20. * std::sin(b)), Vec3d(std::cos(a), 0., std::sin(a)), 2.f);
            }
        };
    }
    SECTION("brush strokes on a ball")
    {
        mesh  = make_sphere(12., PI / 45.);
        most  = 40000;
        paint = [](Model &m) {
            for (int s = 0; s < 4; ++s) {
                const Vec3d a = Vec3d(1., 0.35 * s - 0.4, 0.3).normalized(), b = Vec3d(1., 0.35 * s - 0.2, -0.2).normalized();
                pi_brush(*m.objects.front()->volumes.front(), 12. * a, 12. * b, a, 1.5f);
            }
        };
    }
    struct TooLong {};
    using Clock = std::chrono::steady_clock;
    const auto seconds = [](Clock::time_point from, Clock::time_point to) { return std::chrono::duration<double>(to - from).count(); };
    PiSliced                       s(pi_config(0.4, true), {mesh}, paint);
    PaintedInset::PermanentOptions options;
    PaintedInset::Permanent        result;
    const Clock::time_point        start = Clock::now();
    Clock::time_point              last  = start;
    double                         unasked = 0.; // the longest time in which it could not be stopped
    options.throw_on_cancel = [&]() {
        const Clock::time_point now = Clock::now();
        unasked = std::max(unasked, seconds(last, now));
        last    = now;
        if (seconds(start, now) > 90.)
            throw TooLong();
    };
    bool in_time = true;
    try {
        result = PaintedInset::make_permanent(*s.model.objects.front(), s.config, options);
        options.throw_on_cancel();
    } catch (const TooLong &) {
        in_time = false;
    }
    // A second or two here. Wide limits, for slow machines.
    CAPTURE(seconds(start, last), unasked);
    CHECK(unasked < 10.);
    REQUIRE(in_time);
    REQUIRE(result.ok());
    REQUIRE(result.parts.size() == 1);
    CHECK(result.parts.front().pocket.facets_count() < most);
    // And it is the pocket that is printed.
    pi_check_permanent(PiPermanent(pi_config(0.4, true), {mesh}, paint));
}

TEST_CASE("Painted inset, permanent: a wall at the edge of other shapes", "[PaintedInset][PaintedInsetPermanent][PaintedInsetEdgeWall]")
{
    SECTION("a tight curve")
    {
        const float radius = float(GENERATE(1.5, 2.5, 4.));
        CAPTURE(radius);
        // A round bar, lying and standing, painted a third of the way around. By whole faces: how finely paint is cut is another test.
        const bool   lying = GENERATE(false, true);
        CAPTURE(lying);
        TriangleMesh bar   = pi_ringed_bar(radius, 72, {0.f, 3.f, 11.f, 14.f});
        if (lying) {
            bar.rotate_x(float(PI / 2.));
            bar.translate(0.f, 7.f, radius);
        }
        const Vec3d towards = lying ? Vec3d(0.8, 0., 0.6) : Vec3d(1., 0., 0.);
        PiPermanent p(pi_config(0.4, true), {bar}, pi_paint_first([&](const Vec3d &c, const Vec3d &n) {
            return n.dot(towards) > 0.6 && (lying ? std::abs(n.y()) < 0.01 && std::abs(c.y()) < 4. : std::abs(n.z()) < 0.01 && std::abs(c.z() - 7.) < 4.);
        }));
        pi_check_permanent(p);
        // The surface goes on around the paint: no wall there, though it turns away. Layers are too coarse to tell. 22 of the 72 sides.
        CHECK_THAT(p.removed(), Catch::WithinRel(22. / 72. * PI * (radius * radius - (radius - 0.4) * (radius - 0.4)) * 8., 0.06));
    }
    SECTION("a side that lies in another part")
    {
        // The two halves of one block, each with its own mesh.
        const double overlap = GENERATE(0., 0.5);
        CAPTURE(overlap);
        PiPermanent p(pi_config(0.8, true), {pi_wedge(45.)}, [overlap](Model &m) {
            ModelObject &o    = *m.objects.front();
            TriangleMesh more = pi_wedge(45.);
            more.translate(0.f, float(20. - overlap), 0.f);
            o.add_volume(more, false);
            pi_paint(*o.volumes.front(), pi_facing(pi_uphill(45.)));
        });
        pi_check_permanent(p);
    }
    SECTION("a hole in the pocket")
    {
        const bool round = GENERATE(false, true);
        CAPTURE(round);
        TriangleMesh hole = round ? make_cylinder(2., 40., PI / 18.) : pi_box(-2, -2, 0, 2, 2, 40);
        hole.translate(5.f, 10.f, -5.f);
        std::vector<TriangleMesh> drilled;
        REQUIRE(MeshBoolean::mfd::make_boolean(pi_wedge(45.), hole, drilled, "A_NOT_B"));
        REQUIRE(drilled.size() == 1);
        PiPermanent p(pi_config(0.8, true), {drilled.front()}, pi_paint_first(pi_facing(pi_uphill(45.))));
        pi_check_permanent(p);
    }
    SECTION("rounded sides")
    {
        // Around the corners of the outline, with a slope cut off the top.
        std::vector<Vec2d> outline;
        for (int k = 0; k < 4; ++k)
            for (int i = 0; i <= 9; ++i) {
                const double a = PI * (0.5 * k + i / 18.);
                outline.emplace_back((k == 0 || k == 3 ? 9. : -9.) + 3. * std::cos(a), (k < 2 ? 7. : -7.) + 3. * std::sin(a));
            }
        std::vector<Vec3f> points;
        for (const Vec2d &q : outline) {
            points.emplace_back(float(q.x()), float(q.y()), 0.f);
            points.emplace_back(float(q.x()), float(q.y()), float(10. + 0.6 * q.x()));
        }
        PiPermanent p(pi_config(0.8, true), {TriangleMesh(its_convex_hull(points))}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.5; }));
        pi_check_permanent(p);
    }
}

TEST_CASE("Painted inset, permanent: what the print keeps back is kept back", "[PaintedInset][PaintedInsetPermanent]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    SECTION("a thin wall painted on both sides")
    {
        PiPermanent p(pi_config(1.5, wall), {pi_box(0, 0, 0, 30, 2.4, 12)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return std::abs(n.y()) > 0.99; }));
        pi_check_permanent(p);
    }
    SECTION("thin at one end")
    {
        PiPermanent p(pi_config(2.5, wall), {pi_prism({Vec2d(0, -4), Vec2d(24, -0.4), Vec2d(24, 0.4), Vec2d(0, 4)}, 8)},
                      pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.y() > 0.9; }));
        pi_check_permanent(p);
    }
    SECTION("down to the bed")
    {
        PiPermanent p(pi_config(0.8, wall), {pi_wedge(30.)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > -0.5; }));
        pi_check_permanent(p);
    }
}

TEST_CASE("Painted inset, permanent: several depths", "[PaintedInset][PaintedInsetPermanent][PaintedInsetSlots]")
{
    const bool wall = GENERATE(false, true);
    CAPTURE(wall);
    SECTION("side by side in a top")
    {
        PiPermanent p(pi_depths(0.4, 0.8, wall, 1.2, 1.6), {pi_plate()}, pi_slots_on(pi_top(3.), [](const Vec3d &q) { return 1 + std::min(3, int(q.x() / 7.5)); }));
        pi_check_permanent(p);
        if (!wall)
            CHECK_THAT(p.removed(), Catch::WithinRel(7.5 * 20. * (0.4 + 0.8 + 1.2 + 1.6), 0.01));
    }
    SECTION("side by side in a side and a slope")
    {
        const bool slope = GENERATE(false, true);
        CAPTURE(slope);
        PiPermanent p(pi_depths(0.5, 1.3, wall), {slope ? pi_wedge(45.) : pi_box(0, 0, 0, 30, 20, 12)},
                      pi_slots_on(slope ? pi_facing(pi_uphill(45.)) : pi_facing(Vec3d(0, -1, 0)),
                                  [slope](const Vec3d &q) { return (slope ? q.y() - 10. : q.x() - 15.) + 0.3 * (q.z() - 6.) < 0. ? 1 : 2; }));
        pi_check_permanent(p);
    }
    SECTION("one on the top and one on the side, over the edge")
    {
        PiPermanent p(pi_depths(0.6, 1.4, wall), {pi_box(0, 0, 0, 30, 20, 10)}, [](Model &m) {
            pi_paint(*m.objects.front()->volumes.front(), pi_top(10.));
            pi_paint(*m.objects.front()->volumes.front(), pi_facing(Vec3d(1, 0, 0)), &ModelVolume::inset_facets, EnforcerBlockerType(2));
        });
        pi_check_permanent(p);
    }
    SECTION("on a dome")
    {
        PiPermanent p(pi_depths(0.4, 1., wall), {make_sphere(9., PI / 36.)},
                      pi_slots_on([](const Vec3d &, const Vec3d &n) { return n.z() > 0.3; }, [](const Vec3d &q) { return q.x() < 0. ? 1 : 2; }));
        pi_check_permanent(p, 0.3);
    }
}

namespace {

// A brush stroke that turns, half of it deeper, on a ball or on the outside of a tube.
std::function<void(Model &)> pi_turning_stroke(bool tube, int at)
{
    const double turn = 0.37 + 0.71 * at, height = -4. + 1.3 * at;
    return [tube, turn, height](Model &m) {
        pi_sample_slots(*m.objects.front()->volumes.front(), [&](const Vec3d &q) {
            const double r = std::hypot(q.x(), q.y());
            if (tube && r < 14.)
                return 0;
            // Along the surface, from the middle of the stroke.
            const double u = r * std::remainder(std::atan2(q.y(), q.x()) - turn, 2. * PI), v = q.z() - (tube ? 7. + 0.4 * height : height);
            const double s = std::clamp(u, -4., 4.);
            return std::hypot(u - s, v - 1.2 * std::sin(0.8 * s)) < 1.3 ? (u < 0.3 * v ? 1 : 2) : 0;
        });
    };
}

// How much of a band two lines wide around the pockets of a layer has no plastic, mm2.
double pi_open_wall(const PiSliced &s, int i, const ExPolygons &pocket)
{
    Polygons lines;
    for (const LayerRegion *region : s.layer(i).regions()) {
        region->perimeters.polygons_covered_by_width(lines, 0.f);
        region->fills.polygons_covered_by_width(lines, 0.f);
    }
    const ExPolygons ring = intersection_ex(diff_ex(offset_ex(pocket, scaled<float>(pi_two_lines(s.layer(i)) - 0.05)), pocket), pi_outline(s.layer(i)));
    return pi_mm2(opening_ex(diff_ex(ring, union_ex(lines)), scaled<float>(0.04)));
}

} // namespace

TEST_CASE("Painted inset, permanent: strokes in many places", "[PaintedInset][PaintedInsetPermanent][PaintedInsetSlots][PaintedInsetPermanentStrokes]")
{
    // Wherever the stroke comes to lie.
    const bool wall = GENERATE(false, true);
    const bool tube = GENERATE(false, true);
    const int  at   = GENERATE(0, 3);
    CAPTURE(wall, tube, at);
    PiPermanent p(pi_depths(0.45, 1.05, wall), {tube ? pi_tube(48, 14.f) : make_sphere(12., PI / 40.)}, pi_turning_stroke(tube, at));
    WARN(p.took << ", notches " << (p.result.parts.empty() ? -1 : p.result.parts.front().notches) << ", triangles "
                << (p.result.parts.empty() ? 0 : int(p.result.parts.front().mesh.facets_count())));
    CHECK(p.result.warning.empty());
    pi_check_permanent(p, 0.3);
}

TEST_CASE("Painted inset, permanent: strokes in many more places", "[PaintedInset][PaintedInsetPermanentStrokes][slow]")
{
    const bool wall = GENERATE(false, true);
    const bool tube = GENERATE(false, true);
    const int  at   = GENERATE(1, 2, 4, 5, 6, 7);
    CAPTURE(wall, tube, at);
    PiPermanent p(pi_depths(0.45, 1.05, wall), {tube ? pi_tube(48, 14.f) : make_sphere(12., PI / 40.)}, pi_turning_stroke(tube, at));
    CHECK(p.result.warning.empty());
    pi_check_permanent(p, 0.3);
}

TEST_CASE("Painted inset, permanent: scaled, turned and mirrored", "[PaintedInset][PaintedInsetPermanent]")
{
    const int which = GENERATE(0, 1, 2, 3);
    CAPTURE(which);
    const auto place = [which](ModelInstance &instance) {
        if (which == 1)
            instance.set_scaling_factor(Vec3d(2., 0.5, 1.5));
        else if (which == 2)
            instance.set_mirror(Vec3d(-1., 1., 1.));
        else if (which == 3) {
            instance.set_scaling_factor(Vec3d(1.5, 1.5, 1.5));
            instance.set_mirror(Vec3d(1., -1., 1.));
            instance.set_rotation(Vec3d(0., 0., 0.4));
        }
    };
    PiPermanent p(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 10)}, [&place](Model &m) {
        ModelObject &o = *m.objects.front();
        place(*o.instances.front());
        o.volumes.front()->set_mirror(Vec3d(1., 1., -1.));
        o.volumes.front()->set_rotation(Vec3d(0., 0., PI));
        pi_paint(*o.volumes.front(), [](const Vec3d &, const Vec3d &n) { return n.z() < -0.99 || n.x() > 0.99; });
    });
    pi_check_permanent(p);
    // The depth is that of the print, in mm, however the part is scaled.
    const Vec3d s = which == 1 ? Vec3d(2., 0.5, 1.5) : which == 3 ? Vec3d(1.5, 1.5, 1.5) : Vec3d(1., 1., 1.);
    CHECK_THAT(p.removed(), Catch::WithinRel(0.6 * 20. * s.y() * (30. * s.x() + 10. * s.z() - 0.6), 0.01));
}

TEST_CASE("Painted inset, permanent: two parts", "[PaintedInset][PaintedInsetPermanent]")
{
    const auto two = [](Model &m) {
        ModelObject &o = *m.objects.front();
        o.add_volume(pi_box(40, 0, 0, 60, 20, 6), false);
        for (ModelVolume *v : o.volumes)
            pi_paint(*v, [](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; });
        o.config.set_key_value("inset_depth", new ConfigOptionFloat(1.));
        o.config.set_key_value("inset_edge_wall", new ConfigOptionBool(true));
    };
    SECTION("one of them")
    {
        PiPermanent p(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 6)}, two, [](const ModelObject &o) { return std::vector<ObjectID>{ o.volumes[1]->id() }; });
        CAPTURE(p.result.error);
        REQUIRE(p.result.ok());
        REQUIRE(p.result.parts.size() == 1);
        CHECK(p.result.parts.front().volume == 1);
        const ModelObject &o = *p.made->model.objects.front();
        CHECK(o.volumes[0]->is_inset_painted());
        CHECK_FALSE(o.volumes[1]->is_inset_painted());
        CHECK(o.volumes[0]->mesh().its.vertices == p.object().volumes[0]->mesh().its.vertices);
        // The other part still needs the settings, which are those of the object.
        CHECK(o.config.has("inset_depth"));
        CHECK(o.config.has("inset_edge_wall"));
        CHECK(p.made->object().painted_insets().made == 1);
        for (int i = 0; i < p.painted.count(); ++i) {
            CAPTURE(i);
            CHECK(p.differs(i, 0.15) < 0.02);
        }
    }
    SECTION("both")
    {
        PiPermanent p(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 6)}, two);
        pi_check_permanent(p);
        CHECK(p.result.parts.size() == 2);
        CHECK(p.result.made == 2);
        CHECK_FALSE(p.made->model.objects.front()->config.has("inset_depth"));
        CHECK_FALSE(p.made->model.objects.front()->config.has("inset_edge_wall"));
    }
    SECTION("a pocket that goes through another part cuts it too, and says so")
    {
        PiPermanent p(pi_config(1.), {pi_plate()}, [](Model &m) {
            ModelObject &o = *m.objects.front();
            // Inside the plate, up to 0.2 mm below its top.
            o.add_volume(pi_box(10, 5, 1, 20, 15, 2.8), false);
            pi_paint(*o.volumes.front(), pi_top(3.));
        });
        pi_check_permanent(p);
        CHECK(p.result.parts.size() == 2);
        CHECK(p.result.differences.size() == 1);
    }
    SECTION("a part that only stands on the painted top stays as it is")
    {
        PiPermanent p(pi_config(0.6), {pi_plate()}, [](Model &m) {
            ModelObject &o = *m.objects.front();
            o.add_volume(pi_box(10, 5, 3, 20, 15, 5), false);
            pi_paint(*o.volumes.front(), pi_top(3.));
        });
        pi_check_permanent(p);
        CHECK(p.result.parts.size() == 1);
        CHECK(p.result.differences.empty());
    }
}

TEST_CASE("Painted inset, permanent: only what is lost or did not come out as set is told", "[PaintedInset][PaintedInsetPermanent]")
{
    const auto told = [](double depth, double thick, const std::function<bool(const Vec3d &)> &where) {
        PiSliced   s(pi_config(depth), {pi_box(0, 0, 0, 30, 20, thick)}, [&](Model &m) {
            pi_sample(*m.objects.front()->volumes.front(), [&](const Vec3d &p) { return p.z() > thick - 0.01 && where(p); }, 0.05f, 0.02f);
        });
        const auto result = PaintedInset::make_permanent(*s.model.objects.front(), s.config);
        CAPTURE(result.error);
        CHECK(result.ok());
        CHECK(result.warning.empty());
        std::string out;
        for (const std::string &one : result.differences)
            out += one + "\n";
        return out;
    };
    const auto middle = [](const Vec3d &p) { return p.x() > 8. && p.x() < 22. && p.y() > 6. && p.y() < 14.; };
    CHECK(told(0.6, 3., middle).empty());
    CHECK(told(2.8, 3., middle) == "Insets less deep than set, because the part is too thin there: 1.\n");
    CHECK(told(0.6, 3., [&middle](const Vec3d &p) { return middle(p) || (p.x() > 3. && p.x() < 3.3 && p.y() > 6. && p.y() < 14.); }) ==
          "Painted areas that got no inset and lost their paint: 1 (1 too narrow).\n");
}

TEST_CASE("Painted inset, permanent: the other painting stays", "[PaintedInset][PaintedInsetPermanent]")
{
    using Facets = FacetsAnnotation ModelVolume::*;
    const std::vector<Facets> kinds{ &ModelVolume::supported_facets, &ModelVolume::seam_facets, &ModelVolume::mmu_segmentation_facets, &ModelVolume::fuzzy_skin_facets };
    // On a side that stays, or on the painted top as well.
    const bool on_top = GENERATE(false, true);
    CAPTURE(on_top);
    const auto side = pi_facing(Vec3d(-1, 0, 0));
    PiPermanent p(pi_config(0.6, true), {pi_box(0, 0, 0, 30, 20, 6)}, [&](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_paint(v, pi_top(6.));
        for (Facets kind : kinds) {
            pi_paint(v, side, kind, EnforcerBlockerType(2));
            if (on_top)
                pi_paint(v, pi_top(6.), kind, EnforcerBlockerType(1));
        }
    });
    CAPTURE(p.result.error);
    REQUIRE(p.result.ok());
    CHECK(p.result.differences.size() == (on_top ? 1 : 0));
    const ModelVolume &v = p.volume();
    CHECK(v.inset_facets.empty());
    const auto area = [&v](const FacetsAnnotation &facets, EnforcerBlockerType state) {
        const indexed_triangle_set its = facets.get_facets(v, state);
        double                     sum = 0.;
        for (const stl_triangle_vertex_indices &t : its.indices)
            sum += 0.5 * (its.vertices[size_t(t[1])] - its.vertices[size_t(t[0])]).cast<double>().cross((its.vertices[size_t(t[2])] - its.vertices[size_t(t[0])]).cast<double>()).norm();
        return sum;
    };
    const double rim = pi_two_lines(p.painted.layer(20));
    for (size_t k = 0; k < kinds.size(); ++k) {
        CAPTURE(k);
        CHECK_THAT(area(v.*kinds[k], EnforcerBlockerType(2)), Catch::WithinRel(20. * 6., 0.01));
        // On the top only the rim is left of it, but the colour goes down with the floor.
        const double left = kinds[k] == &ModelVolume::mmu_segmentation_facets ? 600. : 600. - (30. - 2. * rim) * (20. - 2. * rim);
        CHECK_THAT(area(v.*kinds[k], EnforcerBlockerType(1)), Catch::WithinAbs(on_top ? left : 0., 1.));
    }
    if (on_top) {
        CHECK_THAT(p.result.differences.front(), Catch::Contains("support"));
        CHECK_THAT(p.result.differences.front(), Catch::Contains("seam"));
        CHECK_THAT(p.result.differences.front(), Catch::Contains("fuzzy"));
        CHECK_THAT(p.result.differences.front(), !Catch::Contains("color"));
    }
}

TEST_CASE("Painted inset, permanent: the colour goes down to the floor", "[PaintedInset][PaintedInsetPermanent][PaintedInsetColour]")
{
    const std::vector<PiSpot> spots = pi_spots();
    const PiSpot             &spot  = spots[size_t(GENERATE(0, 1, 2))];
    const double              depth = GENERATE(0.4, 1.);
    // The part stands turned and stretched on the plate.
    const bool placed = GENERATE(false, true);
    CAPTURE(spot.name, depth, placed);
    // A border across the pocket, and paint right beside it.
    PiPermanent p(pi_three_filaments(depth), {spot.mesh}, [&](Model &m) {
        pi_sunk_spot(spot, [](double a, double b) { return std::hypot(a, b) >= 4. ? 0 : a < 0.5 ? 2 : 3; })(m);
        if (placed) {
            m.objects.front()->instances.front()->set_scaling_factor(Vec3d(1.5, 1.5, 1.));
            m.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., 0.4));
        }
    });
    WARN(spot.name << ", " << depth << (placed ? ", placed: " : ": ") << p.took);
    pi_check_permanent(p);
    CHECK(p.result.differences.empty());
    REQUIRE(p.made->count() == p.painted.count());
    // Both print the same, as wide as a line or more.
    const Point moved = p.made->object().center_offset() - p.painted.object().center_offset();
    for (int filament : {1, 2, 3})
        for (int i = 0; i < p.painted.count(); ++i) {
            CAPTURE(filament, i);
            const auto of = [filament, i](const PiSliced &s) {
                ExPolygons out;
                for (const LayerRegion *region : s.layer(i).regions())
                    if (region->region().config().wall_filament.value == filament)
                        append(out, to_expolygons(region->slices.surfaces));
                return union_ex(out);
            };
            ExPolygons made = of(*p.made);
            for (ExPolygon &e : made)
                e.translate(moved);
            // What can be seen of it. Deep inside, how far a colour goes behind the wall of a pocket hangs on tiny corners.
            const ExPolygons outline = pi_outline(p.painted.layer(i));
            const ExPolygons differs = opening_ex(intersection_ex(xor_ex(of(p.painted), made), diff_ex(outline, offset_ex(outline, -scaled<float>(0.5)))), scaled<float>(0.15));
            // Where a pocket ends within a layer they are a little apart.
            CHECK(pi_mm2(differs) < 1.5);
        }
}

TEST_CASE("Painted inset, permanent: airbrush paint", "[PaintedInset][PaintedInsetPermanent][PaintedInsetColour]")
{
    using namespace Airbrush;
    // Sprayed at full strength around the pocket and over it.
    PiPermanent p(pi_two_filaments(1.), {pi_box(0, 0, 0, 30, 20, 6)}, [](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_disc(v, Vec3d(15, 10, 6), 3.f);
        AirbrushSurface surface(v.mesh().its);
        auto            field = std::make_shared<AirbrushField>();
        field->add_slot(2);
        Dab dab;
        dab.center   = (v.get_matrix().inverse() * Vec3d(15, 10, 6)).cast<float>();
        dab.radius   = 5.f;
        dab.hardness = 1.f;
        dab.flow     = 1.f;
        dab.normal   = Vec3f::UnitZ();
        field->dab(surface, dab);
        v.airbrush_field = field;
        REQUIRE(airbrush_bake_volume(v, AirbrushBakeParams()));
    });
    pi_check_permanent(p);
    const Vec3d middle(15, 10, 5);
    for (const auto &[a, b] : {std::pair(0., 0.), std::pair(2., 0.3), std::pair(-1.4, -1.4)}) {
        CAPTURE(a, b);
        CHECK(pi_filament_at(p.painted, middle + Vec3d(a, b, -0.1)) == 2);
        CHECK(pi_filament_at(*p.made, middle + Vec3d(a, b, -0.1)) == 2);
    }
    // Around the pocket it is as before.
    CHECK(pi_filament_at(p.painted, middle + Vec3d(4., 0., 0.9)) == 2);
    CHECK(pi_filament_at(*p.made, middle + Vec3d(4., 0., 0.9)) == 2);
}

TEST_CASE("Painted inset, permanent: a border next to the pocket stays as fine as it was", "[PaintedInset][PaintedInsetPermanent]")
{
    // The top around the pocket becomes a fan of long thin triangles, and the border of the other painting crosses all of them.
    PiPermanent p(pi_config(0.6), {pi_box(0, 0, 0, 30, 20, 6)}, [](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_disc(v, Vec3d(15, 10, 6), 3.f);
        TriangleSelector  selector(v.mesh(), 0.05f);
        const Transform3d to_object = v.get_matrix();
        selector.resample([&to_object](const Vec3f &local) {
            const Vec3d                    q = to_object * local.cast<double>();
            TriangleSelector::SampledState state;
            state.leaf_area = 0.3f;
            state.state     = q.z() > 5.99 && std::hypot(q.x() - 15., q.y() - 10.) < 4. ? EnforcerBlockerType::ENFORCER : EnforcerBlockerType::NONE;
            return state;
        }, 0.05f);
        v.seam_facets.set(selector);
    });
    pi_check_permanent(p);
    const indexed_triangle_set its = p.volume().seam_facets.get_facets(p.volume(), EnforcerBlockerType::ENFORCER);
    double                     mm2 = 0.;
    for (const stl_triangle_vertex_indices &t : its.indices)
        mm2 += 0.5 * (its.vertices[size_t(t[1])] - its.vertices[size_t(t[0])]).cast<double>().cross((its.vertices[size_t(t[2])] - its.vertices[size_t(t[0])]).cast<double>()).norm();
    CHECK_THAT(mm2, Catch::WithinAbs(PI * (16. - 9.), 0.3));
    CHECK(its.indices.size() < 30000);
    CHECK(p.volume().seam_facets.get_data().bitstream.size() < 1000000);
}

TEST_CASE("Painted inset, permanent: the other painting keeps its corners", "[PaintedInset][PaintedInsetPermanent]")
{
    // Whole triangles are painted, small ones, as filling does it. The cut mesh has few and large ones.
    const auto fine = [](const Vec3d &size) {
        indexed_triangle_set its = its_make_cube(size.x(), size.y(), size.z());
        for (int round = 0; round < 5; ++round) {
            std::map<std::pair<int, int>, int> middles;
            const auto                         middle = [&](int a, int b) {
                const auto [it, added] = middles.try_emplace(std::minmax(a, b), int(its.vertices.size()));
                if (added)
                    its.vertices.push_back(0.5f * (its.vertices[size_t(a)] + its.vertices[size_t(b)]));
                return it->second;
            };
            std::vector<stl_triangle_vertex_indices> split;
            for (const stl_triangle_vertex_indices &f : its.indices) {
                const int ab = middle(f[0], f[1]), bc = middle(f[1], f[2]), ca = middle(f[2], f[0]);
                split.insert(split.end(), { { f[0], ab, ca }, { ab, f[1], bc }, { ca, bc, f[2] }, { ab, bc, ca } });
            }
            its.indices = std::move(split);
        }
        return TriangleMesh(std::move(its));
    };
    // The painted rectangle, beside the pocket at (10, 8).
    const std::array<double, 4> box = GENERATE(std::array<double, 4>{ 18, 3, 30, 13 }, std::array<double, 4>{ 16, 2, 26, 7 }, std::array<double, 4>{ 6, 13, 27, 15 });
    CAPTURE(box[0], box[1], box[2], box[3]);
    PiPermanent p(pi_config(0.6), { fine(Vec3d(32, 16, 6)) }, [&](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        pi_disc(v, Vec3d(10, 8, 6), 3.f);
        pi_paint(v, [&](const Vec3d &c, const Vec3d &n) { return n.z() > 0.99 && c.x() > box[0] && c.x() < box[2] && c.y() > box[1] && c.y() < box[3]; },
                 &ModelVolume::seam_facets, EnforcerBlockerType::ENFORCER);
    });
    pi_check_permanent(p);
    const auto area = [](const ModelVolume &v) {
        const indexed_triangle_set its = v.seam_facets.get_facets(v, EnforcerBlockerType::ENFORCER);
        double                     mm2 = 0.;
        for (const stl_triangle_vertex_indices &t : its.indices)
            mm2 += 0.5 * (its.vertices[size_t(t[1])] - its.vertices[size_t(t[0])]).cast<double>().cross((its.vertices[size_t(t[2])] - its.vertices[size_t(t[0])]).cast<double>()).norm();
        return mm2;
    };
    CHECK_THAT(area(p.volume()), Catch::WithinAbs(area(*p.object().volumes.front()), 0.3));
}

TEST_CASE("Painted inset, permanent: a sealed pocket stays sealed", "[PaintedInset][PaintedInsetPermanent][ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    // A disc; squares of two depths that meet in corners, where the mesh has to be parted; a top 0.2 degrees off level.
    const int   shape     = GENERATE(0, 1, 2);
    CAPTURE(generator, shape);
    auto config = pi_depths(0.6, 1.2, false);
    config.set_deserialize_strict({{"resin_well_mode", "seal"}, {"top_shell_layers", 1}, {"wall_loops", 1}, {"wall_generator", generator}});
    PiPermanent p(config, {shape == 2 ? pi_tilted(0.2) : pi_box(0, 0, 0, 30, 20, 4)}, [shape](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        if (shape == 0)
            pi_disc(v, Vec3d(15, 10, 4), 6.f);
        else if (shape == 1)
            pi_sample_slots(v, [](const Vec3d &q) {
                if (q.z() < 3.99 || std::abs(q.x() - 15.) > 8. || std::abs(q.y() - 10.) > 6.)
                    return 0;
                return (q.x() > 15.) == (q.y() > 10.) ? 1 : 2;
            });
        else
            pi_sample(v, [](const Vec3d &q) { return q.z() > 3.9 && std::hypot(q.x() - 30., q.y() - 10.) < 7.; }, 0.1f, 0.3f);
    });
    pi_check_permanent(p);
    WARN("sealed, shape " << shape << ": " << p.result.parts.front().notches << " notches");
    CHECK(p.painted.object().resin_wells().made == 1);
    CHECK(p.made->object().resin_wells().made == 1);
    const Point moved  = p.made->object().center_offset() - p.painted.object().center_offset();
    int         layers = 0;
    for (int i = 0; i < p.made->count(); ++i) {
        CAPTURE(i);
        CHECK_THAT(pi_mm2(p.made->layer(i).resin_wells), Catch::WithinAbs(pi_mm2(p.painted.layer(i).resin_wells), 1.));
        // The wall all around, on each layer: as closed as that of the painted object.
        const ExPolygons pocket = p.painted.layer(i).resin_wells;
        if (pi_mm2(pocket) < 1.)
            continue;
        ++layers;
        ExPolygons there = p.made->layer(i).resin_wells;
        for (ExPolygon &e : there)
            e.translate(-moved);
        CHECK(pi_mm2(opening_ex(diff_ex(pocket, there), scaled<float>(0.1))) < 0.1);
        CHECK(pi_mm2(opening_ex(diff_ex(there, pocket), scaled<float>(0.1))) < 0.1);
        // Where two squares meet in a corner there is a gap between them, in both. So there is, smaller, where the disc in the tilted top
        // ends at a step between two layers.
        const double open = pi_open_wall(p.painted, i, pocket);
        CHECK(open < (shape == 1 ? 0.3 : shape == 2 ? 0.12 : 0.05));
        CHECK(pi_open_wall(*p.made, i, p.made->layer(i).resin_wells) < open + 0.05);
    }
    // The topmost layer of the tilted one is open to its lower side.
    CHECK(layers == (shape == 1 ? 6 : 3));
}

TEST_CASE("Painted inset: how deep a hardly tilted top gets", "[.][PaintedInsetHardly]")
{
    std::string out;
    for (const bool wall : {false, true})
        for (const double degrees : {0.49, 0.51, 0.7, 1.})
            for (const double depth : {0.4, 0.5, 0.55, 0.6, 0.65, 0.7, 0.8, 1.}) {
                PiPair pair(pi_config(depth, wall), {pi_tilted(degrees)}, pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() > 0.99; }));
                double mm3 = 0.;
                std::string by_layer;
                for (int i = 0; i < pair.count(); ++i) {
                    mm3 += 0.2 * pi_mm2(pair.cut(i));
                    if (wall && degrees == 0.51)
                        by_layer += " " + std::to_string(int(pi_mm2(pair.cut(i))));
                }
                const double rim = wall ? pi_two_lines(pair.plain.layer(10)) : 0.;
                out += "wall " + std::to_string(int(wall)) + ", " + std::to_string(degrees) + " degrees, " + std::to_string(depth) + " mm: " +
                       std::to_string(mm3 / ((60. - 2. * rim) * (20. - 2. * rim))) + by_layer + " " + pair.notice() + "\n";
            }
    WARN(out);
}

TEST_CASE("Painted inset, permanent: when it cannot be done", "[PaintedInset][PaintedInsetPermanent]")
{
    const auto why = [](const std::function<void(Model &)> &prepare, const std::vector<TriangleMesh> &meshes = {pi_plate()}, double depth = 0.6) {
        PiSliced       s(pi_config(depth), meshes, prepare);
        const Model    before = s.model;
        const auto     result = PaintedInset::make_permanent(*s.model.objects.front(), s.config);
        CHECK_FALSE(result.ok());
        CHECK(result.parts.empty());
        CHECK(s.model.objects.front()->volumes.front()->inset_facets.get_data() == before.objects.front()->volumes.front()->inset_facets.get_data());
        // Nothing to do then.
        PaintedInset::apply_permanent(*s.model.objects.front(), result);
        CHECK(s.model.objects.front()->volumes.front()->mesh().its.vertices == before.objects.front()->volumes.front()->mesh().its.vertices);
        return result.error;
    };
    const auto top = pi_paint_first(pi_top(3.));
    CHECK(why({}).find("There is no painted inset") != std::string::npos);
    CHECK(why([&top](Model &m) {
        top(m);
        m.objects.front()->add_instance(*m.objects.front()->instances.front())->set_scaling_factor(Vec3d(1., 1., 2.));
    }).find("copies of this object") != std::string::npos);
    CHECK(why(pi_paint_first([](const Vec3d &, const Vec3d &n) { return n.z() < -0.99; })).find("1 on an underside") != std::string::npos);
    CHECK(why(pi_paint_first(pi_top(0.6)), {pi_box(0, 0, 0, 30, 20, 0.6)}).find("No painted inset") != std::string::npos);
    // A box without its bottom.
    TriangleMesh open = pi_plate();
    indexed_triangle_set its = open.its;
    its.indices.erase(std::remove_if(its.indices.begin(), its.indices.end(), [&its](const stl_triangle_vertex_indices &t) {
        return its.vertices[size_t(t[0])].z() < 0.01f && its.vertices[size_t(t[1])].z() < 0.01f && its.vertices[size_t(t[2])].z() < 0.01f;
    }), its.indices.end());
    CHECK(why(top, {TriangleMesh(its)}).find("not a closed solid") != std::string::npos);
    // Copies that are only turned or moved are fine.
    PiSliced s(pi_config(0.6), {pi_plate()}, [&top](Model &m) {
        top(m);
        m.objects.front()->add_instance(*m.objects.front()->instances.front())->set_rotation(Vec3d(0., 0., 1.));
    });
    CHECK(PaintedInset::make_permanent(*s.model.objects.front(), s.config).ok());
}

TEST_CASE("Painted inset, permanent: stopped at any point", "[PaintedInset][PaintedInsetPermanent][PaintedInsetTouch]")
{
    // A stroke whose pockets have to be parted afterwards, so every step is on the way.
    PiSliced           s(pi_depths(0.45, 1.05, true), {pi_tube(48, 14.f)}, pi_turning_stroke(true, 5));
    const ModelObject &object = *s.model.objects.front();
    const auto         before = object.volumes.front()->inset_facets.get_data();
    const auto         mesh   = object.volumes.front()->mesh_ptr();
    struct Stop {};
    std::atomic<int>               calls{ 0 };
    int                            percent = 0;
    PaintedInset::PermanentOptions options;
    options.progress        = [&percent](int now) { percent = now; };
    options.throw_on_cancel = [&calls]() { ++calls; };
    REQUIRE(PaintedInset::make_permanent(object, s.config, options).ok());
    const int all = calls;
    CAPTURE(all);
    REQUIRE(all > 20);
    std::set<int> reached;
    // The last one while the pockets are made: that is quick, and evenly spread stops can miss it.
    for (int step = 0; step <= 9; ++step) {
        const bool in_pockets = step == 9;
        const int  at         = in_pockets ? all : std::max(1, all * step / 8);
        CAPTURE(at, in_pockets);
        calls   = 0;
        percent = 0;
        options.throw_on_cancel = [&]() { if (++calls >= at || (in_pockets && percent >= 30)) throw Stop(); };
        bool stopped = false;
        try {
            PaintedInset::make_permanent(object, s.config, options);
        } catch (const Stop &) {
            stopped = true;
        }
        // How often it looks varies a little with the threads.
        CHECK((stopped || calls < at));
        if (stopped)
            reached.insert(percent);
        CHECK(object.volumes.front()->inset_facets.get_data() == before);
        CHECK(object.volumes.front()->mesh_ptr() == mesh);
    }
    // During the slicing, the pockets, and the cut with what comes after it.
    CHECK(*reached.begin() <= 5);
    CHECK(*reached.rbegin() >= 70);
    CHECK(std::any_of(reached.begin(), reached.end(), [](int p) { return p >= 30 && p < 70; }));
}

TEST_CASE("Painted inset, permanent: a mesh that still touches itself is told", "[PaintedInset][PaintedInsetPermanent][PaintedInsetTouch]")
{
    bool any = false;
    for (const bool wall : {false, true}) {
        CAPTURE(wall);
        PiSliced   s(pi_depths(0.45, 1.05, wall), {pi_tube(48, 14.f)}, pi_turning_stroke(true, 5));
        const auto usual = PaintedInset::make_permanent(*s.model.objects.front(), s.config);
        REQUIRE(usual.ok());
        CHECK(usual.warning.empty());
        CHECK_FALSE(usual.parts.front().touches);
        // Given up at once.
        PaintedInset::PermanentOptions options;
        options.rounds    = 0;
        const auto result = PaintedInset::make_permanent(*s.model.objects.front(), s.config, options);
        REQUIRE(result.ok());
        CHECK(result.parts.front().touches == (usual.parts.front().notches > 0));
        CHECK(result.parts.front().notches == 0);
        CHECK(result.warning.empty() == !result.parts.front().touches);
        if (!result.parts.front().touches)
            continue;
        any = true;
        CHECK(result.warning.find("touch itself") != std::string::npos);
        // The pockets are there all the same.
        CHECK(its_num_open_edges(result.parts.front().mesh.its) == 0);
        CHECK_THAT(result.parts.front().removed, Catch::WithinRel(usual.parts.front().removed, 1e-6));
        PaintedInset::apply_permanent(*s.model.objects.front(), result);
        CHECK_FALSE(s.model.objects.front()->is_inset_painted());
    }
    CHECK(any);
    // Three triangles at one edge: no answer is not the answer "clean".
    indexed_triangle_set fan;
    fan.vertices = { Vec3f(0, 0, 0), Vec3f(1, 0, 0), Vec3f(0, 1, 0), Vec3f(0, -1, 0), Vec3f(0, 0, 1) };
    fan.indices  = { {0, 1, 2}, {1, 0, 3}, {0, 1, 4} };
    CHECK_FALSE(MeshBoolean::cgal::self_intersections(fan).has_value());
}

TEST_CASE("Painted inset, permanent: a notch is as small on a stretched part", "[PaintedInset][PaintedInsetPermanent][PaintedInsetTouch]")
{
    // Two blocks that touch along an upright edge, as they stand on the plate.
    const Vec3d stretch = GENERATE(Vec3d(1., 1., 1.), Vec3d(10., 1., 1.), Vec3d(1., 10., 1.), Vec3d(0.1, 1., 3.), Vec3d(1., 1., 10.));
    const double turn   = GENERATE(0., 0.7);
    CAPTURE(stretch.transpose(), turn);
    const Transform3d to_plate = Eigen::AngleAxisd(turn, Vec3d::UnitZ()) * Transform3d(Eigen::Scaling(stretch));
    indexed_triangle_set plate = pi_box(0, 0, 0, 10, 10, 8).its;
    its_merge(plate, pi_box(10, 10, 0, 20, 20, 8).its);
    its_transform(plate, Transform3d(Eigen::AngleAxisd(turn, Vec3d::UnitZ())));
    indexed_triangle_set mesh = plate;
    its_transform(mesh, to_plate.inverse());
    REQUIRE_FALSE(MeshBoolean::cgal::self_intersections(mesh)->empty());
    CHECK(PaintedInset::part_contacts(mesh, to_plate.linear().inverse(), 0).touches);
    PaintedInset::Parted parted = PaintedInset::part_contacts(mesh, to_plate.linear().inverse(), 16);
    CHECK_FALSE(parted.touches);
    CHECK(parted.notches > 0);
    CHECK_FALSE(MeshBoolean::cgal::does_self_intersect(TriangleMesh(parted.its)));
    CHECK(its_num_open_edges(parted.its) == 0);
    its_transform(parted.its, to_plate);
    for (double z : { 0.5, 4., 7.5 }) {
        CAPTURE(z);
        const std::vector<float> at{ float(z) };
        // Without the hairs along the sides that the rounding of the coordinates makes.
        const ExPolygons gone = opening_ex(diff_ex(slice_mesh_ex(plate, at).front(), slice_mesh_ex(parted.its, at).front()), scaled<float>(0.001));
        const Vec2d      size = unscale(get_extents(gone).size());
        CAPTURE(size.transpose());
        CHECK(pi_mm2(gone) > 0.);
        // 0.01 mm each way, a little more in the later rounds.
        CHECK(size.x() < 0.15);
        CHECK(size.y() < 0.15);
    }
}

TEST_CASE("Painted inset, permanent: a cut part is no text and no copy of a file any more", "[PaintedInset][PaintedInsetPermanent]")
{
    const bool text = GENERATE(false, true);
    CAPTURE(text);
    PiPermanent p(pi_config(0.6), {pi_plate()}, [text](Model &m) {
        ModelObject &o = *m.objects.front();
        pi_paint(*o.volumes.front(), pi_top(3.));
        // Another one that is not cut.
        ModelVolume *other = o.add_volume(pi_box(40, 0, 0, 50, 10, 3));
        for (ModelVolume *v : o.volumes) {
            v->source.input_file = "plate.stl";
            if (text) {
                v->text_configuration.emplace();
                v->emboss_shape.emplace();
            }
        }
        other->name = "other";
    });
    REQUIRE(p.result.ok());
    CHECK(std::count_if(p.result.differences.begin(), p.result.differences.end(), [](const std::string &d) { return d.find("text or SVG") != std::string::npos; }) == (text ? 1 : 0));
    CHECK_FALSE(p.volume(0).text_configuration.has_value());
    CHECK_FALSE(p.volume(0).emboss_shape.has_value());
    CHECK(p.volume(0).source.input_file.empty());
    CHECK(p.volume(1).text_configuration.has_value() == text);
    CHECK(p.volume(1).emboss_shape.has_value() == text);
    CHECK(p.volume(1).source.input_file == "plate.stl");
}

TEST_CASE("Painted inset, permanent: how long it takes", "[.][PaintedInsetSpeed][PaintedInsetPermanentSpeed]")
{
    const int shape = GENERATE(0, 1, 2, 3);
    PiSliced  s(pi_config(0.6, true), {shape == 0 ? pi_box(0, 0, 0, 100, 100, 6) : make_sphere(20., shape == 3 ? PI / 400. : PI / 90.)}, [shape](Model &m) {
        ModelVolume &v = *m.objects.front()->volumes.front();
        if (shape == 0)
            pi_sample(v, [](const Vec3d &p) { return p.z() > 5.99 && std::hypot(std::fmod(p.x(), 3.) - 1.5, std::fmod(p.y(), 3.) - 1.5) < 1.; }, 0.05f, 0.3f);
        else if (shape < 3)
            pi_sample(v, [shape](const Vec3d &p) { return p.x() > 0. && std::hypot(p.y(), p.z() - 5.) < (shape == 1 ? 3. : 12.); });
        else
            pi_paint(v, [](const Vec3d &, const Vec3d &n) { return n.z() > -0.6 && n.x() > 0.; });
    });
    const ModelVolume &v         = *s.model.objects.front()->volumes.front();
    const size_t       triangles = v.inset_facets.get_facets_strict(v, EnforcerBlockerType::INSET).indices.size();
    const auto         start     = std::chrono::steady_clock::now();
    const auto         result    = PaintedInset::make_permanent(*s.model.objects.front(), s.config);
    WARN("permanent " << shape << ": " << triangles << " painted triangles, " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s, " << result.error
                      << (result.parts.empty() ? 0 : result.parts.front().mesh.its.indices.size()) << " triangles");
}

// ---- How straight the sides of a pocket in a slope are.

namespace {

// A block 22 mm wide in y with a slope of 14 mm that rises along x from 4 mm, and 6 mm of level top behind it. The slope has edges along a
// rectangle from 3 to 11 mm up and from 6 to 16 mm across.
struct PiRamp
{
    // The last two are painted up to the sides, where a wall stays; in the last the sides lean in.
    enum Paint { Whole, Fine, Sampled, Diagonal, Brush, Edge, Leaning };

    double      rise, depth, left, right, lean{ 0. }, skew{ 0. };
    Vec3d       origin{ 0, 0, 4 }, u{ Vec3d::UnitY() }, v, n;
    TriangleMesh mesh;

    PiRamp(double degrees, double depth, Paint paint) : rise(degrees * PI / 180.), depth(depth), left(paint == Brush ? 8. : 6.), right(paint == Brush ? 14. : 16.)
    {
        v = Vec3d(std::cos(rise), 0., std::sin(rise));
        n = Vec3d(-std::sin(rise), 0., std::cos(rise));
        const auto steps = [paint](std::vector<double> at) {
            std::vector<double> out{ at.front() };
            for (size_t i = 1; i < at.size(); ++i) {
                const int parts = paint == Fine ? std::max(1, int(std::round((at[i] - at[i - 1]) / 0.7))) : 1;
                for (int k = 1; k <= parts; ++k)
                    out.push_back(at[i - 1] + (at[i] - at[i - 1]) * k / parts);
            }
            return out;
        };
        if (paint == Diagonal)
            skew = PI / 6.;
        if (paint == Edge || paint == Leaning) {
            left  = 0.;
            right = paint == Edge ? 22. : 32.;
            lean  = paint == Edge ? 0. : std::tan(PI / 7.);
        }
        const double              c  = std::cos(rise);
        const bool                own = paint == Whole || paint == Fine;
        const std::vector<double> xs = steps(own ? std::vector<double>{ 0., 3. * c, 11. * c, 14. * c, 14. * c + 6. } : std::vector<double>{ 0., 14. * c, 14. * c + 6. });
        const std::vector<double> ys = steps(own ? std::vector<double>{ 0., 6., 16., 22. } : std::vector<double>{ 0., paint == Leaning ? 32. : 22. });
        indexed_triangle_set      its;
        const int                 nx = int(xs.size()), ny = int(ys.size());
        const auto                id = [ny](int i, int j, int top) { return 2 * (i * ny + j) + top; };
        for (double x : xs)
            for (double y : ys) {
                its.vertices.emplace_back(float(x), float(y), 0.f);
                const double z = 4. + std::tan(rise) * std::min(x, 14. * c);
                its.vertices.emplace_back(float(x), float(y + (y > 10. ? -1. : 1.) * lean * z), float(z));
            }
        for (int i = 0; i + 1 < nx; ++i)
            for (int j = 0; j + 1 < ny; ++j) {
                its.indices.emplace_back(id(i, j, 1), id(i + 1, j, 1), id(i + 1, j + 1, 1));
                its.indices.emplace_back(id(i, j, 1), id(i + 1, j + 1, 1), id(i, j + 1, 1));
                its.indices.emplace_back(id(i, j, 0), id(i + 1, j + 1, 0), id(i + 1, j, 0));
                its.indices.emplace_back(id(i, j, 0), id(i, j + 1, 0), id(i + 1, j + 1, 0));
            }
        const auto side = [&](int a, int b, int c, int d) {
            its.indices.emplace_back(id(a, b, 0), id(c, d, 0), id(c, d, 1));
            its.indices.emplace_back(id(a, b, 0), id(c, d, 1), id(a, b, 1));
        };
        for (int i = 0; i + 1 < nx; ++i) {
            side(i, 0, i + 1, 0);
            side(i + 1, ny - 1, i, ny - 1);
        }
        for (int j = 0; j + 1 < ny; ++j) {
            side(nx - 1, j, nx - 1, j + 1);
            side(0, j + 1, 0, j);
        }
        mesh = TriangleMesh(its);
    }
    // Across the slope, up the slope and below it, of a point of the object.
    Vec3d place(const Vec3d &p) const
    {
        // Turned about the middle of the paint, where that lies across the slope.
        const double a = u.dot(p - origin) - 11., b = v.dot(p - origin) - 7., c = std::cos(skew), s = std::sin(skew);
        return Vec3d(11. + c * a + s * b, 7. - s * a + c * b, -n.dot(p - origin));
    }
    bool  walled() const { return left == 0.; }
    // How far a point is beside the two sides of the pocket.
    std::array<double, 2> beside(const Vec3d &p) const { const double across = lean > 0. ? p.y() : place(p).x(); return { left + lean * p.z() - across, across - (right - lean * p.z()) }; }

    void paint(Model &m, Paint how, double turn) const
    {
        ModelObject &object = *m.objects.front();
        object.instances.front()->set_rotation(Vec3d(0., 0., turn * PI / 180.));
        ModelVolume &volume = *object.volumes.front();
        const auto   within = [this](const Vec3d &p) {
            const Vec3d q = place(p);
            return std::abs(q.z()) < 0.01 && (walled() || (q.x() > 6. && q.x() < 16. && q.y() > 3. && q.y() < 11.));
        };
        if (how != Sampled && how != Diagonal && how != Brush)
            pi_paint(volume, [&within](const Vec3d &c, const Vec3d &) { return within(c); });
        else if (how != Brush)
            pi_sample(volume, within, 0.05f, 0.3f);
        else {
            const Transform3f to_mesh = volume.get_matrix().inverse().cast<float>();
            const Vec3f       p = to_mesh * Vec3d(origin + 11. * u + 5. * v).cast<float>(), q = to_mesh * Vec3d(origin + 11. * u + 9. * v).cast<float>();
            const Vec3f       eye = p + 50.f * n.cast<float>();
            TriangleSelector  selector(volume.mesh(), 0.6f);
            int               facet = -1;
            const auto       &its   = volume.mesh().its;
            for (int f = 0; f < int(its.indices.size()) && facet < 0; ++f) {
                const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)], w = (b - a).cross(c - a);
                if (w.normalized().dot(n.cast<float>()) > 0.99f && std::abs(w.normalized().dot(p - a)) < 0.01f && w.dot((b - a).cross(p - a)) >= 0.f &&
                    w.dot((c - b).cross(p - b)) >= 0.f && w.dot((a - c).cross(p - c)) >= 0.f)
                    facet = f;
            }
            REQUIRE(facet >= 0);
            const TriangleSelector::ClippingPlane no_clip;
            selector.select_patch(facet, std::make_unique<TriangleSelector::Capsule2D>(p, q, eye, 3.f, Transform3d::Identity(), no_clip), EnforcerBlockerType::INSET,
                                  Transform3d::Identity(), true, 0.f);
            volume.inset_facets.set(selector);
        }
    }
};

// How far a pocket is off its two straight sides, mm: into the part, and into the pocket.
struct PiOff
{
    double out{ 0. }, in{ 0. };
    int    left{ 0 }, right{ 0 }; // points seen of each side
    Vec3d  worst_at{ Vec3d::Zero() };

    double worst() const { return std::max(out, in); }
    // A line between two points of the object: half way up the slope, `margin` away from the painted face and from the floor.
    void add(const PiRamp &ramp, const Vec3d &a, const Vec3d &b, double margin = 0.19)
    {
        const int steps = std::max(1, int((b - a).norm() / 0.02));
        for (int k = 0; k <= steps; ++k) {
            const Vec3d p = a + (b - a) * (double(k) / steps), q = ramp.place(p);
            if (q.y() < 5.5 || q.y() > 8.5 || q.z() < margin || q.z() > ramp.depth - margin)
                continue;
            const std::array<double, 2> by = ramp.beside(p);
            for (size_t side : { 0, 1 })
                if (std::abs(by[side]) < 0.6) {
                    ++(side == 0 ? left : right);
                    if (std::abs(by[side]) > worst())
                        worst_at = q;
                    out = std::max(out, by[side]);
                    in  = std::max(in, -by[side]);
                }
        }
    }
    std::string text() const
    {
        const auto um = [](double mm) { return std::to_string(int(std::lround(1000. * mm))); };
        return um(out) + "/" + um(in) + " um" + (worst() > 0.02 ? " at " + um(worst_at.x()) + " " + um(worst_at.y()) + " " + um(worst_at.z()) : "") +
            (left > 0 && right > 0 ? "" : ", a side is missing");
    }
};

// The mesh, cut along the slope at several depths; or right below the painted face and right above the floor, where teeth are seen.
PiOff pi_mesh_off(const PiRamp &ramp, const TriangleMesh &mesh, const Transform3d &to_object, bool at_ends = false)
{
    PiOff               out;
    std::vector<double> depths;
    if (at_ends)
        for (double d : { 0.01, 0.03, 0.05, 0.1 })
            depths.insert(depths.end(), { d, ramp.depth - d });
    else
        for (double deep = 0.2; deep < ramp.depth - 0.19; deep += 0.05)
            depths.push_back(deep);
    for (const stl_triangle_vertex_indices &t : mesh.its.indices)
        for (double deep : depths) {
            std::vector<Vec3d> cut;
            for (int k = 0; k < 3; ++k) {
                const Vec3d  a = to_object * mesh.its.vertices[t[k]].cast<double>(), b = to_object * mesh.its.vertices[t[(k + 1) % 3]].cast<double>();
                const double from = ramp.place(a).z() - deep, until = ramp.place(b).z() - deep;
                if ((from < 0.) != (until < 0.))
                    cut.push_back(a + from / (from - until) * (b - a));
            }
            if (cut.size() == 2)
                out.add(ramp, cut[0], cut[1], at_ends ? 0.005 : 0.19);
        }
    return out;
}

// The outlines of the layers.
PiOff pi_layers_off(const PiRamp &ramp, const PiSliced &s)
{
    PiOff             out;
    const Transform3d back = s.object().trafo_centered().inverse();
    for (int i = 0; i < s.count(); ++i)
        for (const ExPolygon &e : pi_outline(s.layer(i)))
            for (const Line &line : to_lines(e)) {
                const Vec2d a = unscale(line.a), b = unscale(line.b);
                out.add(ramp, back * Vec3d(a.x(), a.y(), s.layer(i).slice_z), back * Vec3d(b.x(), b.y(), s.layer(i).slice_z));
            }
    return out;
}

struct PiStraight
{
    std::string error, name;
    PiOff       mesh, mesh_ends, print, print_of_mesh;

    PiStraight(PiRamp::Paint how, double degrees, double turn, double height, bool keep_wall)
    {
        PiRamp ramp(degrees, 0.8, how);
        auto   config = pi_config(0.8, keep_wall || ramp.walled());
        config.set_deserialize_strict({{"layer_height", height}});
        PiPermanent p(config, {ramp.mesh}, [&](Model &m) { ramp.paint(m, how, turn); });
        if (ramp.walled()) {
            const double wall = pi_two_lines(p.painted.layer(20));
            ramp.left += wall;
            ramp.right -= wall;
        }
        static const char *names[] = { "whole", "fine", "rectangle", "diagonal", "brush", "edge", "leaning" };
        name  = std::string(names[int(how)]) + (keep_wall ? ", wall on" : "") + ", " + std::to_string(int(degrees)) + " degrees, turned " + std::to_string(int(turn)) + ", layers " +
            std::to_string(height).substr(0, 4);
        error = p.result.error;
        if (!p.result.ok())
            return;
        mesh          = pi_mesh_off(ramp, p.result.parts.front().mesh, p.painted.model.objects.front()->volumes.front()->get_matrix());
        mesh_ends     = pi_mesh_off(ramp, p.result.parts.front().mesh, p.painted.model.objects.front()->volumes.front()->get_matrix(), true);
        print         = pi_layers_off(ramp, p.painted);
        print_of_mesh = pi_layers_off(ramp, *p.made);
    }
    std::string text() const { return name + ": " + error + "mesh " + mesh.text() + ", at face and floor " + mesh_ends.text() + "; print " + print.text() + "; print of the mesh " + print_of_mesh.text(); }
};

} // namespace

TEST_CASE("Painted inset: the sides of a pocket on a slope are straight", "[PaintedInset][PaintedInsetPermanent][PaintedInsetStraight]")
{
    const auto [how, keep_wall, mesh_off] = GENERATE(table<PiRamp::Paint, bool, double>({
        { PiRamp::Whole, true, 0.001 },
        { PiRamp::Sampled, false, 0.01 },
        { PiRamp::Diagonal, true, 0.03 }, // the paint has steps of 0.05 mm, and a side is as smooth as the slicer makes it
        { PiRamp::Brush, true, 0.04 },
        { PiRamp::Edge, true, 0.001 },
        { PiRamp::Leaning, true, 0.001 },
    }));
    const double degrees        = GENERATE(20., 35., 45., 60.);
    const auto [turn, height]   = GENERATE(table<double, double>({ { 0., 0.2 }, { 30., 0.12 }, { 90., 0.2 } }));
    const PiStraight s(how, degrees, turn, height, keep_wall);
    INFO(s.text());
    REQUIRE(s.error.empty());
    CHECK(s.mesh.left > 0);
    CHECK(s.mesh.right > 0);
    CHECK(s.mesh.worst() < mesh_off);
    const bool stepped = how == PiRamp::Diagonal || how == PiRamp::Brush;
    CHECK(s.mesh_ends.left > 0);
    CHECK(s.mesh_ends.right > 0);
    CHECK(s.mesh_ends.worst() < (stepped ? 0.1 : mesh_off));
    CHECK(s.print.left > 0);
    CHECK(s.print.right > 0);
    // Where the paint itself has steps, a single corner of a layer can lie farther off.
    const double print_off = stepped ? 0.1 : 0.02;
    CHECK(s.print.worst() < print_off);
    CHECK(s.print_of_mesh.worst() < print_off);
}

TEST_CASE("Painted inset: how straight the sides on slopes are", "[.][PaintedInsetStraightTable]")
{
    for (PiRamp::Paint how : { PiRamp::Whole, PiRamp::Fine, PiRamp::Sampled, PiRamp::Diagonal, PiRamp::Brush, PiRamp::Edge, PiRamp::Leaning })
        for (double degrees : { 20., 35., 45., 60. })
            for (double turn : { 0., 30., 90. })
                for (double height : { 0.2, 0.12 })
                    std::cout << PiStraight(how, degrees, turn, height, true).text() << std::endl;
}
