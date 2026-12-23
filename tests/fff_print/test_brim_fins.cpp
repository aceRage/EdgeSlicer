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

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/Utils.hpp"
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

// BF-1's and BF-2's cases were written for two flank webs per corner: since BF-4 that is the Side pair layout, no longer
// the default (Corner tip), so they ask for it. The BF-4 cases below cover Corner tip and Both.
brimfins::BrimFinSettings auto_settings()
{
    brimfins::BrimFinSettings st;
    st.mode       = bfmAuto;
    st.web_layout = brimfins::WebLayout::Flank;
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

// --- BF-2: painted sites from the Brim Ears points (design 2.4 D4 (a), 6.1 cases 15-18) ----------------------------

namespace {

brimfins::BrimFinSettings painted_settings()
{
    brimfins::BrimFinSettings st;
    st.mode       = bfmPainted;
    st.web_layout = brimfins::WebLayout::Flank;
    return st;
}

const brimfins::BrimFinSite *site_at(const brimfins::BrimFinPlan &plan, const Vec2d &c, double tol = 1e-3)
{
    for (const brimfins::BrimFinSite &s : plan.sites)
        if ((s.centre - c).norm() < tol)
            return &s;
    return nullptr;
}

size_t sites_near(const brimfins::BrimFinPlan &plan, const Vec2d &c, double tol)
{
    return size_t(std::count_if(plan.sites.begin(), plan.sites.end(), [&](const brimfins::BrimFinSite &s) { return (s.centre - c).norm() < tol; }));
}

} // namespace

TEST_CASE("Brim fins BF-2: Painted makes one fin per Brim Ears point, of the point's radius, and none at the corners", "[SupportMaterial][BrimFins]")
{
    // Case 15.
    const Synth                     s  = block();
    const brimfins::BrimFinSettings st = painted_settings();

    SECTION("two points on the sides, one too far from the part")
    {
        const std::vector<brimfins::BrimFinPoint> pts = { { Vec2d(0., -20.), 5. }, { Vec2d(20., 4.), 8. }, { Vec2d(0., -35.), 6. } };
        brimfins::BrimFinReport                   rep;
        const brimfins::BrimFinPlan               plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts, &rep);
        REQUIRE(plan.sites.size() == 2);
        CHECK(rep.points == 2);
        CHECK(rep.points_skipped == 1);
        CHECK(rep.corners == 0);
        CHECK(rep.sites == 2);
        for (const brimfins::BrimFinSite &site : plan.sites)
            CHECK(nearest_corner_distance(site.centre) > 10.);
        const brimfins::BrimFinSite *a = site_at(plan, Vec2d(0., -20.));
        const brimfins::BrimFinSite *b = site_at(plan, Vec2d(20., 4.));
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        CHECK_THAT(a->radius, WithinAbs(5., 1e-9));
        CHECK_THAT(b->radius, WithinAbs(8., 1e-9));
        // One web each, from the outline, square to it and outward.
        REQUIRE(a->webs.size() == 1);
        REQUIRE(b->webs.size() == 1);
        CHECK_THAT((a->webs.front().anchor - Vec2d(0., -20.)).norm(), WithinAbs(0., 1e-6));
        CHECK_THAT(a->webs.front().dir.y(), WithinAbs(-1., 1e-9));
        CHECK_THAT(b->webs.front().dir.x(), WithinAbs(1., 1e-9));

        // Sliced: one foot per point, inside the point's disc and off the part; one web on every fin layer.
        brimfins::BrimFinReport           srep;
        const std::vector<fins::FinSlice> slices = brimfins::brim_fin_slices(s.layers, st, plan, nullptr, &srep);
        const ExPolygons                 &foot   = slices.front().body;
        REQUIRE(foot.size() == 2);
        CHECK(srep.fins_standing == 2);
        for (const ExPolygon &e : foot) {
            const Vec2d c0     = unscaled(e.contour.centroid());
            const auto *site   = (c0 - a->centre).norm() < (c0 - b->centre).norm() ? a : b;
            for (const Point &p : e.contour.points)
                CHECK((unscaled(p) - site->centre).norm() <= site->radius + 0.01);
        }
        CHECK(area_mm2(intersection_ex(foot, offset_ex(s.islands.front(), scaled<float>(st.gap - 0.02)))) < 1e-3);
        const size_t nf = fin_layer_count(slices);
        CHECK(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            INFO("layer " << i);
            CHECK(slices[i].tines.size() == 2);
        }
    }
    SECTION("a point's radius is kept to 2-20 mm")
    {
        const std::vector<brimfins::BrimFinPoint> pts  = { { Vec2d(0., -20.), 0.5 }, { Vec2d(0., 20.), 50. } };
        const brimfins::BrimFinPlan               plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts);
        REQUIRE(plan.sites.size() == 2);
        REQUIRE(site_at(plan, Vec2d(0., -20.)) != nullptr);
        REQUIRE(site_at(plan, Vec2d(0., 20.)) != nullptr);
        CHECK_THAT(site_at(plan, Vec2d(0., -20.))->radius, WithinAbs(brimfins::POINT_RADIUS_MIN, 1e-9));
        CHECK_THAT(site_at(plan, Vec2d(0., 20.))->radius, WithinAbs(brimfins::POINT_RADIUS_MAX, 1e-9));
    }
    SECTION("a point beside the outline is moved onto it; two points on one spot make one fin")
    {
        const std::vector<brimfins::BrimFinPoint> pts  = { { Vec2d(3., -21.), 6. }, { Vec2d(3.2, -20.), 4. } };
        brimfins::BrimFinReport                   rep;
        const brimfins::BrimFinPlan               plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts, &rep);
        REQUIRE(plan.sites.size() == 1);
        CHECK(rep.points == 2);
        CHECK_THAT(plan.sites.front().centre.y(), WithinAbs(-20., 1e-6));
        CHECK_THAT(plan.sites.front().radius, WithinAbs(6., 1e-9));
        CHECK(plan.sites.front().webs.size() == 1);
    }
    SECTION("a point at a corner makes that corner's fin, with its flank webs")
    {
        const std::vector<brimfins::BrimFinPoint> pts  = { { Vec2d(20.3, 19.6), 5. } };
        const brimfins::BrimFinPlan               plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts);
        REQUIRE(plan.sites.size() == 1);
        CHECK_THAT(nearest_corner_distance(plan.sites.front().centre), WithinAbs(0., 1e-3));
        CHECK_THAT(plan.sites.front().radius, WithinAbs(5., 1e-9));
        CHECK(plan.sites.front().webs.size() == 2);
    }
    SECTION("off, or no points: nothing")
    {
        CHECK(brimfins::plan_brim_fins_with_points(s.layers, st, {}).sites.empty());
        brimfins::BrimFinSettings off;
        CHECK(brimfins::plan_brim_fins_with_points(s.layers, off, { { Vec2d(0., -20.), 6. } }).sites.empty());
    }
}

TEST_CASE("Brim fins BF-2: Auto adds the points to the corners, and a point on a corner gives one fin", "[SupportMaterial][BrimFins]")
{
    // Case 16.
    const Synth                     s  = block();
    const brimfins::BrimFinSettings st = auto_settings();

    SECTION("two points at one corner and one on a side")
    {
        const std::vector<brimfins::BrimFinPoint> pts = { { Vec2d(20.5, 19.4), 4. }, { Vec2d(19., 20.), 3. }, { Vec2d(0., 20.), 6. } };
        brimfins::BrimFinReport                   rep;
        const brimfins::BrimFinPlan               plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts, &rep);
        REQUIRE(plan.sites.size() == 5);
        CHECK(rep.corners == 4);
        CHECK(rep.points == 3);
        // One fin at the painted corner, the larger point's radius, the corner's two flank webs.
        CHECK(sites_near(plan, Vec2d(20., 20.), 3.) == 1);
        const brimfins::BrimFinSite *c = site_at(plan, Vec2d(20., 20.));
        REQUIRE(c != nullptr);
        CHECK_THAT(c->radius, WithinAbs(4., 1e-9));
        CHECK(c->webs.size() == 2);
        // The other corners keep the automatic radius.
        for (const Vec2d &k : { Vec2d(-20., 20.), Vec2d(-20., -20.), Vec2d(20., -20.) }) {
            const brimfins::BrimFinSite *o = site_at(plan, k);
            REQUIRE(o != nullptr);
            CHECK_THAT(o->radius, WithinAbs(st.radius, 1e-9));
        }
        const brimfins::BrimFinSite *e = site_at(plan, Vec2d(0., 20.));
        REQUIRE(e != nullptr);
        CHECK(e->webs.size() == 1);

        const std::vector<fins::FinSlice> slices = brimfins::brim_fin_slices(s.layers, st, plan, nullptr, nullptr);
        CHECK(slices.front().body.size() == 5);
        // Flank webs at four corners plus the side's web.
        CHECK(slices.front().tines.size() == 9);
    }
    SECTION("no points: the same plan as BF-1's")
    {
        const brimfins::BrimFinPlan a = brimfins::plan_brim_fins(s.layers, st);
        const brimfins::BrimFinPlan b = brimfins::plan_brim_fins_with_points(s.layers, st, {});
        REQUIRE(a.sites.size() == b.sites.size());
        for (size_t i = 0; i < a.sites.size(); ++i) {
            CHECK((a.sites[i].centre - b.sites[i].centre).norm() == 0.);
            CHECK(a.sites[i].radius == b.sites[i].radius);
            CHECK(a.sites[i].webs.size() == b.sites[i].webs.size());
        }
    }
    SECTION("brim_fin_count limits the automatic corners, not the points")
    {
        brimfins::BrimFinSettings one = st;
        one.count                     = 1;
        const brimfins::BrimFinPlan auto_only = brimfins::plan_brim_fins_with_points(s.layers, one, {});
        REQUIRE(auto_only.sites.size() == 1);
        // A point at a corner the count left out.
        Vec2d other = Vec2d(20., 20.);
        if ((auto_only.sites.front().centre - other).norm() < 1.)
            other = Vec2d(-20., -20.);
        const brimfins::BrimFinPlan plan = brimfins::plan_brim_fins_with_points(s.layers, one, { { other, 4. } });
        REQUIRE(plan.sites.size() == 2);
        REQUIRE(site_at(plan, other) != nullptr);
        CHECK_THAT(site_at(plan, other)->radius, WithinAbs(4., 1e-9));
    }
}

namespace {

// slice_block with Brim Ears points, given as (offset from the block's middle, radius), on the bed.
void slice_block_points(BfPrint &p, const Settings &extra, const std::vector<std::pair<Vec2d, float>> &points, bool process = true)
{
    ModelObject *object = p.model.add_object();
    object->name        = "block";
    object->add_volume(make_cube(40., 40., 5.));
    object->add_instance();
    // As the application loads a model: the single volume's offset goes to the instance. The 3MF loader does that to
    // every single-volume object on open (bbs_3mf.cpp) and leaves the Brim Ears points where they were, so points set
    // beside an off-centre volume would move on reload.
    object->center_around_origin();
    object->ensure_on_bed();
    const BoundingBoxf3 bb = object->volumes.front()->mesh().transformed_bounding_box(object->volumes.front()->get_matrix());
    const Vec3d         c  = bb.center();
    for (const auto &[off, r] : points)
        // Just under the bed, as the gizmo leaves them; ears and fins skip points above it.
        object->brim_points.emplace_back(float(c.x() + off.x()), float(c.y() + off.y()), float(bb.min.z() - 0.01), r);
    p.config = bf_config(extra, 1);
    p.print.auto_assign_extruders(object);
    if (! process)
        return;
    p.print.apply(p.model, p.config);
    p.print.set_status_silent();
    p.print.process();
}

const std::vector<std::pair<Vec2d, float>> P2_POINTS = { { Vec2d(20., 20.), 6.f },  { Vec2d(-20., 20.), 6.f }, { Vec2d(-20., -20.), 6.f },
                                                         { Vec2d(20., -20.), 6.f }, { Vec2d(0., 20.), 6.f },   { Vec2d(0., -20.), 6.f } };

} // namespace

TEST_CASE("Brim fins BF-2: live, the points in the object's frame; Painted brim plus fins prints nothing twice", "[SupportMaterial][BrimFins][slow]")
{
    // Case 17.
    BfPrint p;
    slice_block_points(p, { { "brim_type", "painted" }, { "brim_fins", "painted" } }, P2_POINTS);
    // The points land on the first layer's outline.
    const std::vector<brimfins::BrimFinPoint> pts = brimfins::brim_fin_points_of(p.po());
    REQUIRE(pts.size() == P2_POINTS.size());
    for (const brimfins::BrimFinPoint &pt : pts)
        CHECK(distance_to_contour(p.po().layers().front()->lslices, Point(scaled(pt.pos.x()), scaled(pt.pos.y()))) < 0.01);
    const ExPolygons foot = foot_on_plate(p);
    CHECK(foot.size() == 6);
    // The ears share the fins' spots: no brim inside a foot beyond the line where they meet.
    const double w = p.print.brim_flow().width();
    CHECK(intersection_pl(brim_paths(p), offset_ex(foot, -scaled<float>(0.5 * w))).empty());

    SECTION("Auto with the same points: still one fin per corner")
    {
        BfPrint q;
        slice_block_points(q, { { "brim_type", "painted" }, { "brim_fins", "auto" } }, P2_POINTS);
        CHECK(q.po().brim_fin_foot().size() == 6);
        CHECK(intersection_pl(brim_paths(q), offset_ex(foot_on_plate(q), -scaled<float>(0.5 * w))).empty());
    }
    SECTION("a point lifted off the bed makes neither an ear nor a fin")
    {
        BfPrint q;
        slice_block_points(q, { { "brim_type", "painted" }, { "brim_fins", "painted" } }, { { Vec2d(0., -20.), 6.f } }, false);
        q.model.objects.front()->brim_points.front().pos.z() += 2.f;
        q.print.apply(q.model, q.config);
        q.print.set_status_silent();
        q.print.process();
        CHECK(brimfins::brim_fin_points_of(q.po()).empty());
        CHECK(q.po().brim_fin_foot().empty());
    }
}

TEST_CASE("Brim fins BF-2: Brim Ears points with brim fins off are as before", "[SupportMaterial][BrimFins][slow]")
{
    // Case 18.
    SECTION("painted ears: the fin settings change nothing while off")
    {
        BfPrint a, b;
        slice_block_points(a, { { "brim_type", "painted" }, { "brim_fins", "off" } }, P2_POINTS);
        slice_block_points(b, { { "brim_type", "painted" }, { "brim_fins", "off" }, { "brim_fin_radius", "10" }, { "brim_fin_gap", "0" } }, P2_POINTS);
        CHECK(a.po().support_layers().empty());
        CHECK(a.po().brim_fin_foot().empty());
        CHECK(! brim_paths(a).empty());
        check_same(signature(a), signature(b));
    }
    SECTION("an outer brim: the points change nothing while off")
    {
        BfPrint a, b;
        slice_block_points(a, { { "brim_type", "outer_only" }, { "brim_width", "5" }, { "brim_fins", "off" } }, P2_POINTS);
        slice_block_points(b, { { "brim_type", "outer_only" }, { "brim_width", "5" }, { "brim_fins", "off" } }, {});
        CHECK(a.po().support_layers().empty());
        check_same(signature(a), signature(b));
    }
}

TEST_CASE("Brim fins BF-2: the points and the Painted setting survive a 3MF save and reload", "[SupportMaterial][BrimFins][3mf][slow]")
{
    BfPrint p;
    slice_block_points(p, { { "brim_type", "no_brim" }, { "brim_fins", "off" } }, P2_POINTS, false);
    ModelObject *object = p.model.objects.front();
    object->config.set_key_value("brim_fins", new ConfigOptionEnum<BrimFinsMode>(bfmPainted));
    p.print.apply(p.model, p.config);
    p.print.set_status_silent();
    p.print.process();
    const ExPolygons foot_before = p.po().brim_fin_foot();
    REQUIRE(foot_before.size() == 6);

    const boost::filesystem::path tmp_root = boost::filesystem::temp_directory_path() /
        ("snorca_tests_brimfins2_" + std::to_string(get_current_pid()));
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string path = (tmp_root / "brim_fins_painted.3mf").string();

    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    plate->objects_and_instances.emplace_back(0, 0);
    StoreParams sp;
    sp.path            = path.c_str();
    sp.model           = &p.model;
    sp.config          = &p.config;
    sp.plate_data_list = { plate };
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored  = store_bbs_3mf(sp);
    delete plate;
    REQUIRE(stored);

    Model                     loaded_model;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl_3mf = false;
    Semver                    version;
    const bool loaded = load_bbs_3mf(path.c_str(), &loaded_config, &ctxt, &loaded_model, &plates, &presets, &is_bbl_3mf, &version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    REQUIRE(loaded);
    REQUIRE(loaded_model.objects.size() == 1);
    const ModelObject *back = loaded_model.objects.front();

    SECTION("the points come back with their radius")
    {
        REQUIRE(back->brim_points.size() == object->brim_points.size());
        for (size_t i = 0; i < back->brim_points.size(); ++i) {
            INFO("point " << i);
            for (int k = 0; k < 3; ++k)
                CHECK_THAT(double(back->brim_points[i].pos(k)), WithinAbs(double(object->brim_points[i].pos(k)), 1e-5));
            CHECK_THAT(double(back->brim_points[i].head_front_radius), WithinAbs(double(object->brim_points[i].head_front_radius), 1e-5));
        }
    }
    SECTION("the object's brim fins setting comes back as Painted")
    {
        const ConfigOption *opt = back->config.option("brim_fins");
        REQUIRE(opt != nullptr);
        CHECK(opt->getInt() == int(bfmPainted));
    }
    SECTION("re-slicing the reloaded project gives the same fins")
    {
        DynamicPrintConfig reslice = p.config;
        reslice.apply(loaded_config, true);
        Print print;
        print.apply(loaded_model, reslice);
        print.set_status_silent();
        print.process();
        const ExPolygons foot_after = print.objects().front()->brim_fin_foot();
        REQUIRE(foot_after.size() == foot_before.size());
        CHECK_THAT(area_mm2(foot_after), WithinAbs(area_mm2(foot_before), 1e-3));
    }

    release_PlateData_list(plates);
    for (Preset *pr : presets)
        delete pr;
    boost::filesystem::remove(path);
}

// --- BF-4: the web layout (brim_fin_web_layout, brim_fin_web_offset) ----------------------------------------------

namespace {

brimfins::BrimFinSettings layout_settings(brimfins::WebLayout layout)
{
    brimfins::BrimFinSettings st;
    st.mode       = bfmAuto;
    st.web_layout = layout;
    return st;
}

// An isosceles triangle with its sharp corner (apex angle `deg`) at (30, 0) pointing +x, 5 mm tall. Its base corners
// turn by less, and get fins too.
Synth wedge(double deg)
{
    const double h = 30. * std::tan(0.5 * deg * M_PI / 180.);
    return synth(5., 0.2, [h](double) {
        return ExPolygons{ ExPolygon(Polygon({ { scaled(0.), scaled(-h) }, { scaled(30.), scaled(0.) }, { scaled(0.), scaled(h) } })) };
    });
}

// The tines on layer i whose part end is within `tol` of `p`.
size_t tines_ending_near(const fins::FinSlice &slice, const Vec2d &p, double tol)
{
    return size_t(std::count_if(slice.tines.begin(), slice.tines.end(), [&](const Polyline &t) { return (unscaled(t.points.back()) - p).norm() < tol; }));
}

} // namespace

TEST_CASE("Brim fins BF-4: the settings choose the web layout and the side webs' offset", "[SupportMaterial][BrimFins]")
{
    PrintObjectConfig cfg;
    // The default is Corner tip, 1.5 mm.
    CHECK(cfg.brim_fin_web_layout.value == bfwlCorner);
    CHECK_THAT(cfg.brim_fin_web_offset.value, WithinAbs(1.5, 1e-9));
    CHECK(brimfins::BrimFinSettings::from_config(cfg, 0.42).web_layout == brimfins::WebLayout::Bisector);
    CHECK(brimfins::BrimFinSettings().web_layout == brimfins::WebLayout::Bisector);
    cfg.brim_fin_web_layout.value = bfwlSide;
    CHECK(brimfins::BrimFinSettings::from_config(cfg, 0.42).web_layout == brimfins::WebLayout::Flank);
    cfg.brim_fin_web_layout.value = bfwlBoth;
    CHECK(brimfins::BrimFinSettings::from_config(cfg, 0.42).web_layout == brimfins::WebLayout::Both);
    cfg.brim_fin_web_offset.value = 3.;
    CHECK_THAT(brimfins::BrimFinSettings::from_config(cfg, 0.42).flank_offset, WithinAbs(3., 1e-9));
    cfg.brim_fin_web_offset.value = 0.;
    CHECK_THAT(brimfins::BrimFinSettings::from_config(cfg, 0.42).flank_offset, WithinAbs(0.5, 1e-9));
    // The keys parse.
    DynamicPrintConfig d;
    d.set_deserialize_strict({ { "brim_fin_web_layout", "both" }, { "brim_fin_web_offset", "2.5" } });
    CHECK(d.opt_enum<BrimFinWebLayout>("brim_fin_web_layout") == bfwlBoth);
    CHECK_THAT(d.opt_float("brim_fin_web_offset"), WithinAbs(2.5, 1e-9));
}

TEST_CASE("Brim fins BF-4: web count and place per layout on a block", "[SupportMaterial][BrimFins]")
{
    const Synth s = block();
    SECTION("Corner tip: one web per fin, into the corner along its bisector, on every fin layer")
    {
        const brimfins::BrimFinSettings st = layout_settings(brimfins::WebLayout::Bisector);
        const Sliced                    r  = slice_synth(s, st);
        REQUIRE(r.plan.sites.size() == 4);
        for (const brimfins::BrimFinSite &site : r.plan.sites) {
            REQUIRE(site.webs.size() == 1);
            CHECK(site.webs.front().tip);
            CHECK_THAT((site.webs.front().anchor - site.centre).norm(), WithinAbs(0., 1e-6));
            CHECK_THAT(site.webs.front().dir.dot(site.bisector), WithinAbs(1., 1e-9));
        }
        const size_t nf = fin_layer_count(r.slices);
        REQUIRE(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            INFO("layer " << i);
            REQUIRE(r.slices[i].tines.size() == 4);
            for (const Polyline &t : r.slices[i].tines) {
                CHECK(inside(r.slices[i].body, t.points.front()));
                CHECK_THAT(nearest_corner_distance(unscaled(t.points.back())), WithinAbs(0., 0.02));
                // Across the corner's gap on the bisector: gap / sin(45 degrees), and one line into the body.
                CHECK(unscaled(t.length()) < st.gap * std::sqrt(2.) + st.line_width + 0.02);
            }
        }
        CHECK(r.report.webs == 4 * nf);
        CHECK(r.report.webs_skipped == 0);
    }
    SECTION("Side pair: two webs per fin, flank_offset from the corner (BF-1's layout)")
    {
        const brimfins::BrimFinSettings st = layout_settings(brimfins::WebLayout::Flank);
        const Sliced                    r  = slice_synth(s, st);
        const size_t                    nf = fin_layer_count(r.slices);
        REQUIRE(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            REQUIRE(r.slices[i].tines.size() == 8);
            for (const Polyline &t : r.slices[i].tines)
                CHECK_THAT(nearest_corner_distance(unscaled(t.points.back())), WithinAbs(brimfins::FLANK_OFFSET, 0.02));
        }
        for (const brimfins::BrimFinSite &site : r.plan.sites)
            for (const brimfins::BrimFinWeb &web : site.webs)
                CHECK_FALSE(web.tip);
        CHECK(r.report.webs_skipped == 0);
    }
    SECTION("Both: the tip web and the side pair")
    {
        const brimfins::BrimFinSettings st = layout_settings(brimfins::WebLayout::Both);
        const Sliced                    r  = slice_synth(s, st);
        const size_t                    nf = fin_layer_count(r.slices);
        REQUIRE(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            INFO("layer " << i);
            REQUIRE(r.slices[i].tines.size() == 12);
            size_t at_tip = 0, at_side = 0;
            for (const Polyline &t : r.slices[i].tines) {
                const double d = nearest_corner_distance(unscaled(t.points.back()));
                at_tip += d < 0.02;
                at_side += std::abs(d - brimfins::FLANK_OFFSET) < 0.02;
                CHECK(inside(r.slices[i].body, t.points.front()));
            }
            CHECK(at_tip == 4);
            CHECK(at_side == 8);
        }
        CHECK(r.report.webs_skipped == 0);
    }
    SECTION("the offset moves the side webs, not the tip web")
    {
        for (const brimfins::WebLayout layout : { brimfins::WebLayout::Flank, brimfins::WebLayout::Both }) {
            brimfins::BrimFinSettings st = layout_settings(layout);
            st.flank_offset              = 3.;
            const Sliced r               = slice_synth(s, st);
            const size_t nf              = fin_layer_count(r.slices);
            REQUIRE(nf == 10);
            for (size_t i = 0; i < nf; ++i) {
                size_t at_tip = 0, at_side = 0, at_old = 0;
                for (const Polyline &t : r.slices[i].tines) {
                    const double d = nearest_corner_distance(unscaled(t.points.back()));
                    at_tip += d < 0.02;
                    at_side += std::abs(d - 3.) < 0.02;
                    at_old += std::abs(d - brimfins::FLANK_OFFSET) < 0.02;
                }
                CHECK(at_side == 8);
                CHECK(at_old == 0);
                CHECK(at_tip == (layout == brimfins::WebLayout::Both ? 4u : 0u));
            }
            CHECK(r.report.webs_skipped == 0);
            // The top keeps a body for the moved webs to start in.
            CHECK(st.effective_top_radius() > 3.);
        }
    }
}

TEST_CASE("Brim fins BF-4: a sharp corner's tip web reaches the part on every fin layer", "[SupportMaterial][BrimFins]")
{
    // The part's clearance is mitred: on a sharp corner's bisector the gap is gap / sin(half the angle), up to 3 x gap,
    // and the body runs down both sides of the wedge to beside the apex. The tip web is measured on its centre line,
    // so it is made, starts inside the body and ends on the apex (or web gap short of it).
    for (const double deg : { 30., 40., 60., 90. })
        for (const double gap : { 0.2, 0.5, 1.0 })
            for (const double web_gap : { 0., 0.2 }) {
                DYNAMIC_SECTION(deg << " degrees, gap " << gap << ", web gap " << web_gap)
                {
                    const Synth               s  = wedge(deg);
                    brimfins::BrimFinSettings st = layout_settings(brimfins::WebLayout::Bisector);
                    st.gap                       = gap;
                    st.web_gap                   = web_gap;
                    const Sliced r               = slice_synth(s, st);
                    REQUIRE(r.plan.sites.size() == 3);
                    CHECK(r.report.fins_standing == 3);
                    CHECK(r.report.webs_skipped == 0);
                    const Vec2d  apex(30., 0.);
                    const size_t nf = fin_layer_count(r.slices);
                    REQUIRE(nf == 10);
                    for (size_t i = 0; i < nf; ++i) {
                        INFO("layer " << i);
                        REQUIRE(r.slices[i].tines.size() == 3);
                        const auto it = std::find_if(r.slices[i].tines.begin(), r.slices[i].tines.end(),
                                                     [&](const Polyline &t) { return (unscaled(t.points.back()) - apex).norm() < 0.5; });
                        REQUIRE(it != r.slices[i].tines.end());
                        CHECK(inside(r.slices[i].body, it->points.front()));
                        const Vec2d end = unscaled(it->points.back());
                        if (web_gap > 0.) {
                            // Web gap short of the apex, outside the part, on the bisector.
                            CHECK_FALSE(inside(s.islands[i], it->points.back()));
                            CHECK_THAT((end - apex).norm(), WithinAbs(web_gap, 0.02));
                        } else
                            // Touching the part at its tip.
                            CHECK_THAT((end - apex).norm(), WithinAbs(0., 0.02));
                        CHECK(std::abs(end.y()) < 0.02);
                        // It crosses the tip's gap, and no more than 3 x gap plus a line.
                        CHECK(unscaled(it->length()) < 3. * gap + st.line_width + 0.02);
                    }
                }
            }
}

TEST_CASE("Brim fins BF-4: the tip web at a hairpin end and a rounded corner", "[SupportMaterial][BrimFins]")
{
    SECTION("a 2 x 40 bar: the tip web runs out of the bar's end along its middle line")
    {
        const Synth s = synth(5., 0.2, [](double) { return ExPolygons{ rect(-1., -20., 1., 20.) }; });
        for (const brimfins::WebLayout layout : { brimfins::WebLayout::Bisector, brimfins::WebLayout::Both }) {
            const brimfins::BrimFinSettings st = layout_settings(layout);
            const Sliced                    r  = slice_synth(s, st);
            REQUIRE(r.plan.sites.size() == 2);
            CHECK(r.report.fins_standing == 2);
            CHECK(r.report.webs_skipped == 0);
            const size_t nf = fin_layer_count(r.slices);
            REQUIRE(nf == 10);
            for (size_t i = 0; i < nf; ++i) {
                INFO("layer " << i);
                REQUIRE(r.slices[i].tines.size() == (layout == brimfins::WebLayout::Both ? 6u : 2u));
                CHECK(tines_ending_near(r.slices[i], Vec2d(0., 20.), 0.02) == 1);
                CHECK(tines_ending_near(r.slices[i], Vec2d(0., -20.), 0.02) == 1);
                for (const Polyline &t : r.slices[i].tines)
                    CHECK(inside(r.slices[i].body, t.points.front()));
            }
        }
    }
    SECTION("a corner rounded at 1.5 mm: the tip web ends on the rounding")
    {
        const Synth s = synth(5., 0.2, [](double) { return ExPolygons{ ExPolygon(rounded_square(20., 1.5, 12)) }; });
        const brimfins::BrimFinSettings st = layout_settings(brimfins::WebLayout::Bisector);
        const Sliced                    r  = slice_synth(s, st);
        REQUIRE(r.plan.sites.size() == 4);
        CHECK(r.report.webs_skipped == 0);
        const size_t nf = fin_layer_count(r.slices);
        REQUIRE(nf == 10);
        for (size_t i = 0; i < nf; ++i) {
            REQUIRE(r.slices[i].tines.size() == 4);
            for (const Polyline &t : r.slices[i].tines) {
                CHECK(inside(r.slices[i].body, t.points.front()));
                CHECK_THAT(distance_to_contour(s.islands[i], t.points.back()), WithinAbs(0., 0.02));
                CHECK(unscaled(t.length()) < st.gap + st.line_width + 0.02);
            }
        }
    }
}

TEST_CASE("Brim fins BF-4: a Brim Ears point on a corner follows the layout, one on a side keeps its square web", "[SupportMaterial][BrimFins]")
{
    const Synth                               s   = block();
    const std::vector<brimfins::BrimFinPoint> pts = { { Vec2d(20.3, 19.6), 5. }, { Vec2d(0., -20.), 5. } };
    for (const brimfins::WebLayout layout : { brimfins::WebLayout::Bisector, brimfins::WebLayout::Flank, brimfins::WebLayout::Both }) {
        brimfins::BrimFinSettings st = layout_settings(layout);
        st.mode                      = bfmPainted;
        const brimfins::BrimFinPlan plan = brimfins::plan_brim_fins_with_points(s.layers, st, pts);
        REQUIRE(plan.sites.size() == 2);
        const brimfins::BrimFinSite *corner = site_at(plan, Vec2d(20., 20.));
        const brimfins::BrimFinSite *side   = site_at(plan, Vec2d(0., -20.));
        REQUIRE(corner != nullptr);
        REQUIRE(side != nullptr);
        const size_t want = layout == brimfins::WebLayout::Bisector ? 1 : layout == brimfins::WebLayout::Flank ? 2 : 3;
        CHECK(corner->webs.size() == want);
        CHECK(size_t(std::count_if(corner->webs.begin(), corner->webs.end(), [](const brimfins::BrimFinWeb &w) { return w.tip; })) ==
              (layout == brimfins::WebLayout::Flank ? 0u : 1u));
        REQUIRE(side->webs.size() == 1);
        CHECK_FALSE(side->webs.front().tip);
        CHECK_THAT(side->webs.front().dir.y(), WithinAbs(-1., 1e-9));
        const std::vector<fins::FinSlice> slices = brimfins::brim_fin_slices(s.layers, st, plan, nullptr, nullptr);
        CHECK(slices.front().tines.size() == want + 1);
    }
}

// --- the neighbour check (Print::check_brim_fin_neighbours) ------------------------------------------------------------

namespace {

// The 40 x 40 x 5 mm block at `pos` on the plate whose origin is `plate_origin` (instance offsets include the plate's
// origin, as the GUI and CLI lay plates out), on a 200 x 200 mm bed. True when the brim step warns that a fin's foot
// reaches the edge of the build plate.
bool fin_foot_off_bed_warning(const Vec3d &plate_origin, const Vec2d &pos, const Settings &extra = {})
{
    BfPrint      p;
    ModelObject *object = p.model.add_object();
    object->name        = "block";
    object->add_volume(make_cube(40., 40., 5.));
    object->add_instance()->set_offset(plate_origin + Vec3d(pos.x(), pos.y(), 0.));
    object->ensure_on_bed();
    p.config = bf_config(extra, 1);
    p.print.auto_assign_extruders(object);
    p.print.set_plate_origin(plate_origin);
    p.print.apply(p.model, p.config);
    p.print.set_status_silent();
    p.print.process();
    REQUIRE(! p.po().brim_fin_foot().empty());
    bool off_bed = false;
    for (const PrintStateBase::Warning &w : p.print.step_state_with_warnings(psSkirtBrim).warnings)
        if (w.message_id == PrintStateBase::SlicingBrimFinsNeighbour && w.message.find("edge of the build plate") != std::string::npos)
            off_bed = true;
    return off_bed;
}

} // namespace

TEST_CASE("Brim fins: the off-the-bed warning reads the plate the print is on", "[SupportMaterial][BrimFins][Regression]")
{
    // The global bed the brim code reads, as the GUI leaves it at the last explicit slice: the plate-local 200 x 200 bed.
    // The check read it too and compared it with feet on their plate, so every plate but the first warned.
    struct RestoreBed
    {
        Polygon saved = Model::printSpeedMap.bed_poly;
        ~RestoreBed() { Model::printSpeedMap.bed_poly = saved; }
    } restore_bed;
    Model::printSpeedMap.bed_poly = Polygon::new_scale({ Vec2d(0., 0.), Vec2d(200., 0.), Vec2d(200., 200.), Vec2d(0., 200.) });
    const Vec3d plate1(0., 0., 0.), plate2(250., 0., 0.), plate4(0., -250., 0.);

    SECTION("a centred block warns on no plate")
    {
        CHECK_FALSE(fin_foot_off_bed_warning(plate1, Vec2d(80., 80.)));
        CHECK_FALSE(fin_foot_off_bed_warning(plate2, Vec2d(80., 80.)));
        CHECK_FALSE(fin_foot_off_bed_warning(plate4, Vec2d(80., 80.)));
    }
    SECTION("a block against the edge warns on every plate")
    {
        // 1 mm from the left edge: the corner fins reach past it.
        CHECK(fin_foot_off_bed_warning(plate1, Vec2d(1., 80.)));
        CHECK(fin_foot_off_bed_warning(plate2, Vec2d(1., 80.)));
        CHECK(fin_foot_off_bed_warning(plate4, Vec2d(80., 159.)));
    }
    SECTION("this print's bed, not the global one")
    {
        // A stale global from another printer (a 100 mm bed) neither adds a warning nor takes one away.
        Model::printSpeedMap.bed_poly = Polygon::new_scale({ Vec2d(0., 0.), Vec2d(100., 0.), Vec2d(100., 100.), Vec2d(0., 100.) });
        CHECK_FALSE(fin_foot_off_bed_warning(plate1, Vec2d(140., 140.)));
        Model::printSpeedMap.bed_poly = Polygon::new_scale({ Vec2d(-500., -500.), Vec2d(500., -500.), Vec2d(500., 500.), Vec2d(-500., 500.) });
        CHECK(fin_foot_off_bed_warning(plate2, Vec2d(159., 80.)));
    }
    SECTION("the excluded area counts as off the bed")
    {
        // A 60 x 60 mm excluded corner: a block centred on the plate is clear of it, one just beside it is not.
        const Settings excl{ { "bed_exclude_area", "0x0,60x0,60x60,0x60" } };
        CHECK_FALSE(fin_foot_off_bed_warning(plate2, Vec2d(80., 80.), excl));
        CHECK(fin_foot_off_bed_warning(plate2, Vec2d(61., 10.), excl));
    }
}
