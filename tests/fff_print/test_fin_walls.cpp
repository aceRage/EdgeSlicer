// Overhang fin walls (libslic3r/Support/FinWalls.hpp, tests/design_overhang_fin_walls.md PR 1): placement under a
// level ledge and a sloped underside, the whole-layer top gap, end tines on slopes only, the held areas against
// normal and tree support, an independent support layer height, blockers, the raft refusal, walls off = the fins
// as they were, and the bare-overhang warning.

#include <catch2/catch.hpp>

#include <algorithm>
#include <functional>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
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
void check_clear_of_part(const Synth &s, const fins::WallSettings &st, const std::vector<fins::WallSlice> &slices)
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
            CHECK(area_mm2(diff_ex(here, offset_ex(below, scaled<float>(0.001)))) < 1e-3);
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
