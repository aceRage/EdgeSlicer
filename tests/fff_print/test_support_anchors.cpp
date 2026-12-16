// Support anchors (libslic3r/Support/SupportAnchors.hpp, tests/design_support_anchor_tines.md 8.1).
// SA-1: automatic sites, count and spacing, the gap in whole layers, the tine's pure interface role and its filament
// (support groups included), the clearance and the cone, tree supports, the shared copy, and
// off = unchanged. Plus the pure helpers: the farthest-point pick and the dot's extrusions.
// SA-2: paint state 5 and painted sites. SA-3: horizontal tines and the direction.

#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/SupportAnchors.hpp"
#include "libslic3r/Support/SupportLayerAt.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

struct AnchorPrint
{
    Print print;
    Model model;
    const PrintObject &po(size_t i = 0) const { return *print.objects()[i]; }
};

DynamicPrintConfig anchor_config(bool anchors, const char *style = "normal(auto)")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support",             "1" },
        { "support_type",               style },
        { "support_top_z_distance",     "0.2" },
        { "support_bottom_z_distance",  "0.2" },
        { "support_object_xy_distance", "0.35" },
        { "skirt_loops",                "0" },
        { "brim_type",                  "no_brim" },
        { "support_anchors",            anchors ? "auto" : "off" },
    });
    return config;
}

DynamicPrintConfig two_filaments(DynamicPrintConfig config, int interface_filament)
{
    config.set_deserialize_strict({
        { "nozzle_diameter",            "0.4,0.4,0.4" },
        { "filament_diameter",          "1.75,1.75,1.75" },
        { "filament_type",              "PLA;PETG;PETG" },
        { "filament_soluble",           "0,0,0" },
        { "filament_colour",            "#FF0000;#00FF00;#0000FF" },
        { "support_filament",           "1" },
        { "support_interface_filament", std::to_string(interface_filament) },
    });
    return config;
}

// A cube of `size` mm whose lowest point is `lift` mm above the bed (Auto-Drop off), centred on (100, 100).
ModelObject *add_cube(AnchorPrint &p, double size, double lift, const char *name = "cube")
{
    ModelObject *object = p.model.add_object();
    object->name        = name;
    object->add_volume(TriangleMesh(its_make_cube(size, size, size)));
    object->add_instance()->set_offset(Vec3d(100. - 0.5 * size, 100. - 0.5 * size, lift));
    object->auto_drop = false;
    object->ensure_on_bed();
    return object;
}

// A shallow cone standing on its tip (8.5 degrees from flat): it rests on the bed on a point.
ModelObject *add_tip_cone(AnchorPrint &p)
{
    ModelObject *object = p.model.add_object();
    object->name        = "tip_cone";
    TriangleMesh mesh(its_make_cone(20., 3., PI / 45.));
    mesh.rotate_x(float(PI));
    object->add_volume(mesh);
    object->add_instance()->set_offset(Vec3d(100., 100., 3.));
    object->auto_drop = true;
    object->ensure_on_bed();
    return object;
}

ModelObject *add_ball(AnchorPrint &p, double radius, double lift)
{
    ModelObject *object = p.model.add_object();
    object->name        = "ball";
    object->add_volume(TriangleMesh(its_make_sphere(radius, PI / 45.)));
    object->add_instance()->set_offset(Vec3d(100., 100., radius + lift));
    object->auto_drop = lift <= 0.;
    object->ensure_on_bed();
    return object;
}

void process(AnchorPrint &p, const DynamicPrintConfig &config)
{
    for (ModelObject *object : p.model.objects)
        p.print.auto_assign_extruders(object);
    p.print.apply(p.model, config);
    p.print.set_status_silent();
    p.print.process();
}

const SupportLayer *support_layer_at_z(const PrintObject &po, double z)
{
    for (const SupportLayer *sl : po.support_layers())
        if (std::abs(sl->print_z - z) < 1e-6)
            return sl;
    return nullptr;
}

void collect(const ExtrusionEntityCollection &c, std::vector<const ExtrusionEntity *> &out)
{
    for (const ExtrusionEntity *ee : c.entities) {
        if (const auto *sub = dynamic_cast<const ExtrusionEntityCollection *>(ee))
            collect(*sub, out);
        else
            out.push_back(ee);
    }
}

std::vector<const ExtrusionEntity *> leaves(const SupportLayer &sl)
{
    std::vector<const ExtrusionEntity *> out;
    collect(sl.support_fills, out);
    for (const auto &kv : sl.interface_by_extruder)
        collect(kv.second, out);
    return out;
}

// Centres of the interface loops / strokes on a support layer: one per 0.8 mm tip.
Points dot_centres(const SupportLayer &sl)
{
    Points out;
    for (const ExtrusionEntity *ee : leaves(sl)) {
        if (ee->role() != erSupportMaterialInterface)
            continue;
        Points pts;
        if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(ee))
            pts = loop->polygon().points;
        else if (const auto *path = dynamic_cast<const ExtrusionPath *>(ee))
            pts = path->polyline.points;
        if (pts.empty())
            continue;
        out.push_back(get_extents(pts).center());
    }
    return out;
}

// What the anchors added to a support layer: its islands with anchors on, less those with anchors off at that height.
ExPolygons tine_area(const PrintObject &on, const PrintObject &off, double z)
{
    const SupportLayer *a = support_layer_at_z(on, z);
    if (a == nullptr)
        return {};
    const SupportLayer *b = support_layer_at_z(off, z);
    return b == nullptr ? a->support_islands : diff_ex(a->support_islands, b->support_islands);
}

std::vector<double> tine_layers(const PrintObject &on, const PrintObject &off)
{
    std::vector<double> zs;
    for (const SupportLayer *sl : on.support_layers())
        if (area(tine_area(on, off, sl->print_z)) > scaled<double>(0.05) * scaled<double>(1.))
            zs.push_back(sl->print_z);
    return zs;
}

std::string support_signature(const PrintObject &po)
{
    std::string s;
    for (const SupportLayer *sl : po.support_layers()) {
        s += std::to_string(sl->print_z) + ":" + std::to_string(sl->support_fills.entities.size()) + ":" +
             std::to_string(area(sl->support_islands)) + ";";
    }
    return s;
}

} // namespace

// --- pure helpers ------------------------------------------------------------------------------------------------------

TEST_CASE("Support anchors: farthest-point pick spreads anchors and respects count and spacing", "[SupportMaterial][SupportAnchors]")
{
    // A 30 x 30 mm grid at 1 mm, primary at the middle.
    Points              pts;
    std::vector<size_t> lay;
    size_t              mid = 0;
    for (int y = 0; y <= 30; ++ y)
        for (int x = 0; x <= 30; ++ x) {
            if (x == 15 && y == 15)
                mid = pts.size();
            pts.emplace_back(scaled(double(x)), scaled(double(y)));
            lay.push_back(0);
        }
    const std::vector<size_t> pick = anchors::farthest_point_pick(pts, lay, mid, 6, scaled<double>(5.));
    REQUIRE(pick.size() == 6);
    CHECK(pick.front() == mid);
    for (size_t i = 0; i < pick.size(); ++ i)
        for (size_t j = i + 1; j < pick.size(); ++ j)
            CHECK((pts[pick[i]] - pts[pick[j]]).cast<double>().norm() >= scaled<double>(5.));
    // Spacing wider than the grid allows: fewer than the count.
    CHECK(anchors::farthest_point_pick(pts, lay, mid, 50, scaled<double>(15.)).size() < 10);
    // Count 1: the primary only.
    CHECK(anchors::farthest_point_pick(pts, lay, mid, 1, scaled<double>(5.)).size() == 1);
    // A pick turned down leaves the pool and does not count.
    size_t asked = 0;
    const std::vector<size_t> some = anchors::farthest_point_pick(pts, lay, mid, 3, scaled<double>(5.), [&asked](size_t) { return ++ asked > 2; });
    CHECK(some.size() == 3);
    CHECK(asked == 4);
}

TEST_CASE("Support anchors: horizontal tine spots spread along a thin outline, not round one point", "[SupportMaterial][SupportAnchors]")
{
    // The contact of a cube standing on an edge: a 20 x 0.6 mm strip centred on the origin.
    Polygon strip({ Point::new_scale(-10., -0.3), Point::new_scale(10., -0.3), Point::new_scale(10., 0.3), Point::new_scale(-10., 0.3) });
    const bool ccw = GENERATE(true, false);
    CAPTURE(ccw);
    if (! ccw)
        strip.reverse();
    const double length  = strip.length();
    const double spacing = scaled<double>(5.);
    const std::vector<anchors::OutlineSpot> spots = anchors::outline_spots(strip, scaled<double>(0.25));
    REQUIRE(spots.size() > 100);
    // Every normal points out of the strip, square to its edge.
    for (const anchors::OutlineSpot &sp : spots) {
        CHECK_THAT(sp.normal.norm(), WithinAbs(1., 1e-9));
        CHECK_FALSE(strip.contains((sp.p.cast<double>() + sp.normal * scaled<double>(0.1)).cast<coord_t>()));
        CHECK(strip.contains((sp.p.cast<double>() - sp.normal * scaled<double>(0.1)).cast<coord_t>()));
    }
    auto along = [&](size_t a, size_t b) {
        const double d = std::abs(spots[a].s - spots[b].s);
        return std::min(d, length - d);
    };
    auto check_spread = [&](const std::vector<size_t> &pick) {
        REQUIRE(pick.size() == 6);
        // The first next to the target (the lowest point).
        CHECK(std::abs(unscaled<double>(spots[pick.front()].p.x())) < 0.5);
        double xmin = std::numeric_limits<double>::max(), xmax = std::numeric_limits<double>::lowest();
        bool   top = false, bottom = false;
        for (size_t i = 0; i < pick.size(); ++ i) {
            const Point &p = spots[pick[i]].p;
            xmin = std::min(xmin, unscaled<double>(p.x()));
            xmax = std::max(xmax, unscaled<double>(p.x()));
            top    |= spots[pick[i]].normal.y() > 0.9;
            bottom |= spots[pick[i]].normal.y() < -0.9;
            for (size_t j = i + 1; j < pick.size(); ++ j)
                CHECK(along(pick[i], pick[j]) >= spacing);
        }
        // Spread along the edge (six in even slots round a 41 mm outline: about 7 mm apart), on both sides of it.
        CHECK(xmax - xmin >= 12.);
        CHECK(top);
        CHECK(bottom);
    };
    check_spread(anchors::outline_pick(spots, length, Point(0, 0), 6, spacing));
    // Spots on the short ends (no support beside an end face) are turned down: the count goes to the long sides.
    const std::vector<size_t> sides = anchors::outline_pick(spots, length, Point(0, 0), 6, spacing,
                                                            [&](size_t k) { return std::abs(spots[k].normal.x()) < 0.5; });
    check_spread(sides);
    for (size_t k : sides)
        CHECK(std::abs(spots[k].normal.x()) < 0.5);
    // A short round outline (a ball's first ring, 15 mm round) takes as many as the spacing allows along it: three.
    const Polygon ring = make_circle_num_segments(scaled<double>(2.43), 64);
    const std::vector<anchors::OutlineSpot> rs = anchors::outline_spots(ring, scaled<double>(0.25));
    CHECK(anchors::outline_pick(rs, ring.length(), Point(0, 0), 6, spacing).size() == 3);
    // Count 1, and nothing when every spot is turned down.
    CHECK(anchors::outline_pick(spots, length, Point(0, 0), 1, spacing).size() == 1);
    CHECK(anchors::outline_pick(spots, length, Point(0, 0), 6, spacing, [](size_t) { return false; }).empty());
}

TEST_CASE("Support anchors: a dot's extruded volume grows with the tip and fills the disc", "[SupportMaterial][SupportAnchors]")
{
    const Flow flow(0.42f, 0.2f, 0.4f);
    double     last = 0.;
    for (double d : { 0.4, 0.6, 0.8, 1.0, 1.2, 1.6, 2.0 }) {
        CAPTURE(d);
        Polygon c = make_circle_num_segments(scaled<double>(0.5 * d), 32);
        ExtrusionEntitiesPtr ents;
        anchors::tine_extrusions(ExPolygons{ ExPolygon(c) }, flow, ents);
        REQUIRE(! ents.empty());
        const double v    = anchors::extruded_volume(ents);
        const double disc = PI * 0.25 * d * d * 0.2;
        CHECK(v > last);
        CHECK(v >= 0.6 * disc);
        CHECK(v <= 1.6 * disc + 0.03);
        for (const ExtrusionEntity *ee : ents)
            CHECK(ee->role() == erSupportMaterialInterface);
        if (std::abs(d - 0.8) < 1e-9) {
            // The default tip: exactly one closed loop.
            REQUIRE(ents.size() == 1);
            CHECK(dynamic_cast<const ExtrusionLoop *>(ents.front()) != nullptr);
        }
        last = v;
        for (ExtrusionEntity *ee : ents)
            delete ee;
    }
}

// --- the pass ----------------------------------------------------------------------------------------------------------

TEST_CASE("Support anchors: a lifted cube gets six tips on the gap layer, spread and centred", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    add_cube(p, 30., 5.);
    process(p, anchor_config(true));
    const PrintObject &po = p.po();
    REQUIRE(anchors::auto_site_kind(po) == anchors::SiteKind::Floating);
    const SupportLayer *gap = support_layer_at_z(po, 5.0);
    REQUIRE(gap != nullptr);
    const Points dots = dot_centres(*gap);
    REQUIRE(dots.size() == 6);
    // The cube's footprint in the object's own coordinates (its first real layer).
    const Layer *first = nullptr;
    for (const Layer *l : po.layers())
        if (! l->lslices.empty()) {
            first = l;
            break;
        }
    REQUIRE(first != nullptr);
    CHECK_THAT(first->bottom_z(), WithinAbs(5.0, 1e-6));
    const Point centre = get_extents(first->lslices).center();
    size_t near_centre = 0;
    for (size_t i = 0; i < dots.size(); ++ i) {
        bool inside = false;
        for (const ExPolygon &e : first->lslices)
            inside |= e.contains(dots[i]);
        CHECK(inside);
        if ((dots[i] - centre).cast<double>().norm() <= scaled<double>(0.4))
            ++ near_centre;
        for (size_t j = i + 1; j < dots.size(); ++ j)
            CHECK((dots[i] - dots[j]).cast<double>().norm() >= scaled<double>(5.) - SCALED_EPSILON);
    }
    CHECK(near_centre == 1);
    // Every tine extrusion is pure interface, on a support layer that is never the first one (stInnerTree is read only
    // there outside tree code).
    for (const ExtrusionEntity *ee : leaves(*gap))
        CHECK(ee->role() == erSupportMaterialInterface);
    CHECK(gap->id() > 0);
    // Nothing else on that layer, and the tine's own support stands one layer below.
    CHECK(support_layer_at_z(po, 4.8) != nullptr);
}

TEST_CASE("Support anchors: the gap counts in whole layers", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p;
    add_cube(off_p, 20., 5.);
    DynamicPrintConfig off_cfg = anchor_config(false);
    off_cfg.set_deserialize_strict({ { "support_top_z_distance", "0.4" } });
    process(off_p, off_cfg);

    SECTION("gap 0: the tip's top is z0") {
        AnchorPrint p;
        add_cube(p, 20., 5.);
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_top_z_distance", "0.4" } });
        process(p, cfg);
        const std::vector<double> zs = tine_layers(p.po(), off_p.po());
        REQUIRE(zs.size() == 2);
        CHECK_THAT(zs.back(), WithinAbs(5.0, 1e-6));
        CHECK_THAT(zs.front(), WithinAbs(4.8, 1e-6));
    }
    SECTION("gap 0.2 with a 0.4 top Z distance: one layer shorter") {
        AnchorPrint p;
        add_cube(p, 20., 5.);
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_top_z_distance", "0.4" }, { "support_anchor_gap", "0.2" } });
        process(p, cfg);
        const std::vector<double> zs = tine_layers(p.po(), off_p.po());
        REQUIRE(zs.size() == 1);
        CHECK_THAT(zs.front(), WithinAbs(4.8, 1e-6));
    }
    SECTION("gap equal to the top Z distance: no tines") {
        AnchorPrint p;
        add_cube(p, 20., 5.);
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_top_z_distance", "0.4" }, { "support_anchor_gap", "0.4" } });
        process(p, cfg);
        CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    }
}

TEST_CASE("Support anchors: tines print in the interface filament and the tool ordering schedules it", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    add_cube(p, 20., 5.);
    process(p, two_filaments(anchor_config(true), 2));
    const PrintObject  &po  = p.po();
    const SupportLayer *gap = support_layer_at_z(po, 5.0);
    REQUIRE(gap != nullptr);
    REQUIRE(! gap->support_fills.entities.empty());
    CHECK(gap->support_fills.role() == erSupportMaterialInterface);
    CHECK(gap->interface_by_extruder.empty());
    ToolOrdering        ordering(po, (unsigned int) -1);
    const LayerTools   &lt = ordering.tools_for_layer(5.0);
    CHECK(std::find(lt.extruders.begin(), lt.extruders.end(), 1u) != lt.extruders.end());
}

TEST_CASE("Support anchors: a support group's own interface filament takes the tines over its part", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    // One object, two 10 mm cube parts 2 mm apart, lifted 5 mm; the second part's group pins filament 3.
    ModelObject *object = p.model.add_object();
    object->name        = "two_part";
    TriangleMesh a(its_make_cube(10., 10., 10.));
    TriangleMesh b(its_make_cube(10., 10., 10.));
    b.translate(12.f, 0.f, 0.f);
    object->add_volume(a);
    object->add_volume(b);
    object->volumes[1]->config.set_key_value("support_interface_filament", new ConfigOptionInt(3));
    object->volumes[1]->config.set_key_value("support_group", new ConfigOptionString("B"));
    object->add_instance()->set_offset(Vec3d(90., 95., 5.));
    object->auto_drop = false;
    object->ensure_on_bed();
    process(p, two_filaments(anchor_config(true), 2));
    const PrintObject &po = p.po();
    REQUIRE(po.support_groups().size() == 2);
    const SupportLayer *gap = support_layer_at_z(po, 5.0);
    REQUIRE(gap != nullptr);
    const auto it = gap->interface_by_extruder.find(2u);
    REQUIRE(it != gap->interface_by_extruder.end());
    CHECK(! it->second.entities.empty());
    // The default group's part keeps its tines in support_fills (filament 2).
    CHECK(! gap->support_fills.entities.empty());
    ToolOrdering      ordering(po, (unsigned int) -1);
    const LayerTools &lt = ordering.tools_for_layer(5.0);
    CHECK(std::find(lt.extruders.begin(), lt.extruders.end(), 2u) != lt.extruders.end());
    CHECK(std::find(lt.extruders.begin(), lt.extruders.end(), 1u) != lt.extruders.end());
}

TEST_CASE("Support anchors: the cone widens one layer height per side under a tall gap", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_cube(off_p, 20., 5.);
    add_cube(p, 20., 5.);
    DynamicPrintConfig cfg = anchor_config(false);
    cfg.set_deserialize_strict({ { "support_top_z_distance", "0.6" } });
    process(off_p, cfg);
    cfg.set_deserialize_strict({ { "support_anchors", "auto" } });
    process(p, cfg);
    const std::vector<double> zs = tine_layers(p.po(), off_p.po());
    REQUIRE(zs.size() == 3);
    for (size_t i = 0; i + 1 < zs.size(); ++ i) {
        const ExPolygons lower = tine_area(p.po(), off_p.po(), zs[i]);
        const ExPolygons upper = tine_area(p.po(), off_p.po(), zs[i + 1]);
        CHECK(area(diff_ex(upper, offset_ex(lower, float(scaled<double>(0.2 + 0.01))))) < scaled<double>(0.01) * scaled<double>(0.01));
        CHECK(area(lower) > area(upper));
    }
}

TEST_CASE("Support anchors: a part resting on the bed on a point is anchored on its supported underside, clear of the part", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_tip_cone(off_p);
    add_tip_cone(p);
    process(off_p, anchor_config(false));
    process(p, anchor_config(true));
    REQUIRE(anchors::auto_site_kind(p.po()) == anchors::SiteKind::Contact);
    const std::vector<double> zs = tine_layers(p.po(), off_p.po());
    REQUIRE(! zs.empty());
    CHECK(zs.back() <= anchors::ANCHOR_FIELD_HEIGHT + 0.2 + 1e-6);
    // No tine area within the support XY distance of the ball's slice on the same layer.
    for (double z : zs) {
        CAPTURE(z);
        const Layer *layer = nullptr;
        for (const Layer *l : p.po().layers())
            if (std::abs(l->print_z - z) < 1e-6)
                layer = l;
        REQUIRE(layer != nullptr);
        const ExPolygons clash = intersection_ex(tine_area(p.po(), off_p.po(), z), offset_ex(layer->lslices, float(scaled<double>(0.3))));
        CHECK(area(clash) < scaled<double>(0.01) * scaled<double>(0.01));
    }
}

TEST_CASE("Support anchors: a hanging ball gets its first tip at the pole and the rest within the field height", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_ball(off_p, 10., 5.);
    add_ball(p, 10., 5.);
    process(off_p, anchor_config(false));
    process(p, anchor_config(true));
    REQUIRE(anchors::auto_site_kind(p.po()) == anchors::SiteKind::Floating);
    const std::vector<double> zs = tine_layers(p.po(), off_p.po());
    REQUIRE(! zs.empty());
    const Layer *first = nullptr;
    for (const Layer *l : p.po().layers())
        if (! l->lslices.empty()) {
            first = l;
            break;
        }
    REQUIRE(first != nullptr);
    CHECK_THAT(zs.front(), WithinAbs(first->bottom_z(), 1e-6));
    CHECK(zs.back() <= first->bottom_z() + anchors::ANCHOR_FIELD_HEIGHT + 1e-6);
    // The pole's tip is one dot near the ball's axis.
    const SupportLayer *pole = support_layer_at_z(p.po(), zs.front());
    REQUIRE(pole != nullptr);
    const Points dots = dot_centres(*pole);
    REQUIRE(! dots.empty());
    const Point axis = get_extents(first->lslices).center();
    double nearest = std::numeric_limits<double>::max();
    for (const Point &d : dots)
        nearest = std::min(nearest, (d - axis).cast<double>().norm());
    CHECK(nearest <= scaled<double>(0.5));
}

TEST_CASE("Support anchors: tree supports carry tines too", "[SupportMaterial][SupportAnchors][slow]")
{
    const std::string style = GENERATE(std::string("tree(auto)"));
    const std::string tree_style = GENERATE(std::string("organic"), std::string("tree_slim"), std::string("tree_hybrid"));
    CAPTURE(tree_style);
    AnchorPrint p;
    add_cube(p, 15., 5.);
    DynamicPrintConfig cfg = anchor_config(true, style.c_str());
    cfg.set_deserialize_strict({ { "support_style", tree_style } });
    process(p, cfg);
    const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
    REQUIRE(gap != nullptr);
    CHECK(! dot_centres(*gap).empty());
}

TEST_CASE("Support anchors: with an independent support layer height tines keep out of the support", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_cube(off_p, 15., 5.);
    add_cube(p, 15., 5.);
    DynamicPrintConfig cfg = anchor_config(false);
    cfg.set_deserialize_strict({ { "independent_support_layer_height", "1" }, { "support_top_z_distance", "0.3" },
                                 { "enable_prime_tower", "0" } });
    process(off_p, cfg);
    cfg.set_deserialize_strict({ { "support_anchors", "auto" } });
    process(p, cfg);
    for (const Layer *l : p.po().layers()) {
        const ExPolygons tines = tine_area(p.po(), off_p.po(), l->print_z);
        if (tines.empty())
            continue;
        CAPTURE(l->print_z);
        const ExPolygons other = support_layer_util::support_coverage(off_p.po(), l->bottom_z(), l->print_z);
        CHECK(area(intersection_ex(tines, other)) < scaled<double>(0.01) * scaled<double>(0.01));
    }
}

TEST_CASE("Support anchors: no tines at top Z distance 0, nor for an object on the bed", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("top Z distance 0") {
        AnchorPrint off_p, p;
        add_cube(off_p, 15., 5.);
        add_cube(p, 15., 5.);
        DynamicPrintConfig cfg = anchor_config(false);
        cfg.set_deserialize_strict({ { "support_top_z_distance", "0" } });
        process(off_p, cfg);
        cfg.set_deserialize_strict({ { "support_anchors", "auto" } });
        process(p, cfg);
        CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    }
    SECTION("object on the bed") {
        AnchorPrint off_p, p;
        add_cube(off_p, 15., 0.);
        add_cube(p, 15., 0.);
        process(off_p, anchor_config(false));
        process(p, anchor_config(true));
        CHECK(anchors::auto_site_kind(p.po()) == anchors::SiteKind::None);
        CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    }
}

TEST_CASE("Support anchors: off is unchanged and count 1 makes one tip", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("off equals no anchor keys at all") {
        AnchorPrint a, b;
        add_cube(a, 15., 5.);
        add_cube(b, 15., 5.);
        DynamicPrintConfig with_keys = anchor_config(false);
        with_keys.set_deserialize_strict({ { "support_anchor_tip_diameter", "1.5" }, { "support_anchor_count", "20" } });
        process(a, with_keys);
        DynamicPrintConfig plain = anchor_config(false);
        process(b, plain);
        CHECK(support_signature(a.po()) == support_signature(b.po()));
        CHECK(support_layer_at_z(a.po(), 5.0) == nullptr);
    }
    SECTION("count 1") {
        AnchorPrint p;
        add_cube(p, 30., 5.);
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_anchor_count", "1" } });
        process(p, cfg);
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        CHECK(dot_centres(*gap).size() == 1);
    }
}

TEST_CASE("Support anchors: a shared copy shows its source's tines", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    ModelObject *a = add_cube(p, 15., 5., "a");
    a->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelObject *b = p.model.add_object(*a);
    for (ModelInstance *instance : b->instances)
        instance->set_offset(instance->get_offset() + Vec3d(40., 0., 0.));
    process(p, anchor_config(true));
    REQUIRE(p.print.objects().size() == 2);
    const PrintObject &pa = p.po(0);
    const PrintObject &pb = p.po(1);
    REQUIRE(pb.get_shared_object() == &pa);
    const SupportLayer *gap = support_layer_at_z(pb, 5.0);
    REQUIRE(gap != nullptr);
    // Tines once (the source's), not twice.
    CHECK(dot_centres(*gap).size() == dot_centres(*support_layer_at_z(pa, 5.0)).size());
    CHECK(dot_centres(*gap).size() == 6);
}

// --- review fixes (PR #1344 review a-f) --------------------------------------------------------------------------------

namespace {

// A steep cone standing on its point, the point `lift` mm above the bed (Auto-Drop off): a floating island narrower
// than any tip.
ModelObject *add_hanging_point(AnchorPrint &p, double lift)
{
    ModelObject *object = p.model.add_object();
    object->name        = "point";
    TriangleMesh mesh(its_make_cone(5., 10., PI / 45.));
    mesh.rotate_x(float(PI));
    object->add_volume(mesh);
    object->add_instance()->set_offset(Vec3d(100., 100., lift + 10.));
    object->auto_drop = false;
    object->ensure_on_bed();
    return object;
}

const Layer *first_printing_layer(const PrintObject &po)
{
    for (const Layer *l : po.layers())
        if (! l->lslices.empty())
            return l;
    return nullptr;
}

Points dots_in(const ExtrusionEntityCollection &coll)
{
    std::vector<const ExtrusionEntity *> ents;
    collect(coll, ents);
    Points out;
    for (const ExtrusionEntity *ee : ents) {
        Points pts;
        if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(ee))
            pts = loop->polygon().points;
        else if (const auto *path = dynamic_cast<const ExtrusionPath *>(ee))
            pts = path->polyline.points;
        if (! pts.empty())
            out.push_back(get_extents(pts).center());
    }
    return out;
}

} // namespace

TEST_CASE("Support anchors: a floating point narrower than the tip gets one tine under it", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_hanging_point(off_p, 5.);
    add_hanging_point(p, 5.);
    process(off_p, anchor_config(false));
    process(p, anchor_config(true));
    const PrintObject &po = p.po();
    REQUIRE(anchors::auto_site_kind(po) == anchors::SiteKind::Floating);
    const Layer *first = first_printing_layer(po);
    REQUIRE(first != nullptr);
    const Point tip = get_extents(first->lslices).center();
    // The gap layer also carries the generator's interface under the cone's wider layers: the anchors add the dots
    // that are not there with anchors Off. One, under the point (the wider layers above add rings narrower than the tip,
    // so they have no candidates).
    const SupportLayer *gap = support_layer_at_z(po, first->bottom_z());
    REQUIRE(gap != nullptr);
    const SupportLayer *gap_off = support_layer_at_z(off_p.po(), first->bottom_z());
    const Points        off     = gap_off == nullptr ? Points{} : dot_centres(*gap_off);
    Points added;
    for (const Point &d : dot_centres(*gap))
        if (std::none_of(off.begin(), off.end(), [&](const Point &o) { return (o - d).cast<double>().norm() < scaled<double>(0.01); }))
            added.push_back(d);
    REQUIRE(added.size() == 1);
    CHECK((added.front() - tip).cast<double>().norm() <= scaled<double>(0.5));
}

TEST_CASE("Support anchors: the gap rounds up to whole layers", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("0.1 mm at 0.2 mm layers is one layer: no room under a 0.2 mm top Z distance") {
        AnchorPrint off_p, p;
        add_cube(off_p, 20., 5.);
        add_cube(p, 20., 5.);
        process(off_p, anchor_config(false));
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_anchor_gap", "0.1" } });
        process(p, cfg);
        CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    }
    SECTION("0.3 mm is two layers: a 0.6 mm top Z distance keeps one tine layer") {
        AnchorPrint off_p, p;
        add_cube(off_p, 20., 5.);
        add_cube(p, 20., 5.);
        DynamicPrintConfig cfg = anchor_config(false);
        cfg.set_deserialize_strict({ { "support_top_z_distance", "0.6" } });
        process(off_p, cfg);
        cfg.set_deserialize_strict({ { "support_anchors", "auto" }, { "support_anchor_gap", "0.3" } });
        process(p, cfg);
        const std::vector<double> zs = tine_layers(p.po(), off_p.po());
        REQUIRE(zs.size() == 1);
        CHECK_THAT(zs.front(), WithinAbs(4.6, 1e-6));
    }
}

TEST_CASE("Support anchors: each group's dots are in its own bucket", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    ModelObject *object = p.model.add_object();
    object->name        = "two_part";
    TriangleMesh a(its_make_cube(10., 10., 10.));
    TriangleMesh b(its_make_cube(10., 10., 10.));
    b.translate(12.f, 0.f, 0.f);
    object->add_volume(a);
    object->add_volume(b);
    object->volumes[1]->config.set_key_value("support_interface_filament", new ConfigOptionInt(3));
    object->volumes[1]->config.set_key_value("support_group", new ConfigOptionString("B"));
    object->add_instance()->set_offset(Vec3d(90., 95., 5.));
    object->auto_drop = false;
    object->ensure_on_bed();
    process(p, two_filaments(anchor_config(true), 2));
    const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
    REQUIRE(gap != nullptr);
    // In the object's centred frame part A lies at x < 0 and part B (group B, filament 3) at x > 0.
    const auto it = gap->interface_by_extruder.find(2u);
    REQUIRE(it != gap->interface_by_extruder.end());
    const Points in_b = dots_in(it->second);
    const Points in_a = dots_in(gap->support_fills);
    REQUIRE(! in_b.empty());
    REQUIRE(! in_a.empty());
    for (const Point &d : in_b)
        CHECK(d.x() > 0);
    for (const Point &d : in_a)
        CHECK(d.x() < 0);
}

TEST_CASE("Support anchors: a ball resting on the bed gets no vertical tine", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_ball(off_p, 10., 0.);
    add_ball(p, 10., 0.);
    process(off_p, anchor_config(false));
    process(p, anchor_config(true));
    CHECK(anchors::auto_site_kind(p.po()) == anchors::SiteKind::Contact);
    // Its underside rings are narrower than a 0.8 mm tip (design 4.2 needs horizontal tines for it).
    CHECK(support_signature(p.po()) == support_signature(off_p.po()));
}

TEST_CASE("Support anchors: with a raft no tine stands under the object's first layer", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("lifted cube on a raft") {
        AnchorPrint off_p, p;
        add_cube(off_p, 20., 5.);
        add_cube(p, 20., 5.);
        DynamicPrintConfig cfg = anchor_config(false);
        cfg.set_deserialize_strict({ { "raft_layers", "2" } });
        process(off_p, cfg);
        cfg.set_deserialize_strict({ { "support_anchors", "auto" } });
        process(p, cfg);
        const std::vector<double> zs = tine_layers(p.po(), off_p.po());
        REQUIRE(! zs.empty());
        for (double z : zs)
            CHECK(z > p.po().layers().front()->print_z + 1e-6);
    }
    SECTION("seated cube on a raft") {
        AnchorPrint off_p, p;
        add_cube(off_p, 20., 0.);
        add_cube(p, 20., 0.);
        DynamicPrintConfig cfg = anchor_config(false);
        cfg.set_deserialize_strict({ { "raft_layers", "2" } });
        process(off_p, cfg);
        cfg.set_deserialize_strict({ { "support_anchors", "auto" } });
        process(p, cfg);
        CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    }
}

// --- SA-2: painted anchor points (design 4.1, 6.2, tests 13-17) ---------------------------------------------------------

namespace {

// Paints anchor points (a disc of `radius` mm of the surface) around `world`, a point on the first volume's surface in
// world coordinates, with the surface's outward normal there.
void paint_anchor_spot(ModelObject &object, const Vec3d &world, const Vec3d &world_normal, float radius = 1.5f,
                       EnforcerBlockerType state = EnforcerBlockerType::ANCHOR)
{
    ModelVolume                *mv  = object.volumes.front();
    const Transform3d           m   = object.instances.front()->get_matrix() * mv->get_matrix();
    const Vec3d                 p   = m.inverse() * world;
    const Vec3d                 n   = (m.linear().inverse().transpose() * world_normal).normalized();
    const indexed_triangle_set &its = mv->mesh().its;
    int    facet = -1;
    double best  = std::numeric_limits<double>::max();
    for (size_t i = 0; i < its.indices.size(); ++ i) {
        const Vec3d a = its.vertices[its.indices[i](0)].cast<double>(), b = its.vertices[its.indices[i](1)].cast<double>(),
                    c = its.vertices[its.indices[i](2)].cast<double>();
        const Vec3d nrm = (b - a).cross(c - a);
        if (nrm.norm() < 1e-12)
            continue;
        const Vec3d  un = nrm.normalized();
        const double d  = std::abs((p - a).dot(un));
        const Vec3d  q  = p - un * (p - a).dot(un);
        const Vec3d  v0 = b - a, v1 = c - a, v2 = q - a;
        const double d00 = v0.dot(v0), d01 = v0.dot(v1), d11 = v1.dot(v1), d20 = v2.dot(v0), d21 = v2.dot(v1);
        const double den = d00 * d11 - d01 * d01;
        const double v = (d11 * d20 - d01 * d21) / den, w = (d00 * d21 - d01 * d20) / den, u = 1. - v - w;
        // A point on a curved surface sits just outside the facets; over an edge it projects just outside both facets
        // that share it, so the containment test has some slack.
        if (u < -0.02 || v < -0.02 || w < -0.02 || un.dot(n) < 0.5)
            continue;
        if (d < best) {
            best  = d;
            facet = int(i);
        }
    }
    REQUIRE(facet >= 0);
    TriangleSelector sel(mv->mesh());
    sel.deserialize(mv->supported_facets.get_data(), false);
    Transform3d linear = Transform3d::Identity();
    linear.linear()    = m.linear();
    sel.select_patch(facet,
                     std::make_unique<TriangleSelector::Sphere>(p.cast<float>(), (p + n * 50.).cast<float>(), radius, linear,
                                                                TriangleSelector::ClippingPlane()),
                     state, linear, true, 0.f);
    mv->supported_facets.set(sel);
}

DynamicPrintConfig painted_config()
{
    DynamicPrintConfig cfg = anchor_config(true);
    cfg.set_deserialize_strict({ { "support_anchors", "painted" } });
    return cfg;
}

// A point given in mm in the object's centred frame (the lifted cubes here are centred on (100, 100)).
Point centred(double x, double y) { return Point::new_scale(x - 100., y - 100.); }

} // namespace

TEST_CASE("Support anchors: paint state 5 and the Painted mode survive a 3MF round trip", "[SupportMaterial][SupportAnchors]")
{
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "anchors";
    object->add_volume(TriangleMesh(its_make_cube(20., 20., 20.)));
    object->add_instance();
    object->ensure_on_bed();
    {
        DynamicPrintConfig c;
        c.set_deserialize_strict({ { "support_anchors", "painted" }, { "support_anchor_tip_diameter", "1.2" } });
        object->config.assign_config(std::move(c));
    }
    {
        ModelVolume     *v = object->volumes.front();
        TriangleSelector selector(v->mesh());
        const auto      &its = v->mesh().its;
        for (int f = 0; f < int(its.indices.size()); ++ f) {
            const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
            if ((b - a).cross(c - a).normalized().z() < -0.7f)
                selector.set_facet(f, EnforcerBlockerType::ANCHOR);
        }
        v->supported_facets.set(selector);
    }
    const ModelVolume &v0      = *object->volumes.front();
    const size_t       painted = v0.supported_facets.get_facets_strict(v0, EnforcerBlockerType::ANCHOR).indices.size();
    REQUIRE(painted == 2);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const boost::filesystem::path tmp_root = boost::filesystem::temp_directory_path() /
        ("snorca_tests_anchors_" + std::to_string(get_current_pid()));
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string path = (tmp_root / "anchors.3mf").string();

    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    plate->objects_and_instances.emplace_back(0, 0);
    StoreParams sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &config;
    sp.plate_data_list = { plate };
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored  = store_bbs_3mf(sp);
    delete plate;
    REQUIRE(stored);

    Model                     loaded;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const bool ok = load_bbs_3mf(path.c_str(), &loaded_config, &ctxt, &loaded, &plates, &presets, &is_bbl, &version, nullptr,
                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    release_PlateData_list(plates);
    REQUIRE(ok);
    REQUIRE(loaded.objects.size() == 1);
    const ModelObject &lo = *loaded.objects.front();
    REQUIRE(lo.config.has("support_anchors"));
    CHECK(lo.config.option("support_anchors")->getInt() == int(samPainted));
    CHECK_THAT(lo.config.option("support_anchor_tip_diameter")->getFloat(), WithinAbs(1.2, 1e-9));
    const ModelVolume &lv = *lo.volumes.front();
    CHECK(lv.supported_facets.get_facets_strict(lv, EnforcerBlockerType::ANCHOR).indices.size() == painted);
    // The other paint states stay empty: anchor points never turn into enforcers, blockers or fin spots.
    CHECK_FALSE(lv.supported_facets.has_facets(lv, EnforcerBlockerType::ENFORCER));
    CHECK_FALSE(lv.supported_facets.has_facets(lv, EnforcerBlockerType::BLOCKER));
    CHECK_FALSE(lv.supported_facets.has_facets(lv, EnforcerBlockerType::SUPPORT_FIN));
    // The serialisation of a state above 4 (one extension nibble) reads back as it was written.
    TriangleSelector sel(lv.mesh());
    sel.deserialize(lv.supported_facets.get_data(), false, EnforcerBlockerType::ANCHOR);
    CHECK(sel.get_facets_strict(EnforcerBlockerType::ANCHOR).indices.size() == painted);
    boost::system::error_code ec;
    boost::filesystem::remove_all(tmp_root, ec);
}

TEST_CASE("Support anchors: one site per painted patch, its first tip at the patch", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("one small patch") {
        AnchorPrint p;
        ModelObject *o = add_cube(p, 30., 5.);
        paint_anchor_spot(*o, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
        process(p, painted_config());
        REQUIRE(anchors::painted_anchor_sites(p.po()).size() == 1);
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        const Points dots = dot_centres(*gap);
        REQUIRE(dots.size() == 1);
        CHECK((dots.front() - centred(105., 100.)).cast<double>().norm() <= scaled<double>(0.6));
    }
    SECTION("two patches far apart") {
        AnchorPrint p;
        ModelObject *o = add_cube(p, 30., 5.);
        paint_anchor_spot(*o, Vec3d(92., 100., 5.), Vec3d(0., 0., -1.));
        paint_anchor_spot(*o, Vec3d(108., 100., 5.), Vec3d(0., 0., -1.));
        process(p, painted_config());
        REQUIRE(anchors::painted_anchor_sites(p.po()).size() == 2);
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        const Points dots = dot_centres(*gap);
        REQUIRE(dots.size() == 2);
        size_t near_left = 0, near_right = 0;
        for (const Point &d : dots) {
            near_left  += (d - centred(92., 100.)).cast<double>().norm() <= scaled<double>(0.6) ? 1 : 0;
            near_right += (d - centred(108., 100.)).cast<double>().norm() <= scaled<double>(0.6) ? 1 : 0;
        }
        CHECK(near_left == 1);
        CHECK(near_right == 1);
    }
}

TEST_CASE("Support anchors: a large painted patch spreads up to the count inside it", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    ModelObject *o = add_cube(p, 30., 5.);
    paint_anchor_spot(*o, Vec3d(100., 100., 5.), Vec3d(0., 0., -1.), 9.f);
    process(p, painted_config());
    const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
    REQUIRE(gap != nullptr);
    const Points dots = dot_centres(*gap);
    CHECK(dots.size() >= 3);
    CHECK(dots.size() <= 6);
    for (size_t i = 0; i < dots.size(); ++ i) {
        CHECK((dots[i] - centred(100., 100.)).cast<double>().norm() <= scaled<double>(9.));
        for (size_t j = i + 1; j < dots.size(); ++ j)
            CHECK((dots[i] - dots[j]).cast<double>().norm() >= scaled<double>(5.) - SCALED_EPSILON);
    }
}

TEST_CASE("Support anchors: a painted point with no support under it gets no tine", "[SupportMaterial][SupportAnchors][slow]")
{
    // The cube stands on the bed: nothing can stand under its painted bottom.
    AnchorPrint off_p, p;
    add_cube(off_p, 20., 0.);
    ModelObject *o = add_cube(p, 20., 0.);
    paint_anchor_spot(*o, Vec3d(100., 100., 0.), Vec3d(0., 0., -1.));
    process(off_p, anchor_config(false));
    process(p, painted_config());
    CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    CHECK(anchors::plan_support_anchors(p.po()).painted_unreachable == 1);
}

TEST_CASE("Support anchors: paint with the mode Off changes nothing; Auto does not double up on painted points", "[SupportMaterial][SupportAnchors][slow]")
{
    SECTION("Off with paint equals no paint") {
        AnchorPrint plain, painted;
        add_cube(plain, 30., 5.);
        ModelObject *o = add_cube(painted, 30., 5.);
        paint_anchor_spot(*o, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
        process(plain, anchor_config(false));
        process(painted, anchor_config(false));
        CHECK(support_signature(painted.po()) == support_signature(plain.po()));
    }
    SECTION("Auto with a point painted at the middle keeps six tips") {
        AnchorPrint p;
        ModelObject *o = add_cube(p, 30., 5.);
        paint_anchor_spot(*o, Vec3d(100., 100., 5.), Vec3d(0., 0., -1.));
        process(p, anchor_config(true));
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        CHECK(dot_centres(*gap).size() == 6);
    }
    SECTION("Auto with a point painted off the automatic tips adds it") {
        AnchorPrint p;
        ModelObject *o = add_cube(p, 30., 5.);
        // Count 1: the automatic tip is at the middle; the painted one 10 mm away is its own site.
        paint_anchor_spot(*o, Vec3d(110., 100., 5.), Vec3d(0., 0., -1.));
        DynamicPrintConfig cfg = anchor_config(true);
        cfg.set_deserialize_strict({ { "support_anchor_count", "1" } });
        process(p, cfg);
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        CHECK(dot_centres(*gap).size() == 2);
    }
}

// --- SA-3: horizontal tines and the direction (design 2.2, 2.3, tests 18-21) --------------------------------------------

namespace {

// The anchor settings of `po` with Auto, the given direction and gap: planning with them on a print sliced without
// anchors sees the generators' support only.
PrintObjectConfig with_anchors(const PrintObject &po, const char *direction, const char *gap = "0", const char *mode = "auto")
{
    PrintObjectConfig cfg = po.config();
    DynamicPrintConfig d;
    d.set_deserialize_strict({ { "support_anchors", mode }, { "support_anchor_direction", direction }, { "support_anchor_gap", gap } });
    cfg.apply(d, true);
    return cfg;
}

// Distance (mm) from `p` to the nearest outline of `slices`.
double to_outline(const ExPolygons &slices, const Point &p)
{
    double best = std::numeric_limits<double>::max();
    for (const ExPolygon &e : slices)
        best = std::min(best, (e.contour.point_projection(p) - p).cast<double>().norm());
    return unscaled<double>(best);
}

} // namespace

TEST_CASE("Support anchors: a ball on the bed gets horizontal tines on its lowest supported layers", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    add_ball(p, 10., 0.);
    process(p, anchor_config(false));
    const PrintObject &po = p.po();
    const double gap = GENERATE(0., 0.2);
    CAPTURE(gap);
    const PrintObjectConfig cfg  = with_anchors(po, "horizontal", gap == 0. ? "0" : "0.2");
    const anchors::AnchorPlan plan = anchors::plan_support_anchors(po, cfg);
    CHECK_FALSE(plan.no_side);
    std::vector<size_t> layers_used;
    size_t horizontal = 0;
    for (const anchors::Tine &t : plan.tines) {
        CHECK(t.horizontal);
        CHECK(t.slabs.empty());
        REQUIRE(t.beads.size() == 1);
        ++ horizontal;
        const size_t i = t.beads.front().first;
        if (std::find(layers_used.begin(), layers_used.end(), i) == layers_used.end())
            layers_used.push_back(i);
        const Layer &layer = *po.layers()[i];
        const double w = support_material_interface_flow(&po, cfg, float(layer.height)).width();
        for (const Polyline &pl : t.beads.front().second) {
            REQUIRE(pl.points.size() == 2);
            // The end at the part: its edge the gap short of the wall (gap 0: on it).
            CHECK_THAT(to_outline(layer.lslices, pl.points.front()) - 0.5 * w, WithinAbs(gap, 0.03));
            // The other end inside the support of that layer, and the bead crosses no part of the model.
            bool in_support = false;
            for (const ExPolygon &e : support_layer_util::support_coverage(po, layer.bottom_z(), layer.print_z))
                in_support |= e.contains(pl.points.back());
            CHECK(in_support);
            CHECK(intersection_pl(Polylines{ pl }, offset(layer.lslices, - float(scaled<double>(0.01)))).empty());
        }
    }
    CHECK(horizontal >= 3);
    CHECK(layers_used.size() >= 1);
    CHECK(layers_used.size() <= anchors::ANCHOR_SIDE_LAYERS);
}

TEST_CASE("Support anchors: horizontal tines print as interface and stay off with direction Vertical", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, vert, both;
    add_ball(off_p, 10., 0.);
    add_ball(vert, 10., 0.);
    add_ball(both, 10., 0.);
    process(off_p, anchor_config(false));
    process(vert, anchor_config(true));
    DynamicPrintConfig cfg = anchor_config(true);
    cfg.set_deserialize_strict({ { "support_anchor_direction", "both" } });
    process(both, cfg);
    // Vertical: a ball on the bed gets nothing (SA-1); Both adds the beads.
    CHECK(support_signature(vert.po()) == support_signature(off_p.po()));
    const std::vector<double> zs = tine_layers(both.po(), off_p.po());
    REQUIRE(! zs.empty());
    CHECK(zs.size() <= anchors::ANCHOR_SIDE_LAYERS);
    for (double z : zs) {
        const SupportLayer *sl = support_layer_at_z(both.po(), z);
        REQUIRE(sl != nullptr);
        bool has_interface = false;
        for (const ExtrusionEntity *ee : leaves(*sl))
            has_interface |= ee->role() == erSupportMaterialInterface;
        CHECK(has_interface);
    }
}

TEST_CASE("Support anchors: a flat lifted bottom gets no horizontal tine", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint off_p, p;
    add_cube(off_p, 20., 5.);
    add_cube(p, 20., 5.);
    process(off_p, anchor_config(false));
    DynamicPrintConfig cfg = anchor_config(true);
    cfg.set_deserialize_strict({ { "support_anchor_direction", "horizontal" } });
    process(p, cfg);
    CHECK(support_signature(p.po()) == support_signature(off_p.po()));
    CHECK(anchors::plan_support_anchors(p.po()).no_side);
    SECTION("Both keeps the vertical dots") {
        AnchorPrint b;
        add_cube(b, 20., 5.);
        cfg.set_deserialize_strict({ { "support_anchor_direction", "both" } });
        process(b, cfg);
        const SupportLayer *gap = support_layer_at_z(b.po(), 5.0);
        REQUIRE(gap != nullptr);
        CHECK(dot_centres(*gap).size() == 6);
    }
}

TEST_CASE("Support anchors: a point painted on a steep side gets a horizontal tine with direction Vertical", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    ModelObject *o = add_ball(p, 10., 0.);
    // A point on the ball's side 3.2 mm up, where it faces more than 45 degrees from straight down; with a 50 degree
    // threshold the support reaches beside it.
    const double z = 3.2, r = std::sqrt(100. - (z - 10.) * (z - 10.));
    const Vec3d  n = Vec3d(r, 0., z - 10.).normalized();
    paint_anchor_spot(*o, Vec3d(100. + r, 100., z), n, 1.f);
    DynamicPrintConfig cfg = anchor_config(false);
    cfg.set_deserialize_strict({ { "support_threshold_angle", "50" } });
    process(p, cfg);
    const std::vector<anchors::PaintedSite> sites = anchors::painted_anchor_sites(p.po());
    REQUIRE(sites.size() == 1);
    REQUIRE(sites.front().side);
    const anchors::AnchorPlan plan = anchors::plan_support_anchors(p.po(), with_anchors(p.po(), "vertical", "0", "painted"));
    size_t side = 0;
    for (const anchors::Tine &t : plan.tines)
        if (t.horizontal && t.painted) {
            ++ side;
            const Polyline &pl = t.beads.front().second.front();
            // It points away from the part along the paint's normal (+X).
            CHECK(pl.points.back().x() > pl.points.front().x());
        }
    CHECK(side >= 1);
    CHECK(plan.painted_unreachable == 0);
}

namespace {

// A 20 mm cube turned 45 degrees about X so it stands on one edge (along X, through (100, 100)): its contact is a
// 20 mm line, its two lower faces 45 degree undersides.
ModelObject *add_edge_cube(AnchorPrint &p)
{
    ModelObject *object = p.model.add_object();
    object->name        = "edge_cube";
    TriangleMesh mesh(its_make_cube(20., 20., 20.));
    mesh.translate(-10.f, -10.f, -10.f);
    mesh.rotate_x(float(PI / 4.));
    object->add_volume(mesh);
    object->add_instance()->set_offset(Vec3d(100., 100., 20.));
    object->auto_drop = true;
    object->ensure_on_bed();
    return object;
}

} // namespace

TEST_CASE("Support anchors: a cube on its edge gets horizontal tines spread along the edge, not clumped at its middle", "[SupportMaterial][SupportAnchors][slow]")
{
    AnchorPrint p;
    add_edge_cube(p);
    DynamicPrintConfig config = anchor_config(false);
    config.set_deserialize_strict({ { "support_threshold_angle", "50" } });
    process(p, config);
    const PrintObject &po = p.po();
    REQUIRE(anchors::auto_site_kind(po) == anchors::SiteKind::Contact);
    const char *direction = GENERATE("horizontal", "both");
    CAPTURE(direction);
    const PrintObjectConfig cfg     = with_anchors(po, direction);
    const double            spacing = cfg.support_anchor_spacing.value;
    const size_t            count   = size_t(cfg.support_anchor_count.value);
    const anchors::AnchorPlan plan  = anchors::plan_support_anchors(po, cfg);
    CHECK_FALSE(plan.no_side);
    // The beads per layer: where each starts at the wall, and which way it runs.
    std::map<size_t, std::vector<const anchors::Tine *>> by_layer;
    std::vector<const anchors::Tine *> vertical;
    for (const anchors::Tine &t : plan.tines)
        if (t.horizontal)
            by_layer[t.base_layer].push_back(&t);
        else
            vertical.push_back(&t);
    REQUIRE(! by_layer.empty());
    CHECK(by_layer.size() <= anchors::ANCHOR_SIDE_LAYERS);
    const double cx = 100. - unscaled<double>(po.instances().front().shift.x());
    for (const auto &[layer, beads] : by_layer) {
        CAPTURE(layer);
        // Up to the count, at least four along a 20 mm edge at 5 mm spacing (before the fix: every bead within a
        // fraction of a millimetre of the edge's middle).
        CHECK(beads.size() >= 4);
        CHECK(beads.size() <= count);
        double xmin = std::numeric_limits<double>::max(), xmax = std::numeric_limits<double>::lowest();
        bool   near_middle = false;
        for (size_t i = 0; i < beads.size(); ++ i) {
            const double x = unscaled<double>(beads[i]->point.x());
            xmin = std::min(xmin, x);
            xmax = std::max(xmax, x);
            near_middle |= std::abs(x - cx) < 1.;
            // Square off the long wall: the bead runs across the edge, not along it.
            const Polyline &pl = beads[i]->beads.front().second.front();
            const Vec2d     d  = (pl.points.back() - pl.points.front()).cast<double>();
            CHECK(std::abs(d.x()) < 0.2 * std::abs(d.y()));
            // Beads on the same side of the edge keep the spacing between them.
            for (size_t j = i + 1; j < beads.size(); ++ j) {
                const Polyline &pj = beads[j]->beads.front().second.front();
                const Vec2d     dj = (pj.points.back() - pj.points.front()).cast<double>();
                if ((d.y() > 0.) == (dj.y() > 0.))
                    CHECK(unscaled<double>(std::abs(beads[i]->point.x() - beads[j]->point.x())) >= spacing - 0.05);
            }
        }
        // The first next to the lowest point (the edge's middle), the rest spread along the edge.
        CHECK(near_middle);
        CHECK(xmax - xmin >= 10.);
    }
    // Vertical tines (Both), if any, keep the spacing on their layer too.
    for (size_t i = 0; i < vertical.size(); ++ i)
        for (size_t j = i + 1; j < vertical.size(); ++ j)
            if (vertical[i]->base_layer == vertical[j]->base_layer)
                CHECK(unscaled<double>((vertical[i]->point - vertical[j]->point).cast<double>().norm()) >= spacing - 0.05);
}

// --- Anchor paint enforces support (owner 2026-12-16) -------------------------------------------------------------------
// Patches painted with "Paint anchor points" act as painted support enforcers (PrintObject::append_anchor_paint_enforcers),
// so a manual support type, which supports only what is enforced, makes support under them and the anchor attaches.

namespace {

DynamicPrintConfig manual_painted_config(const std::string &style, const std::string &tree_style = std::string(), const char *mode = "painted")
{
    DynamicPrintConfig cfg = anchor_config(true, style.c_str());
    cfg.set_deserialize_strict({ { "support_anchors", mode } });
    if (! tree_style.empty())
        cfg.set_deserialize_strict({ { "support_style", tree_style } });
    return cfg;
}

// Support layers below `z` (mm) with a support extrusion within `r` mm of `p` (the object's centred frame).
size_t support_layers_near(const PrintObject &po, const Point &p, double z, double r = 3.)
{
    size_t n = 0;
    for (const SupportLayer *sl : po.support_layers()) {
        if (sl->print_z > z - EPSILON)
            continue;
        bool hit = false;
        for (const ExtrusionEntity *ee : leaves(*sl)) {
            for (const Polyline &pl : ee->as_polylines())
                for (const Point &q : pl.points)
                    if ((q - p).cast<double>().norm() <= scaled<double>(r)) {
                        hit = true;
                        break;
                    }
            if (hit)
                break;
        }
        n += hit ? 1 : 0;
    }
    return n;
}

// A 30 mm cube lifted 5 mm on a 10 x 10 mm post at its -X/-Y corner, so the object stands on the bed (a lifted
// object with no support under it is refused by the G-code export). World: cube x/y 85..115, z 5..35; post x/y 85..95.
// The cube is the first volume (paint_anchor_spot paints it); the object frame's origin is world (85, 85, 0).
ModelObject *add_post_cube(AnchorPrint &p)
{
    ModelObject *object = p.model.add_object();
    object->name        = "post_cube";
    TriangleMesh cube(its_make_cube(30., 30., 30.));
    cube.translate(0.f, 0.f, 5.f);
    object->add_volume(std::move(cube));
    object->add_volume(TriangleMesh(its_make_cube(10., 10., 5.)));
    object->add_instance()->set_offset(Vec3d(85., 85., 0.));
    object->auto_drop = false;
    object->ensure_on_bed();
    return object;
}

size_t support_extrusions(const PrintObject &po)
{
    size_t n = 0;
    for (const SupportLayer *sl : po.support_layers())
        n += leaves(*sl).size();
    return n;
}

} // namespace

TEST_CASE("Anchor paint enforces support: anchor paint alone gets support under it and the anchor", "[SupportMaterial][SupportAnchors][AnchorEnforce][slow]")
{
    // Manual support types support only what is enforced: before, anchor paint alone got no support and no anchor.
    // "type:style" pairs; one GENERATE, so no generator runs conditionally.
    const std::string combo      = GENERATE(as<std::string>{}, "normal(manual):", "tree(manual):organic", "tree(manual):tree_slim", "tree(manual):tree_hybrid");
    const std::string style      = combo.substr(0, combo.find(':'));
    const std::string tree_style = combo.substr(combo.find(':') + 1);
    const std::string mode       = GENERATE(as<std::string>{}, "painted", "auto");
    CAPTURE(style, tree_style, mode);
    AnchorPrint p;
    ModelObject *o = add_cube(p, 30., 5.);
    paint_anchor_spot(*o, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
    process(p, manual_painted_config(style, tree_style, mode.c_str()));
    // Support stands under the painted spot, all the way down.
    CHECK(support_layers_near(p.po(), centred(105., 100.), 4.5) >= 15);
    // And the anchor is made there.
    const anchors::AnchorPlan plan = anchors::plan_support_anchors(p.po());
    CHECK(plan.painted_unreachable == 0);
    CHECK(! plan.tines.empty());
    // Painted: the tine is at the spot. Auto: the automatic site (the cube is lifted) plans first and puts its tines on
    // the support the paint made, so the painted pick is left out as crowded; they stand within the spacing of it.
    const double reach = mode == "painted" ? 1.5 : 5.;
    bool at_spot = false;
    for (const anchors::Tine &t : plan.tines)
        at_spot |= (t.point - centred(105., 100.)).cast<double>().norm() <= scaled<double>(reach);
    CHECK(at_spot);
    if (style == "normal(manual)" && mode == "painted") {
        const SupportLayer *gap = support_layer_at_z(p.po(), 5.0);
        REQUIRE(gap != nullptr);
        bool dot = false;
        for (const Point &d : dot_centres(*gap))
            dot |= (d - centred(105., 100.)).cast<double>().norm() <= scaled<double>(0.6);
        CHECK(dot);
    }
}

TEST_CASE("Anchor paint enforces support: Support anchors Off leaves the paint inert", "[SupportMaterial][SupportAnchors][AnchorEnforce][slow]")
{
    const std::string style = GENERATE(std::string("normal(manual)"), std::string("tree(manual)"));
    CAPTURE(style);
    AnchorPrint p;
    ModelObject *o = add_post_cube(p);
    paint_anchor_spot(*o, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
    process(p, manual_painted_config(style, std::string(), "off"));
    CHECK(support_extrusions(p.po()) == 0);
}

TEST_CASE("Anchor paint enforces support: under a support blocker it does what enforcer paint does", "[SupportMaterial][SupportAnchors][AnchorEnforce][slow]")
{
    // Owner 2026-12-16: anchor paint behaves exactly like enforcer paint, which the generators add after they have removed
    // the blockers, so it wins over them.
    const std::string combo      = GENERATE(as<std::string>{}, "normal(manual):", "tree(manual):organic", "tree(manual):tree_hybrid");
    const std::string style      = combo.substr(0, combo.find(':'));
    const std::string tree_style = combo.substr(combo.find(':') + 1);
    CAPTURE(style, tree_style);
    // A blocker box round the painted spot, through the cube's bottom: world x 98..112, y 93..107, z 3..7.
    auto add_blocker = [](ModelObject &o) {
        TriangleMesh box = make_cube(14., 14., 4.);
        box.translate(13.f, 8.f, 3.f);
        o.add_volume(std::move(box), ModelVolumeType::SUPPORT_BLOCKER);
    };
    AnchorPrint anchor_p, enforcer_p;
    ModelObject *a = add_post_cube(anchor_p);
    paint_anchor_spot(*a, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
    add_blocker(*a);
    ModelObject *e = add_post_cube(enforcer_p);
    paint_anchor_spot(*e, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.), 1.5f, EnforcerBlockerType::ENFORCER);
    add_blocker(*e);
    process(anchor_p, manual_painted_config(style, tree_style));
    process(enforcer_p, manual_painted_config(style, tree_style));
    const size_t under_anchor   = support_layers_near(anchor_p.po(), centred(105., 100.), 4.5);
    const size_t under_enforcer = support_layers_near(enforcer_p.po(), centred(105., 100.), 4.5);
    // Whatever the generator does with enforcer paint under a blocker, anchor paint gets the same.
    CHECK(under_anchor == under_enforcer);
    const anchors::AnchorPlan plan = anchors::plan_support_anchors(anchor_p.po());
    if (tree_style != "organic") {
        // Normal and classic tree supports add the enforcers after removing the blockers: support stands under the
        // spot despite the blocker, and the anchor is made there.
        CHECK(under_anchor >= 15);
        CHECK(plan.painted_unreachable == 0);
        CHECK(! plan.tines.empty());
    } else {
        // Organic trees put nothing under this blocked spot even for enforcer paint (measured 2026-12-16), so the anchor
        // paint gets no support and no anchor either.
        CHECK(under_anchor == 0);
        CHECK(plan.painted_unreachable == 1);
    }
}

TEST_CASE("Anchor paint enforces support: no anchor paint, nothing added", "[SupportMaterial][SupportAnchors][AnchorEnforce][slow]")
{
    SECTION("a manual support type with anchors on and no paint makes no support") {
        AnchorPrint p;
        add_post_cube(p);
        process(p, manual_painted_config("normal(manual)", std::string(), "auto"));
        CHECK(support_extrusions(p.po()) == 0);
        std::vector<Polygons> enforcers;
        p.po().append_anchor_paint_enforcers(enforcers);
        CHECK(enforcers.empty());
    }
    SECTION("with paint the projection holds the painted spot") {
        AnchorPrint p;
        ModelObject *o = add_cube(p, 30., 5.);
        paint_anchor_spot(*o, Vec3d(105., 100., 5.), Vec3d(0., 0., -1.));
        process(p, painted_config());
        std::vector<Polygons> enforcers;
        p.po().append_anchor_paint_enforcers(enforcers);
        REQUIRE(! enforcers.empty());
        bool holds = false;
        for (const Polygons &layer : enforcers)
            for (const Polygon &poly : layer)
                holds |= poly.contains(centred(105., 100.));
        CHECK(holds);
    }
}
