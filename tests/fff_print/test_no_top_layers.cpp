// "No top layers" paint (libslic3r/NoTopLayers.hpp): a painted level top prints open, as walls and sparse infill up to its surface.
// The checks look at what is extruded, not at the types of the surfaces: a solid line on a painted area is a fault, whoever made it.

#include <catch2/catch.hpp>

#include "libslic3r/AABBTreeIndirect.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/NoTopLayers.hpp"
#include "libslic3r/PaintedInset.hpp"
#include "libslic3r/PaintedInsetPermanent.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ResinWells.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

using NtItems = std::vector<std::pair<std::string, std::string>>;

// Four solid layers under a top, three at the bottom. One wall on top, so that a painted area can be told by its walls too.
DynamicPrintConfig nt_config(const NtItems &extra = {})
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"wall_generator", "arachne"},
                                   {"wall_loops", 3},
                                   {"only_one_wall_top", 1},
                                   {"top_shell_layers", 4},
                                   {"top_shell_thickness", 0.0},
                                   {"bottom_shell_layers", 3},
                                   {"bottom_shell_thickness", 0.0},
                                   {"sparse_infill_density", "15%"},
                                   {"sparse_infill_pattern", "grid"},
                                   {"elefant_foot_compensation", 0},
                                   {"skirt_loops", 0},
                                   {"brim_type", "no_brim"}});
    for (const auto &[key, value] : extra)
        config.set_deserialize_strict(key, value);
    return config;
}

TriangleMesh nt_box(double x0, double y0, double z0, double x1, double y1, double z1)
{
    TriangleMesh mesh = make_cube(x1 - x0, y1 - y0, z1 - z0);
    mesh.translate(float(x0), float(y0), float(z0));
    return mesh;
}

// 30 x 20 x 6 mm, layers 0 to 29.
TriangleMesh nt_block() { return nt_box(0, 0, 0, 30, 20, 6); }
constexpr int NT_TOP = 29;

using NtFace = std::function<bool(const Vec3d &centre, const Vec3d &normal)>;

NtFace nt_level(double z)
{
    return [z](const Vec3d &c, const Vec3d &n) { return n.z() > 0.99 && std::abs(c.z() - z) < 0.01; };
}

// Whole triangles of the part.
void nt_faces(ModelVolume &volume, const NtFace &where, FacetsAnnotation ModelVolume::*layer = &ModelVolume::open_top_facets,
              EnforcerBlockerType state = EnforcerBlockerType::OPEN_TOP)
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

// Part of the faces, by a state for each spot. In the coordinates of the object.
void nt_where(ModelVolume &volume, const std::function<int(const Vec3d &)> &state, FacetsAnnotation ModelVolume::*layer = &ModelVolume::open_top_facets)
{
    const Transform3d m = volume.get_matrix();
    TriangleSelector  selector(volume.mesh(), 0.1f);
    selector.resample([&](const Vec3f &p) {
        TriangleSelector::SampledState s;
        s.leaf_area = 0.3f;    // finds a small spot in a large triangle
        s.state     = EnforcerBlockerType(state(m * p.cast<double>()));
        return s;
    }, 0.1f);
    (volume.*layer).set(selector);
}

std::function<int(const Vec3d &)> nt_disc(double x, double y, double z, double radius, int state = 1)
{
    return [=](const Vec3d &p) { return std::abs(p.z() - z) < 1e-3 && std::hypot(p.x() - x, p.y() - y) < radius ? state : 0; };
}

ModelVolume &nt_part(Model &model, size_t i = 0) { return *model.objects.front()->volumes[i]; }

std::function<void(Model &)> nt_paint(const NtFace &where)
{
    return [where](Model &model) { nt_faces(nt_part(model), where); };
}

struct NtSliced
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;

    NtSliced(const DynamicPrintConfig &c, const TriangleMesh &mesh, const std::function<void(Model &)> &prepare, bool process = true) : config(c)
    {
        Test::init_print(std::vector<TriangleMesh>{ mesh }, print, model, config, false, false);
        if (prepare)
            prepare(model);
        print.apply(model, config);
        if (process)
            print.process();
    }
    void               again() { print.apply(model, config); print.process(); }
    const PrintObject &object(size_t i = 0) const { return *print.objects()[i]; }
    int                count() const { return int(object().layer_count()); }
    const Layer       &layer(int i) const { return *object().get_layer(i); }
    ExPolygons         area(double x0, double y0, double x1, double y1) const
    {
        Polygon p{ Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1) };
        p.translate(-object().center_offset());
        return { ExPolygon(p) };
    }
    ExPolygons disc(double x, double y, double radius) const
    {
        Polygon p;
        for (int k = 0; k < 90; ++k)
            p.points.emplace_back(Point::new_scale(x + radius * std::cos(k * PI / 45.), y + radius * std::sin(k * PI / 45.)));
        p.translate(-object().center_offset());
        return { ExPolygon(p) };
    }
};

double nt_mm2(const ExPolygons &expolygons)
{
    double a = 0;
    for (const ExPolygon &e : expolygons)
        a += e.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

bool nt_is_wall(ExtrusionRole role) { return role == erPerimeter || role == erExternalPerimeter || role == erOverhangPerimeter; }
bool nt_is_sparse(ExtrusionRole role) { return role == erInternalInfill; }
bool nt_is_ironing(ExtrusionRole role) { return role == erIroning; }
bool nt_is_solid(ExtrusionRole role)
{
    return role == erSolidInfill || role == erTopSolidInfill || role == erBottomSurface || role == erBridgeInfill || role == erInternalBridgeInfill ||
           role == erIroning;
}

// How much of `area` the extrusions of a kind cover on a layer, mm2.
double nt_covered(const Layer &layer, const ExPolygons &area, bool (*kind)(ExtrusionRole))
{
    Polygons beads;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntityCollection *all : { &region->perimeters, &region->fills }) {
            const ExtrusionEntityCollection flat = all->flatten();
            for (const ExtrusionEntity *e : flat.entities) {
                const std::vector<ExtrusionPath> *paths = nullptr;
                if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(e))
                    paths = &loop->paths;
                else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(e))
                    paths = &multi->paths;
                if (paths != nullptr) {
                    for (const ExtrusionPath &path : *paths)
                        if (kind(path.role()))
                            path.polygons_covered_by_width(beads, 0.f);
                } else if (kind(e->role()))
                    e->polygons_covered_by_width(beads, 0.f);
            }
        }
    return nt_mm2(intersection_ex(area, union_(beads)));
}

double nt_solid(const Layer &layer, const ExPolygons &area) { return nt_covered(layer, area, nt_is_solid); }
double nt_sparse(const Layer &layer, const ExPolygons &area) { return nt_covered(layer, area, nt_is_sparse); }

// The lowest layer of the shell beside an open area. The internal bridge that carries it ends on the next lines of the sparse infill, as
// under any shell, and reaches in that far. Nothing else is solid.
void nt_check_only_bridged(const Layer &layer, const ExPolygons &area)
{
    CAPTURE(layer.print_z);
    CHECK(nt_covered(layer, area, [](ExtrusionRole role) { return nt_is_solid(role) && role != erInternalBridgeInfill; }) < 0.05);
}

// Open: sparse infill and nothing solid.
void nt_check_open(const Layer &layer, const ExPolygons &area)
{
    CAPTURE(layer.print_z);
    CHECK(nt_solid(layer, area) == 0.);
    CHECK(nt_sparse(layer, area) > 0.1 * nt_mm2(area));
}

void nt_check_closed(const Layer &layer, const ExPolygons &area)
{
    CAPTURE(layer.print_z);
    // The lines of an internal bridge do not touch.
    CHECK(nt_solid(layer, area) > 0.85 * nt_mm2(area));
}

// The G-code without its "; generated by ... at <time>" line: two slices can straddle a second.
std::string nt_gcode(Print &print)
{
    std::string  gcode = Test::gcode(print);
    const size_t begin = gcode.find("; generated by ");
    REQUIRE(begin != std::string::npos);
    gcode.erase(begin, gcode.find('\n', begin) - begin);
    return gcode;
}

// The extrusions of the two are the same.
void nt_check_same(const NtSliced &a, const NtSliced &b)
{
    const auto sums = [](const ExtrusionEntityCollection &all) {
        const ExtrusionEntityCollection flat = all.flatten();
        double                          length = 0., volume = 0.;
        for (const ExtrusionEntity *e : flat.entities) {
            length += e->length();
            volume += e->total_volume();
        }
        return std::vector<double>{ double(flat.entities.size()), length, volume };
    };
    REQUIRE(a.count() == b.count());
    for (int i = 0; i < a.count(); ++i) {
        CAPTURE(i);
        REQUIRE(a.layer(i).region_count() == b.layer(i).region_count());
        for (size_t r = 0; r < a.layer(i).region_count(); ++r) {
            CHECK(sums(a.layer(i).get_region(int(r))->perimeters) == sums(b.layer(i).get_region(int(r))->perimeters));
            CHECK(sums(a.layer(i).get_region(int(r))->fills) == sums(b.layer(i).get_region(int(r))->fills));
        }
    }
}

std::string nt_notice(const PrintObject &object)
{
    for (const PrintStateBase::Warning &w : object.step_state_with_warnings(posDetectOverhangsForLift).warnings)
        if (w.current && w.message_id == int(PrintStateBase::SlicingNoTopLayers))
            return w.message;
    return {};
}

} // namespace

TEST_CASE("No top layers: the line about an object", "[NoTopLayers]")
{
    NoTopLayersSummary s;
    s.not_level = 1;
    CHECK(s.notice().empty());
    s.enabled = true;
    CHECK(s.notice() == "No top layers: 1 not made (1 not a level top).");
    s.in_pocket = 2;
    s.too_small = 1;
    CHECK(s.notice() == "No top layers: 3 not made (1 not a level top, 2 in a pocket), 1 closed on top (1 too small).");
    s.other_solid = 1;
    s.support     = 1;
    CHECK(s.notice() == "No top layers: 3 not made (1 not a level top, 2 in a pocket), 2 closed on top (1 too small, 1 in other solid layers). "
                        "Supports stand on areas without top layers (1). Block supports there or expect a rough base.");
    s         = {};
    s.enabled = true;
    CHECK(s.notice().empty());
    s.support = 2;
    CHECK(s.notice() == "Supports stand on areas without top layers (2). Block supports there or expect a rough base.");
    s.vase = true;
    CHECK(s.notice() == "Spiral vase: No top layers paint is not used.");
}

TEST_CASE("No top layers: a whole painted top is open, with all its walls", "[NoTopLayers]")
{
    const std::string generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    const auto     config = nt_config({ { "wall_generator", generator } });
    const NtSliced plain(config, nt_block(), {}), open(config, nt_block(), nt_paint(nt_level(6.)));
    REQUIRE(plain.count() == NT_TOP + 1);
    REQUIRE(open.count() == NT_TOP + 1);
    const ExPolygons inner = open.area(2, 2, 28, 18), all = open.area(-1, -1, 31, 21);
    for (int i = NT_TOP - 3; i <= NT_TOP; ++i)
        nt_check_closed(plain.layer(i), inner);
    for (int i = 3; i <= NT_TOP; ++i)
        nt_check_open(open.layer(i), inner);
    for (int i = 0; i < 3; ++i)
        nt_check_closed(open.layer(i), inner);
    // As many walls as further down, where the plain one has a single wall.
    const double walls = nt_covered(open.layer(15), all, nt_is_wall);
    CHECK_THAT(nt_covered(open.layer(NT_TOP), all, nt_is_wall), Catch::WithinRel(walls, 0.02));
    CHECK(nt_covered(plain.layer(NT_TOP), all, nt_is_wall) < 0.5 * walls);
    CHECK(open.object().no_top_layers().enabled);
    CHECK(nt_notice(open.object()).empty());
    CHECK_FALSE(plain.object().no_top_layers().enabled);
}

TEST_CASE("No top layers: half of a top", "[NoTopLayers]")
{
    // The last layer has nothing above it, a step has.
    const std::string generator = GENERATE("classic", "arachne");
    const bool        step      = GENERATE(false, true);
    CAPTURE(generator, step);
    TriangleMesh mesh = nt_block();
    if (step)
        mesh.merge(nt_box(0, 17, 6, 30, 20, 9));
    const NtSliced s(nt_config({ { "wall_generator", generator } }), mesh, [step](Model &m) {
        // Not the underside of the step.
        nt_where(nt_part(m), [step](const Vec3d &p) { return std::abs(p.z() - 6.) < 1e-3 && p.x() < 15. && (!step || p.y() < 16.9) ? 1 : 0; });
    });
    const double y1 = step ? 15 : 18;
    // The skin of the other half reaches in by less than 2.5 mm, the solid layers under it by about a line.
    const ExPolygons painted = s.area(2, 2, 12.5, y1), below = s.area(2, 2, 13.5, y1), rest = s.area(16, 2, 28, y1);
    nt_check_open(s.layer(NT_TOP), painted);
    nt_check_closed(s.layer(NT_TOP), rest);
    for (int i = NT_TOP - 3; i < NT_TOP; ++i) {
        // The walls of the step need solid layers under them as well, from its first layer on.
        if (i == NT_TOP - 3 || (step && i == NT_TOP - 2))
            nt_check_only_bridged(s.layer(i), below);
        else
            nt_check_open(s.layer(i), below);
        nt_check_closed(s.layer(i), rest);
    }
    // Right under the bridge lie a few solid spots, as anywhere.
    nt_check_open(s.layer(NT_TOP - 5), s.area(2, 2, 28, y1));
    // Three walls beside the painted half, one beside the other.
    const ExPolygons strip_open = s.area(3, -1, 11, 2.5), strip_rest = s.area(19, -1, 27, 2.5);
    CHECK_THAT(nt_covered(s.layer(NT_TOP), strip_open, nt_is_wall), Catch::WithinRel(nt_covered(s.layer(15), strip_open, nt_is_wall), 0.03));
    CHECK(nt_covered(s.layer(NT_TOP), strip_rest, nt_is_wall) < 0.5 * nt_covered(s.layer(15), strip_rest, nt_is_wall));
    CHECK(s.object().no_top_layers().solid() == 0);
    CHECK(nt_notice(s.object()).empty());
}

TEST_CASE("No top layers: every way to make the shells, with another region around", "[NoTopLayers]")
{
    const std::string shells    = GENERATE("none", "ensure_critical_only", "ensure_moderate", "ensure_all");
    const bool        interface = GENERATE(false, true);
    // A modifier through the whole height, or in the two topmost layers only. The part below a thin one ends inside of the block: with
    // interface shells it has a top of its own there, which is not painted.
    const bool        thin      = GENERATE(false, true);
    // Or the painted top is not on the last layer.
    const bool        step      = GENERATE(false, true);
    if (thin && interface)
        return;
    CAPTURE(shells, interface, thin, step);
    TriangleMesh mesh = nt_block();
    if (step)
        mesh.merge(nt_box(0, 17, 6, 30, 20, 9));
    const double y1 = step ? 15 : 17;
    const auto config = nt_config({ { "ensure_vertical_shell_thickness", shells }, { "interface_shells", interface ? "1" : "0" } });
    const auto with   = [thin](bool paint) {
        return [thin, paint](Model &m) {
            m.objects.front()->add_volume(nt_box(10, -1, thin ? 5.6 : -1., 20, 21, 7), ModelVolumeType::PARAMETER_MODIFIER)
                ->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(25));
            if (paint)
                nt_faces(nt_part(m), nt_level(6.));
        };
    };
    const NtSliced plain(config, mesh, with(false)), open(config, mesh, with(true));
    REQUIRE(open.object().num_printing_regions() == 2);
    const ExPolygons middle = open.area(12.5, 3, 17.5, y1), side = open.area(3, 3, 7.5, y1);
    nt_check_closed(plain.layer(NT_TOP), middle);
    for (int i = NT_TOP - 6; i <= NT_TOP; ++i)
        for (const ExPolygons &area : { middle, side })
            if (step && i == NT_TOP - 2)
                nt_check_only_bridged(open.layer(i), area);
            else
                nt_check_open(open.layer(i), area);
    CHECK(nt_notice(open.object()).empty());
}

TEST_CASE("No top layers: the floor of a closed cavity", "[NoTopLayers]")
{
    // From 2 to 4 mm, under a ceiling that bridges 10 mm.
    TriangleMesh mesh = nt_block();
    MeshBoolean::cgal::minus(mesh, nt_box(5, 5, 2, 25, 15, 4));
    const NtSliced   plain(nt_config(), mesh, {}), open(nt_config(), mesh, nt_paint(nt_level(2.)));
    const ExPolygons floor = open.area(8, 8, 22, 12);
    for (int i = 6; i < 10; ++i) {
        nt_check_closed(plain.layer(i), floor);
        // The walls of the cavity need solid layers under them, from its first layer on.
        if (i == 7)
            nt_check_only_bridged(open.layer(i), floor);
        else
            nt_check_open(open.layer(i), floor);
    }
    // The ceiling and the top as before.
    for (int i = 20; i <= NT_TOP; ++i) {
        CAPTURE(i);
        CHECK(nt_solid(open.layer(i), floor) == nt_solid(plain.layer(i), floor));
    }
    CHECK(nt_solid(open.layer(20), floor) > 0.9 * nt_mm2(floor));
    CHECK(nt_notice(open.object()).empty());
}

TEST_CASE("No top layers: areas that print solid all the same", "[NoTopLayers]")
{
    SECTION("too small for sparse infill")
    {
        const double   radius = GENERATE(1.5, 2.5);
        const NtSliced s(nt_config(), nt_block(), [radius](Model &m) { nt_where(nt_part(m), nt_disc(15, 10, 6, radius)); });
        // Walls and solid infill.
        const auto       closes = [](ExtrusionRole role) { return nt_is_wall(role) || nt_is_solid(role) || role == erGapFill; };
        const ExPolygons spot   = s.disc(15, 10, radius);
        CHECK(nt_covered(s.layer(NT_TOP), spot, closes) > 0.85 * nt_mm2(spot));
        CHECK(nt_sparse(s.layer(NT_TOP), spot) == 0.);
        CHECK(nt_notice(s.object()) == "No top layers: 1 closed on top (1 too small).");
    }
    SECTION("large enough")
    {
        const NtSliced s(nt_config(), nt_block(), [](Model &m) { nt_where(nt_part(m), nt_disc(15, 10, 6, 7.)); });
        nt_check_open(s.layer(NT_TOP), s.disc(15, 10, 4.));
        CHECK(nt_notice(s.object()).empty());
    }
    SECTION("in the bottom layers")
    {
        const NtSliced s(nt_config(), nt_box(0, 0, 0, 30, 20, 0.6), nt_paint(nt_level(0.6)));
        nt_check_closed(s.layer(2), s.area(3, 3, 27, 17));
        CHECK(nt_notice(s.object()) == "No top layers: 1 closed on top (1 in other solid layers).");
    }
    SECTION("100 % infill is what was asked for")
    {
        const NtSliced s(nt_config({ { "sparse_infill_density", "100%" }, { "sparse_infill_pattern", "rectilinear" } }), nt_block(), nt_paint(nt_level(6.)));
        nt_check_closed(s.layer(NT_TOP), s.area(3, 3, 27, 17));
        CHECK(nt_notice(s.object()).empty());
    }
}

TEST_CASE("No top layers: kinds of infill", "[NoTopLayers]")
{
    SECTION("no infill: only walls")
    {
        const NtSliced   s(nt_config({ { "sparse_infill_density", "0%" } }), nt_block(), nt_paint(nt_level(6.)));
        const ExPolygons inner = s.area(3, 3, 27, 17);
        for (int i = 3; i <= NT_TOP; ++i) {
            CAPTURE(i);
            CHECK(nt_solid(s.layer(i), inner) == 0.);
            CHECK(nt_sparse(s.layer(i), inner) == 0.);
        }
        CHECK(nt_notice(s.object()).empty());
    }
    SECTION("patterns that grow towards a top still reach it")
    {
        const std::string pattern = GENERATE("lightning", "adaptivecubic", "supportcubic", "gyroid", "crosshatch");
        CAPTURE(pattern);
        const NtSliced   s(nt_config({ { "sparse_infill_pattern", pattern } }), nt_block(), nt_paint(nt_level(6.)));
        const ExPolygons inner = s.area(3, 3, 27, 17);
        for (int i = NT_TOP - 4; i <= NT_TOP; ++i) {
            CAPTURE(i);
            CHECK(nt_solid(s.layer(i), inner) == 0.);
            CHECK(nt_sparse(s.layer(i), inner) > 0.);
        }
        CHECK(nt_notice(s.object()).empty());
    }
}

TEST_CASE("No top layers: nothing that belongs to a top", "[NoTopLayers]")
{
    SECTION("ironing")
    {
        const std::string type = GENERATE("top", "topmost");
        const NtSliced    plain(nt_config({ { "ironing_type", type } }), nt_block(), {}), open(nt_config({ { "ironing_type", type } }), nt_block(), nt_paint(nt_level(6.)));
        const ExPolygons  all = open.area(-1, -1, 31, 21);
        CHECK(nt_covered(plain.layer(NT_TOP), all, nt_is_ironing) > 0.);
        CHECK(nt_covered(open.layer(NT_TOP), all, nt_is_ironing) == 0.);
    }
    SECTION("denser infill below top shells")
    {
        const NtItems  denser{ { "under_top_infill_layers", "5" }, { "under_top_infill_density", "40%" } };
        const NtSliced plain(nt_config(), nt_block(), {}), plain_denser(nt_config(denser), nt_block(), {});
        const ExPolygons inner = plain.area(3, 3, 27, 17);
        CHECK(nt_sparse(plain_denser.layer(NT_TOP - 5), inner) > 1.5 * nt_sparse(plain.layer(NT_TOP - 5), inner));
        const NtSliced open(nt_config(), nt_block(), nt_paint(nt_level(6.))), open_denser(nt_config(denser), nt_block(), nt_paint(nt_level(6.)));
        nt_check_same(open, open_denser);
    }
    SECTION("the grown skin of the rest of a top")
    {
        const NtSliced s(nt_config({ { "top_surface_expansion", "5" } }), nt_block(), [](Model &m) {
            nt_where(nt_part(m), [](const Vec3d &p) { return std::abs(p.z() - 6.) < 1e-3 && p.x() < 15. ? 1 : 0; });
        });
        nt_check_open(s.layer(NT_TOP), s.area(2, 2, 12.5, 18));
        nt_check_closed(s.layer(NT_TOP), s.area(16, 2, 28, 18));
    }
}

TEST_CASE("No top layers: supports still land on the area", "[NoTopLayers]")
{
    using Kind      = std::pair<std::string, std::string>;
    const Kind kind = GENERATE(Kind{ "normal(auto)", "default" }, Kind{ "tree(auto)", "tree_slim" }, Kind{ "tree(auto)", "organic" });
    CAPTURE(kind.first, kind.second);
    // A shelf 6 mm above a plate.
    TriangleMesh mesh = nt_box(0, 0, 0, 30, 20, 2);
    mesh.merge(nt_box(0, 0, 2, 5, 20, 8));
    mesh.merge(nt_box(0, 0, 8, 30, 20, 10));
    const auto config = nt_config({ { "enable_support", "1" }, { "support_type", kind.first }, { "support_style", kind.second }, { "support_on_build_plate_only", "0" },
                                    { "support_bottom_z_distance", "0.2" } });
    const NtSliced plain(config, mesh, {});
    NtSliced       open(config, mesh, nt_paint(nt_level(2.)));
    for (int i = 6; i < 10; ++i)
        // The walls of the post need solid layers under them, from its first layer on.
        if (i == 7)
            nt_check_only_bridged(open.layer(i), open.area(8, 3, 27, 17));
        else
            nt_check_open(open.layer(i), open.area(8, 3, 27, 17));
    // The lowest support above the plate.
    const auto lands = [](const NtSliced &s) {
        double           z     = std::numeric_limits<double>::max();
        const ExPolygons plate = s.area(7, 1, 29, 19);
        for (const SupportLayer *layer : s.object().support_layers())
            if (layer->print_z > 2. + EPSILON && !intersection_ex(plate, layer->support_fills.polygons_covered_by_width(0.f)).empty())
                z = std::min(z, layer->print_z - layer->height);
        return z;
    };
    CHECK(lands(plain) > 2.1);
    CHECK_THAT(lands(open), Catch::WithinAbs(lands(plain), 1e-6));
    const std::string told = "Supports stand on areas without top layers (1). Block supports there or expect a rough base.";
    CHECK(nt_notice(open.object()) == told);
    CHECK(nt_notice(plain.object()).empty());

    // Each step that runs again counts afresh.
    open.config.set_deserialize_strict({ { "sparse_infill_density", "25%" } });
    open.again();
    CHECK(open.object().no_top_layers().support == 1);
    CHECK(nt_notice(open.object()) == told);
    open.config.set_deserialize_strict({ { "enable_support", "0" } });
    open.again();
    CHECK(nt_notice(open.object()).empty());
    open.config.set_deserialize_strict({ { "enable_support", "1" } });
    open.again();
    CHECK(nt_notice(open.object()) == told);
}

TEST_CASE("No top layers: a pocket wins", "[NoTopLayers][PaintedInset]")
{
    const auto config = [](int slots) {
        auto out = nt_config({ { "inset_edge_wall", "0" } });
        for (int slot = 1; slot <= slots; ++slot)
            out.set_key_value(PaintedInset::depth_key(slot), new ConfigOptionFloat(0.4 * slot));
        return out;
    };
    SECTION("an inset on the same area, in each of its four depths")
    {
        const auto spots = [](const Vec3d &p) {
            for (int slot = 1; slot <= 4; ++slot)
                if (const int state = nt_disc(4. + 7.3 * (slot - 1), 10, 6, 3., slot)(p); state > 0)
                    return state;
            return 0;
        };
        const bool colour = GENERATE(false, true);
        CAPTURE(colour);
        auto four = config(4);
        if (colour) {
            four.set_num_extruders(2);
            four.set_num_filaments(2);
            four.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "filament_diameter", "1.75,1.75" }, { "filament_colour", "#FF0000;#00FF00" },
                                          { "single_extruder_multi_material", 1 }, { "enable_prime_tower", 0 } });
        }
        const auto insets = [&](Model &m) {
            nt_where(nt_part(m), spots, &ModelVolume::inset_facets);
            // The floors take the colour of what is painted above them.
            if (colour)
                nt_where(nt_part(m), [&spots](const Vec3d &p) { return spots(p) > 0 ? 2 : 0; }, &ModelVolume::mmu_segmentation_facets);
        };
        const NtSliced plain(four, nt_block(), insets), both(four, nt_block(), [&](Model &m) {
            insets(m);
            nt_where(nt_part(m), [&spots](const Vec3d &p) { return spots(p) > 0 ? 1 : 0; });
        });
        CHECK(both.object().painted_insets().made == 4);
        nt_check_same(plain, both);
        CHECK(nt_notice(both.object()) == "No top layers: 4 not made (4 in a pocket).");
    }
    SECTION("an inset on most of a painted area: what is left of it is open")
    {
        const NtSliced s(config(1), nt_block(), [](Model &m) {
            const NtFace top = nt_level(6.);
            nt_where(nt_part(m), [](const Vec3d &p) { return std::abs(p.z() - 6.) < 1e-3 && p.x() < 18. ? 1 : 0; }, &ModelVolume::inset_facets);
            nt_faces(nt_part(m), top);
        });
        nt_check_open(s.layer(NT_TOP), s.area(21, 3, 27, 17));
        nt_check_closed(s.layer(NT_TOP - 2), s.area(3, 3, 15, 17));
        CHECK(nt_notice(s.object()).empty());
    }
    SECTION("an inset in a painted top: the rest of the top is open, the floor is not")
    {
        const NtSliced s(config(1), nt_block(), [](Model &m) {
            nt_where(nt_part(m), nt_disc(8, 10, 6, 5.), &ModelVolume::inset_facets);
            nt_faces(nt_part(m), nt_level(6.));
        });
        nt_check_open(s.layer(NT_TOP), s.area(17, 3, 27, 17));
        nt_check_closed(s.layer(NT_TOP - 2), s.disc(8, 10, 3.5));
        CHECK(nt_notice(s.object()).empty());
    }
    SECTION("the floor of a sealed well")
    {
        // A recess of the model whose floor is painted, and an inset with Seal for resin.
        const bool   inset = GENERATE(false, true);
        CAPTURE(inset);
        TriangleMesh mesh = nt_block();
        if (!inset)
            MeshBoolean::cgal::minus(mesh, nt_box(8, 5, 5, 22, 15, 7));
        auto sealed = config(1);
        sealed.set_key_value("resin_well_mode", new ConfigOptionEnum<ResinWellMode>(ResinWellMode::Seal));
        const auto prepare = [inset](bool open) {
            return [inset, open](Model &m) {
                if (inset)
                    nt_where(nt_part(m), nt_disc(15, 10, 6, 6.), &ModelVolume::inset_facets);
                if (open)
                    nt_where(nt_part(m), inset ? nt_disc(15, 10, 6, 6.) : [](const Vec3d &p) { return std::abs(p.z() - 5.) < 1e-3 ? 1 : 0; });
            };
        };
        const NtSliced plain(sealed, mesh, prepare(false)), open(sealed, mesh, prepare(true));
        CHECK(open.object().resin_wells().made == 1);
        nt_check_same(plain, open);
        CHECK(nt_notice(open.object()) == "No top layers: 1 not made (1 in a pocket).");
    }
}

TEST_CASE("No top layers: an applied inset prints as before", "[NoTopLayers][PaintedInset][PaintedInsetPermanent]")
{
    const auto prepare = [](Model &m) {
        nt_where(nt_part(m), nt_disc(8, 10, 6, 5.), &ModelVolume::inset_facets);
        nt_faces(nt_part(m), nt_level(6.));
    };
    const auto     config = nt_config({ { "inset_edge_wall", "0" }, { "inset_depth", "0.8" } });
    const NtSliced painted(config, nt_block(), prepare);
    const auto     result = PaintedInset::make_permanent(*painted.model.objects.front(), painted.config);
    REQUIRE(result.ok());
    // The paint on what sinks goes, and that is said.
    CHECK(result.differences == std::vector<std::string>{ "Other painting on the sunk areas was removed: no top layers." });
    const NtSliced made(config, nt_block(), [&](Model &m) {
        prepare(m);
        PaintedInset::apply_permanent(*m.objects.front(), result);
    });
    const ModelVolume          &volume = *made.model.objects.front()->volumes.front();
    const indexed_triangle_set  paint  = volume.open_top_facets.get_facets_strict(volume, EnforcerBlockerType::OPEN_TOP);
    double                      mm2    = 0.;
    for (const auto &f : paint.indices)
        mm2 += 0.5 * double((paint.vertices[f[1]] - paint.vertices[f[0]]).cross(paint.vertices[f[2]] - paint.vertices[f[0]]).norm());
    CHECK_THAT(mm2, Catch::WithinAbs(600. - 25. * PI, 10.));
    for (const NtSliced *s : { &painted, &made }) {
        CAPTURE(s == &made);
        nt_check_open(s->layer(NT_TOP), s->area(17, 3, 27, 17));
        for (int i = NT_TOP - 7; i <= NT_TOP - 4; ++i)
            nt_check_closed(s->layer(i), s->disc(8, 10, 3.));
        CHECK(nt_notice(s->object()).empty());
    }
}

TEST_CASE("No top layers: under another part", "[NoTopLayers]")
{
    // The second part stands on the painted spot. It has a region of its own.
    const bool interface = GENERATE(false, true);
    CAPTURE(interface);
    const auto config = nt_config({ { "interface_shells", interface ? "1" : "0" } });
    const auto with   = [](bool paint) {
        return [paint](Model &m) {
            m.objects.front()->add_volume(nt_box(6, 1, 6, 24, 19, 9))->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(25));
            if (paint)
                nt_where(nt_part(m), nt_disc(15, 10, 6, 7.));
        };
    };
    const NtSliced plain(config, nt_block(), with(false)), open(config, nt_block(), with(true));
    if (interface) {
        // Its half of the border goes, the bottom of the part above stays.
        nt_check_closed(plain.layer(NT_TOP), open.disc(15, 10, 4.));
        nt_check_only_bridged(open.layer(NT_TOP - 3), open.disc(15, 10, 4.));
        for (int i = NT_TOP - 2; i <= NT_TOP; ++i)
            nt_check_open(open.layer(i), open.disc(15, 10, 4.));
        nt_check_closed(open.layer(NT_TOP + 1), open.disc(15, 10, 4.));
    } else
        nt_check_same(plain, open);
    CHECK(nt_notice(open.object()).empty());
}

TEST_CASE("No top layers: paint that is not on a level top", "[NoTopLayers]")
{
    const NtFace side = [](const Vec3d &, const Vec3d &n) { return n.x() > 0.99; };
    SECTION("a side alone changes nothing")
    {
        const NtSliced plain(nt_config(), nt_block(), {}), open(nt_config(), nt_block(), nt_paint(side));
        nt_check_same(plain, open);
        CHECK(nt_notice(open.object()) == "No top layers: 1 not made (1 not a level top).");
    }
    SECTION("a stroke over an edge")
    {
        const NtSliced s(nt_config(), nt_block(), nt_paint([side](const Vec3d &c, const Vec3d &n) { return side(c, n) || nt_level(6.)(c, n); }));
        nt_check_open(s.layer(NT_TOP), s.area(3, 3, 27, 17));
        CHECK(nt_notice(s.object()) == "No top layers: 1 not made (1 not a level top).");
    }
    SECTION("a slope")
    {
        indexed_triangle_set wedge = its_make_cube(30., 20., 6.);
        for (stl_vertex &v : wedge.vertices)
            if (v.z() > 3.f && v.x() > 15.f)
                v.z() = 3.f;
        const NtSliced plain(nt_config(), TriangleMesh(wedge), {});
        const NtSliced open(nt_config(), TriangleMesh(wedge), nt_paint([](const Vec3d &, const Vec3d &n) { return n.z() > 0.5; }));
        nt_check_same(plain, open);
        CHECK(nt_notice(open.object()) == "No top layers: 1 not made (1 not a level top).");
    }
    SECTION("a fleck is no request")
    {
        const NtSliced plain(nt_config(), nt_block(), {});
        const NtSliced open(nt_config(), nt_block(), [](Model &m) { nt_where(nt_part(m), nt_disc(15, 10, 6, 0.35)); });
        CHECK(open.model.objects.front()->is_open_top_painted());
        nt_check_same(plain, open);
        CHECK_FALSE(open.object().no_top_layers().enabled);
        CHECK(nt_notice(open.object()).empty());
    }
    SECTION("the states kept for a number of layers do nothing yet")
    {
        const NtSliced plain(nt_config(), nt_block(), {});
        const NtSliced open(nt_config(), nt_block(), [](Model &m) { nt_faces(nt_part(m), nt_level(6.), &ModelVolume::open_top_facets, EnforcerBlockerType(2)); });
        nt_check_same(plain, open);
        CHECK_FALSE(open.object().no_top_layers().enabled);
    }
}

TEST_CASE("No top layers: the tool sees paint that does nothing", "[NoTopLayers]")
{
    // The block of 30 x 20 x 6 mm, as the tool holds its paint.
    const TriangleMesh mesh = nt_block();
    const auto off_level = [&mesh](const NtFace &where, const Transform3d &trafo = Transform3d::Identity()) {
        TriangleSelector selector(mesh);
        const indexed_triangle_set &its = mesh.its;
        for (int f = 0; f < int(its.indices.size()); ++f) {
            const Vec3d a = its.vertices[its.indices[f](0)].cast<double>(), b = its.vertices[its.indices[f](1)].cast<double>(),
                        c = its.vertices[its.indices[f](2)].cast<double>();
            if (where((a + b + c) / 3., (b - a).cross(c - a).normalized()))
                selector.set_facet(f, EnforcerBlockerType::OPEN_TOP);
        }
        return NoTopLayers::painted_off_level(selector, its, trafo);
    };
    const auto turned = [](double degrees) { return Transform3d(Eigen::AngleAxisd(degrees * PI / 180., Vec3d::UnitX())); };
    const NtFace nothing = [](const Vec3d &, const Vec3d &) { return false; };
    const NtFace top     = nt_level(6.);
    const NtFace side    = [](const Vec3d &, const Vec3d &n) { return n.x() > 0.99; };
    const NtFace bottom  = [](const Vec3d &, const Vec3d &n) { return n.z() < -0.99; };

    CHECK_FALSE(off_level(nothing));
    CHECK_FALSE(off_level(top));
    CHECK(off_level(side));
    CHECK(off_level(bottom));
    CHECK(off_level([&](const Vec3d &c, const Vec3d &n) { return top(c, n) || side(c, n); }));
    // How the part stands on the plate decides, not how it was drawn.
    CHECK(off_level(top, turned(10.)));
    CHECK(off_level(top, turned(180.)));
    CHECK_FALSE(off_level(bottom, turned(180.)));
    CHECK_FALSE(off_level(top, turned(0.1)));
    // A mirrored part has its triangles the other way round.
    CHECK_FALSE(off_level(top, Transform3d(Eigen::Scaling(-1., 1., 1.))));

    // What a stroke spills over an edge.
    TriangleSelector spill(mesh, 0.1f);
    const auto paint_side = [&spill](double size) {
        spill.resample([size](const Vec3f &p) {
            TriangleSelector::SampledState s;
            s.leaf_area = 0.05f;
            s.state     = EnforcerBlockerType(std::abs(p.x() - 30.f) < 1e-3f && p.z() > 6. - size && p.y() < size ? 1 : 0);
            return s;
        }, 0.1f);
    };
    paint_side(0.5);
    CHECK_FALSE(NoTopLayers::painted_off_level(spill, mesh.its, Transform3d::Identity()));
    paint_side(2.);
    CHECK(NoTopLayers::painted_off_level(spill, mesh.its, Transform3d::Identity()));
}

TEST_CASE("No top layers: a face right on a slicing plane, a raft and changed outlines", "[NoTopLayers]")
{
    SECTION("height")
    {
        // The slicer cuts layer 29 at 5.9 mm.
        const double     height = GENERATE(5.85, 5.9, 5.95, 6.05);
        CAPTURE(height);
        const NtSliced   s(nt_config(), nt_box(0, 0, 0, 30, 20, height), nt_paint(nt_level(height)));
        const ExPolygons inner = s.area(3, 3, 27, 17);
        for (int i = 3; i < s.count(); ++i) {
            CAPTURE(i);
            CHECK(nt_solid(s.layer(i), inner) == 0.);
        }
        CHECK(nt_notice(s.object()).empty());
    }
    SECTION("raft")
    {
        const NtSliced s(nt_config({ { "raft_layers", "2" } }), nt_block(), nt_paint(nt_level(6.)));
        nt_check_open(s.layer(s.count() - 1), s.area(3, 3, 27, 17));
        nt_check_open(s.layer(s.count() - 4), s.area(3, 3, 27, 17));
    }
    SECTION("an outline that is larger or smaller than the model")
    {
        const std::string by = GENERATE("0.15", "-0.15");
        CAPTURE(by);
        const NtSliced   s(nt_config({ { "xy_contour_compensation", by } }), nt_block(), nt_paint(nt_level(6.)));
        for (int i = 3; i <= NT_TOP; ++i) {
            CAPTURE(i);
            // Not even a strip along the edge.
            CHECK(nt_solid(s.layer(i), s.area(-1, -1, 31, 21)) == 0.);
        }
    }
}

TEST_CASE("No top layers: colour paint on the same top", "[NoTopLayers]")
{
    auto config = nt_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "filament_diameter", "1.75,1.75" }, { "filament_colour", "#FF0000;#00FF00" },
                                    { "single_extruder_multi_material", 1 }, { "enable_prime_tower", 0 } });
    const NtSliced s(config, nt_block(), [](Model &m) {
        nt_faces(nt_part(m), nt_level(6.));
        nt_where(nt_part(m), [](const Vec3d &p) { return std::abs(p.z() - 6.) < 1e-3 && p.x() < 15. ? 2 : 0; }, &ModelVolume::mmu_segmentation_facets);
    });
    REQUIRE(s.object().num_printing_regions() == 2);
    for (int i = NT_TOP - 3; i <= NT_TOP; ++i) {
        CAPTURE(i);
        CHECK(nt_solid(s.layer(i), s.area(3, 3, 12, 17)) == 0.);
        CHECK(nt_solid(s.layer(i), s.area(18, 3, 27, 17)) == 0.);
        CHECK(nt_sparse(s.layer(i), s.area(3, 3, 27, 17)) > 0.);
    }
}

TEST_CASE("No top layers: Z contouring stays on", "[NoTopLayers]")
{
    const auto     config = nt_config({ { "zaa_enabled", "1" } });
    const NtSliced s(config, nt_box(0, 0, 0, 30, 20, 5.93), nt_paint(nt_level(5.93)));
    CHECK(s.object().need_z_contouring());
    const ExPolygons inner = s.area(3, 3, 27, 17);
    for (int i = 3; i < s.count(); ++i) {
        CAPTURE(i);
        CHECK(nt_solid(s.layer(i), inner) == 0.);
    }
    CHECK(nt_notice(s.object()).empty());
}

TEST_CASE("No top layers: spiral vase wins", "[NoTopLayers]")
{
    const auto config = nt_config({ { "spiral_mode", "1" }, { "wall_loops", "1" }, { "top_shell_layers", "0" }, { "sparse_infill_density", "0%" } });
    const NtSliced plain(config, nt_block(), {}), open(config, nt_block(), nt_paint(nt_level(6.)));
    nt_check_same(plain, open);
    CHECK(nt_notice(open.object()) == "Spiral vase: No top layers paint is not used.");
}

TEST_CASE("No top layers: two copies share their layers and both say what was left out", "[NoTopLayers]")
{
    NtSliced s(nt_config(), nt_block(), [](Model &m) {
        nt_where(nt_part(m), nt_disc(15, 10, 6, 2.));
        // add_object() gives the copy extruder 1, and only objects with the same settings share.
        m.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
        ModelObject *copy = m.add_object(*m.objects.front());
        copy->instances.front()->set_offset(m.objects.front()->instances.front()->get_offset() + Vec3d(60., 0., 0.));
    });
    REQUIRE(s.print.objects().size() == 2);
    REQUIRE(s.object(1).get_shared_object() == &s.object(0));
    for (size_t i = 0; i < 2; ++i)
        CHECK(nt_notice(s.object(i)) == "No top layers: 1 closed on top (1 too small).");

    // Painted in another way they no longer share, and each tells its own.
    s.model.objects[1]->volumes.front()->open_top_facets.reset();
    s.again();
    CHECK(s.object(1).get_shared_object() == nullptr);
    CHECK_FALSE(nt_notice(s.object(0)).empty());
    CHECK(nt_notice(s.object(1)).empty());
}

TEST_CASE("No top layers: painting, slicing again and erasing", "[NoTopLayers]")
{
    NtSliced          s(nt_config(), nt_block(), {});
    const ExPolygons  inner = s.area(3, 3, 27, 17);
    const std::string never = nt_gcode(s.print);
    nt_check_closed(s.layer(NT_TOP), inner);

    nt_faces(nt_part(s.model), nt_level(6.));
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.print.process();
    nt_check_open(s.layer(NT_TOP), inner);
    const std::string open = nt_gcode(s.print);
    CHECK(open != never);

    // Steps that run again on their own: the walls and the infill find the paint too.
    s.config.set_deserialize_strict({ { "sparse_infill_density", "25%" } });
    s.again();
    nt_check_open(s.layer(NT_TOP), inner);
    s.config.set_deserialize_strict({ { "wall_loops", "2" } });
    s.again();
    nt_check_open(s.layer(NT_TOP), inner);
    s.config.set_deserialize_strict({ { "sparse_infill_density", "15%" }, { "wall_loops", "3" } });
    s.again();
    CHECK(nt_gcode(s.print) == open);

    // The same project sliced from the start.
    NtSliced fresh(nt_config(), nt_block(), nt_paint(nt_level(6.)));
    nt_check_same(s, fresh);

    TriangleSelector selector(nt_part(s.model).mesh());
    selector.deserialize(nt_part(s.model).open_top_facets.get_data(), false);
    selector.reset();
    nt_part(s.model).open_top_facets.set(selector);
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.print.process();
    CHECK(nt_gcode(s.print) == never);
}

TEST_CASE("No top layers: a finely brushed round top is no burden", "[NoTopLayers][NoTopLayersFinePaint]")
{
    // The brush cuts the long narrow triangles of a round top into hundreds of thousands of splinters. Slicing them took minutes.
    const auto spiral = [](double turn) { return Vec3d(10. * turn * std::cos(2. * PI * turn), 10. * turn * std::sin(2. * PI * turn), 4.); };
    NtSliced   s(nt_config(), make_cylinder(40., 4., 2. * PI / 360.), [&spiral](Model &m) {
        ModelVolume                          &volume  = nt_part(m);
        const indexed_triangle_set           &its     = volume.mesh().its;
        const Transform3f                     to_mesh = volume.get_matrix().inverse().cast<float>();
        const TriangleSelector::ClippingPlane no_clip;
        TriangleSelector                      selector(volume.mesh(), 0.05f);
        for (double turn = 0.; turn < 3.5; turn += 0.02) {
            const Vec3f from = to_mesh * spiral(turn).cast<float>(), to = to_mesh * spiral(turn + 0.02).cast<float>();
            // The stroke spreads from the face under its start.
            int   facet = -1;
            float least = std::numeric_limits<float>::max();
            for (int f = 0; f < int(its.indices.size()); ++f) {
                const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
                const float away = (AABBTreeIndirect::detail::closest_point_to_triangle<Vec3f>(from, a, b, c) - from).norm();
                if ((b - a).cross(c - a).normalized().z() > 0.9f && away < least) {
                    least = away;
                    facet = f;
                }
            }
            selector.select_patch(facet, std::make_unique<TriangleSelector::Capsule2D>(from, to, Vec3f(from + 100.f * Vec3f::UnitZ()), 3.f, Transform3d::Identity(), no_clip),
                                  EnforcerBlockerType::OPEN_TOP, Transform3d::Identity(), true, 0.f);
        }
        volume.open_top_facets.set(selector);
    }, false);
    const indexed_triangle_set painted = nt_part(s.model).open_top_facets.get_facets(nt_part(s.model), EnforcerBlockerType::OPEN_TOP);
    REQUIRE(painted.indices.size() > 200000);
    double mm2 = 0.;
    for (const stl_triangle_vertex_indices &f : painted.indices) {
        const Vec3d a = painted.vertices[f(0)].cast<double>(), b = painted.vertices[f(1)].cast<double>(), c = painted.vertices[f(2)].cast<double>();
        mm2 += 0.5 * (b - a).cross(c - a).norm();
    }

    const auto start = std::chrono::steady_clock::now();
    s.print.process();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    CAPTURE(painted.indices.size(), seconds);
    CHECK(seconds < 20.);
    // It comes out as painted, without a corner at every splinter.
    const Layer &top = s.layer(s.count() - 1);
    CHECK_THAT(nt_mm2(top.open_tops), Catch::Matchers::WithinRel(mm2, 0.02));
    CHECK(count_points(top.open_tops) < 5000);
    CHECK(s.layer(s.count() - 2).open_tops.empty());
    CHECK(nt_solid(top, s.disc(20., 0., 1.)) == 0.);
}
