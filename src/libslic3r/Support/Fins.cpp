// Support fins (see Fins.hpp). The technique is Slant3D's designed-in supports, as specified by Support
// Fins (gittrahan/support-fins, printfins.com, MIT); this is an independent native implementation.

#include "Fins.hpp"
#include "FinWalls.hpp"

#include "../ClipperUtils.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Flow.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../TriangleSelector.hpp"
#include "SupportLayerAt.hpp"

#include <boost/log/trivial.hpp>
#include <Eigen/Eigenvalues>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>

namespace Slic3r {

namespace fins {

// --- settings and layers -------------------------------------------------------------------------

FinSettings FinSettings::from_config(const PrintObjectConfig &cfg, double support_line_width)
{
    FinSettings s;
    s.mode           = cfg.support_fins.value;
    s.line_width     = support_line_width > EPSILON ? support_line_width : 0.42;
    // Two lines at least, or the wall is a single wobbly bead.
    s.thickness      = std::max(cfg.support_fin_thickness.value, 2. * s.line_width);
    s.depth          = std::max(1., cfg.support_fin_depth.value);
    s.height         = std::max(0., cfg.support_fin_height.value);
    s.spacing        = std::max(2., cfg.support_fin_spacing.value);
    s.gap            = std::max(0.1, cfg.support_fin_gap.value);
    s.tine_spacing   = std::max(0.5, cfg.support_fin_tine_spacing.value);
    s.tine_depth     = std::clamp(cfg.support_fin_tine_depth.value, 0., 2.);
    s.tine_base_rows = cfg.support_fin_tine_base_rows.value;
    s.lean_side_only = cfg.support_fin_lean_side_only.value;
    s.downward_to_walls = cfg.support_fin_walls.value != sfwOff;
    return s;
}

static std::atomic<size_t> s_fin_plans{ 0 };
size_t fin_plan_count() { return s_fin_plans.load(); }

FinSettings settings_of(const PrintObject &object)
{
    return FinSettings::from_config(object.config(), support_material_flow(&object).width());
}

std::vector<FinLayer> layers_of(const PrintObject &object)
{
    std::vector<FinLayer> out;
    out.reserve(object.layers().size());
    for (const Layer *layer : object.layers())
        out.push_back({ layer->print_z, layer->height, &layer->lslices });
    return out;
}

double Fin::outer_at(double z) const
{
    // The 45 degree slope starts where it reaches the part's edge exactly at top_z.
    return reach - std::max(0., z - (top_z - (reach - edge)));
}

double Fin::half_thickness_at(const FinSettings &settings, double z) const
{
    return 0.5 * settings.thickness + std::clamp(FOOT_HEIGHT - z, 0., FOOT_GROWTH);
}

// --- geometry helpers ----------------------------------------------------------------------------

// The fin's band from t0 to t1 along its centre line, `half` to either side of it.
static ExPolygon band(const Fin &f, double t0, double t1, double half)
{
    const Vec2d p = f.perp();
    Polygon     poly;
    for (const Vec2d &v : { Vec2d(f.at(t0) - p * half), Vec2d(f.at(t1) - p * half), Vec2d(f.at(t1) + p * half),
                            Vec2d(f.at(t0) + p * half) })
        poly.points.emplace_back(scaled(v.x()), scaled(v.y()));
    if (poly.is_clockwise())
        poly.reverse();
    return ExPolygon(std::move(poly));
}

// The range of t (along the fin's centre line) the outlines' contour points span. False when empty.
static bool t_range(const Fin &f, const ExPolygons &expolys, double &tmin, double &tmax)
{
    tmin = std::numeric_limits<double>::max();
    tmax = std::numeric_limits<double>::lowest();
    for (const ExPolygon &e : expolys)
        for (const Point &pt : e.contour.points) {
            const double t = (unscaled(pt) - f.origin).dot(f.dir);
            tmin = std::min(tmin, t);
            tmax = std::max(tmax, t);
        }
    return tmin <= tmax;
}

// Area (mm^2) and area centroid (mm) of the outlines, holes taken out.
static double area_centroid(const ExPolygons &expolys, Vec2d &centroid)
{
    double a_sum = 0.;
    Vec2d  c_sum = Vec2d::Zero();
    auto   add   = [&](const Polygon &poly, double sign) {
        if (poly.size() < 3)
            return;
        const double a = sign * std::abs(unscaled(unscaled(poly.area())));
        a_sum += a;
        c_sum += a * unscaled(poly.centroid());
    };
    for (const ExPolygon &e : expolys) {
        add(e.contour, 1.);
        for (const Polygon &h : e.holes)
            add(h, -1.);
    }
    centroid = a_sum > EPSILON ? Vec2d(c_sum / a_sum) : Vec2d::Zero();
    return a_sum;
}

// The minor axis (unit) of the points' spread and how elongated they are (major / minor variance).
static Vec2d minor_axis(const std::vector<Vec2d> &pts, double &ratio)
{
    ratio = 1.;
    if (pts.size() < 2)
        return Vec2d(0., 1.);
    Vec2d mean = Vec2d::Zero();
    for (const Vec2d &p : pts)
        mean += p;
    mean /= double(pts.size());
    double cxx = 0., cxy = 0., cyy = 0.;
    for (const Vec2d &p : pts) {
        const Vec2d d = p - mean;
        cxx += d.x() * d.x();
        cxy += d.x() * d.y();
        cyy += d.y() * d.y();
    }
    const double theta = 0.5 * std::atan2(2. * cxy, cxx - cyy);
    const double tr    = cxx + cyy;
    const double det   = cxx * cyy - cxy * cxy;
    const double disc  = std::sqrt(std::max(0., 0.25 * tr * tr - det));
    const double l1    = 0.5 * tr + disc;
    const double l2    = std::max(0.5 * tr - disc, 1e-12);
    ratio              = l1 / l2;
    // theta is the major axis; the minor one is square to it.
    return Vec2d(-std::sin(theta), std::cos(theta));
}

static void append_points(const ExPolygons &expolys, std::vector<Vec2d> &pts)
{
    for (const ExPolygon &e : expolys)
        for (const Point &p : e.contour.points)
            pts.push_back(unscaled(p));
}

// Where the fin's band first meets the part from the bed up (to top_z): its edge there sets the fin's
// reach. False when the band never meets the part.
// A painted fin only counts the pieces of the part its painted surface belongs to, the ones the band meets
// at or before the spot (its centre line starts PAINTED_INSET behind it). A piece wholly beyond the spot is
// other geometry in front of the painted face, across air: taking its edge stood the fin against that far
// piece, tens of mm from the paint (a leg painted on its overhanging side, the body further out at the bed).
// When such a piece stands in the fin's way below the spot, no fin standing on the bed reaches the spot:
// false, and the spot is reported unreachable.
static bool complete_fin(const std::vector<FinLayer> &layers, const FinSettings &st, Fin &f, double top_z)
{
    const ExPolygons b{ band(f, 0., 1000., 0.5 * st.thickness) };
    // A painted fin's pieces on a layer: the outermost t of its own ones (false when none) and the
    // nearest t of the far ones.
    const double own_max_start = PAINTED_INSET + st.gap + 0.5;
    auto painted_pieces = [&](const ExPolygons &hit, double &own_tmax, double &far_tmin) {
        bool found = false;
        far_tmin   = std::numeric_limits<double>::max();
        for (const ExPolygon &e : hit) {
            double a, z;
            if (! t_range(f, ExPolygons{ e }, a, z))
                continue;
            if (a > own_max_start)
                far_tmin = std::min(far_tmin, a);
            else {
                own_tmax = found ? std::max(own_tmax, z) : z;
                found    = true;
            }
        }
        return found;
    };
    for (const FinLayer &l : layers) {
        if (l.print_z > top_z + EPSILON)
            break;
        if (l.islands == nullptr || l.islands->empty())
            continue;
        const ExPolygons hit = intersection_ex(*l.islands, b);
        double           tmin = 0., tmax = 0.;
        if (f.painted) {
            if (! painted_pieces(hit, tmax, tmin))
                continue;
        } else if (hit.empty() || ! t_range(f, hit, tmin, tmax))
            continue;
        f.edge  = tmax;
        f.reach = tmax + st.gap + st.depth;
        f.top_z = top_z;
        if (f.painted)
            // A far piece across the fin (up to its outer end and the gap) below the spot cuts it off.
            for (const FinLayer &m : layers) {
                if (m.print_z > std::min(top_z, std::max(f.need_z, l.print_z)) + EPSILON)
                    break;
                if (m.islands == nullptr || m.islands->empty())
                    continue;
                double own_t = 0., far_t = 0.;
                painted_pieces(intersection_ex(*m.islands, b), own_t, far_t);
                if (far_t < f.reach + st.gap)
                    return false;
            }
        return true;
    }
    return false;
}

// --- planner -------------------------------------------------------------------------------------

std::vector<size_t> tine_layers(const std::vector<FinLayer> &layers, const FinSettings &st, double top_z)
{
    std::vector<size_t> out;
    long   last_i = -2;
    double last_z = 0.;
    for (size_t i = 1; i < layers.size(); ++i) {
        const double z = layers[i].print_z;
        if (z > top_z + EPSILON)
            break;
        if (long(i) - last_i < 2)
            continue;
        const bool take = st.tine_base_rows && z <= TINE_BASE_ROWS_HEIGHT + EPSILON ? true : z - last_z >= st.tine_spacing - EPSILON;
        if (take) {
            out.push_back(i);
            last_i = long(i);
            last_z = z;
        }
    }
    return out;
}

FinPlan plan_fins(const std::vector<FinLayer> &layers, const FinSettings &st, const std::vector<stabilizers::PaintedSpot> &painted,
                  FinReport *report)
{
    ++s_fin_plans;
    FinPlan   plan;
    FinReport rep;
    // The bed contact: the first layer with an outline (a part balanced on an edge may slice to nothing on
    // its very first layer).
    auto first = std::find_if(layers.begin(), layers.end(), [](const FinLayer &l) { return l.islands != nullptr && ! l.islands->empty(); });
    if (layers.size() < 2 || first == layers.end() || ! st.painted_fins()) {
        if (report != nullptr)
            *report = rep;
        return plan;
    }

    // The bed contact, and the part's centre of mass (each layer's area times its height).
    const ExPolygons &contact = *first->islands;
    Vec2d             c0;
    area_centroid(contact, c0);
    double vol = 0.;
    Vec3d  cg  = Vec3d::Zero();
    for (const FinLayer &l : layers) {
        if (l.islands == nullptr || l.islands->empty())
            continue;
        Vec2d        c;
        const double a = area_centroid(*l.islands, c) * l.height;
        vol += a;
        cg += a * Vec3d(c.x(), c.y(), l.print_z - 0.5 * l.height);
    }
    if (vol <= EPSILON) {
        if (report != nullptr)
            *report = rep;
        return plan;
    }
    cg /= vol;
    const double part_top = layers.back().print_z;
    // As tall as asked, or up to the centre of mass (at least 5 mm, never above the part).
    const double top_z = st.height > EPSILON ? std::min(st.height, part_top) :
                                               std::clamp(cg.z(), std::min(5., part_top), part_top);
    rep.lean    = Vec2d(cg.x(), cg.y()) - c0;
    rep.leaning = rep.lean.norm() > LEAN_MIN;

    if (st.auto_fins()) {
        std::vector<Vec2d> dirs;
        if (rep.leaning) {
            const Vec2d l = rep.lean.normalized();
            dirs.push_back(l);
            if (! st.lean_side_only)
                dirs.push_back(-l);
        } else {
            // Balanced on an edge: it can tip either way across the edge, so both sides, square to it.
            std::vector<Vec2d> pts;
            append_points(contact, pts);
            double ratio = 1.;
            Vec2d  n     = minor_axis(pts, ratio);
            if (ratio < 2.) {
                // A corner or a round contact says nothing: the part's spread above it up to the fin height.
                pts.clear();
                for (const FinLayer &l : layers)
                    if (l.print_z <= top_z + EPSILON && l.islands != nullptr)
                        append_points(*l.islands, pts);
                n = minor_axis(pts, ratio);
                if (ratio < 1.5)
                    n = Vec2d(0., 1.);
            }
            dirs.push_back(n);
            dirs.push_back(-n);
        }
        for (const Vec2d &d : dirs) {
            Fin proto;
            proto.dir    = d;
            const Vec2d p = proto.perp();
            // The part's extent across the fins, up to the fin height.
            double pmin = std::numeric_limits<double>::max(), pmax = std::numeric_limits<double>::lowest();
            for (const FinLayer &l : layers) {
                if (l.print_z > top_z + EPSILON)
                    break;
                if (l.islands != nullptr)
                    for (const ExPolygon &e : *l.islands)
                        for (const Point &pt : e.contour.points) {
                            const double s = unscaled(pt).dot(p);
                            pmin = std::min(pmin, s);
                            pmax = std::max(pmax, s);
                        }
            }
            if (pmin > pmax)
                continue;
            // One fin in the middle of a short part; otherwise one near each end and more between, at most
            // `spacing` apart.
            const double span   = pmax - pmin;
            const double inset  = std::min(0.25 * span, 2. + 0.5 * st.thickness);
            const double usable = span - 2. * inset;
            std::vector<double> positions;
            if (usable < 0.5 * st.spacing)
                positions.push_back(0.5 * (pmin + pmax));
            else {
                const size_t n = size_t(std::ceil(usable / st.spacing - EPSILON)) + 1;
                for (size_t k = 0; k < n; ++k)
                    positions.push_back(pmin + inset + usable * double(k) / double(n - 1));
            }
            for (const double s : positions) {
                Fin f    = proto;
                // On the line through the contact's centre (along the fin), at lateral position s.
                f.origin = c0 + p * (s - c0.dot(p));
                if (complete_fin(layers, st, f, top_z)) {
                    plan.fins.push_back(f);
                    ++rep.auto_fins;
                }
            }
        }
    }

    // Painted spots: a fin through each, along the painted surface's own direction.
    rep.painted = painted.size();
    for (const stabilizers::PaintedSpot &spot : painted) {
        const Vec2d  nxy(spot.normal.x(), spot.normal.y());
        const Vec2d  pos(spot.pos.x(), spot.pos.y());
        // A flat top or bottom has no side to stand a fin beside. A downward one asks for a fin wall under it
        // when the walls are on (D8): the walls plan it, so it is not the fins' to report.
        if (st.downward_to_walls && is_downward_spot(spot) && spot.pos.z() <= part_top + EPSILON) {
            ++rep.painted_to_walls;
            continue;
        }
        if (nxy.norm() < 0.3 || spot.pos.z() > part_top + EPSILON) {
            rep.unreachable.push_back(spot.pos);
            continue;
        }
        const Vec2d d = nxy.normalized();
        // An automatic fin already holds the part there.
        if (std::any_of(plan.fins.begin(), plan.fins.end(), [&](const Fin &a) {
                return ! a.painted && a.dir.dot(d) > 0.9 && std::abs((pos - a.origin).dot(a.perp())) < 0.25 * st.spacing;
            })) {
            ++rep.painted_on_auto;
            continue;
        }
        // A painted fin already stands there, tall enough (one stretch of a stroke straight up the part).
        if (std::any_of(plan.fins.begin(), plan.fins.end(), [&](const Fin &a) {
                return a.painted && a.dir.dot(d) > 0.9 && std::abs((pos - a.origin).dot(a.perp())) < 0.5 * st.thickness + st.line_width &&
                       a.top_z >= spot.pos.z() - 2. - EPSILON;
            })) {
            ++rep.painted_shared;
            continue;
        }
        Fin f;
        f.dir     = d;
        f.origin  = pos - d * PAINTED_INSET;
        f.painted = true;
        f.need_z  = spot.pos.z();
        if (complete_fin(layers, st, f, std::clamp(std::max(top_z, spot.pos.z() + 1.), 0., part_top))) {
            plan.fins.push_back(f);
            ++rep.painted_placed;
        } else
            rep.unreachable.push_back(spot.pos);
    }
    rep.painted_without_paint = st.mode == sfmPainted && painted.empty();

    double top = 0.;
    for (const Fin &f : plan.fins)
        top = std::max(top, f.top_z);
    plan.tine_layers = tine_layers(layers, st, top);
    if (report != nullptr)
        *report = rep;
    return plan;
}

// --- slicer --------------------------------------------------------------------------------------

// The tine of fin `f` on a layer: a single bead along the centre line from inside the fin wall, across
// the opening, `tine_depth` into the part's section. False when the fin has no wall on its centre line
// there, the part is not in front of it, or the opening is wider than a tine bridges.
bool make_tine(const Fin &f, const FinLayer &layer, const ExPolygons &section, const FinSettings &st, Polyline &path,
               ExPolygon &area)
{
    if (layer.islands == nullptr || layer.islands->empty())
        return false;
    const double     w     = st.line_width;
    const double     outer = f.outer_at(layer.print_z);
    const ExPolygons wall  = intersection_ex(section, ExPolygons{ band(f, 0., outer, 0.5 * w) });
    double           wall_min, wall_max;
    if (wall.empty() || ! t_range(f, wall, wall_min, wall_max))
        return false;
    const ExPolygons part = intersection_ex(*layer.islands, ExPolygons{ band(f, 0., wall_min, 0.5 * w) });
    double           part_min, part_max;
    if (part.empty() || ! t_range(f, part, part_min, part_max))
        return false;
    const double span = wall_min - part_max;
    if (span <= 0. || span > st.gap + TINE_MAX_EXTRA_SPAN)
        return false;
    // From the wall's outer loop (half a line in) to tine_depth inside the part.
    const double t_fin  = std::min(wall_min + 0.5 * w, wall_max);
    const double t_part = part_max - st.tine_depth;
    const Vec2d  a = f.at(t_fin), b = f.at(t_part);
    path = Polyline(Point(scaled(a.x()), scaled(a.y())), Point(scaled(b.x()), scaled(b.y())));
    area = band(f, t_part - 0.5 * w, t_fin, 0.5 * w);
    return true;
}

std::vector<ExPolygons> part_clearance(const std::vector<FinLayer> &layers, double gap, bool by_bottom)
{
    const size_t            n = layers.size();
    std::vector<ExPolygons> clip(n);
    for (size_t i = 0; i < n; ++i) {
        ExPolygons part;
        for (size_t j = i; j < n && (j <= i + 1 || (by_bottom ? layers[j].print_z - layers[j].height < layers[i].print_z + gap - EPSILON :
                                                               layers[j].print_z <= layers[i].print_z + gap + EPSILON)); ++j)
            if (layers[j].islands != nullptr)
                expolygons_append(part, *layers[j].islands);
        if (! part.empty())
            clip[i] = offset_ex(union_ex(part), scaled<float>(gap));
    }
    return clip;
}

std::vector<ExPolygons> grown_obstacles(size_t n, const std::vector<ExPolygons> *obstacles, double line_width)
{
    const float             half_w = scaled<float>(0.5 * line_width);
    std::vector<ExPolygons> keep_out(n);
    if (obstacles != nullptr)
        for (size_t i = 0; i < n && i < obstacles->size(); ++i)
            if (! (*obstacles)[i].empty())
                keep_out[i] = offset_ex((*obstacles)[i], half_w);
    return keep_out;
}

void slice_band(const std::vector<FinLayer> &layers, const std::vector<ExPolygons> &clip, const std::vector<ExPolygons> &keep_out,
                double line_width, const std::function<bool(size_t, ExPolygons &)> &band_at,
                const std::function<void(ExPolygons &)> &on_bed, const std::function<void(size_t, ExPolygons &)> &on_layer,
                const std::vector<ExPolygons> *standable)
{
    const size_t n        = layers.size();
    const float  half_w   = scaled<float>(0.5 * line_width);
    const double min_area = sqr(scaled<double>(0.3));
    ExPolygons   prev;
    for (size_t i = 0; i < n; ++i) {
        ExPolygons b;
        if (! band_at(i, b))
            break;
        ExPolygons sec = diff_ex(b, clip[i]);
        if (! keep_out[i].empty())
            sec = diff_ex(sec, keep_out[i]);
        if (i == 0) {
            if (on_bed)
                on_bed(sec);
        } else if (standable == nullptr)
            // Each layer stands on the one below: a fin never grows, so it never hangs over anything.
            sec = intersection_ex(sec, prev);
        else {
            // Or on the part's top a gap below (fin walls, Full).
            ExPolygons base = prev;
            if (i < standable->size() && ! (*standable)[i].empty()) {
                expolygons_append(base, (*standable)[i]);
                if (! prev.empty())
                    base = union_ex(base);
            }
            sec = base.empty() ? ExPolygons() : intersection_ex(sec, base);
        }
        // No slivers thinner than half a line.
        sec = offset2_ex(sec, -0.5f * half_w, 0.5f * half_w);
        sec.erase(std::remove_if(sec.begin(), sec.end(), [min_area](const ExPolygon &e) { return e.area() < min_area; }), sec.end());
        if (sec.empty()) {
            if (standable == nullptr)
                break;
            prev.clear();
            continue;
        }
        on_layer(i, sec);
        prev = std::move(sec);
    }
}

std::vector<FinSlice> slice_fins(const std::vector<FinLayer> &layers, const FinSettings &st, const FinPlan &plan,
                                 const std::vector<ExPolygons> *obstacles, const std::vector<ExPolygons> *blockers,
                                 FinReport *report, const std::function<void()> &throw_if_canceled,
                                 const std::vector<ExPolygons> *clip_in)
{
    const size_t          n = layers.size();
    std::vector<FinSlice> out(n);
    if (plan.fins.empty())
        return out;

    const double w          = st.line_width;

    // What a fin keeps the gap off: the part on its layer and on the layers up to the gap above (the next
    // layer always, or an overhang would print straight onto the fin's top). Computed once per step by the caller.
    std::vector<ExPolygons>        clip_own;
    if (clip_in == nullptr || clip_in->size() != n)
        clip_own = part_clearance(layers, st.gap);
    const std::vector<ExPolygons> &clip     = clip_in != nullptr && clip_in->size() == n ? *clip_in : clip_own;
    const std::vector<ExPolygons> keep_out = grown_obstacles(n, obstacles, w);
    const std::set<size_t> tine_set(plan.tine_layers.begin(), plan.tine_layers.end());

    for (const Fin &f : plan.fins) {
        if (throw_if_canceled)
            throw_if_canceled();
        // A painted support blocker anywhere along the fin removes it.
        if (blockers != nullptr) {
            bool blocked = false;
            for (size_t i = 0; i < n && i < blockers->size() && ! blocked; ++i) {
                if (layers[i].print_z > f.top_z + EPSILON)
                    break;
                if (! (*blockers)[i].empty())
                    blocked = ! intersection_ex((*blockers)[i],
                                                ExPolygons{ band(f, 0., f.reach, f.half_thickness_at(st, layers[i].print_z) + st.gap + w) })
                                    .empty();
            }
            if (blocked) {
                if (report != nullptr)
                    ++report->blocked;
                continue;
            }
        }

        bool       reached = ! f.painted;
        double     outer   = 0.;
        auto band_at = [&](size_t i, ExPolygons &b) {
            const double z = layers[i].print_z;
            if (z > f.top_z + EPSILON)
                return false;
            outer = f.outer_at(z);
            if (outer <= 0.)
                return false;
            b = ExPolygons{ band(f, 0., outer, f.half_thickness_at(st, z)) };
            return true;
        };
        auto on_bed = [&](ExPolygons &sec) {
            // Standing on the bed: only the piece that reaches the fin's outer end (not bits behind the
            // part's contact).
            sec.erase(std::remove_if(sec.begin(), sec.end(),
                                     [&](const ExPolygon &e) {
                                         double tmin, tmax;
                                         return ! t_range(f, ExPolygons{ e }, tmin, tmax) || tmax < outer - w;
                                     }),
                      sec.end());
        };
        auto on_layer = [&](size_t i, ExPolygons &sec) {
            const double z = layers[i].print_z;
            if (i == 0 && report != nullptr)
                ++report->fins_standing;
            if (f.painted && z >= f.need_z - 2. - EPSILON)
                reached = true;

            if (tine_set.count(i)) {
                Polyline  path;
                ExPolygon area;
                if (make_tine(f, layers[i], sec, st, path, area)) {
                    // Never print twice where other support is: leave the tine out instead.
                    if (! keep_out[i].empty() && ! intersection_ex(ExPolygons{ area }, keep_out[i]).empty()) {
                        if (report != nullptr)
                            ++report->tines_skipped;
                    } else {
                        out[i].tines.push_back(std::move(path));
                        out[i].tine_areas.push_back(std::move(area));
                        if (report != nullptr)
                            ++report->tines;
                    }
                }
            }
            expolygons_append(out[i].body, sec);
        };
        slice_band(layers, clip, keep_out, w, band_at, on_bed, on_layer);
        if (! reached && report != nullptr)
            report->unreachable.push_back(Vec3d(f.at(PAINTED_INSET).x(), f.at(PAINTED_INSET).y(), f.need_z));
    }
    for (FinSlice &s : out)
        if (s.body.size() > 1)
            s.body = union_ex(s.body);
    return out;
}

// --- painted spots and the export warning --------------------------------------------------------

std::vector<stabilizers::PaintedSpot> fin_spots_of_patches(const std::vector<stabilizers::PaintedPatch> &patches, double spacing)
{
    std::vector<stabilizers::PaintedSpot> out;
    for (const stabilizers::PaintedPatch &patch : patches) {
        if (patch.empty())
            continue;
        // The patch's long axis: the main axis of its area-weighted triangle centres (3D), and its length there
        // over the triangles' corners.
        double area = 0.;
        Vec3d  mean = Vec3d::Zero();
        for (const stabilizers::PaintedTriangle &t : patch) {
            area += t.area;
            mean += t.area * (t.a + t.b + t.c) / 3.;
        }
        if (area <= 0.)
            continue;
        mean /= area;
        Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
        for (const stabilizers::PaintedTriangle &t : patch) {
            const Vec3d d = (t.a + t.b + t.c) / 3. - mean;
            cov += t.area * d * d.transpose();
        }
        const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> eig(cov);
        Vec3d axis = eig.eigenvectors().col(2);
        // Deterministic sign: bottom up, then +X, then +Y.
        if (axis.z() < -EPSILON || (std::abs(axis.z()) <= EPSILON && (axis.x() < -EPSILON || (std::abs(axis.x()) <= EPSILON && axis.y() < 0.))))
            axis = -axis;
        double smin = std::numeric_limits<double>::max(), smax = std::numeric_limits<double>::lowest();
        for (const stabilizers::PaintedTriangle &t : patch)
            for (const Vec3d *v : { &t.a, &t.b, &t.c }) {
                const double s = (*v - mean).dot(axis);
                smin = std::min(smin, s);
                smax = std::max(smax, s);
            }
        // At least one spot; a stroke longer than the fin spacing one per spacing of its length, each the
        // area-weighted centre and normal of its stretch.
        const double len   = smax - smin;
        const size_t bands = spacing > EPSILON && len > spacing + EPSILON ? size_t(std::ceil(len / spacing - EPSILON)) : 1;
        std::vector<Vec3d>  sum_c(bands, Vec3d::Zero()), sum_n(bands, Vec3d::Zero());
        std::vector<double> sum_a(bands, 0.);
        for (const stabilizers::PaintedTriangle &t : patch) {
            const Vec3d  c = (t.a + t.b + t.c) / 3.;
            const size_t b = bands == 1 ? 0 : std::min(bands - 1, size_t(std::max(0., ((c - mean).dot(axis) - smin) / (len / double(bands)))));
            sum_c[b] += t.area * c;
            sum_n[b] += t.area * t.normal;
            sum_a[b] += t.area;
        }
        for (size_t b = 0; b < bands; ++b)
            if (sum_a[b] > 0.) {
                const double nn = sum_n[b].norm();
                out.push_back({ sum_c[b] / sum_a[b], nn > EPSILON ? Vec3d(sum_n[b] / nn) : Vec3d::Zero() });
            }
    }
    // Deterministic order (as stabilizers::painted_spots): bottom up, then by position.
    std::sort(out.begin(), out.end(), [](const stabilizers::PaintedSpot &a, const stabilizers::PaintedSpot &b) {
        return std::make_tuple(a.pos.z(), a.pos.x(), a.pos.y()) < std::make_tuple(b.pos.z(), b.pos.x(), b.pos.y());
    });
    return out;
}

std::vector<stabilizers::PaintedSpot> painted_fin_spots(const PrintObject &object)
{
    if (object.model_object() == nullptr)
        return {};
    return fin_spots_of_patches(stabilizers::painted_patches(*object.model_object(), object.trafo_centered(), EnforcerBlockerType::SUPPORT_FIN),
                                FinSettings::from_config(object.config(), 0.).spacing);
}

bool is_downward_spot(const stabilizers::PaintedSpot &spot)
{
    return Vec2d(spot.normal.x(), spot.normal.y()).norm() < 0.3 && spot.normal.z() < 0.;
}

void fin_blockers(const PrintObject &object, std::vector<ExPolygons> &volumes, std::vector<ExPolygons> &painted)
{
    const size_t n = object.layers().size();
    volumes.assign(n, ExPolygons());
    painted.assign(n, ExPolygons());
    const std::vector<Polygons> v = object.slice_support_blockers();
    for (size_t i = 0; i < n && i < v.size(); ++i)
        if (! v[i].empty())
            volumes[i] = union_ex(v[i]);
    std::vector<Polygons> p;
    object.project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, p);
    for (size_t i = 0; i < n && i < p.size(); ++i)
        if (! p[i].empty())
            painted[i] = union_ex(p[i]);
}

std::shared_ptr<const FinStepPlan> make_fin_step_plan(const PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    if (! object.has_fins() || object.layers().size() < 2 || object.has_raft())
        return nullptr;
    auto p      = std::make_shared<FinStepPlan>();
    p->layers   = layers_of(object);
    p->settings = settings_of(object);
    p->plan     = plan_fins(p->layers, p->settings, painted_fin_spots(object), &p->report);
    fin_blockers(object, p->volumes, p->painted);
    p->footprint.assign(p->layers.size(), ExPolygons());
    if (p->plan.fins.empty())
        return p;
    p->clip = part_clearance(p->layers, p->settings.gap);
    std::vector<FinSlice> slices = slice_fins(p->layers, p->settings, p->plan, &p->volumes, &p->painted, &p->free_report, throw_if_canceled, &p->clip);
    for (size_t i = 0; i < slices.size() && i < p->footprint.size(); ++i) {
        if (slices[i].body.empty() && slices[i].tine_areas.empty())
            continue;
        ExPolygons f = std::move(slices[i].body);
        expolygons_append(f, slices[i].tine_areas);
        p->footprint[i] = union_ex(f);
    }
    return p;
}

std::vector<ExPolygons> fin_footprints(const PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    const std::shared_ptr<const FinStepPlan> p = object.fin_step_plan(throw_if_canceled);
    return p == nullptr ? std::vector<ExPolygons>(object.layers().size()) : p->footprint;
}

std::vector<std::string> objects_with_live_fins(const Model &model, const DynamicPrintConfig &print_config)
{
    // support_fins and support_fin_walls are enums whose 0 is Off.
    auto on       = [](const ConfigOption *opt) { return opt != nullptr && opt->getInt() != 0; };
    auto resolved = [&print_config, &on](const ModelObject &obj, const char *key) {
        if (const ConfigOption *opt = obj.config.option(key); opt != nullptr)
            return on(opt);
        return on(print_config.option(key));
    };
    std::vector<std::string> out;
    for (const ModelObject *obj : model.objects)
        if (obj != nullptr && (resolved(*obj, "support_fins") || resolved(*obj, "support_fin_walls")))
            out.push_back(obj->name);
    return out;
}

// The fins' (or fin walls') sections into the object's support layers at the object layers' heights, inserting
// support layers where none exist: walls as solid concentric loops, tines as one-bead open paths.
void emit_fin_slices(PrintObject &object, std::vector<FinSlice> &slices)
{
    const size_t n = std::min(slices.size(), object.layers().size());
    const double min_island_area = sqr(scaled<double>(0.2));
    bool         inserted        = false;
    for (size_t i = 0; i < n; ++i) {
        FinSlice &s = slices[i];
        if (s.body.empty() && s.tines.empty())
            continue;
        const Layer &layer = *object.layers()[i];
        // The fins' own extrusions carry the object layer's height, whatever support layer they join.
        const Flow flow = i == 0 ? support_material_1st_layer_flow(&object, float(layer.height)) :
                                   support_material_flow(&object, float(layer.height));
        const float half_w  = 0.5f * float(flow.scaled_width());
        const float spacing = float(flow.scaled_spacing());

        auto *coll = new ExtrusionEntityCollection();
        ExPolygons printed;
        for (ExPolygon &island : s.body) {
            if (island.area() < min_island_area)
                continue;
            // Solid concentric loops, outside in: a fin wall a few lines thick is all wall. A speck too thin
            // for one line (what other support left of a wall) is not printed: it would be a zero-length bead.
            Polygons loop = offset(island, -half_w);
            if (loop.empty())
                continue;
            while (! loop.empty()) {
                Polygons next = offset(loop, -spacing);
                extrusion_entities_append_loops(coll->entities, std::move(loop), erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height());
                loop = std::move(next);
            }
            printed.emplace_back(std::move(island));
        }
        // Tines: one bead each, an open path (a loop would trace the thin footprint twice).
        if (! s.tines.empty()) {
            extrusion_entities_append_paths(coll->entities, std::move(s.tines), erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height());
            expolygons_append(printed, s.tine_areas);
        }
        if (coll->entities.empty()) {
            delete coll;
            continue;
        }
        SupportLayer *sl = support_layer_util::support_layer_at(object, layer, inserted);
        // By construction: a fin layer, tines included, is always the object layer's own height.
        assert(std::abs(sl->print_z - layer.print_z) < EPSILON);
        sl->support_fills.entities.push_back(coll);
        expolygons_append(sl->support_islands, printed);
        if (sl->support_type == stInnerTree)
            expolygons_append(sl->lslices, printed);
    }
    if (inserted)
        support_layer_util::relink_support_layers(object);
}

} // namespace fins

// --- live generation -----------------------------------------------------------------------------

fins::FinReport generate_fin_supports(PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    fins::FinReport report;
    if (! object.has_fins() || object.layers().size() < 2)
        return report;
    // On a raft the fins would stand on the raft, not on the bed, and their tines would no longer be
    // where the planner put them: refuse rather than misplace them.
    if (object.has_raft()) {
        report.refused_raft = true;
        return report;
    }

    // One plan per support step, shared with the displacement and the fin walls.
    const std::shared_ptr<const fins::FinStepPlan> step = object.fin_step_plan(throw_if_canceled);
    if (step == nullptr)
        return report;
    report = step->report;
    const std::vector<fins::FinLayer> &layers = step->layers;
    const fins::FinSettings           &st     = step->settings;
    const fins::FinPlan               &plan   = step->plan;
    if (plan.fins.empty())
        return report;
    throw_if_canceled();

    const size_t n = layers.size();
    // Keep out of: support blocker volumes, and every support layer whose Z range overlaps this object
    // layer's, whatever its print_z. The support generators' support was cut back from the fins already
    // (displace_supports_for_fins), so in practice that is the side stabilizers.
    std::vector<ExPolygons>        obstacles = step->volumes;
    const std::vector<ExPolygons> &blockers  = step->painted;
    for (size_t i = 0; i < n; ++i) {
        const Layer &layer = *object.layers()[i];
        ExPolygons   o     = support_layer_util::support_coverage(object, layer.print_z - layer.height, layer.print_z);
        if (o.empty())
            continue;
        expolygons_append(o, obstacles[i]);
        obstacles[i] = union_ex(o);
    }

    std::vector<fins::FinSlice> slices = fins::slice_fins(layers, st, plan, &obstacles, &blockers, &report, throw_if_canceled, &step->clip);
    // What the other support took: the plan sliced without it (but with the blocker volumes, once per step), so a
    // fin or tine that disappears is never silent.
    {
        const fins::FinReport &free_report = step->free_report;
        report.fins_lost  = free_report.fins_standing > report.fins_standing ? free_report.fins_standing - report.fins_standing : 0;
        report.tines_lost = free_report.tines > report.tines ? free_report.tines - report.tines : 0;
    }

    // How far the fins reach beyond the object's own footprint.
    {
        BoundingBox part_bb, fin_bb;
        for (const Layer *l : object.layers())
            for (const ExPolygon &e : l->lslices)
                part_bb.merge(get_extents(e.contour));
        for (const fins::FinSlice &s : slices)
            for (const ExPolygon &e : s.body)
                fin_bb.merge(get_extents(e.contour));
        if (part_bb.defined && fin_bb.defined)
            report.beyond_footprint = unscaled(std::max<coord_t>({ coord_t(0), part_bb.min.x() - fin_bb.min.x(), part_bb.min.y() - fin_bb.min.y(),
                                                                   fin_bb.max.x() - part_bb.max.x(), fin_bb.max.y() - part_bb.max.y() }));
    }

    fins::emit_fin_slices(object, slices);

    BOOST_LOG_TRIVIAL(debug) << "Support fins: " << plan.fins.size() << " fins (" << report.auto_fins << " auto, " << report.painted_placed
                             << " painted), " << report.tines << " tines, " << report.tines_skipped << " tines skipped, "
                             << report.blocked << " blocked, " << report.unreachable.size() << " unreachable, lean "
                             << report.lean.norm() << " mm";
    return report;
}

// --- fins win the space --------------------------------------------------------------------------

namespace {

// Cuts the extrusions of `entities` (recursively) outside `mask`: an extrusion that does not meet it is
// kept as it is; a path, multi-path or loop that does is split into the open paths left outside it
// (pieces shorter than `min_len` dropped); anything else that meets it is dropped whole.
void fin_cut_entities(ExtrusionEntitiesPtr &entities, const Polygons &mask, const BoundingBox &mask_bb, double min_len, size_t &cut)
{
    ExtrusionEntitiesPtr out;
    out.reserve(entities.size());
    auto keep_pieces = [&](const ExtrusionPath &path) {
        for (Polyline &piece : diff_pl(path.polyline, mask))
            if (piece.length() >= min_len) {
                auto *p     = static_cast<ExtrusionPath *>(path.clone());
                p->polyline = std::move(piece);
                out.push_back(p);
            }
    };
    for (ExtrusionEntity *e : entities) {
        if (auto *coll = dynamic_cast<ExtrusionEntityCollection *>(e)) {
            fin_cut_entities(coll->entities, mask, mask_bb, min_len, cut);
            if (coll->entities.empty())
                delete coll;
            else
                out.push_back(coll);
            continue;
        }
        const Polylines polys = e->as_polylines();
        BoundingBox     bb;
        for (const Polyline &pl : polys)
            bb.merge(get_extents(pl));
        if (! bb.defined || ! bb.overlap(mask_bb) || intersection_pl(polys, mask).empty()) {
            out.push_back(e);
            continue;
        }
        ++cut;
        if (auto *path = dynamic_cast<ExtrusionPath *>(e))
            keep_pieces(*path);
        else if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(e)) {
            for (const ExtrusionPath &p : multi->paths)
                keep_pieces(p);
        } else if (auto *loop = dynamic_cast<ExtrusionLoop *>(e)) {
            for (const ExtrusionPath &p : loop->paths)
                keep_pieces(p);
        }
        delete e;
    }
    entities = std::move(out);
}

void fin_cut_areas(ExPolygons &areas, const Polygons &mask, const BoundingBox &mask_bb)
{
    if (areas.empty() || ! get_extents(areas).overlap(mask_bb) || intersection_ex(areas, mask).empty())
        return;
    areas = diff_ex(areas, mask);
}

} // namespace

size_t displace_supports_for_fins(PrintObject &object, const std::function<void()> &throw_if_canceled, FinDisplaceReport *report)
{
    size_t cut = 0;
    if (report != nullptr)
        *report = FinDisplaceReport();
    if (! (object.has_fins() || object.fin_walls_active()) || object.layers().size() < 2 || object.has_raft() || object.support_layers().empty())
        return cut;
    std::vector<ExPolygons> foot = fins::fin_footprints(object, throw_if_canceled);
    // The overhang fin walls win their space the same way (FinWalls.hpp). Walls off: nothing is added.
    const std::shared_ptr<const fins::WallPlan> walls = object.fin_walls_active() ? object.fin_wall_plan() : nullptr;
    if (walls != nullptr)
        for (size_t i = 0; i < foot.size() && i < walls->footprint.size(); ++i)
            if (! walls->footprint[i].empty()) {
                expolygons_append(foot[i], walls->footprint[i]);
                foot[i] = union_ex(foot[i]);
            }
    if (std::all_of(foot.begin(), foot.end(), [](const ExPolygons &f) { return f.empty(); }))
        return cut;
    // The ceiling the walls hold is a support blocker, but the generators grow their contacts (margins, closing),
    // so support next to a held area can still reach under it: cut it back there too, on the support layers from
    // the ceiling down through its top gap and interface layers.
    const PrintObjectConfig &ocfg       = object.config();
    const double             held_depth = ocfg.support_top_z_distance.value +
                                          double(ocfg.support_interface_top_layers.value + 2) * ocfg.layer_height.value;
    const fins::FinSettings st = fins::settings_of(object);
    // Cut back by the fin gap, plus a line: the support's extrusions end a gap and half a line off the
    // fins, and what remains of the support's islands stays out of the fins' own keep-out (half a line).
    const float  dist    = scaled<float>(st.gap + st.line_width);
    const double min_len = scaled<double>(st.line_width);

    // With fin walls and tree support: count the branches the cut crosses, and the branch sections it leaves with
    // nothing under them (a piece that stood on the layer below's support before the cut and does not after it).
    // The organic generator routes around the walls (TreeModelVolumes), so this is the safety net.
    const bool track = walls != nullptr && report != nullptr && is_tree(ocfg.support_type.value);
    auto coverage_of = [](const SupportLayer &l) {
        ExPolygons c = l.support_islands;
        expolygons_append(c, l.tree_support_areas());
        return c.size() > 1 ? union_ex(c) : c;
    };
    ExPolygons prev_pre, prev_post;
    bool       prev_cut = false;
    auto check_floating = [&](const ExPolygons &post, double z) {
        for (const ExPolygon &e : post)
            if (! intersection_ex(ExPolygons{ e }, prev_pre).empty() && intersection_ex(ExPolygons{ e }, prev_post).empty()) {
                ++report->floating;
                if (report->floating_z < 0.)
                    report->floating_z = z;
            }
    };

    for (SupportLayer *sl : object.support_layers()) {
        throw_if_canceled();
        const double top    = sl->print_z;
        const double bottom = support_layer_util::support_layer_bottom(*sl);
        ExPolygons   f;
        for (size_t i = 0; i < foot.size(); ++i) {
            const Layer &l = *object.layers()[i];
            // Overlapping Z ranges (open: only touching does not count).
            if (foot[i].empty() || l.print_z <= bottom + EPSILON || l.print_z - l.height >= top - EPSILON)
                continue;
            expolygons_append(f, foot[i]);
        }
        ExPolygons held;
        if (walls != nullptr)
            for (size_t i = 0; i < walls->held.size() && i < object.layers().size(); ++i) {
                const Layer &l = *object.layers()[i];
                const double b = l.print_z - l.height;
                if (! walls->held[i].empty() && top <= b + EPSILON && top >= b - held_depth - EPSILON)
                    expolygons_append(held, walls->held[i]);
            }
        if (f.empty() && held.empty()) {
            if (track && prev_cut)
                check_floating(coverage_of(*sl), sl->print_z);
            prev_cut = false;
            continue;
        }
        const size_t cut_before = cut;
        ExPolygons   pre        = track ? coverage_of(*sl) : ExPolygons();
        Polygons mask = f.empty() ? Polygons() : offset(union_ex(f), dist);
        if (! held.empty()) {
            polygons_append(mask, to_polygons(held));
            mask = union_(mask);
        }
        const BoundingBox mask_bb = get_extents(mask);
        fin_cut_entities(sl->support_fills.entities, mask, mask_bb, min_len, cut);
        for (auto &[extruder, coll] : sl->interface_by_extruder)
            fin_cut_entities(coll.entities, mask, mask_bb, min_len, cut);
        fin_cut_areas(sl->support_islands, mask, mask_bb);
        sl->for_each_tree_support_areas([&mask, &mask_bb](ExPolygons &areas) { fin_cut_areas(areas, mask, mask_bb); });
        // A tree layer's outlines, with their boxes when they were kept in step.
        const bool boxed = ! sl->lslices.empty() && sl->lslices_bboxes.size() == sl->lslices.size();
        fin_cut_areas(sl->lslices, mask, mask_bb);
        if (boxed) {
            sl->lslices_bboxes.clear();
            for (const ExPolygon &e : sl->lslices)
                sl->lslices_bboxes.emplace_back(get_extents(e.contour));
        }
        if (track) {
            ExPolygons post = coverage_of(*sl);
            if (prev_cut)
                check_floating(post, sl->print_z);
            report->tree_cut += cut - cut_before;
            prev_cut  = cut > cut_before;
            prev_pre  = std::move(pre);
            prev_post = std::move(post);
        }
    }
    if (report != nullptr)
        report->cut = cut;
    BOOST_LOG_TRIVIAL(debug) << "Support fins: " << cut << " support extrusions cut back from the fins"
                             << (report != nullptr && report->tree_cut > 0 ? ", " + std::to_string(report->tree_cut) + " on tree branches, " +
                                                                                 std::to_string(report->floating) + " branch sections left floating" :
                                                                             std::string());
    return cut;
}

} // namespace Slic3r
