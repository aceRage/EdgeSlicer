// Painted inset (libslic3r/PaintedInset.hpp): painted areas are sunk into the part by a depth in mm.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PaintedInset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/ResinWells.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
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
        Test::init_print(std::move(copy), print, model, config);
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
    SECTION("colour: walls and floor print in what the layers had there")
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
        // The painted colour reaches as deep as the top shell: four layers here. A floor within that has the colour,
        // a deeper one the part's own filament.
        const Layer &floor    = s.layer(14 - layers);
        double       coloured = 0.;
        for (const LayerRegion *region : floor.regions())
            if (region->region().config().wall_filament.value == 2)
                coloured += pi_mm2(intersection_ex(to_expolygons(region->slices.surfaces), inner));
        CAPTURE(deep, coloured, pi_mm2(inner));
        CHECK_THAT(coloured, Catch::WithinAbs(deep ? 0. : pi_mm2(inner), 1.));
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
void pi_sample(ModelVolume &volume, const std::function<bool(const Vec3d &)> &where, float step = 0.05f)
{
    TriangleSelector  selector(volume.mesh(), step);
    const Transform3d to_object = volume.get_matrix();
    selector.resample([&where, to_object](const Vec3f &local) {
        TriangleSelector::SampledState state;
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

// A tube, radius 8 mm inside and 15 mm outside, of `n` flat sides.
TriangleMesh pi_tube(int n, float height)
{
    indexed_triangle_set its;
    for (int k = 0; k < n; ++k) {
        const float c = float(std::cos(2. * PI * k / n)), s = float(std::sin(2. * PI * k / n));
        for (float r : {8.f, 15.f})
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

} // namespace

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
