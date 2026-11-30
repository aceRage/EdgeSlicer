// Overhang fin walls (libslic3r/Support/FinWalls.hpp, tests/design_overhang_fin_walls.md PR 1): placement under a
// level ledge and a sloped underside, the whole-layer top gap, end tines on slopes only, the held areas against
// normal and tree support, an independent support layer height, blockers, the raft refusal, walls off = the fins
// as they were, and the bare-overhang warning. PR 4: the diamond cutouts (no bridging, solid rails, posts and webs,
// no window without room for 3 mm or near a tine).

#include <catch2/catch.hpp>

#include <algorithm>
#include <functional>
#include <cmath>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/FinWalls.hpp"
#include "libslic3r/Support/Fins.hpp"
#include "libslic3r/Support/Stabilizers.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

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

// Plain layer outlines: `section(z)` gives the part at slicing height z.
struct Synth
{
    std::vector<ExPolygons>     islands;
    std::vector<fins::FinLayer> layers;
};

template<class F> Synth synth(const std::vector<double> &heights, F section)
{
    Synth  s;
    double z = 0.;
    for (const double h : heights) {
        s.islands.push_back(section(z + 0.5 * h));
        z += h;
        s.layers.push_back({ z, h, nullptr });
    }
    for (size_t i = 0; i < s.layers.size(); ++i)
        s.layers[i].islands = &s.islands[i];
    return s;
}

std::vector<double> uniform(double top, double h)
{
    std::vector<double> out;
    for (double z = 0.; z + h <= top + EPSILON; z += h)
        out.push_back(h);
    return out;
}

// A 10 x 30 mm post 10 mm tall under a 30 x 30 x 2 mm slab: a level 20 x 30 mm ledge on +X.
ExPolygons ledge_section(double z)
{
    return z < 10. ? ExPolygons{ rect(0., 0., 10., 30.) } : z < 12. ? ExPolygons{ rect(0., 0., 30., 30.) } : ExPolygons{};
}

// A 10 x 20 mm post 20 mm tall with a 45 degree chamfer under a 10 mm ledge on +X, from z 5 to 15.
ExPolygons chamfer_section(double z)
{
    if (z >= 20.)
        return {};
    const double x = z < 5. ? 10. : z < 15. ? 10. + (z - 5.) : 20.;
    return ExPolygons{ rect(0., 0., x, 20.) };
}

fins::WallSettings auto_walls()
{
    fins::WallSettings st;
    st.mode = sfwAuto;
    return st;
}

// The first layer of the ledge (its slab).
size_t ceiling_layer(const Synth &s, double x_beyond)
{
    for (size_t i = 0; i < s.islands.size(); ++i)
        if (! s.islands[i].empty() && unscaled(get_extents(s.islands[i]).max.x()) > x_beyond)
            return i;
    return s.islands.size();
}

// The top of the walls under the ceiling: the highest layer below it with wall sections (bodies or tips).
double wall_top(const Synth &s, const std::vector<fins::WallSlice> &slices, size_t ceiling)
{
    double top = -1.;
    for (size_t i = 0; i < ceiling; ++i)
        if (! slices[i].body.empty() || ! slices[i].tip_areas.empty())
            top = s.layers[i].print_z;
    return top;
}

// No wall section (body, tip) within the gap of the part on its own layer or the next.
// `tol`: mm^2 of rounding allowed (walls at an angle to the axes round a little more).
void check_clear_of_part(const Synth &s, const fins::WallSettings &st, const std::vector<fins::WallSlice> &slices, double tol = 1e-3)
{
    for (size_t i = 0; i < slices.size(); ++i) {
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        ExPolygons part = s.islands[i];
        if (i + 1 < s.islands.size())
            expolygons_append(part, s.islands[i + 1]);
        if (part.empty())
            continue;
        const ExPolygons close_by = offset_ex(union_ex(part), scaled<float>(st.fin.gap - 0.02));
        CHECK(area_mm2(intersection_ex(slices[i].body, close_by)) < 1e-3);
        CHECK(area_mm2(intersection_ex(slices[i].tip_areas, close_by)) < 1e-3);
        if (i > 0) {
            // Never wider than the layer below.
            ExPolygons below = slices[i - 1].body;
            expolygons_append(below, slices[i - 1].tip_areas);
            ExPolygons here = slices[i].body;
            expolygons_append(here, slices[i].tip_areas);
            CHECK(area_mm2(diff_ex(here, offset_ex(below, scaled<float>(0.001)))) < tol);
        }
    }
}

// --- live slicing ---------------------------------------------------------------------------------

enum class Part { Ledge, TwoLedges, TiltedCube };

TriangleMesh part_mesh(Part part)
{
    if (part == Part::TiltedCube) {
        TriangleMesh m = make_cube(20., 20., 20.);
        m.translate(-10.f, -10.f, -10.f);
        m.rotate_x(float(M_PI / 4.));
        return m;
    }
    if (part == Part::Ledge) {
        TriangleMesh m = make_cube(10., 30., 12.);
        TriangleMesh slab = make_cube(21., 30., 2.);
        slab.translate(9.f, 0.f, 10.f);
        m.merge(slab);
        return m;
    }
    // A 10 x 30 x 20 post with a 20 mm ledge on top (z 18-20) and a 10 mm ledge under it (z 8-10): the top ledge
    // above the lower one cannot be reached from the bed.
    TriangleMesh m     = make_cube(10., 30., 20.);
    TriangleMesh upper = make_cube(21., 30., 2.);
    upper.translate(9.f, 0.f, 18.f);
    TriangleMesh lower = make_cube(11., 30., 2.);
    lower.translate(9.f, 0.f, 8.f);
    m.merge(upper);
    m.merge(lower);
    return m;
}

using Settings = std::vector<std::pair<std::string, std::string>>;

struct WallPrint
{
    Model model;
    Print print;
    const PrintObject &po() const { return *print.objects().front(); }
};

template<class Prepare> void slice_part(WallPrint &p, Part part, const Settings &extra, Prepare prepare)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" }, { "enable_support", "0" },
                                    { "support_fins", "off" }, { "support_fin_walls", "auto" }, { "support_threshold_angle", "30" } });
    for (const auto &kv : extra)
        config.set_deserialize_strict(kv.first, kv.second);
    ModelObject *object = p.model.add_object();
    object->name        = part == Part::Ledge ? "ledge" : part == Part::TwoLedges ? "two_ledges" : "tilted_cube";
    object->add_volume(part_mesh(part));
    object->add_instance();
    object->ensure_on_bed();
    prepare(*object);
    p.print.auto_assign_extruders(object);
    p.print.apply(p.model, config);
    p.print.set_status_silent();
    p.print.process();
}

void slice_part(WallPrint &p, Part part, const Settings &extra)
{
    slice_part(p, part, extra, [](ModelObject &) {});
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

ExPolygons coverage(const SupportLayer &sl)
{
    ExPolygons c = sl.support_islands;
    expolygons_append(c, sl.tree_support_areas());
    return c.empty() ? c : union_ex(c);
}

struct Signature
{
    std::vector<double> z, h;
    std::vector<size_t> entities;
    double              length = 0., area = 0.;
};

Signature signature(const PrintObject &po)
{
    Signature s;
    for (const SupportLayer *sl : po.support_layers()) {
        s.z.push_back(sl->print_z);
        s.h.push_back(sl->height);
        std::vector<const ExtrusionEntity *> ls;
        leaves(sl->support_fills, ls);
        s.entities.push_back(ls.size());
        for (const ExtrusionEntity *e : ls)
            s.length += e->length();
        s.area += area_mm2(coverage(*sl));
    }
    return s;
}

void check_same(const Signature &a, const Signature &b)
{
    REQUIRE(a.z.size() == b.z.size());
    for (size_t i = 0; i < a.z.size(); ++i) {
        CHECK(a.z[i] == b.z[i]);
        CHECK(a.h[i] == b.h[i]);
        CHECK(a.entities[i] == b.entities[i]);
    }
    CHECK(a.length == b.length);
    CHECK(a.area == b.area);
}

bool has_warning(const PrintObject &po, int id)
{
    for (const PrintStateBase::Warning &w : po.step_state_with_warnings(posSupportMaterial).warnings)
        if (w.message_id == id)
            return true;
    return false;
}

// Everything a support layer prints besides the fin walls.
ExPolygons other_support(const SupportLayer &sl, const std::vector<ExPolygons> &foot, const PrintObject &po)
{
    ExPolygons walls;
    for (size_t i = 0; i < foot.size() && i < po.layers().size(); ++i)
        if (std::abs(po.layers()[i]->print_z - sl.print_z) < EPSILON)
            walls = foot[i];
    const ExPolygons c = coverage(sl);
    return walls.empty() ? c : diff_ex(c, offset_ex(walls, scaled<float>(0.01)));
}

struct InterplayResult
{
    double held_supported = 0.;  // mm^2 of other support under the ceiling the walls hold
    double near_walls     = 0.;  // mm^2 of other support within the gap and a line of a wall on an overlapping Z range
    size_t duplicate_z    = 0;
};

// Walls versus the support generators: nothing else under what the walls hold, nothing else next to them, and
// one support layer per Z.
InterplayResult check_interplay(const PrintObject &po)
{
    InterplayResult                               r;
    const std::shared_ptr<const fins::WallPlan>   plan = po.fin_wall_plan();
    REQUIRE(plan != nullptr);
    const fins::WallSettings                      st   = fins::wall_settings_of(po);
    const std::vector<const SupportLayer *>       sls  = po.support_layers().vector();
    for (size_t k = 1; k < sls.size(); ++k)
        if (sls[k]->print_z <= sls[k - 1]->print_z + EPSILON)
            ++r.duplicate_z;
    for (const SupportLayer *sl : sls) {
        const ExPolygons other = other_support(*sl, plan->footprint, po);
        if (other.empty())
            continue;
        const double bottom = sl->print_z - std::max({ double(sl->height), sl->base_slab_height, sl->interface_slab_height });
        for (size_t i = 0; i < po.layers().size(); ++i) {
            const Layer &l = *po.layers()[i];
            // The two support layers' worth under each held ceiling layer.
            if (i < plan->held.size() && ! plan->held[i].empty() && sl->print_z < l.print_z - l.height + EPSILON &&
                sl->print_z > l.print_z - l.height - 0.5)
                r.held_supported += area_mm2(intersection_ex(other, offset_ex(plan->held[i], -scaled<float>(0.5))));
            if (i < plan->footprint.size() && ! plan->footprint[i].empty() && l.print_z > bottom + EPSILON && l.print_z - l.height < sl->print_z - EPSILON)
                r.near_walls += area_mm2(intersection_ex(other, offset_ex(plan->footprint[i], scaled<float>(st.fin.gap + st.fin.line_width - 0.1))));
        }
    }
    return r;
}

} // namespace

// --- planner geometry -----------------------------------------------------------------------------

TEST_CASE("Fin walls: a level ledge gets a rim and rows, no tines, and holds the whole ledge", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(12., 0.2), ledge_section);
    const fins::WallSettings st = auto_walls();
    const fins::WallPlan     plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
    REQUIRE(plan.report.regions == 1);
    CHECK(plan.report.level_regions == 1);
    CHECK(plan.report.rims >= 1);
    CHECK(plan.report.rows >= 1);
    // The rim is cut into pieces: none closes on itself, none is longer than the limit.
    for (const fins::FinWall &w : plan.walls) {
        CHECK(w.centre.first_point() != w.centre.last_point());
        CHECK(unscaled(w.centre.length()) <= fins::WALL_RIM_MAX_LENGTH + 0.01);
        CHECK(unscaled(w.centre.length()) >= fins::WALL_MIN_LENGTH - 0.01);
        CHECK_FALSE(w.tined);
    }
    check_clear_of_part(s, st, plan.slices);
    // No tines under a level ceiling.
    for (const fins::WallSlice &sl : plan.slices)
        CHECK(sl.tines.empty());
    // Every wall stands on the bed.
    CHECK(plan.report.walls_standing == plan.walls.size());
    // The walls hold the ledge: within half the spacing of a wall top everywhere.
    const size_t c = ceiling_layer(s, 10.5);
    REQUIRE(c < s.layers.size());
    CHECK(area_mm2(plan.held[c]) > 0.95 * area_mm2(plan.overhangs[c]));
    CHECK(plan.report.bare_area < 0.05 * area_mm2(plan.overhangs[c]));
    // Each wall's top: one bead, the 1 mm under the ceiling.
    CHECK(! plan.slices[c - 2].tips.empty());
}

TEST_CASE("Fin walls: the gap under the ceiling is whole layers", "[SupportMaterial][Fins][FinWalls]")
{
    auto gap_at = [](const std::vector<double> &heights, double gap) {
        const Synth        s  = synth(heights, ledge_section);
        fins::WallSettings st = auto_walls();
        st.fin.gap            = gap;
        const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        const size_t         c    = ceiling_layer(s, 10.5);
        REQUIRE(c < s.layers.size());
        const double top = wall_top(s, plan.slices, c);
        REQUIRE(top > 0.);
        const double real = s.layers[c].print_z - s.layers[c].height - top;
        // A whole number of the layers between, never less than the setting.
        double layers_between = 0.;
        for (size_t i = 0; i < c; ++i)
            if (s.layers[i].print_z > top + EPSILON)
                layers_between += s.layers[i].height;
        CHECK_THAT(real, WithinAbs(layers_between, 1e-6));
        CHECK(real >= gap - 1e-6);
        return real;
    };
    SECTION("0.2 mm at 0.2 mm layers")
    {
        CHECK_THAT(gap_at(uniform(12., 0.2), 0.2), WithinAbs(0.2, 1e-6));
    }
    SECTION("0.2 mm at 0.28 mm layers: one layer, 0.28 mm")
    {
        CHECK_THAT(gap_at(uniform(12., 0.28), 0.2), WithinAbs(0.28, 1e-6));
    }
    SECTION("0.5 mm at 0.2 mm layers: three layers")
    {
        CHECK_THAT(gap_at(uniform(12., 0.2), 0.5), WithinAbs(0.6, 1e-6));
    }
    SECTION("variable layers: the gap follows the local layer")
    {
        // 0.1 mm layers up to 8 mm, then 0.3 mm layers.
        std::vector<double> h;
        double              z = 0.;
        while (z < 8. - EPSILON) {
            h.push_back(0.1);
            z += 0.1;
        }
        while (z < 12. - EPSILON) {
            h.push_back(0.3);
            z += 0.3;
        }
        CHECK_THAT(gap_at(h, 0.2), WithinAbs(0.3, 1e-6));
    }
}

TEST_CASE("Fin walls: a chamfered underside gets rows downhill with end tines", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(20., 0.2), chamfer_section);
    const fins::WallSettings st = auto_walls();
    // At 50 degrees a 45 degree chamfer is an overhang.
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    REQUIRE(plan.report.regions == 1);
    CHECK(plan.report.level_regions == 0);
    REQUIRE(plan.regions.size() == 1);
    CHECK(plan.regions.front().uphill.x() > 0.95);
    // 20 mm wide at a 10 mm spacing: two rows, running downhill, their first point at the part.
    CHECK(plan.report.rows == 2);
    for (const fins::FinWall &w : plan.walls) {
        CHECK(w.tined);
        const Vec2d d = unscaled(w.centre.last_point()) - unscaled(w.centre.first_point());
        CHECK(d.normalized().x() > 0.99);
    }
    check_clear_of_part(s, st, plan.slices);
    const std::set<size_t> tine_set(plan.tine_layers.begin(), plan.tine_layers.end());
    size_t tines = 0;
    for (size_t i = 0; i < plan.slices.size(); ++i) {
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        for (const Polyline &t : plan.slices[i].tines) {
            ++tines;
            // On a tine layer, within the slope (not on the post below it), one bead, horizontal on its own layer.
            CHECK(tine_set.count(i) == 1);
            CHECK(s.layers[i].print_z > 4.8);
            REQUIRE(t.points.size() == 2);
            const Point &wall_end = t.points.front(), &part_end = t.points.back();
            ExPolygons here = plan.slices[i].body;
            expolygons_append(here, plan.slices[i].tip_areas);
            CHECK(std::any_of(here.begin(), here.end(), [&](const ExPolygon &e) { return e.contains(wall_end); }));
            CHECK(std::any_of(s.islands[i].begin(), s.islands[i].end(), [&](const ExPolygon &e) { return e.contains(part_end); }));
            // tine_depth into the part's section on that layer.
            const double x_edge = unscaled(get_extents(s.islands[i]).max.x());
            CHECK(x_edge - unscaled(part_end.x()) > st.fin.tine_depth - 0.02);
            CHECK(unscaled(t.length()) < st.fin.gap + fins::TINE_MAX_EXTRA_SPAN + st.fin.tine_depth + st.fin.line_width + 0.01);
        }
    }
    CHECK(tines >= 4);
    CHECK(tines == plan.report.tines);
}

TEST_CASE("Fin walls: off, or nothing to hold, adds nothing", "[SupportMaterial][Fins][FinWalls]")
{
    SECTION("the planner with the walls off")
    {
        const Synth          s  = synth(uniform(12., 0.2), ledge_section);
        fins::WallSettings   st;
        const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        CHECK(plan.walls.empty());
        CHECK(plan.held.empty());
    }
    SECTION("supports off: no support layers with the walls off")
    {
        WallPrint p;
        slice_part(p, Part::Ledge, { { "support_fin_walls", "off" } });
        CHECK(p.po().support_layers().empty());
        CHECK(p.po().fin_wall_plan() == nullptr);
    }
    SECTION("fins on: walls off and walls on a part with no overhang are the same (the shared band slicer)")
    {
        // A cube balanced on its edge: its 45 degree sides are no overhang at 30 degrees.
        WallPrint a, b;
        slice_part(a, Part::TiltedCube, { { "support_fins", "auto" }, { "support_fin_walls", "off" } });
        slice_part(b, Part::TiltedCube, { { "support_fins", "auto" }, { "support_fin_walls", "auto" } });
        REQUIRE(! a.po().support_layers().empty());
        check_same(signature(a.po()), signature(b.po()));
    }
    SECTION("normal supports: with the walls off their spacing changes nothing")
    {
        WallPrint a, b;
        slice_part(a, Part::Ledge, { { "support_fin_walls", "off" }, { "enable_support", "1" }, { "support_type", "normal(auto)" } });
        slice_part(b, Part::Ledge, { { "support_fin_walls", "off" }, { "enable_support", "1" }, { "support_type", "normal(auto)" },
                                     { "support_fin_wall_spacing", "25" } });
        REQUIRE(! a.po().support_layers().empty());
        check_same(signature(a.po()), signature(b.po()));
    }
}

TEST_CASE("Fin walls: supports off, the walls print and the bare overhang is reported", "[SupportMaterial][Fins][FinWalls]")
{
    SECTION("a level ledge: held whole, no warning")
    {
        WallPrint p;
        slice_part(p, Part::Ledge, {});
        REQUIRE(! p.po().support_layers().empty());
        const std::shared_ptr<const fins::WallPlan> plan = p.po().fin_wall_plan();
        REQUIRE(plan != nullptr);
        CHECK(plan->report.walls_standing > 0);
        CHECK(! has_warning(p.po(), PrintStateBase::SlicingFinWallsBare));
        // Every support layer is at an object layer's height.
        for (const SupportLayer *sl : p.po().support_layers())
            CHECK(std::any_of(p.po().layers().begin(), p.po().layers().end(),
                              [sl](const Layer *l) { return std::abs(l->print_z - sl->print_z) < EPSILON; }));
    }
    SECTION("two ledges: the top one over the lower one is out of reach")
    {
        WallPrint p;
        slice_part(p, Part::TwoLedges, {});
        const std::shared_ptr<const fins::WallPlan> plan = p.po().fin_wall_plan();
        REQUIRE(plan != nullptr);
        CHECK(plan->report.bare_area > 50.);
        CHECK(has_warning(p.po(), PrintStateBase::SlicingFinWallsBare));
    }
}

TEST_CASE("Fin walls: the overhangs they hold get no other support", "[SupportMaterial][Fins][FinWalls]")
{
    auto check = [](const Settings &extra) {
        WallPrint p;
        slice_part(p, Part::TwoLedges, extra);
        const PrintObject &po = p.po();
        REQUIRE(! po.support_layers().empty());
        const InterplayResult r = check_interplay(po);
        CHECK(r.held_supported < 1.);
        CHECK(r.near_walls < 1.);
        CHECK(r.duplicate_z == 0);
        // What the walls do not hold (the top ledge over the lower one) is still supported: support between the ledges.
        const BoundingBox post = get_extents(po.layers().front()->lslices);
        const double      x0   = unscaled(post.min.x());
        const std::shared_ptr<const fins::WallPlan> plan = po.fin_wall_plan();
        const ExPolygons between{ rect(x0 + 12., unscaled(post.min.y()) + 5., x0 + 18., unscaled(post.max.y()) - 5.) };
        double supported = 0.;
        for (const SupportLayer *sl : po.support_layers())
            if (sl->print_z > 11. && sl->print_z < 17.)
                supported += area_mm2(intersection_ex(other_support(*sl, plan->footprint, po), between));
        CHECK(supported > 10.);
        // No warning about bare overhangs with supports on.
        CHECK(! has_warning(po, PrintStateBase::SlicingFinWallsBare));
    };
    SECTION("normal supports")
    {
        check({ { "enable_support", "1" }, { "support_type", "normal(auto)" } });
    }
    SECTION("tree supports")
    {
        check({ { "enable_support", "1" }, { "support_type", "tree(auto)" } });
    }
    SECTION("organic tree supports")
    {
        check({ { "enable_support", "1" }, { "support_type", "tree(auto)" }, { "support_style", "tree_organic" } });
    }
}

TEST_CASE("Fin walls: an independent support layer height never prints twice where the walls are", "[SupportMaterial][Fins][FinWalls][slow]")
{
    WallPrint p;
    slice_part(p, Part::TwoLedges,
               { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "independent_support_layer_height", "1" },
                 { "support_top_z_distance", "0.15" }, { "support_bottom_z_distance", "0.15" } });
    const PrintObject &po = p.po();
    REQUIRE(! po.support_layers().empty());
    const InterplayResult r = check_interplay(po);
    CHECK(r.near_walls < 1.);
    CHECK(r.held_supported < 1.);
    CHECK(r.duplicate_z == 0);
    // The walls' own extrusions are on object layers, with the object layer's height.
    const std::shared_ptr<const fins::WallPlan> plan = po.fin_wall_plan();
    for (size_t i = 0; i < po.layers().size(); ++i) {
        if (plan->footprint[i].empty())
            continue;
        const Layer &l = *po.layers()[i];
        bool found = false;
        for (const SupportLayer *sl : po.support_layers())
            if (std::abs(sl->print_z - l.print_z) < EPSILON)
                found = true;
        CHECK(found);
    }
}

TEST_CASE("Fin walls: blockers and the raft", "[SupportMaterial][Fins][FinWalls]")
{
    SECTION("a support blocker volume through the ledge's outer half: no wall there")
    {
        WallPrint p;
        slice_part(p, Part::Ledge, {}, [](ModelObject &o) {
            TriangleMesh box = make_cube(12., 40., 20.);
            box.translate(20.f, -5.f, 0.f);
            o.add_volume(std::move(box), ModelVolumeType::SUPPORT_BLOCKER);
        });
        const PrintObject &po = p.po();
        const std::shared_ptr<const fins::WallPlan> plan = po.fin_wall_plan();
        REQUIRE(plan != nullptr);
        const std::vector<Polygons> blockers = po.slice_support_blockers();
        for (size_t i = 0; i < plan->footprint.size() && i < blockers.size(); ++i)
            CHECK(area_mm2(intersection_ex(plan->footprint[i], union_ex(blockers[i]))) < 1e-3);
    }
    SECTION("the ledge's underside painted as a support blocker: no walls")
    {
        WallPrint p;
        slice_part(p, Part::Ledge, {}, [](ModelObject &o) {
            ModelVolume     *v = o.volumes.front();
            TriangleSelector selector(v->mesh());
            const auto      &its = v->mesh().its;
            for (int f = 0; f < int(its.indices.size()); ++f) {
                const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
                const Vec3f n = (b - a).cross(c - a).normalized();
                // Downward faces above the bed: the ledge's underside.
                if (n.z() < -0.9 && a.z() > 1.f)
                    selector.set_facet(f, EnforcerBlockerType::BLOCKER);
            }
            v->supported_facets.set(selector);
        });
        const std::shared_ptr<const fins::WallPlan> plan = p.po().fin_wall_plan();
        REQUIRE(plan != nullptr);
        CHECK(plan->report.blocked == plan->walls.size());
        CHECK(plan->report.walls_standing == 0);
        CHECK(p.po().support_layers().empty());
    }
    SECTION("a raft: refused with a warning, the raft as without walls")
    {
        WallPrint a, b;
        slice_part(a, Part::Ledge, { { "raft_layers", "2" }, { "support_fin_walls", "off" } });
        slice_part(b, Part::Ledge, { { "raft_layers", "2" } });
        check_same(signature(a.po()), signature(b.po()));
        CHECK(has_warning(b.po(), PrintStateBase::SlicingFinsRefused));
        CHECK(b.po().fin_wall_plan() == nullptr);
    }
}

// --- PR 2: interplay hardening -------------------------------------------------------------------------

namespace {

// A post 10 mm wide with a 5 mm ledge at z 10-12: at a threshold of 1 degree (an offset of 11 mm a layer) it is no
// overhang, so Auto places nothing there.
ExPolygons narrow_ledge_section(double z)
{
    return z < 10. ? ExPolygons{ rect(0., 0., 10., 30.) } : z < 12. ? ExPolygons{ rect(0., 0., 15., 30.) } : ExPolygons{};
}

// Two ledges on a post: a 10 mm one at z 8-10 and a 20 mm one at z 18-20 over it.
ExPolygons two_ledges_section(double z)
{
    if (z >= 20.)
        return {};
    if (z >= 18.)
        return ExPolygons{ rect(0., 0., 30., 30.) };
    if (z >= 8. && z < 10.)
        return ExPolygons{ rect(0., 0., 20., 30.) };
    return ExPolygons{ rect(0., 0., 10., 30.) };
}

stabilizers::PaintedSpot downward_spot(double x, double y, double z)
{
    return { Vec3d(x, y, z), Vec3d(0., 0., -1.) };
}

} // namespace

TEST_CASE("Fin walls: a fin spot painted on a downward face becomes a wall, only with the walls on", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth s = synth(uniform(12., 0.2), narrow_ledge_section);
    const std::vector<stabilizers::PaintedSpot> spots{ downward_spot(12.5, 15., 10.) };
    const std::vector<double> offsets = fins::overhang_offsets(s.layers, 1.);
    SECTION("walls on: a wall under the spot, holding it")
    {
        const fins::WallSettings st   = auto_walls();
        const fins::WallPlan     none = fins::plan_walls(s.layers, st, offsets, nullptr, nullptr, {});
        CHECK(none.walls.empty());
        const fins::WallPlan plan = fins::plan_walls(s.layers, st, offsets, nullptr, nullptr, {}, &spots);
        CHECK(plan.report.painted == 1);
        CHECK(plan.report.painted_placed == 1);
        CHECK(plan.report.painted_unreachable.empty());
        REQUIRE(plan.walls.size() == 1);
        CHECK(plan.walls.front().painted);
        CHECK(plan.report.walls_standing == 1);
        check_clear_of_part(s, st, plan.slices);
        const size_t c = ceiling_layer(s, 10.5);
        REQUIRE(c < s.layers.size());
        const Point spot_pt(scaled(12.5), scaled(15.));
        CHECK(std::any_of(plan.held[c].begin(), plan.held[c].end(), [&](const ExPolygon &e) { return e.contains(spot_pt); }));
        // Its top one whole-layer gap under the ledge.
        const double top = wall_top(s, plan.slices, c);
        CHECK_THAT(s.layers[c].print_z - s.layers[c].height - top, WithinAbs(0.2, 1e-6));
    }
    SECTION("walls on, an automatic wall already there: no second wall")
    {
        const Synth          l    = synth(uniform(12., 0.2), ledge_section);
        const std::vector<stabilizers::PaintedSpot> on_ledge{ downward_spot(20., 15., 10.) };
        const fins::WallPlan a    = fins::plan_walls(l.layers, auto_walls(), fins::overhang_offsets(l.layers, 30.), nullptr, nullptr, {});
        const fins::WallPlan b    = fins::plan_walls(l.layers, auto_walls(), fins::overhang_offsets(l.layers, 30.), nullptr, nullptr, {}, &on_ledge);
        CHECK(b.report.painted_on_auto == 1);
        CHECK(b.walls.size() == a.walls.size());
    }
    SECTION("over a lower ledge the bed is out of reach: reported")
    {
        const Synth          t    = synth(uniform(20., 0.2), two_ledges_section);
        const std::vector<stabilizers::PaintedSpot> high{ downward_spot(15., 15., 18.) };
        const fins::WallPlan plan = fins::plan_walls(t.layers, auto_walls(), fins::overhang_offsets(t.layers, 1.), nullptr, nullptr, {}, &high);
        CHECK(plan.report.painted == 1);
        CHECK(plan.report.painted_unreachable.size() == 1);
    }
    SECTION("the edge fins: unreachable as before with the walls off, left to the walls with them on")
    {
        fins::FinSettings fst;
        fst.mode = sfmPainted;
        fins::FinReport off_rep, on_rep;
        fins::plan_fins(s.layers, fst, spots, &off_rep);
        CHECK(off_rep.unreachable.size() == 1);
        CHECK(off_rep.painted_to_walls == 0);
        fst.downward_to_walls = true;
        fins::plan_fins(s.layers, fst, spots, &on_rep);
        CHECK(on_rep.unreachable.empty());
        CHECK(on_rep.painted_to_walls == 1);
        // A spot on a top face is still the fins' to report.
        const std::vector<stabilizers::PaintedSpot> up{ { Vec3d(12.5, 15., 12.), Vec3d(0., 0., 1.) } };
        fins::FinReport up_rep;
        fins::plan_fins(s.layers, fst, up, &up_rep);
        CHECK(up_rep.unreachable.size() == 1);
    }
}

TEST_CASE("Fin walls: what the edge fins take is counted, not lost silently", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(12., 0.2), ledge_section);
    const fins::WallSettings st = auto_walls();
    const std::vector<double> offsets = fins::overhang_offsets(s.layers, 30.);
    const fins::WallPlan     free_plan = fins::plan_walls(s.layers, st, offsets, nullptr, nullptr, {});
    REQUIRE(free_plan.report.walls_standing > 0);
    // A fin footprint over the whole space under the ledge.
    const std::vector<ExPolygons> fins_foot(s.layers.size(), ExPolygons{ rect(10.3, -1., 31., 31.) });
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, offsets, nullptr, nullptr, {}, nullptr, &fins_foot);
    CHECK(plan.report.walls_standing == 0);
    CHECK(plan.report.walls_lost_to_fins == free_plan.report.walls_standing);
    // A fin footprint elsewhere takes nothing, and the walls are those of the plan without fins.
    const std::vector<ExPolygons> far_foot(s.layers.size(), ExPolygons{ rect(-20., -20., -10., -10.) });
    const fins::WallPlan same = fins::plan_walls(s.layers, st, offsets, nullptr, nullptr, {}, nullptr, &far_foot);
    CHECK(same.report.walls_lost_to_fins == 0);
    CHECK(same.report.walls_standing == free_plan.report.walls_standing);
    CHECK_THAT(area_mm2(same.footprint[10]), WithinAbs(area_mm2(free_plan.footprint[10]), 1e-6));
}

TEST_CASE("Fin walls: edge fins and walls on one tipped part keep out of each other", "[SupportMaterial][Fins][FinWalls][slow]")
{
    // A cube balanced on its edge at a threshold of 50 degrees: its 45 degree undersides are overhangs, so it gets
    // tined walls under them and edge fins beside it.
    WallPrint p;
    slice_part(p, Part::TiltedCube, { { "support_fins", "auto" }, { "support_threshold_angle", "50" } });
    const PrintObject &po = p.po();
    const std::shared_ptr<const fins::WallPlan>      walls = po.fin_wall_plan();
    const std::shared_ptr<const fins::FinStepPlan>   fins_ = po.fin_step_plan();
    REQUIRE(walls != nullptr);
    REQUIRE(fins_ != nullptr);
    CHECK(walls->report.walls_standing > 0);
    CHECK(fins_->free_report.fins_standing > 0);
    double wall_area = 0., fin_area = 0.;
    for (size_t i = 0; i < walls->footprint.size() && i < fins_->footprint.size(); ++i) {
        INFO("layer " << i);
        wall_area += area_mm2(walls->footprint[i]);
        fin_area += area_mm2(fins_->footprint[i]);
        CHECK(area_mm2(intersection_ex(walls->footprint[i], fins_->footprint[i])) < 1e-3);
    }
    CHECK(wall_area > 10.);
    CHECK(fin_area > 10.);
    REQUIRE(! po.support_layers().empty());
    // One support layer per Z.
    const std::vector<const SupportLayer *> sls = po.support_layers().vector();
    for (size_t k = 1; k < sls.size(); ++k)
        CHECK(sls[k]->print_z > sls[k - 1]->print_z + EPSILON);
}

TEST_CASE("Fin walls: one fin plan and one wall plan per slice", "[SupportMaterial][Fins][FinWalls]")
{
    auto check = [](const Settings &extra) {
        const size_t fins0 = fins::fin_plan_count(), walls0 = fins::wall_plan_count();
        WallPrint    p;
        slice_part(p, Part::Ledge, extra);
        // Read before anything after the slice plans afresh.
        CHECK(fins::fin_plan_count() - fins0 == 1);
        CHECK(fins::wall_plan_count() - walls0 == 1);
        REQUIRE(! p.po().support_layers().empty());
    };
    SECTION("supports off")
    {
        check({ { "support_fins", "auto" } });
    }
    SECTION("organic tree supports")
    {
        check({ { "support_fins", "auto" }, { "enable_support", "1" }, { "support_type", "tree(auto)" }, { "support_style", "tree_organic" } });
    }
}

TEST_CASE("Fin walls: a height range keeps the whole-layer gap of its own layers", "[SupportMaterial][Fins][FinWalls]")
{
    WallPrint p;
    slice_part(p, Part::Ledge, {}, [](ModelObject &o) {
        DynamicPrintConfig range;
        range.set_key_value("layer_height", new ConfigOptionFloat(0.1));
        o.layer_config_ranges[t_layer_height_range{ 5., 11. }].assign_config(std::move(range));
    });
    const PrintObject &po = p.po();
    const std::shared_ptr<const fins::WallPlan> plan = po.fin_wall_plan();
    REQUIRE(plan != nullptr);
    REQUIRE(plan->report.walls_standing > 0);
    // The ceiling: the first layer reaching past the post.
    const double x0 = unscaled(get_extents(po.layers().front()->lslices).min.x());
    size_t       c  = po.layers().size();
    for (size_t i = 0; i < po.layers().size() && c == po.layers().size(); ++i)
        if (! po.layers()[i]->lslices.empty() && unscaled(get_extents(po.layers()[i]->lslices).max.x()) > x0 + 10.5)
            c = i;
    REQUIRE(c < po.layers().size());
    double top = -1.;
    for (size_t i = 0; i < c; ++i)
        if (! plan->footprint[i].empty())
            top = po.layers()[i]->print_z;
    REQUIRE(top > 0.);
    const double bottom = po.layers()[c]->print_z - po.layers()[c]->height;
    double       between = 0.;
    for (size_t i = 0; i < c; ++i)
        if (po.layers()[i]->print_z > top + EPSILON)
            between += po.layers()[i]->height;
    // At 0.1 mm layers the 0.2 mm gap is exactly two layers.
    CHECK_THAT(bottom - top, WithinAbs(between, 1e-6));
    CHECK_THAT(bottom - top, WithinAbs(0.2, 1e-6));
    // Every wall layer prints at an object layer's height.
    for (size_t i = 0; i < po.layers().size(); ++i) {
        if (plan->footprint[i].empty())
            continue;
        const double z = po.layers()[i]->print_z;
        CHECK(std::any_of(po.support_layers().begin(), po.support_layers().end(),
                          [z](const SupportLayer *sl) { return std::abs(sl->print_z - z) < EPSILON; }));
    }
}

TEST_CASE("Fin walls: interface layers next to the walls stay off them", "[SupportMaterial][Fins][FinWalls][slow]")
{
    WallPrint p;
    slice_part(p, Part::TwoLedges,
               { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_interface_top_layers", "3" },
                 { "support_interface_bottom_layers", "2" } });
    const InterplayResult r = check_interplay(p.po());
    CHECK(r.held_supported < 1.);
    CHECK(r.near_walls < 1.);
    CHECK(r.duplicate_z == 0);
}

TEST_CASE("Fin walls: organic branches route around the walls", "[SupportMaterial][Fins][FinWalls][slow]")
{
    WallPrint p;
    slice_part(p, Part::TwoLedges, { { "enable_support", "1" }, { "support_type", "tree(auto)" }, { "support_style", "tree_organic" } });
    const PrintObject &po = p.po();
    REQUIRE(! po.support_layers().empty());
    const InterplayResult r = check_interplay(po);
    CHECK(r.near_walls < 1.);
    // No branch section was left floating by the cut.
    CHECK(! has_warning(po, PrintStateBase::SlicingFinWallsTreeCut));
}

// --- PR 3: Full ------------------------------------------------------------------------------------------

namespace {

fins::WallSettings full_walls()
{
    fins::WallSettings st;
    st.mode = sfwFull;
    return st;
}

// A post 10 mm wide on a 4 mm step reaching past the slab (to x 32), under a slab reaching to x 30 at z 10-12: no
// point of the slab's underside can be reached from the bed.
ExPolygons stepped_section(double z)
{
    return z < 4. ? ExPolygons{ rect(0., 0., 32., 30.) } : z < 10. ? ExPolygons{ rect(0., 0., 10., 30.) } :
           z < 12. ? ExPolygons{ rect(0., 0., 30., 30.) } : ExPolygons{};
}

// A 20 x 30 x 16 mm block with a horizontal bore of radius `r` along Y at x 10, z 8.
std::function<ExPolygons(double)> bored_block(double r)
{
    return [r](double z) -> ExPolygons {
        if (z >= 16.)
            return {};
        const double dz = z - 8.;
        if (std::abs(dz) >= r)
            return ExPolygons{ rect(0., 0., 20., 30.) };
        const double hw = std::sqrt(r * r - dz * dz);
        return ExPolygons{ rect(0., 0., 10. - hw, 30.), rect(10. + hw, 0., 20., 30.) };
    };
}

// No wall section (body, tip) within the gap of the part on its own layer or the next (Full walls may grow where they
// stand on the part, so only the clearance is checked).
void check_full_clear_of_part(const Synth &s, const fins::WallSettings &st, const std::vector<fins::WallSlice> &slices)
{
    for (size_t i = 0; i < slices.size(); ++i) {
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        ExPolygons part = s.islands[i];
        if (i + 1 < s.islands.size())
            expolygons_append(part, s.islands[i + 1]);
        if (part.empty())
            continue;
        const ExPolygons close_by = offset_ex(union_ex(part), scaled<float>(st.fin.gap - 0.02));
        CHECK(area_mm2(intersection_ex(slices[i].body, close_by)) < 1e-3);
        CHECK(area_mm2(intersection_ex(slices[i].tip_areas, close_by)) < 1e-3);
    }
}

} // namespace

TEST_CASE("Fin walls Full: walls stand on the lower step one whole-layer gap above it", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth               s       = synth(uniform(12., 0.2), stepped_section);
    const std::vector<double> offsets = fins::overhang_offsets(s.layers, 30.);
    const fins::WallPlan      a       = fins::plan_walls(s.layers, auto_walls(), offsets, nullptr, nullptr, {});
    const fins::WallPlan      f       = fins::plan_walls(s.layers, full_walls(), offsets, nullptr, nullptr, {});
    CHECK(a.report.on_part == 0);
    CHECK(f.report.on_part > 0);
    check_full_clear_of_part(s, full_walls(), f.slices);
    // Over the step: Auto has nothing (only the rims' feet poke past the step's edge on the bed); Full's lowest wall
    // layer there starts one gap above the step's top.
    const ExPolygons over_step{ rect(10.5, 0.5, 29.5, 29.5) };
    size_t lowest = s.layers.size();
    for (size_t i = 0; i < s.layers.size(); ++i) {
        CHECK(area_mm2(intersection_ex(a.footprint[i], over_step)) < 1e-3);
        if (lowest == s.layers.size() && area_mm2(intersection_ex(f.footprint[i], over_step)) > 0.1)
            lowest = i;
    }
    REQUIRE(lowest < s.layers.size());
    CHECK_THAT(s.layers[lowest].print_z - s.layers[lowest].height, WithinAbs(4.2, 1e-6));
    // And holds the slab over the step: Full leaves less bare than Auto.
    CHECK(f.report.bare_area < a.report.bare_area - 50.);
    size_t c = 0;
    while (c < s.layers.size() && s.layers[c].print_z < 10. + 0.1)
        ++c;
    REQUIRE(c < s.layers.size());
    CHECK(area_mm2(intersection_ex(f.held[c], over_step)) > 0.9 * area_mm2(intersection_ex(f.overhangs[c], over_step)));
}

TEST_CASE("Fin walls Full: no walls inside a hole narrower than 6 mm", "[SupportMaterial][Fins][FinWalls]")
{
    const ExPolygons bore_zone{ rect(6.5, -1., 13.5, 31.) };
    SECTION("a 5 mm bore: left out, no wall in it")
    {
        const Synth          s = synth(uniform(16., 0.2), bored_block(2.5));
        const fins::WallPlan f = fins::plan_walls(s.layers, full_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        CHECK(f.report.small_holes >= 1);
        for (size_t i = 0; i < s.layers.size(); ++i)
            CHECK(area_mm2(intersection_ex(f.footprint[i], bore_zone)) < 1e-3);
    }
    SECTION("a 10 mm bore: walls stand on its floor")
    {
        const Synth          s = synth(uniform(16., 0.2), bored_block(5.));
        const fins::WallPlan f = fins::plan_walls(s.layers, full_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        CHECK(f.report.small_holes == 0);
        CHECK(f.report.on_part > 0);
        double inside = 0.;
        for (size_t i = 0; i < s.layers.size(); ++i)
            inside += area_mm2(intersection_ex(f.footprint[i], bore_zone));
        CHECK(inside > 1.);
        check_full_clear_of_part(s, full_walls(), f.slices);
    }
    SECTION("Auto: the hole rule is Full's (Auto stands on the bed only)")
    {
        const Synth          s = synth(uniform(16., 0.2), bored_block(2.5));
        const fins::WallPlan a = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        CHECK(a.report.small_holes == 0);
        CHECK(a.report.walls_standing == 0);
    }
}

TEST_CASE("Fin walls Full: two ledges, supports off, walls on the lower ledge and the warning wording", "[SupportMaterial][Fins][FinWalls]")
{
    WallPrint a, f;
    slice_part(a, Part::TwoLedges, {});
    slice_part(f, Part::TwoLedges, { { "support_fin_walls", "full" } });
    const std::shared_ptr<const fins::WallPlan> pa = a.po().fin_wall_plan(), pf = f.po().fin_wall_plan();
    REQUIRE(pa != nullptr);
    REQUIRE(pf != nullptr);
    CHECK(pf->report.bare_area < pa->report.bare_area - 50.);
    // Walls on the lower ledge (z 8-10, x 9-20 from the post) under the upper one, none there with Auto. Those walls
    // may be pieces of walls that also stand on the bed further out, so this is checked by place, not by on_part.
    const PrintObject &po = f.po();
    const BoundingBox  post = get_extents(po.layers().front()->lslices);
    const double       x0 = unscaled(post.min.x()), y0 = unscaled(post.min.y()), y1 = unscaled(post.max.y());
    const ExPolygons   over_lower{ rect(x0 + 10.5, y0 + 0.5, x0 + 19.5, y1 - 0.5) };
    double             full_there = 0., auto_there = 0.;
    for (size_t i = 0; i < po.layers().size(); ++i) {
        const double z = po.layers()[i]->print_z;
        if (z < 10.3 || z > 17.9)
            continue;
        full_there += area_mm2(intersection_ex(pf->footprint[i], over_lower));
        if (i < pa->footprint.size())
            auto_there += area_mm2(intersection_ex(pa->footprint[i], over_lower));
    }
    CHECK(full_there > 10.);
    CHECK(auto_there < 1e-3);
    // Every support layer is at an object layer's height, one per Z.
    const std::vector<const SupportLayer *> sls = f.po().support_layers().vector();
    REQUIRE(! sls.empty());
    for (size_t k = 0; k < sls.size(); ++k) {
        CHECK(std::any_of(f.po().layers().begin(), f.po().layers().end(), [&](const Layer *l) { return std::abs(l->print_z - sls[k]->print_z) < EPSILON; }));
        if (k > 0)
            CHECK(sls[k]->print_z > sls[k - 1]->print_z + EPSILON);
    }
}

// --- cutouts (PR 4) -------------------------------------------------------------------------------

namespace {

// A 10 x 30 mm post 20 mm tall under a 30 x 30 x 2 mm slab: a level 20 x 30 mm ledge on +X, tall enough for windows.
ExPolygons tall_ledge_section(double z)
{
    return z < 20. ? ExPolygons{ rect(0., 0., 10., 30.) } : z < 22. ? ExPolygons{ rect(0., 0., 30., 30.) } : ExPolygons{};
}

// The same at 7 mm: too low for a 3 mm window under the rails.
ExPolygons low_ledge_section(double z)
{
    return z < 7. ? ExPolygons{ rect(0., 0., 10., 30.) } : z < 9. ? ExPolygons{ rect(0., 0., 30., 30.) } : ExPolygons{};
}

// A 10 x 20 mm post 25 mm tall with a 45 degree chamfer under a 10 mm ledge on +X, from z 10 to 20: tined walls that
// are tall below their tines.
ExPolygons tall_chamfer_section(double z)
{
    if (z >= 25.)
        return {};
    const double x = z < 10. ? 10. : z < 20. ? 10. + (z - 10.) : 20.;
    return ExPolygons{ rect(0., 0., x, 20.) };
}

fins::WallSettings diamond_walls()
{
    fins::WallSettings st = auto_walls();
    st.cutouts            = sfwcDiamond;
    return st;
}

// What a layer of walls prints that the next layer could stand on: bodies and tips (tines are one-layer beads).
ExPolygons printed(const fins::WallSlice &sl)
{
    ExPolygons out = sl.body;
    expolygons_append(out, sl.tip_areas);
    return out.empty() ? out : union_ex(out);
}

size_t layers_with_cuts(const std::vector<fins::WallSlice> &slices)
{
    return size_t(std::count_if(slices.begin(), slices.end(), [](const fins::WallSlice &s) { return ! s.cuts.empty(); }));
}

// Test 16: every layer's walls lie within the layer below's grown by layer height / tan(55 degrees): no bridging.
void check_no_bridging(const Synth &s, const std::vector<fins::WallSlice> &slices)
{
    const double tan55 = std::tan(Geometry::deg2rad(fins::CUTOUT_ROOF_MIN_DEG));
    for (size_t i = 1; i < slices.size(); ++i) {
        const ExPolygons here = printed(slices[i]);
        if (here.empty())
            continue;
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        const ExPolygons below = printed(slices[i - 1]);
        // 5 microns for the polygon rounding.
        const float grow = scaled<float>(s.layers[i].height / tan55 + 0.005);
        CHECK(area_mm2(diff_ex(here, below.empty() ? ExPolygons() : offset_ex(below, grow))) < 1e-3);
    }
}

// The cuts are taken from the solid walls only: with them added back, the bodies are those of cutouts none, and the
// footprint and the held areas do not change.
void check_solid_kept(const Synth &s, const fins::WallPlan &none, const fins::WallPlan &cut)
{
    REQUIRE(none.slices.size() == cut.slices.size());
    for (size_t i = 0; i < none.slices.size(); ++i) {
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        ExPolygons solid = cut.slices[i].body;
        expolygons_append(solid, cut.slices[i].cuts);
        const ExPolygons whole = none.slices[i].body;
        CHECK(area_mm2(diff_ex(whole, offset_ex(solid, scaled<float>(0.002)))) < 1e-3);
        CHECK(area_mm2(diff_ex(solid, offset_ex(whole, scaled<float>(0.002)))) < 1e-3);
        // The cuts never take what was not body.
        CHECK(area_mm2(diff_ex(cut.slices[i].cuts, offset_ex(whole, scaled<float>(0.002)))) < 1e-3);
        CHECK(area_mm2(intersection_ex(cut.slices[i].body, offset_ex(cut.slices[i].cuts, -scaled<float>(0.002)))) < 1e-3);
        CHECK(area_mm2(diff_ex(none.footprint[i], offset_ex(cut.footprint[i], scaled<float>(0.002)))) < 1e-3);
        CHECK(area_mm2(diff_ex(cut.footprint[i], offset_ex(none.footprint[i], scaled<float>(0.002)))) < 1e-3);
        CHECK_THAT(area_mm2(cut.held[i]), WithinAbs(area_mm2(none.held[i]), 0.05));
        // Tips and tines are never cut.
        CHECK(cut.slices[i].tips.size() == none.slices[i].tips.size());
        CHECK(cut.slices[i].tines.size() == none.slices[i].tines.size());
    }
    CHECK(cut.report.walls_standing == none.report.walls_standing);
    CHECK(cut.report.tines == none.report.tines);
}

// A single row along +Y at x under the tall ledge, from y0 to y1.
fins::WallPlan one_row(double x, double y0, double y1, double top_z)
{
    fins::WallPlan plan;
    fins::FinWall  w;
    w.centre = Polyline(Point(scaled(x), scaled(y0)), Point(scaled(x), scaled(y1)));
    w.top_z  = top_z;
    plan.walls.push_back(std::move(w));
    return plan;
}

bool contains(const ExPolygons &e, const Point &pt)
{
    return std::any_of(e.begin(), e.end(), [&pt](const ExPolygon &x) { return x.contains(pt); });
}

} // namespace

TEST_CASE("Fin wall cutouts: no layer bridges over a window", "[SupportMaterial][Fins][FinWalls]")
{
    auto run = [](const Synth &s, double threshold, size_t min_windows) {
        const fins::WallPlan none = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, threshold), nullptr, nullptr, {});
        const fins::WallPlan cut  = fins::plan_walls(s.layers, diamond_walls(), fins::overhang_offsets(s.layers, threshold), nullptr, nullptr, {});
        CHECK(none.report.windows == 0);
        CHECK(layers_with_cuts(none.slices) == 0);
        CHECK(cut.report.windows >= min_windows);
        CHECK(layers_with_cuts(cut.slices) > 0);
        check_no_bridging(s, cut.slices);
        check_solid_kept(s, none, cut);
        // The windows save material.
        double a_none = 0., a_cut = 0.;
        for (size_t i = 0; i < none.slices.size(); ++i) {
            a_none += area_mm2(none.slices[i].body);
            a_cut += area_mm2(cut.slices[i].body);
        }
        CHECK(a_cut < 0.95 * a_none);
    };
    SECTION("a tall level ledge, 0.2 mm layers")
    {
        run(synth(uniform(22., 0.2), tall_ledge_section), 30., 3);
    }
    SECTION("a tall level ledge, 0.28 mm layers")
    {
        run(synth(uniform(22., 0.28), tall_ledge_section), 30., 3);
    }
    SECTION("the 10 mm ledge: room for small windows")
    {
        run(synth(uniform(12., 0.2), ledge_section), 30., 1);
    }
    SECTION("variable layers: 0.1 mm to 8 mm, then 0.3 mm")
    {
        std::vector<double> h;
        double              z = 0.;
        while (z < 8. - EPSILON) {
            h.push_back(0.1);
            z += 0.1;
        }
        while (z < 22. - EPSILON) {
            h.push_back(0.3);
            z += 0.3;
        }
        run(synth(h, tall_ledge_section), 30., 3);
    }
    SECTION("a tall chamfer with tined rows")
    {
        run(synth(uniform(25., 0.2), tall_chamfer_section), 50., 1);
    }
}

TEST_CASE("Fin wall cutouts: the rails, posts and webs are solid", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth        s  = synth(uniform(22., 0.2), tall_ledge_section);
    const fins::WallSettings st = diamond_walls();
    // One 24 mm row under the ledge at x 20, from y 3 to 27.
    const fins::WallPlan plan = one_row(20., 3., 27., s.layers.back().print_z);
    fins::WallReport     rep;
    const std::vector<fins::WallSlice> slices = fins::slice_walls(s.layers, st, plan, nullptr, nullptr, &rep, {});
    REQUIRE(rep.walls_standing == 1);
    CHECK(rep.cut_walls == 1);
    // 20 mm between the end posts: three windows of at most 6 mm with 1.6 mm webs.
    CHECK(rep.windows == 3);
    REQUIRE(layers_with_cuts(slices) > 0);
    std::vector<std::pair<double, double>> widest; // per window: its centre y and its widest cut along the wall
    for (size_t i = 0; i < slices.size(); ++i) {
        if (slices[i].cuts.empty())
            continue;
        INFO("layer " << i << " at z " << s.layers[i].print_z);
        const double bottom = s.layers[i].print_z - s.layers[i].height;
        // The foot rail: nothing cut in the bottom 1.2 mm.
        CHECK(bottom >= fins::CUTOUT_FOOT_RAIL - 1e-6);
        std::vector<std::pair<double, double>> spans;
        for (const ExPolygon &c : slices[i].cuts) {
            const BoundingBox bb = get_extents(c.contour);
            spans.emplace_back(unscaled(bb.min.y()), unscaled(bb.max.y()));
            // The end posts: 2 mm of solid wall at each end of the centre line.
            CHECK(unscaled(bb.min.y()) >= 3. + fins::CUTOUT_END_POST - 0.01);
            CHECK(unscaled(bb.max.y()) <= 27. - fins::CUTOUT_END_POST + 0.01);
            // Across the whole wall.
            CHECK(unscaled(bb.max.x() - bb.min.x()) >= st.fin.thickness - 0.01);
            const double cy = 0.5 * (unscaled(bb.min.y()) + unscaled(bb.max.y())), wy = unscaled(bb.max.y() - bb.min.y());
            auto it = std::find_if(widest.begin(), widest.end(), [cy](const std::pair<double, double> &w) { return std::abs(w.first - cy) < 0.05; });
            if (it == widest.end())
                widest.emplace_back(cy, wy);
            else
                it->second = std::max(it->second, wy);
            // The tip rail: over the window's centre the wall is solid body for 1.2 mm above the window's top layer.
            const Point pt(scaled(20.), scaled(cy));
            size_t      u = i;
            while (u + 1 < slices.size() && contains(slices[u + 1].cuts, pt))
                ++u;
            for (size_t j = u + 1; j < slices.size() && s.layers[j].print_z <= s.layers[u].print_z + fins::CUTOUT_TIP_RAIL + EPSILON; ++j) {
                INFO("over the window, layer " << j);
                CHECK(contains(slices[j].body, pt));
                CHECK_FALSE(contains(slices[j].cuts, pt));
            }
            // And under it down to the foot rail: solid from the bed to the window's lowest layer.
            size_t l = i;
            while (l > 0 && contains(slices[l - 1].cuts, pt))
                --l;
            for (size_t j = 0; j < l; ++j) {
                INFO("under the window, layer " << j);
                CHECK(contains(slices[j].body, pt));
            }
        }
        // The webs: 1.6 mm of solid wall between neighbouring windows.
        std::sort(spans.begin(), spans.end());
        for (size_t k = 1; k < spans.size(); ++k)
            CHECK(spans[k].first - spans[k - 1].second >= fins::CUTOUT_WEB - 0.01);
    }
    // Every window is at least 3 mm wide at its widest layer (a layer straddles its widest row).
    REQUIRE(widest.size() == 3);
    for (const auto &w : widest) {
        CHECK(w.second >= fins::CUTOUT_MIN_HOLE - 0.25);
        CHECK(w.second <= fins::CUTOUT_MAX_HOLE + 0.01);
    }
}

TEST_CASE("Fin wall cutouts: walls without room for a 3 mm window stay solid", "[SupportMaterial][Fins][FinWalls]")
{
    SECTION("a 6.5 mm row: no room between the end posts")
    {
        const Synth          s    = synth(uniform(22., 0.2), tall_ledge_section);
        const fins::WallPlan plan = one_row(20., 10., 16.5, s.layers.back().print_z);
        fins::WallReport     rep;
        const std::vector<fins::WallSlice> slices = fins::slice_walls(s.layers, diamond_walls(), plan, nullptr, nullptr, &rep, {});
        CHECK(rep.walls_standing == 1);
        CHECK(rep.windows == 0);
        CHECK(layers_with_cuts(slices) == 0);
    }
    SECTION("a 7.5 mm row: one column of windows between the end posts")
    {
        const Synth          s    = synth(uniform(22., 0.2), tall_ledge_section);
        const fins::WallPlan plan = one_row(20., 10., 17.5, s.layers.back().print_z);
        fins::WallReport     rep;
        const std::vector<fins::WallSlice> slices = fins::slice_walls(s.layers, diamond_walls(), plan, nullptr, nullptr, &rep, {});
        // 3.5 mm windows, stacked up the 20 mm wall with webs between them.
        CHECK(rep.windows >= 1);
        CHECK(layers_with_cuts(slices) > 0);
        for (const fins::WallSlice &sl : slices)
            for (const ExPolygon &c : sl.cuts) {
                const BoundingBox bb = get_extents(c.contour);
                CHECK_THAT(0.5 * (unscaled(bb.min.y()) + unscaled(bb.max.y())), WithinAbs(13.75, 0.01));
                CHECK(unscaled(bb.max.y() - bb.min.y()) <= 3.5 + 0.01);
            }
    }
    SECTION("under a 7 mm ledge: too low for a window under the rails")
    {
        const Synth          s    = synth(uniform(9., 0.2), low_ledge_section);
        const fins::WallPlan none = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        const fins::WallPlan cut  = fins::plan_walls(s.layers, diamond_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        REQUIRE(cut.report.walls_standing > 0);
        CHECK(cut.report.windows == 0);
        CHECK(layers_with_cuts(cut.slices) == 0);
        // The same walls as with cutouts none.
        REQUIRE(none.slices.size() == cut.slices.size());
        for (size_t i = 0; i < none.slices.size(); ++i)
            CHECK(area_mm2(none.slices[i].body) == area_mm2(cut.slices[i].body));
    }
}

TEST_CASE("Fin wall cutouts: no window where a tine attaches", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth          s    = synth(uniform(25., 0.2), tall_chamfer_section);
    const fins::WallPlan none = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    const fins::WallPlan cut  = fins::plan_walls(s.layers, diamond_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    REQUIRE(cut.report.level_regions == 0);
    REQUIRE(cut.report.tines >= 4);
    CHECK(cut.report.windows >= 1);
    // The tines are the same ones, bead for bead.
    CHECK(cut.report.tines == none.report.tines);
    for (size_t i = 0; i < cut.slices.size(); ++i) {
        REQUIRE(cut.slices[i].tines.size() == none.slices[i].tines.size());
        for (size_t k = 0; k < cut.slices[i].tines.size(); ++k)
            CHECK(cut.slices[i].tines[k] == none.slices[i].tines[k]);
    }
    // No cut within a post's length (2 mm) of a tine, on the layers within a rail (1.2 mm) of its own.
    size_t tines_checked = 0;
    for (size_t i = 0; i < cut.slices.size(); ++i) {
        if (cut.slices[i].tine_areas.empty())
            continue;
        const ExPolygons around = offset_ex(cut.slices[i].tine_areas, scaled<float>(fins::CUTOUT_END_POST - 0.05));
        for (size_t j = 0; j < cut.slices.size(); ++j) {
            if (std::abs(s.layers[j].print_z - s.layers[i].print_z) > fins::CUTOUT_TIP_RAIL - 0.01 || cut.slices[j].cuts.empty())
                continue;
            INFO("tine layer " << i << ", cut layer " << j);
            CHECK(area_mm2(intersection_ex(cut.slices[j].cuts, around)) < 1e-4);
        }
        ++tines_checked;
    }
    CHECK(tines_checked >= 2);
}

TEST_CASE("Fin wall cutouts: a live ledge prints less wall with diamonds, the support layers stay", "[SupportMaterial][Fins][FinWalls]")
{
    WallPrint a, b;
    slice_part(a, Part::Ledge, {});
    slice_part(b, Part::Ledge, { { "support_fin_wall_cutouts", "diamond" } });
    const Signature sa = signature(a.po()), sb = signature(b.po());
    // The same support layers, at the same heights.
    REQUIRE(sa.z.size() == sb.z.size());
    for (size_t i = 0; i < sa.z.size(); ++i)
        CHECK(sa.z[i] == sb.z[i]);
    CHECK(sb.length < sa.length);
    CHECK(sb.area <= sa.area + 1e-6);
    const std::shared_ptr<const fins::WallPlan> plan = b.po().fin_wall_plan();
    REQUIRE(plan != nullptr);
    CHECK(plan->report.windows > 0);
    // The held areas are those of the solid walls.
    const std::shared_ptr<const fins::WallPlan> plan_a = a.po().fin_wall_plan();
    REQUIRE(plan_a != nullptr);
    CHECK_THAT(plan->report.held_area, WithinRel(plan_a->report.held_area, 1e-4));
}

// --- curved undersides: rows follow the local downhill direction ---------------------------------------

namespace {

// A disc of radius r round (cx, cy), 64 sides, counter-clockwise.
ExPolygon disc(double cx, double cy, double r)
{
    Polygon p;
    for (int k = 0; k < 64; ++k) {
        const double a = 2. * M_PI * double(k) / 64.;
        p.points.emplace_back(scaled(cx + r * std::cos(a)), scaled(cy + r * std::sin(a)));
    }
    return ExPolygon(p);
}

// An inverted cone standing on its (cut) point: radius 2 mm on the bed growing 1 mm per mm (45 degrees) up to `top`.
std::function<ExPolygons(double)> cone_section(double top)
{
    return [top](double z) -> ExPolygons { return z < top ? ExPolygons{ disc(0., 0., 2. + z) } : ExPolygons{}; };
}

// A half cone against a 10 x 32 mm post (x -10..0, 20 mm tall): a half disc on +X of radius 1 + z up to z 14, an arc
// ledge round the post's face.
ExPolygons half_cone_section(double z)
{
    if (z >= 20.)
        return {};
    const ExPolygon post = rect(-10., -16., 0., 16.);
    if (z >= 14.)
        return ExPolygons{ post };
    const double r = 1. + z;
    Polygon      half;
    for (int k = 0; k <= 32; ++k) {
        const double a = -0.5 * M_PI + M_PI * double(k) / 32.;
        half.points.emplace_back(scaled(r * std::cos(a)), scaled(r * std::sin(a)));
    }
    return union_ex(ExPolygons{ post, ExPolygon(half) });
}

// A 20 mm cube balanced on its edge (along X): its two 45 degree faces under it, 28.3 mm wide at their top.
ExPolygons tipped_cube_section(double z)
{
    const double h = 10. * std::sqrt(2.);
    if (z >= 2. * h)
        return {};
    const double w = z < h ? 2. * z : 2. * (2. * h - z);
    return ExPolygons{ rect(0., -0.5 * w, 20., 0.5 * w) };
}

double segment_distance(const Vec2d &a0, const Vec2d &a1, const Vec2d &b0, const Vec2d &b1)
{
    auto cross = [](const Vec2d &u, const Vec2d &v) { return u.x() * v.y() - u.y() * v.x(); };
    const double d1 = cross(a1 - a0, b0 - a0), d2 = cross(a1 - a0, b1 - a0), d3 = cross(b1 - b0, a0 - b0), d4 = cross(b1 - b0, a1 - b0);
    if (((d1 > 0. && d2 < 0.) || (d1 < 0. && d2 > 0.)) && ((d3 > 0. && d4 < 0.) || (d3 < 0. && d4 > 0.)))
        return 0.;
    auto point_seg = [](const Vec2d &p, const Vec2d &s0, const Vec2d &s1) {
        const Vec2d  d = s1 - s0;
        const double t = d.squaredNorm() > 0. ? std::clamp((p - s0).dot(d) / d.squaredNorm(), 0., 1.) : 0.;
        return (s0 + d * t - p).norm();
    };
    return std::min({ point_seg(a0, b0, b1), point_seg(a1, b0, b1), point_seg(b0, a0, a1), point_seg(b1, a0, a1) });
}

// Every wall, for the failure messages.
std::string walls_text(const fins::WallPlan &plan)
{
    std::ostringstream ss;
    for (const fins::FinWall &w : plan.walls)
        ss << (w.tined ? "row " : w.rim ? "rim " : "fill ") << unscaled(w.centre.first_point()).transpose() << " -> "
           << unscaled(w.centre.last_point()).transpose() << "\n";
    return ss.str();
}

// The plan's tined rows: straight, their first point downhill, never crossing or touching another wall.
std::vector<const fins::FinWall *> tined_rows(const fins::WallPlan &plan, const fins::WallSettings &st, double min_len = fins::WALL_MIN_LENGTH)
{
    std::vector<const fins::FinWall *> rows;
    for (const fins::FinWall &w : plan.walls)
        if (w.tined) {
            CHECK(w.centre.points.size() == 2);
            CHECK(unscaled(w.centre.length()) >= min_len - 0.01);
            rows.push_back(&w);
        }
    for (size_t a = 0; a < plan.walls.size(); ++a)
        for (size_t b = a + 1; b < plan.walls.size(); ++b) {
            const Polyline &pa = plan.walls[a].centre, &pb = plan.walls[b].centre;
            INFO("walls " << a << " and " << b);
            CHECK(segment_distance(unscaled(pa.first_point()), unscaled(pa.last_point()), unscaled(pb.first_point()),
                                   unscaled(pb.last_point())) > st.fin.thickness);
        }
    return rows;
}

// Every tined row points away from `centre` (towards the rim) within `max_deg` of the radial direction at its rim
// end; returns the rows' rim angles, sorted.
std::vector<double> check_radial(const std::vector<const fins::FinWall *> &rows, const Vec2d &centre, double max_deg)
{
    std::vector<double> angles;
    for (const fins::FinWall *w : rows) {
        const Vec2d low = unscaled(w->centre.first_point()), rim = unscaled(w->centre.last_point());
        const Vec2d radial = (rim - centre).normalized();
        INFO("row from " << low.transpose() << " to " << rim.transpose());
        CHECK((rim - low).normalized().dot(radial) > std::cos(Geometry::deg2rad(max_deg)));
        // Its downhill end is nearer the axis.
        CHECK((low - centre).norm() < (rim - centre).norm());
        angles.push_back(std::atan2(radial.y(), radial.x()));
    }
    std::sort(angles.begin(), angles.end());
    return angles;
}

} // namespace

TEST_CASE("Fin walls: an inverted cone gets rows round it, pointing downhill to its axis", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(18., 0.2), cone_section(18.));
    const fins::WallSettings st = auto_walls();
    // At 50 degrees the 45 degree cone is an overhang all round.
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    REQUIRE(plan.regions.size() == 1);
    CHECK(plan.regions.front().curved);
    CHECK(plan.report.curved_regions == 1);
    CHECK(plan.report.level_regions == 0);
    CHECK(plan.report.rims == 0);
    INFO(walls_text(plan));
    const std::vector<const fins::FinWall *> rows = tined_rows(plan, st);
    CHECK(rows.size() == plan.walls.size());
    REQUIRE(rows.size() >= 8);
    const std::vector<double> angles = check_radial(rows, Vec2d::Zero(), 15.);
    // Spaced round the rim (radius about 19.3 mm, half a wall in from the top's edge): no gap wider than the spacing,
    // none narrower than half of it.
    double rim_r = 0.;
    for (const fins::FinWall *w : rows)
        rim_r += unscaled(w->centre.last_point()).norm() / double(rows.size());
    CHECK_THAT(rim_r, WithinAbs(19.3, 0.5));
    for (size_t k = 0; k < angles.size(); ++k) {
        const double gap = (k + 1 < angles.size() ? angles[k + 1] - angles[k] : angles.front() + 2. * M_PI - angles[k]) * rim_r;
        INFO("gap after angle " << angles[k]);
        CHECK(gap < st.spacing + 0.5);
        CHECK(gap > 0.5 * st.spacing);
    }
    // Some reach in to the tip, the rest stop where they would crowd.
    size_t long_rows = 0;
    for (const fins::FinWall *w : rows)
        if (unscaled(w->centre.first_point()).norm() < 4.)
            ++long_rows;
    CHECK(long_rows >= 2);
    CHECK(long_rows < rows.size());
    check_clear_of_part(s, st, plan.slices, 5e-3);
    CHECK(plan.report.walls_standing == plan.walls.size());
    CHECK(plan.report.tines >= rows.size());
    // The cone is held: most of its underside is within reach of a wall.
    double over = 0., held = 0.;
    for (size_t i = 0; i < plan.overhangs.size(); ++i) {
        over += area_mm2(plan.overhangs[i]);
        held += area_mm2(plan.held[i]);
    }
    CHECK(held > 0.8 * over);
}

TEST_CASE("Fin walls: a half cone against a post gets rows fanning round the arc", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(20., 0.2), half_cone_section);
    const fins::WallSettings st = auto_walls();
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    REQUIRE(plan.regions.size() == 1);
    CHECK(plan.regions.front().curved);
    CHECK(plan.report.curved_regions == 1);
    INFO(walls_text(plan));
    const std::vector<const fins::FinWall *> rows = tined_rows(plan, st);
    CHECK(rows.size() == plan.walls.size());
    REQUIRE(rows.size() >= 4);
    const std::vector<double> angles = check_radial(rows, Vec2d::Zero(), 20.);
    for (const fins::FinWall *w : rows)
        CHECK(unscaled(w->centre.last_point()).x() > 0.);
    // Round the arc (radius about 14.4 mm): no gap wider than the spacing, and the arc's ends within one.
    for (size_t k = 0; k + 1 < angles.size(); ++k)
        CHECK((angles[k + 1] - angles[k]) * 14.4 < st.spacing + 0.5);
    CHECK((angles.front() + 0.5 * M_PI) * 14.4 < st.spacing);
    CHECK((0.5 * M_PI - angles.back()) * 14.4 < st.spacing);
    check_clear_of_part(s, st, plan.slices, 5e-3);
    CHECK(plan.report.tines >= rows.size());
}

TEST_CASE("Fin walls: a cube tipped on its edge gets rows down both faces", "[SupportMaterial][Fins][FinWalls]")
{
    // The two faces join at the edge into one region whose centre drifts nowhere; before the curved rule it got level
    // placement (rows along the edge). Now each face gets rows downhill, across the edge, meeting head on under it.
    const Synth              s  = synth(uniform(28., 0.2), tipped_cube_section);
    const fins::WallSettings st = auto_walls();
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    REQUIRE(plan.regions.size() == 1);
    CHECK(plan.regions.front().curved);
    CHECK(plan.regions.front().level);  // what it falls back to
    CHECK(plan.report.curved_regions == 1);
    INFO(walls_text(plan));
    const std::vector<const fins::FinWall *> rows = tined_rows(plan, st);
    CHECK(rows.size() == plan.walls.size());
    size_t plus = 0, minus = 0;
    for (const fins::FinWall *w : rows) {
        const Vec2d low = unscaled(w->centre.first_point()), rim = unscaled(w->centre.last_point());
        CHECK(std::abs((rim - low).normalized().y()) > 0.99);
        ++(rim.y() > 0. ? plus : minus);
    }
    CHECK(plus >= 2);
    CHECK(minus >= 2);
    check_clear_of_part(s, st, plan.slices, 5e-3);
}

TEST_CASE("Fin walls: straight slopes, ridges and level ledges are not curved", "[SupportMaterial][Fins][FinWalls]")
{
    SECTION("a chamfer")
    {
        const Synth          s    = synth(uniform(20., 0.2), chamfer_section);
        const fins::WallPlan plan = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
        REQUIRE(plan.regions.size() == 1);
        CHECK_FALSE(plan.regions.front().curved);
        CHECK(plan.regions.front().slope_at.empty());
        CHECK(plan.report.curved_regions == 0);
    }
    SECTION("a level ledge")
    {
        const Synth          s    = synth(uniform(12., 0.2), ledge_section);
        const fins::WallPlan plan = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        REQUIRE(plan.regions.size() == 1);
        CHECK_FALSE(plan.regions.front().curved);
    }
    SECTION("a bore's ceiling: its two sides close in on a ridge")
    {
        const Synth          s    = synth(uniform(16., 0.2), bored_block(5.));
        const fins::WallPlan plan = fins::plan_walls(s.layers, full_walls(), fins::overhang_offsets(s.layers, 30.), nullptr, nullptr, {});
        for (const fins::OverhangRegion &r : plan.regions)
            CHECK_FALSE(r.curved);
        CHECK(plan.report.curved_regions == 0);
    }
}

TEST_CASE("Fin walls Full: an inverted cone, the fill rows keep off the radial rows", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth              s  = synth(uniform(18., 0.2), cone_section(18.));
    const fins::WallSettings st = full_walls();
    const fins::WallPlan plan = fins::plan_walls(s.layers, st, fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    CHECK(plan.report.curved_regions == 1);
    // tined_rows checks every pair of walls, fill rows included: none crosses or touches another.
    INFO(walls_text(plan));
    const std::vector<const fins::FinWall *> rows = tined_rows(plan, st, fins::WALL_MIN_LENGTH_FULL);
    REQUIRE(rows.size() >= 8);
    check_radial(rows, Vec2d::Zero(), 15.);
    check_full_clear_of_part(s, st, plan.slices);
    const fins::WallPlan a = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    CHECK(plan.report.bare_area <= a.report.bare_area + 1e-6);
}

TEST_CASE("Fin wall cutouts: an inverted cone's radial rows get windows, no layer bridges", "[SupportMaterial][Fins][FinWalls]")
{
    const Synth          s    = synth(uniform(25., 0.2), cone_section(25.));
    const fins::WallPlan none = fins::plan_walls(s.layers, auto_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    const fins::WallPlan cut  = fins::plan_walls(s.layers, diamond_walls(), fins::overhang_offsets(s.layers, 50.), nullptr, nullptr, {});
    CHECK(none.report.curved_regions == 1);
    CHECK(cut.report.curved_regions == 1);
    CHECK(cut.report.windows >= 1);
    CHECK(cut.report.cut_walls >= 1);
    check_no_bridging(s, cut.slices);
    check_solid_kept(s, none, cut);
}
