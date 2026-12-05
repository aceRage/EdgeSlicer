// Brim fins (libslic3r/Support/BrimFins.hpp, tests/design_brim_upgrades.md 6.1, BF-1 cases 1-14): corner detection,
// the cone body and its full-height webs on plain layer outlines, and the live slicing: stacking with a brim, the
// support role and filament, the keep-outs, off = identical, and the raft refusal.

#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/BrimFins.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

double area_mm2(const ExPolygons &e)
{
    double a = 0.;
    for (const ExPolygon &x : e)
        a += x.area();
    return unscaled(unscaled(a));
}

ExPolygon rect(double x0, double y0, double x1, double y1)
{
    return ExPolygon(Polygon({ { scaled(x0), scaled(y0) }, { scaled(x1), scaled(y0) }, { scaled(x1), scaled(y1) }, { scaled(x0), scaled(y1) } }));
}

// A square of half-size `h` centred on the origin, its corners rounded at `r` with `seg` segments each.
Polygon rounded_square(double h, double r, int seg)
{
    Polygon poly;
    const Vec2d centres[4] = { { h - r, -h + r }, { h - r, h - r }, { -h + r, h - r }, { -h + r, -h + r } };
    for (int c = 0; c < 4; ++c)
        for (int k = 0; k <= seg; ++k) {
            const double a = (-0.5 + 0.5 * double(c)) * M_PI + 0.5 * M_PI * double(k) / double(seg);
            poly.points.emplace_back(scaled(centres[c].x() + r * std::cos(a)), scaled(centres[c].y() + r * std::sin(a)));
        }
    return poly;
}

Polygon circle_poly(double r, int seg)
{
    Polygon poly;
    for (int k = 0; k < seg; ++k) {
        const double a = 2. * M_PI * double(k) / double(seg);
        poly.points.emplace_back(scaled(r * std::cos(a)), scaled(r * std::sin(a)));
    }
    return poly;
}

// Plain layer outlines: island_at(z) gives the part's section at slicing height z.
struct Synth
{
    std::vector<ExPolygons>     islands;
    std::vector<fins::FinLayer> layers;
};

template<class F> Synth synth(double top, double h, F island_at)
{
    Synth  s;
    double z = 0.;
    while (z + h <= top + EPSILON) {
        s.islands.push_back(island_at(z + 0.5 * h));
        z += h;
        s.layers.push_back({ z, h, nullptr });
    }
    for (size_t i = 0; i < s.layers.size(); ++i)
        s.layers[i].islands = &s.islands[i];
    return s;
}

// The 40 x 40 x 5 mm block of case 1, centred on the origin.
Synth block(double half = 20.)
{
    return synth(5., 0.2, [half](double) { return ExPolygons{ rect(-half, -half, half, half) }; });
}

brimfins::BrimFinSettings auto_settings()
{
    brimfins::BrimFinSettings st;
    st.mode = bfmAuto;
    return st;
}

const Vec2d CORNERS[4] = { { 20., 20. }, { -20., 20. }, { -20., -20. }, { 20., -20. } };

double nearest_corner_distance(const Vec2d &p)
{
    double best = std::numeric_limits<double>::max();
    for (const Vec2d &c : CORNERS)
        best = std::min(best, (p - c).norm());
    return best;
}

double distance_to_contour(const ExPolygons &islands, const Point &p)
{
    double best = std::numeric_limits<double>::max();
    for (const ExPolygon &e : islands)
        for (const Line &l : e.contour.lines())
            best = std::min(best, unscaled(l.distance_to(p)));
    return best;
}

bool inside(const ExPolygons &islands, const Point &p)
{
    return std::any_of(islands.begin(), islands.end(), [&p](const ExPolygon &e) { return e.contains(p); });
}

struct Sliced
{
    brimfins::BrimFinPlan       plan;
    brimfins::BrimFinReport     report;
    std::vector<fins::FinSlice> slices;
};

Sliced slice_synth(const Synth &s, const brimfins::BrimFinSettings &st, const std::vector<ExPolygons> *obstacles = nullptr)
{
    Sliced r;
    r.plan   = brimfins::plan_brim_fins(s.layers, st, {}, &r.report);
    r.slices = brimfins::brim_fin_slices(s.layers, st, r.plan, obstacles, &r.report);
    return r;
}

// The fin layers of a slicing: those with a body.
size_t fin_layer_count(const std::vector<fins::FinSlice> &slices)
{
    size_t n = 0;
    while (n < slices.size() && ! slices[n].body.empty())
        ++n;
    return n;
}

} // namespace

// --- corners -------------------------------------------------------------------------------------------------------

TEST_CASE("Brim fins: corner detection", "[SupportMaterial][BrimFins]")
{
    SECTION("a square has four corners, either orientation")
    {
        Polygon sq = rect(-20., -20., 20., 20.).contour;
        CHECK(brimfins::detect_corners(sq, 125., 2.).size() == 4);
        sq.reverse();
        CHECK(brimfins::detect_corners(sq, 125., 2.).size() == 4);
        CHECK(brimfins::detect_corners(sq, 125., 0.).size() == 4);
    }
    SECTION("the corner angle: a regular hexagon's 120 degree corners count at 125, not at 110")
    {
        const Polygon hex = circle_poly(10., 6);
        CHECK(brimfins::detect_corners(hex, 125., 2.).size() == 6);
        CHECK(brimfins::detect_corners(hex, 110., 2.).empty());
    }
    SECTION("case 5: a cylinder gets no corner")
    {
        CHECK(brimfins::detect_corners(circle_poly(10., 64), 125., 2.).empty());
        CHECK(brimfins::detect_corners(circle_poly(3., 64), 125., 2.).empty());
        CHECK(brimfins::detect_corners(circle_poly(20., 200), 125., 2.).empty());
    }
    SECTION("case 6: a corner rounded at 1.5 mm counts with corner radius 2, not with 1")
    {
        for (int seg : { 1, 4, 12 }) {
            INFO("segments per corner " << seg);
            const Polygon rs = rounded_square(20., 1.5, seg);
            const std::vector<brimfins::Corner> c2 = brimfins::detect_corners(rs, 125., 2.);
            REQUIRE(c2.size() == 4);
            // The apex of a rounded corner is where its sides meet.
            for (const brimfins::Corner &c : c2)
                CHECK_THAT(nearest_corner_distance(c.apex), WithinAbs(0., 0.05));
            CHECK(brimfins::detect_corners(rs, 125., 1.).empty());
        }
    }
    SECTION("corners carry their outward bisector and their sides")
    {
        const std::vector<brimfins::Corner> cs = brimfins::detect_corners(rect(-20., -20., 20., 20.).contour, 125., 2.);
        REQUIRE(cs.size() == 4);
        for (const brimfins::Corner &c : cs) {
            CHECK_THAT(c.turn, WithinAbs(0.5 * M_PI, 1e-6));
            // Outward: pointing away from the middle.
            CHECK(c.bisector.dot(c.apex) > 0.);
            CHECK_THAT(c.in_dir.dot(c.out_dir), WithinAbs(0., 1e-6));
        }
    }
}

// --- planner and slicer on plain outlines --------------------------------------------------------------------------

TEST_CASE("Brim fins: a block gets one fin per corner, its foot round the corner and off the part", "[SupportMaterial][BrimFins]")
{
    // Case 1.
    const Synth                     s  = block();
    const brimfins::BrimFinSettings st = auto_settings();
    const Sliced                    r  = slice_synth(s, st);
    REQUIRE(r.plan.sites.size() == 4);
    CHECK(r.report.corners == 4);
    CHECK(r.report.fins_standing == 4);
    CHECK(r.report.fins_dropped == 0);
    for (const brimfins::BrimFinSite &site : r.plan.sites)
        CHECK_THAT(nearest_corner_distance(site.centre), WithinAbs(0., 1e-3));

    const ExPolygons &foot = r.slices.front().body;
    REQUIRE(foot.size() == 4);
    for (const ExPolygon &e : foot) {
        // Inside the disc of radius R on its corner.
        for (const Point &p : e.contour.points)
            CHECK(nearest_corner_distance(unscaled(p)) <= st.radius + 0.01);
        CHECK(area_mm2(ExPolygons{ e }) > 0.5 * 0.75 * M_PI * st.radius * st.radius);
    }
    // Outside the part grown by the gap.
    CHECK(area_mm2(intersection_ex(foot, offset_ex(s.islands.front(), scaled<float>(st.gap - 0.02)))) < 1e-3);
}

TEST_CASE("Brim fins: the body is a cone that stands on itself, up to the fin height", "[SupportMaterial][BrimFins]")
{
    // Case 2.
    const Synth                     s  = block();
    const brimfins::BrimFinSettings st = auto_settings();
    const Sliced                    r  = slice_synth(s, st);
    const size_t                    nf = fin_layer_count(r.slices);
    // 2 mm at 0.2 mm layers.
    CHECK(nf == 10);
    for (size_t i = 1; i < nf; ++i) {
        INFO("layer " << i);
        CHECK(area_mm2(diff_ex(r.slices[i].body, offset_ex(r.slices[i - 1].body, scaled<float>(0.001)))) < 1e-3);
        CHECK(area_mm2(r.slices[i].body) < area_mm2(r.slices[i - 1].body));
    }
    // Nothing above the fin height.
    for (size_t i = nf; i < r.slices.size(); ++i) {
        CHECK(r.slices[i].body.empty());
        CHECK(r.slices[i].tines.empty());
    }
    for (size_t i = 0; i < r.slices.size(); ++i)
        if (! r.slices[i].body.empty())
            CHECK(s.layers[i].print_z <= st.height + EPSILON);
    // The top layer's radius is the top radius, within a line.
    double top = 0.;
    for (const ExPolygon &e : r.slices[nf - 1].body)
        for (const Point &p : e.contour.points)
            top = std::max(top, nearest_corner_distance(unscaled(p)));
    CHECK_THAT(top, WithinAbs(st.effective_top_radius(), st.line_width));
    CHECK(st.effective_top_radius() >= brimfins::TOP_RADIUS);
}

TEST_CASE("Brim fins: the webs", "[SupportMaterial][BrimFins]")
{
    const Synth s = block();
    SECTION("case 3: two flank webs per fin on every fin layer, the first included")
    {
        const brimfins::BrimFinSettings st = auto_settings();
        const Sliced                    r  = slice_synth(s, st);
        const size_t                    nf = fin_layer_count(r.slices);
        REQUIRE(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            INFO("layer " << i);
            CHECK(r.slices[i].tines.size() == 8);
            CHECK(r.slices[i].tine_areas.size() == r.slices[i].tines.size());
        }
        CHECK(r.report.webs == 8 * nf);
        CHECK(r.report.webs_skipped == 0);
    }
    SECTION("case 4 and 5: web gap 0 ends on the outline, 1.5 mm from the corner, starting inside the body")
    {
        const brimfins::BrimFinSettings st = auto_settings();
        const Sliced                    r  = slice_synth(s, st);
        for (size_t i = 0; i < fin_layer_count(r.slices); ++i)
            for (const Polyline &t : r.slices[i].tines) {
                REQUIRE(t.points.size() == 2);
                const Point &fin_end = t.points.front(), &part_end = t.points.back();
                CHECK(inside(r.slices[i].body, fin_end));
                CHECK_THAT(distance_to_contour(s.islands[i], part_end), WithinAbs(0., 0.02));
                CHECK_THAT(nearest_corner_distance(unscaled(part_end)), WithinAbs(brimfins::FLANK_OFFSET, 0.02));
                // Across the gap, no more.
                CHECK(unscaled(t.length()) < st.gap + st.line_width + 0.01);
            }
    }
    SECTION("case 4: web gap 0.1 stops 0.1 short")
    {
        brimfins::BrimFinSettings st = auto_settings();
        st.web_gap                    = 0.1;
        const Sliced r                = slice_synth(s, st);
        REQUIRE(! r.slices.front().tines.empty());
        for (size_t i = 0; i < fin_layer_count(r.slices); ++i)
            for (const Polyline &t : r.slices[i].tines) {
                CHECK(! inside(s.islands[i], t.points.back()));
                CHECK_THAT(distance_to_contour(s.islands[i], t.points.back()), WithinAbs(0.1, 0.02));
            }
    }
    SECTION("the bisector layout: one web per fin, from the apex")
    {
        brimfins::BrimFinSettings st = auto_settings();
        st.web_layout                 = brimfins::WebLayout::Bisector;
        const Sliced r                = slice_synth(s, st);
        CHECK(r.slices.front().tines.size() == 4);
        for (const Polyline &t : r.slices.front().tines)
            CHECK_THAT(nearest_corner_distance(unscaled(t.points.back())), WithinAbs(0., 0.05));
    }
    SECTION("a wider web prints as several beads")
    {
        brimfins::BrimFinSettings st = auto_settings();
        st.web_width                  = 3. * st.line_width;
        CHECK(st.web_beads() == 3);
        const Sliced r = slice_synth(s, st);
        CHECK(r.slices.front().tines.size() == 24);
    }
}

TEST_CASE("Brim fins: fin gap 0 touches the wall and makes no web", "[SupportMaterial][BrimFins]")
{
    // Case 8.
    const Synth               s  = block();
    brimfins::BrimFinSettings st = auto_settings();
    st.gap                       = 0.;
    const Sliced r               = slice_synth(s, st);
    REQUIRE(r.plan.sites.size() == 4);
    for (const brimfins::BrimFinSite &site : r.plan.sites)
        CHECK(site.webs.empty());
    for (const fins::FinSlice &sl : r.slices)
        CHECK(sl.tines.empty());
    CHECK(area_mm2(intersection_ex(r.slices.front().body, offset_ex(s.islands.front(), scaled<float>(0.05)))) > 0.1);
    CHECK(area_mm2(intersection_ex(r.slices.front().body, offset_ex(s.islands.front(), scaled<float>(-0.01)))) < 1e-3);
}

TEST_CASE("Brim fins: the count spreads fins along the outline from the farthest corner", "[SupportMaterial][BrimFins]")
{
    // Case 7: on the block all four corners are equally far from the middle, so the second fin goes half the
    // outline round: the diagonal corner, never a neighbour of the first.
    brimfins::BrimFinSettings st = auto_settings();
    st.count                     = 2;
    {
        const Sliced r = slice_synth(block(), st);
        REQUIRE(r.plan.sites.size() == 2);
        CHECK(r.report.corners == 4);
        CHECK_THAT((r.plan.sites[0].centre + r.plan.sites[1].centre).norm(), WithinAbs(0., 1e-3));
    }
    // An L-shaped plate: its far corner is taken first.
    {
        const Synth L = synth(5., 0.2, [](double) {
            return ExPolygons{ ExPolygon(Polygon({ { scaled(0.), scaled(0.) }, { scaled(60.), scaled(0.) }, { scaled(60.), scaled(10.) },
                                                    { scaled(10.), scaled(10.) }, { scaled(10.), scaled(60.) }, { scaled(0.), scaled(60.) } })) };
        });
        st.count       = 1;
        const Sliced r = slice_synth(L, st);
        REQUIRE(r.plan.sites.size() == 1);
        CHECK(r.report.corners == 5);
        const Vec2d c = r.plan.sites.front().centre;
        // The L's centroid is at (18.6, 18.6): (60, 0) and (0, 60) are 45 mm from it, (0, 0) only 26 mm.
        CHECK((c - Vec2d(0., 0.)).norm() > 1.);
    }
}

TEST_CASE("Brim fins: parts that change shape above the first layer", "[SupportMaterial][BrimFins]")
{
    const brimfins::BrimFinSettings st = auto_settings();
    SECTION("case 11: a part that draws away (a 45 degree draft): the web is left out where the opening is too wide, and counted")
    {
        const Synth  s = synth(5., 0.2, [](double z) { const double h = 20. - z; return ExPolygons{ rect(-h, -h, h, h) }; });
        const Sliced r = slice_synth(s, st);
        CHECK(r.report.webs_skipped > 0);
        CHECK(r.report.webs > 0);
        for (size_t i = 0; i < r.slices.size(); ++i)
            for (const Polyline &t : r.slices[i].tines)
                CHECK(unscaled(t.length()) < st.gap + brimfins::WEB_MAX_EXTRA_SPAN + st.line_width + 0.01);
    }
    SECTION("case 11: a bottom fillet (the part widens over its first millimetre): the body is never over or under the part")
    {
        const Synth  s = synth(5., 0.2, [](double z) { const double h = 19. + std::min(1., z); return ExPolygons{ rect(-h, -h, h, h) }; });
        const Sliced r = slice_synth(s, st);
        CHECK(r.report.fins_standing > 0);
        for (size_t i = 0; i < r.slices.size(); ++i)
            for (size_t j = 0; j < s.islands.size() && j <= i + 1; ++j) {
                INFO("body layer " << i << ", part layer " << j);
                CHECK(area_mm2(intersection_ex(r.slices[i].body, s.islands[j])) < 1e-3);
            }
    }
    SECTION("case 12: a part that widens at 1 mm: nothing of the fin under the overhang")
    {
        const Synth  s = synth(5., 0.2, [](double z) { const double h = z < 1. ? 20. : 25.; return ExPolygons{ rect(-h, -h, h, h) }; });
        const Sliced r = slice_synth(s, st);
        CHECK(r.report.fins_standing == 4);
        for (size_t i = 0; i < r.slices.size(); ++i) {
            INFO("layer " << i << " at " << s.layers[i].print_z);
            if (i + 1 < s.islands.size())
                CHECK(area_mm2(intersection_ex(r.slices[i].body, offset_ex(s.islands[i + 1], scaled<float>(st.gap - 0.02)))) < 1e-3);
            if (s.layers[i].print_z > 1. - EPSILON)
                CHECK(r.slices[i].body.empty());
        }
    }
}

TEST_CASE("Brim fins: other support at a corner", "[SupportMaterial][BrimFins]")
{
    // Case 13: something prints over most of one fin's foot.
    const Synth                     s  = block();
    const brimfins::BrimFinSettings st = auto_settings();
    std::vector<ExPolygons>         obstacles(s.layers.size(), ExPolygons{ rect(18., 18., 40., 40.) });
    const Sliced                    r  = slice_synth(s, st, &obstacles);
    CHECK(r.report.sites == 4);
    CHECK(r.report.fins_dropped == 1);
    CHECK(r.report.fins_standing == 3);
    for (const fins::FinSlice &sl : r.slices)
        CHECK(area_mm2(intersection_ex(sl.body, obstacles.front())) < 1e-3);
    // Something that takes only a sliver: the fin keeps out of it and stands.
    std::vector<ExPolygons> small_body(s.layers.size(), ExPolygons{ rect(24., 24., 40., 40.) });
    const Sliced            r2 = slice_synth(s, st, &small_body);
    CHECK(r2.report.fins_dropped == 0);
    CHECK(r2.report.fins_standing == 4);
    CHECK(area_mm2(intersection_ex(r2.slices.front().body, small_body.front())) < 1e-3);
}

TEST_CASE("Brim fins: close corners merge into one body with their webs kept", "[SupportMaterial][BrimFins]")
{
    // A 6 x 40 bar: the corners of each short end are 6 mm apart, under twice the radius.
    const Synth                     s  = synth(5., 0.2, [](double) { return ExPolygons{ rect(-3., -20., 3., 20.) }; });
    const brimfins::BrimFinSettings st = auto_settings();
    const Sliced                    r  = slice_synth(s, st);
    CHECK(r.plan.sites.size() == 4);
    CHECK(r.slices.front().body.size() == 2);
    CHECK(r.slices.front().tines.size() == 8);
}

TEST_CASE("Brim fins: a thin part keeps its webs", "[SupportMaterial][BrimFins]")
{
    // A 2 x 40 bar, thinner than the 3 mm a web ray starts behind its anchor: the fin's disc wraps round the bar's
    // narrow end, so a ray starting 3 mm back met the fin body first and every web was refused (review item f).
    // The two corners of each end are one corner (the end is under 2 x corner radius), its flank webs run from the
    // bar's middle line 1.5 mm in from the end, square to each long side, and end on that side.
    const Synth                     s  = synth(5., 0.2, [](double) { return ExPolygons{ rect(-1., -20., 1., 20.) }; });
    const brimfins::BrimFinSettings st = auto_settings();
    const Sliced                    r  = slice_synth(s, st);
    REQUIRE(r.plan.sites.size() == 2);
    CHECK(r.report.fins_standing == 2);
    CHECK(r.report.fins_dropped == 0);
    CHECK(r.report.webs_skipped == 0);
    const size_t nf = fin_layer_count(r.slices);
    REQUIRE(nf == 10);
    for (size_t i = 0; i < nf; ++i) {
        INFO("layer " << i);
        REQUIRE(r.slices[i].tines.size() == 4);
        for (const Polyline &t : r.slices[i].tines) {
            const Vec2d part_end = unscaled(t.points.back());
            CHECK_THAT(std::abs(part_end.x()), WithinAbs(1., 0.02));
            CHECK_THAT(20. - std::abs(part_end.y()), WithinAbs(brimfins::FLANK_OFFSET, 0.05));
            CHECK(inside(r.slices[i].body, t.points.front()));
            CHECK(unscaled(t.length()) < st.gap + st.line_width + 0.01);
        }
    }
}

TEST_CASE("Brim fins: off plans nothing", "[SupportMaterial][BrimFins]")
{
    brimfins::BrimFinSettings st;
    const Sliced              r = slice_synth(block(), st);
    CHECK(r.plan.sites.empty());
    for (const fins::FinSlice &sl : r.slices) {
        CHECK(sl.body.empty());
        CHECK(sl.tines.empty());
    }
}

// --- live slicing --------------------------------------------------------------------------------------------------

namespace {

using Settings = std::vector<std::pair<std::string, std::string>>;

struct BfPrint
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;
    const PrintObject &po() const { return *print.objects().front(); }
};

DynamicPrintConfig bf_config(const Settings &extra, int filaments)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    if (filaments > 1) {
        config.set_num_extruders(filaments);
        config.set_num_filaments(filaments);
        config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(size_t(filaments), 1.75);
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(size_t(filaments), 0.4);
        config.option<ConfigOptionStrings>("filament_colour")->values  = std::vector<std::string>(size_t(filaments), "#FF0000");
        config.set_deserialize_strict({ { "single_extruder_multi_material", "1" } });
    }
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support", "0" },
        { "enable_prime_tower", "0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "brim_fins", "auto" },
    });
    for (const auto &kv : extra)
        config.set_deserialize_strict(kv.first, kv.second);
    return config;
}

void slice_block(BfPrint &p, const Settings &extra, int filaments = 1)
{
    ModelObject *object = p.model.add_object();
    object->name        = "block";
    object->add_volume(make_cube(40., 40., 5.));
    object->add_instance();
    object->ensure_on_bed();
    p.config = bf_config(extra, filaments);
    p.print.auto_assign_extruders(object);
    p.print.apply(p.model, p.config);
    p.print.set_status_silent();
    p.print.process();
}

void leaves(const ExtrusionEntityCollection &coll, std::vector<const ExtrusionEntity *> &out)
{
    for (const ExtrusionEntity *e : coll.entities) {
        if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e))
            leaves(*c, out);
        else
            out.push_back(e);
    }
}

// The object's brim paths (plate coordinates).
Polylines brim_paths(BfPrint &p)
{
    Polylines out;
    for (auto &[id, coll] : p.print.get_brimMap()) {
        std::vector<const ExtrusionEntity *> ls;
        leaves(coll, ls);
        for (const ExtrusionEntity *e : ls)
            append(out, e->as_polylines());
    }
    return out;
}

// The fins' first-layer footprint in plate coordinates.
ExPolygons foot_on_plate(const BfPrint &p)
{
    ExPolygons foot = p.po().brim_fin_foot();
    for (ExPolygon &e : foot)
        e.translate(p.po().instances().front().shift);
    return foot;
}

bool has_warning(const PrintObject &po, PrintStateBase::SlicingNotificationType id)
{
    for (const PrintStateBase::Warning &w : po.step_state_with_warnings(posSupportMaterial).warnings)
        if (w.message_id == id)
            return true;
    return false;
}

struct Signature
{
    std::vector<double> z;
    std::vector<size_t> entities;
    double              support_length = 0., brim_length = 0.;
    size_t              brim_entities  = 0;
};

Signature signature(BfPrint &p)
{
    Signature s;
    for (const SupportLayer *sl : p.po().support_layers()) {
        s.z.push_back(sl->print_z);
        std::vector<const ExtrusionEntity *> ls;
        leaves(sl->support_fills, ls);
        s.entities.push_back(ls.size());
        for (const ExtrusionEntity *e : ls)
            s.support_length += e->length();
    }
    for (const Polyline &pl : brim_paths(p)) {
        ++s.brim_entities;
        s.brim_length += pl.length();
    }
    return s;
}

void check_same(const Signature &a, const Signature &b)
{
    REQUIRE(a.z.size() == b.z.size());
    for (size_t i = 0; i < a.z.size(); ++i) {
        CHECK(a.z[i] == b.z[i]);
        CHECK(a.entities[i] == b.entities[i]);
    }
    CHECK(a.support_length == b.support_length);
    CHECK(a.brim_entities == b.brim_entities);
    CHECK(a.brim_length == b.brim_length);
}

// Case 9: no brim inside a fin's foot (beyond the line where they meet), and the brim reaches up to the foot.
void check_brim_stops_at_foot(BfPrint &p, bool expect_brim)
{
    const ExPolygons foot = foot_on_plate(p);
    REQUIRE(! foot.empty());
    const Polylines brim = brim_paths(p);
    if (! expect_brim)
        return;
    REQUIRE(! brim.empty());
    const double w = p.print.brim_flow().width();
    CHECK(intersection_pl(brim, offset_ex(foot, -scaled<float>(0.5 * w))).empty());
    // The nearest brim line runs along the foot's edge, a line from the foot's own outer line.
    double nearest = std::numeric_limits<double>::max();
    for (const Polyline &pl : brim)
        for (const Point &pt : pl.points)
            for (const ExPolygon &e : foot)
                for (const Line &l : e.contour.lines())
                    nearest = std::min(nearest, unscaled(l.distance_to(pt)));
    CHECK(nearest < 1.5 * w);
}

} // namespace

TEST_CASE("Brim fins: stacking with a brim, nothing printed twice", "[SupportMaterial][BrimFins][slow]")
{
    SECTION("an outer brim")
    {
        BfPrint p;
        slice_block(p, { { "brim_type", "outer_only" }, { "brim_width", "5" } });
        check_brim_stops_at_foot(p, true);
    }
    SECTION("mouse ears")
    {
        BfPrint p;
        slice_block(p, { { "brim_type", "brim_ears" }, { "brim_width", "8" } });
        check_brim_stops_at_foot(p, true);
    }
    SECTION("no brim: the fins alone")
    {
        BfPrint p;
        slice_block(p, {});
        check_brim_stops_at_foot(p, false);
        CHECK(brim_paths(p).empty());
    }
    SECTION("an outer brim with the fins in another support filament")
    {
        BfPrint p;
        slice_block(p, { { "brim_type", "outer_only" }, { "brim_width", "5" }, { "support_filament", "2" } }, 2);
        check_brim_stops_at_foot(p, true);
    }
}

TEST_CASE("Brim fins: support role, filament and tools", "[SupportMaterial][BrimFins][slow]")
{
    // Case 10, supports off.
    BfPrint p;
    slice_block(p, { { "support_filament", "2" } }, 2);
    const PrintObject &po = p.po();
    REQUIRE(! po.support_layers().empty());
    size_t n = 0;
    for (const SupportLayer *sl : po.support_layers()) {
        std::vector<const ExtrusionEntity *> ls;
        leaves(sl->support_fills, ls);
        for (const ExtrusionEntity *e : ls) {
            CHECK(e->role() == erSupportMaterial);
            ++n;
        }
        // Only on the fin's layers, at the object's own heights.
        CHECK(sl->print_z <= 2. + EPSILON);
        CHECK(std::any_of(po.layers().begin(), po.layers().end(), [sl](const Layer *l) { return std::abs(l->print_z - sl->print_z) < EPSILON; }));
    }
    CHECK(n > 0);
    // The support filament is one of the print's tools.
    const std::vector<unsigned int> tools = p.print.extruders();
    CHECK(std::find(tools.begin(), tools.end(), 1u) != tools.end());
    // Both filaments are PLA: no notice.
    CHECK(! has_warning(po, PrintStateBase::SlicingBrimFinsFilament));

    SECTION("a support filament of another type gets a notice")
    {
        BfPrint q;
        slice_block(q, { { "support_filament", "2" }, { "filament_type", "PLA;PETG" } }, 2);
        CHECK(has_warning(q.po(), PrintStateBase::SlicingBrimFinsFilament));
    }
    SECTION("with supports on, the fins are added to the support layers")
    {
        BfPrint q;
        slice_block(q, { { "enable_support", "1" }, { "support_type", "normal(auto)" } });
        CHECK(! q.po().support_layers().empty());
        CHECK(! q.po().brim_fin_foot().empty());
    }
}

TEST_CASE("Brim fins: off is identical, and a raft refuses them", "[SupportMaterial][BrimFins][slow]")
{
    // Case 14.
    SECTION("off with other brim fin settings changed is the same as off")
    {
        BfPrint a, b;
        slice_block(a, { { "brim_fins", "off" }, { "brim_type", "outer_only" }, { "brim_width", "5" } });
        slice_block(b, { { "brim_fins", "off" }, { "brim_type", "outer_only" }, { "brim_width", "5" }, { "brim_fin_radius", "10" },
                         { "brim_fin_gap", "0" }, { "brim_fin_count", "1" } });
        CHECK(a.po().support_layers().empty());
        CHECK(a.po().brim_fin_foot().empty());
        check_same(signature(a), signature(b));
    }
    SECTION("a raft: no fins, the raft as without them, and a warning")
    {
        BfPrint a, b;
        slice_block(a, { { "brim_fins", "off" }, { "raft_layers", "2" } });
        slice_block(b, { { "raft_layers", "2" } });
        check_same(signature(a), signature(b));
        CHECK(b.po().brim_fin_foot().empty());
        CHECK(has_warning(b.po(), PrintStateBase::SlicingBrimFinsRefused));
    }
    SECTION("on: support layers where there were none")
    {
        BfPrint p;
        slice_block(p, {});
        CHECK(! p.po().support_layers().empty());
        CHECK(p.po().brim_fin_foot().size() == 4);
    }
}
