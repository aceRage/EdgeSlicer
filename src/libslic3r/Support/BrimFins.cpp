// Brim fins (see BrimFins.hpp, tests/design_brim_upgrades.md section 2).

#include "BrimFins.hpp"
#include "SupportAnchors.hpp"
#include "SupportLayerAt.hpp"

#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>

namespace Slic3r {
namespace brimfins {

// --- settings ------------------------------------------------------------------------------------------------------

size_t BrimFinSettings::web_beads() const
{
    if (web_width <= line_width + EPSILON)
        return 1;
    return std::max<size_t>(1, size_t(std::lround(web_width / line_width)));
}

double BrimFinSettings::effective_top_radius() const
{
    // The body must reach past where a web starts on the top layer: a web starts half a line inside the body's inner
    // edge, which keeps the gap off the part, and the body needs a line or two of width there to be printed at all.
    const double need_across = gap + 2. * line_width + 0.1;
    const double need        = has_flank_webs() && gap > EPSILON ? std::hypot(flank_offset, need_across) : need_across;
    return std::min(radius, std::max(top_radius, need));
}

BrimFinSettings BrimFinSettings::from_config(const PrintObjectConfig &cfg, double support_line_width)
{
    BrimFinSettings s;
    s.mode          = cfg.brim_fins.value;
    s.line_width    = support_line_width > EPSILON ? support_line_width : 0.42;
    s.radius        = std::clamp(cfg.brim_fin_radius.value, 2., 20.);
    s.height        = std::clamp(cfg.brim_fin_height.value, 0.4, 10.);
    s.gap           = std::clamp(cfg.brim_fin_gap.value, 0., 1.);
    s.web_gap       = std::clamp(cfg.brim_fin_web_gap.value, 0., 0.3);
    s.web_width     = std::clamp(cfg.brim_fin_web_width.value, 0., 2.);
    s.corner_angle  = std::clamp(cfg.brim_fin_corner_angle.value, 0., 180.);
    s.corner_radius = std::clamp(cfg.brim_fin_corner_radius.value, 0., 10.);
    s.count         = std::max(0, cfg.brim_fin_count.value);
    switch (cfg.brim_fin_web_layout.value) {
    case bfwlSide: s.web_layout = WebLayout::Flank; break;
    case bfwlBoth: s.web_layout = WebLayout::Both; break;
    default:       s.web_layout = WebLayout::Bisector; break;
    }
    s.flank_offset  = std::clamp(cfg.brim_fin_web_offset.value, 0.5, 10.);
    return s;
}

BrimFinSettings settings_of(const PrintObject &object)
{
    return BrimFinSettings::from_config(object.config(), support_material_flow(&object).width());
}

// --- corners -------------------------------------------------------------------------------------------------------

namespace {

double cross2(const Vec2d &a, const Vec2d &b) { return a.x() * b.y() - a.y() * b.x(); }

// Outward normal of an edge direction on a counter-clockwise outline.
Vec2d outward(const Vec2d &dir) { return Vec2d(dir.y(), -dir.x()); }

} // namespace

std::vector<Corner> detect_corners(const Polygon &contour, double corner_angle_deg, double corner_radius)
{
    std::vector<Corner> out;
    if (contour.points.size() < 3)
        return out;
    // Counter-clockwise, without duplicate and nearly collinear points (slicing noise).
    Points pts = contour.points;
    if (! contour.is_counter_clockwise())
        std::reverse(pts.begin(), pts.end());
    pts.push_back(pts.front());
    pts = MultiPoint::_douglas_peucker(pts, scaled<double>(0.01));
    if (pts.size() < 4)
        return out;
    pts.pop_back();
    const size_t n = pts.size();

    std::vector<Vec2d>  p(n);
    for (size_t i = 0; i < n; ++i)
        p[i] = unscaled(pts[i]);
    std::vector<Vec2d>  e(n);    // e[i]: from p[i] to p[i + 1]
    std::vector<double> len(n);
    for (size_t i = 0; i < n; ++i) {
        e[i]   = p[(i + 1) % n] - p[i];
        len[i] = e[i].norm();
    }
    std::vector<double> s0(n, 0.);  // outline length up to p[i]
    for (size_t i = 1; i < n; ++i)
        s0[i] = s0[i - 1] + len[i - 1];
    const double total_len = s0[n - 1] + len[n - 1];

    auto prev = [n](size_t i) { return (i + n - 1) % n; };
    auto next = [n](size_t i) { return (i + 1) % n; };

    // A corner sits between two straight sides. A side is an edge longer than any chord of a rounding no rounder than
    // corner_radius (2 r for up to a half turn), so the chords of a rounded corner, or of a finely tessellated curve,
    // are never sides. Between two sides the outline turns by `total` along the edges in between: a corner when it
    // turns far enough (180 - corner_angle) within the arc length a rounding of radius corner_radius takes for that
    // turn. A round outline, or one too small to have sides, has no corner.
    const double side_len  = 2. * corner_radius + 0.1;
    const double threshold = std::max(1. * M_PI / 180., (180. - corner_angle_deg) * M_PI / 180.);
    std::vector<double> turn(n, 0.);  // at p[i], positive: convex on a CCW outline
    for (size_t i = 0; i < n; ++i) {
        const Vec2d &a = e[prev(i)], &b = e[i];
        if (len[prev(i)] > 0. && len[i] > 0.)
            turn[i] = std::atan2(cross2(a, b), a.dot(b));
    }
    // The sides, in outline order: e[i] is a side.
    std::vector<size_t> sides;
    for (size_t i = 0; i < n; ++i)
        if (len[i] >= side_len)
            sides.push_back(i);
    if (sides.empty())
        return out;

    for (size_t k = 0; k < sides.size(); ++k) {
        // The transition from the side e[sides[k]] to the next one, e[b]: vertices a .. b, inner edges a .. b - 1 (none at
        // a sharp corner, where a == b).
        const size_t a     = next(sides[k]);
        const size_t b     = sides[(k + 1) % sides.size()];
        const size_t count = (b + n - a) % n + 1;
        double total = 0., span = 0.;
        for (size_t j = 0, i = a; j < count; ++j, i = next(i)) {
            total += turn[i];
            if (j + 1 < count)
                span += len[i];
        }
        if (total < threshold || span > corner_radius * total * 1.05 + 0.05)
            continue;
        Corner c;
        c.turn    = total;
        c.in_dir  = e[prev(a)] / len[prev(a)];
        c.out_dir = e[b] / len[b];
        // Halfway along the transition: the corner's place along the outline, and the apex of a hairpin whose sides are
        // too near parallel to meet.
        double half = 0.5 * span, s_mid = s0[a];
        Vec2d  mid  = p[a];
        for (size_t j = 0, i = a; j + 1 < count; ++j, i = next(i)) {
            if (half <= len[i]) {
                mid = p[i] + e[i] * (len[i] > 0. ? half / len[i] : 0.);
                s_mid += half;
                break;
            }
            half -= len[i];
            s_mid += len[i];
        }
        c.apex = mid;
        if (count > 1) {
            // Where the sides meet.
            const double d = cross2(c.in_dir, c.out_dir);
            if (std::abs(d) > std::sin(10. * M_PI / 180.)) {
                const double t = cross2(p[b] - p[a], c.out_dir) / d;
                if (t >= 0. && t <= span + 2. * corner_radius + 0.1)
                    c.apex = p[a] + c.in_dir * t;
            }
        }
        const Vec2d bis = c.in_dir - c.out_dir;
        c.bisector      = bis.norm() > 1e-6 ? Vec2d(bis.normalized()) : outward(c.in_dir);
        c.s             = std::fmod(s_mid, total_len);
        out.push_back(c);
    }
    std::sort(out.begin(), out.end(), [](const Corner &a, const Corner &b) { return a.s < b.s; });
    return out;
}

// --- planner -------------------------------------------------------------------------------------------------------

namespace {

std::vector<BrimFinWeb> webs_for(const Corner &c, const BrimFinSettings &st)
{
    std::vector<BrimFinWeb> webs;
    if (st.gap <= EPSILON)
        // The body touches the part: there is no gap to cross.
        return webs;
    if (st.has_tip_web())
        // Into the apex along the bisector (Corner tip, Both).
        webs.push_back({ c.apex, c.bisector, true });
    if (st.has_flank_webs()) {
        // Square to each side, flank_offset back from the apex along it (Side pair, Both).
        webs.push_back({ c.apex - c.in_dir * st.flank_offset, outward(c.in_dir) });
        webs.push_back({ c.apex + c.out_dir * st.flank_offset, outward(c.out_dir) });
    }
    return webs;
}

BrimFinSite corner_site(const Corner &c, double radius, const BrimFinSettings &st)
{
    BrimFinSite site;
    site.centre   = c.apex;
    site.radius   = radius;
    site.bisector = c.bisector;
    site.webs     = webs_for(c, st);
    return site;
}

// One first-layer island's outer contour (counter-clockwise), its corners, and the ones Auto takes (brim_fin_count).
struct IslandCorners
{
    Polygon             contour;
    std::vector<Corner> corners;
    std::vector<size_t> chosen;  // ascending
};

std::vector<IslandCorners> island_corners(const ExPolygons &islands, const BrimFinSettings &st)
{
    std::vector<IslandCorners> out;
    out.reserve(islands.size());
    for (const ExPolygon &island : islands) {
        IslandCorners ic;
        ic.contour = island.contour;
        if (! ic.contour.is_counter_clockwise())
            ic.contour.reverse();
        ic.corners = detect_corners(ic.contour, st.corner_angle, st.corner_radius);
        ic.chosen.resize(ic.corners.size());
        std::iota(ic.chosen.begin(), ic.chosen.end(), 0);
        if (st.count > 0 && ic.corners.size() > size_t(st.count)) {
            // The corner farthest from the island's middle first (it lifts most), the rest spread evenly along the
            // outline from it, never by distance from one centre.
            const Vec2d c0 = unscaled(ic.contour.centroid());
            size_t      far_i = 0;
            for (size_t i = 1; i < ic.corners.size(); ++i)
                if ((ic.corners[i].apex - c0).squaredNorm() > (ic.corners[far_i].apex - c0).squaredNorm() + 1e-6)
                    far_i = i;
            std::vector<anchors::OutlineSpot> spots;
            spots.reserve(ic.corners.size());
            for (const Corner &c : ic.corners)
                spots.push_back({ Point(scaled(c.apex.x()), scaled(c.apex.y())), c.bisector, scaled<double>(c.s) });
            ic.chosen = anchors::outline_pick(spots, double(ic.contour.length()), spots[far_i].p, size_t(st.count), scaled<double>(0.1));
            std::sort(ic.chosen.begin(), ic.chosen.end());
        }
        out.push_back(std::move(ic));
    }
    return out;
}

bool first_layer_ready(const std::vector<fins::FinLayer> &layers)
{
    return ! layers.empty() && layers.front().islands != nullptr && ! layers.front().islands->empty();
}

} // namespace

BrimFinPlan plan_brim_fins(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &st, const std::vector<BrimFinSite> &sites,
                           BrimFinReport *report)
{
    BrimFinPlan   plan;
    BrimFinReport rep;
    // The fins stand on the bed: the first layer must be there.
    if (! st.enabled() || ! first_layer_ready(layers)) {
        if (report != nullptr)
            *report = rep;
        return plan;
    }
    // Painted: the given sites only.
    if (st.mode == bfmAuto)
        for (const IslandCorners &ic : island_corners(*layers.front().islands, st)) {
            rep.corners += ic.corners.size();
            for (size_t i : ic.chosen)
                plan.sites.push_back(corner_site(ic.corners[i], st.radius, st));
        }
    append(plan.sites, sites);
    rep.sites = plan.sites.size();
    if (report != nullptr)
        *report = rep;
    return plan;
}

BrimFinPlan plan_brim_fins_with_points(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &st,
                                       const std::vector<BrimFinPoint> &points, BrimFinReport *report)
{
    if (points.empty() || ! st.enabled() || ! first_layer_ready(layers))
        return plan_brim_fins(layers, st, {}, report);

    BrimFinPlan   plan;
    BrimFinReport rep;
    const std::vector<IslandCorners> islands = island_corners(*layers.front().islands, st);
    if (st.mode == bfmAuto)
        for (const IslandCorners &ic : islands)
            rep.corners += ic.corners.size();

    // Unscaled contours, for the projection.
    std::vector<std::vector<Vec2d>> contours(islands.size());
    for (size_t k = 0; k < islands.size(); ++k)
        for (const Point &p : islands[k].contour.points)
            contours[k].push_back(unscaled(p));

    std::map<std::pair<size_t, size_t>, BrimFinSite> at_corner;  // (island, corner) -> the point's fin there
    std::vector<BrimFinSite>                         on_edge;
    for (const BrimFinPoint &pt : points) {
        const double r = std::clamp(pt.radius, POINT_RADIUS_MIN, POINT_RADIUS_MAX);
        // The nearest place on an outer contour.
        double best = std::numeric_limits<double>::max();
        size_t best_k = 0, best_i = 0;
        double best_t = 0.;
        Vec2d  best_q = Vec2d::Zero();
        for (size_t k = 0; k < contours.size(); ++k) {
            const std::vector<Vec2d> &c = contours[k];
            for (size_t i = 0; i < c.size(); ++i) {
                const Vec2d  a = c[i], e = c[(i + 1) % c.size()] - a;
                const double l2 = e.squaredNorm();
                const double t  = l2 > 0. ? std::clamp((pt.pos - a).dot(e) / l2, 0., 1.) : 0.;
                const Vec2d  q  = a + e * t;
                const double d  = (pt.pos - q).norm();
                if (d < best) {
                    best = d, best_k = k, best_i = i, best_t = t, best_q = q;
                }
            }
        }
        if (contours.empty() || best > r) {
            ++rep.points_skipped;
            continue;
        }
        ++rep.points;
        // A corner near the point: the point takes it over.
        const double snap   = std::min(r, std::max(POINT_SNAP_MIN, POINT_SNAP_SHARE * r));
        const auto  &cs     = islands[best_k].corners;
        size_t       corner = size_t(-1);
        double       cbest  = snap;
        for (size_t j = 0; j < cs.size(); ++j) {
            const double d = (cs[j].apex - pt.pos).norm();
            if (d <= cbest) {
                cbest  = d;
                corner = j;
            }
        }
        if (corner != size_t(-1)) {
            auto it = at_corner.find({ best_k, corner });
            if (it == at_corner.end())
                at_corner.emplace(std::make_pair(best_k, corner), corner_site(cs[corner], r, st));
            else
                it->second.radius = std::max(it->second.radius, r);
            continue;
        }
        // On a side: one web square to the outline where the point projects onto it (at a vertex, square to both sides
        // on average).
        const std::vector<Vec2d> &c  = contours[best_k];
        const size_t              n  = c.size();
        auto edge_normal = [&c, n](size_t i) {
            const Vec2d e = c[(i + 1) % n] - c[i];
            return e.norm() > 0. ? outward(e.normalized()) : Vec2d(1., 0.);
        };
        Vec2d normal = edge_normal(best_i);
        if (best_t <= 0.)
            normal += edge_normal((best_i + n - 1) % n);
        else if (best_t >= 1.)
            normal += edge_normal((best_i + 1) % n);
        normal = normal.norm() > 1e-9 ? Vec2d(normal.normalized()) : edge_normal(best_i);
        auto same = std::find_if(on_edge.begin(), on_edge.end(), [&best_q](const BrimFinSite &s) { return (s.centre - best_q).norm() < POINT_MERGE; });
        if (same != on_edge.end()) {
            same->radius = std::max(same->radius, r);
            continue;
        }
        BrimFinSite site;
        site.centre   = best_q;
        site.radius   = r;
        site.bisector = normal;
        if (st.gap > EPSILON)
            site.webs.push_back({ best_q, normal });
        on_edge.push_back(std::move(site));
    }

    // Corners in outline order, each either the point's fin or (Auto) the automatic one; then the fins on the sides.
    for (size_t k = 0; k < islands.size(); ++k) {
        const IslandCorners &ic = islands[k];
        for (size_t j = 0; j < ic.corners.size(); ++j) {
            auto it = at_corner.find({ k, j });
            if (it != at_corner.end())
                plan.sites.push_back(it->second);
            else if (st.mode == bfmAuto && std::binary_search(ic.chosen.begin(), ic.chosen.end(), j))
                plan.sites.push_back(corner_site(ic.corners[j], st.radius, st));
        }
    }
    append(plan.sites, std::move(on_edge));
    rep.sites = plan.sites.size();
    if (report != nullptr)
        *report = rep;
    return plan;
}

std::vector<BrimFinPoint> brim_fin_points_of(const PrintObject &object)
{
    std::vector<BrimFinPoint> out;
    const ModelObject        *mo = object.model_object();
    if (mo == nullptr || mo->brim_points.empty() || mo->instances.empty())
        return out;
    // As make_brim_ears (Brim.cpp): the first instance's transformation without its offset, then the object's centring.
    const Geometry::Transformation &trsf       = mo->instances.front()->get_transformation();
    Transform3d                     model_trsf = trsf.get_matrix_no_offset();
    const Point                    &co         = object.center_offset();
    model_trsf = model_trsf.pretranslate(Vec3d(-unscale<double>(co.x()), -unscale<double>(co.y()), 0));
    for (BrimPoint pt : mo->brim_points) {
        if (pt.transform(trsf.get_matrix()).z() > 0)
            continue;
        const Vec3f p = pt.transform(model_trsf);
        out.push_back({ Vec2d(double(p.x()), double(p.y())), double(pt.head_front_radius) });
    }
    return out;
}

BrimFinPlan plan_brim_fins_of(const PrintObject &object, const std::vector<fins::FinLayer> &layers, const BrimFinSettings &settings,
                              BrimFinReport *report)
{
    return plan_brim_fins_with_points(layers, settings, brim_fin_points_of(object), report);
}

// --- slicer --------------------------------------------------------------------------------------------------------

namespace {

// How far behind its anchor a web ray starts: back, but never past the part's far side. On a part thinner than back
// (a rib, a bar's narrow end) the fin's own disc wraps round behind the part, and a ray starting there meets the fin
// body before the part, so the web would be refused. The run is measured on the layer's part along -dir from the
// anchor, in 0.05 mm steps; with no part behind the anchor the full back is kept.
double ray_start_back(const ExPolygons *islands, const Vec2d &anchor, const Vec2d &dir, double back)
{
    if (islands == nullptr || islands->empty())
        return back;
    const double step   = 0.05;
    double       inside = -1.;
    for (double s = step; s <= back + EPSILON; s += step) {
        const Vec2d p = anchor - dir * s;
        const Point pt(scaled(p.x()), scaled(p.y()));
        if (std::any_of(islands->begin(), islands->end(), [&pt](const ExPolygon &e) { return e.contains(pt); }))
            inside = s;
        else if (inside > 0.)
            break;
    }
    return inside > 0. ? std::min(back, inside) : back;
}

// How far a web's anchor lies inside the part along dir (0 when the anchor is on or outside the outline): the
// distance to where the web ray leaves the part. A hairpin corner's flank anchors sit on the part's middle line.
double anchor_depth(const ExPolygons *islands, const Vec2d &anchor, const Vec2d &dir, double max)
{
    if (islands == nullptr || islands->empty())
        return 0.;
    const double step  = 0.05;
    double       depth = 0.;
    for (double s = step; s <= max + EPSILON; s += step) {
        const Vec2d p = anchor + dir * s;
        const Point pt(scaled(p.x()), scaled(p.y()));
        if (! std::any_of(islands->begin(), islands->end(), [&pt](const ExPolygon &e) { return e.contains(pt); }))
            break;
        depth = s;
    }
    return depth;
}

// A tip web's fin gap on its centre line: how far past the anchor the ray (started `back` behind it) runs in the part's
// clearance `clip` before it first leaves it, mm (0 when it is never inside). At a corner the clearance is mitred, so
// this is gap / sin(half the corner angle), up to 3 x gap at an acute corner, where the side webs see the gap itself.
double tip_clearance(const ExPolygons &clip, const Vec2d &anchor, const Vec2d &dir, double back, double max)
{
    const double step = 0.01;
    double       last = 0.;
    bool         was  = false;
    for (double s = -back; s <= max + EPSILON; s += step) {
        const Vec2d p = anchor + dir * s;
        const Point pt(scaled(p.x()), scaled(p.y()));
        if (std::any_of(clip.begin(), clip.end(), [&pt](const ExPolygon &e) { return e.contains(pt); })) {
            last = s;
            was  = true;
        } else if (was)
            break;
    }
    return was ? std::max(0., last) : 0.;
}

// The band from t0 to t1 along a web's centre line, `half` to either side of it (fins::band, which is Fins.cpp's own).
ExPolygon web_band(const fins::Fin &f, double t0, double t1, double half)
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

bool web_t_range(const fins::Fin &f, const ExPolygons &expolys, double &tmin, double &tmax)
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

// A tip web on a layer: fins::make_tine, but the body and the part are found on the web's centre line alone. A band a
// bead wide meets the body's sides beside an acute corner's apex (they run down both sides of the wedge, gap / cos of
// half the angle off the centre line), before the body on the centre line, and the tine would be refused or start
// short of the body. `max_span` is the widest opening it crosses (the tip's clearance plus WEB_MAX_EXTRA_SPAN).
bool make_tip_web(const fins::Fin &f, const fins::FinLayer &layer, const ExPolygons &section, double line_width, double tine_depth,
                  double max_span, Polyline &path, ExPolygon &area)
{
    if (layer.islands == nullptr || layer.islands->empty())
        return false;
    const double     thin = 0.02;
    const ExPolygons wall = intersection_ex(section, ExPolygons{ web_band(f, 0., f.reach, thin) });
    double           wall_min, wall_max;
    if (wall.empty() || ! web_t_range(f, wall, wall_min, wall_max))
        return false;
    const ExPolygons part = intersection_ex(*layer.islands, ExPolygons{ web_band(f, 0., wall_min, thin) });
    double           part_min, part_max;
    if (part.empty() || ! web_t_range(f, part, part_min, part_max))
        return false;
    const double span = wall_min - part_max;
    if (span <= 0. || span > max_span)
        return false;
    const double t_fin  = std::min(wall_min + 0.5 * line_width, wall_max);
    const double t_part = part_max - tine_depth;
    const Vec2d  a = f.at(t_fin), b = f.at(t_part);
    path = Polyline(Point(scaled(a.x()), scaled(a.y())), Point(scaled(b.x()), scaled(b.y())));
    area = web_band(f, t_part - 0.5 * line_width, t_fin, 0.5 * line_width);
    return true;
}

Polygon circle(const Vec2d &c, double r)
{
    // Fine enough that the inscribed polygon loses under 10 um on a 6 mm disc.
    const size_t segments = std::clamp<size_t>(size_t(std::ceil(2. * M_PI * r / 0.5)), 32, 256);
    Polygon      poly;
    poly.points.reserve(segments);
    for (size_t i = 0; i < segments; ++i) {
        const double a = 2. * M_PI * double(i) / double(segments);
        poly.points.emplace_back(scaled(c.x() + r * std::cos(a)), scaled(c.y() + r * std::sin(a)));
    }
    return poly;
}

double area_mm2(const ExPolygons &e)
{
    double a = 0.;
    for (const ExPolygon &x : e)
        a += x.area();
    return unscaled(unscaled(a));
}

// Fins whose feet overlap are sliced as one body (design 2.4: they merge, webs kept).
std::vector<std::vector<size_t>> groups_of(const std::vector<BrimFinSite> &sites)
{
    std::vector<size_t> parent(sites.size());
    std::iota(parent.begin(), parent.end(), 0);
    std::function<size_t(size_t)> find = [&](size_t i) { return parent[i] == i ? i : parent[i] = find(parent[i]); };
    for (size_t i = 0; i < sites.size(); ++i)
        for (size_t j = i + 1; j < sites.size(); ++j)
            if ((sites[i].centre - sites[j].centre).norm() < sites[i].radius + sites[j].radius)
                parent[find(j)] = find(i);
    std::vector<std::vector<size_t>> out;
    std::vector<size_t>              index(sites.size(), size_t(-1));
    for (size_t i = 0; i < sites.size(); ++i) {
        const size_t r = find(i);
        if (index[r] == size_t(-1)) {
            index[r] = out.size();
            out.emplace_back();
        }
        out[index[r]].push_back(i);
    }
    return out;
}

} // namespace

std::vector<fins::FinSlice> brim_fin_slices(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &st, const BrimFinPlan &plan,
                                            const std::vector<ExPolygons> *obstacles, BrimFinReport *report,
                                            const std::function<void()> &throw_if_canceled)
{
    const size_t                n = layers.size();
    std::vector<fins::FinSlice> out(n);
    if (plan.sites.empty() || n == 0 || layers.front().islands == nullptr || layers.front().islands->empty())
        return out;
    const double w = st.line_width;

    // The fin's layers: from the bed up to brim_fin_height (the first layer always).
    size_t nf = 0;
    while (nf < n && (nf == 0 || layers[nf].print_z <= st.height + EPSILON))
        ++nf;
    const double top_bottom = layers[nf - 1].print_z - layers[nf - 1].height;
    const double r_top      = st.effective_top_radius();
    const std::vector<ExPolygons> clip = fins::part_clearance(layers, st.gap);
    const double                  back = 1. + st.corner_radius;
    // A site's top radius also covers its own webs: the body reaches gap + 2 lines + 0.1 past each web's anchor. On a
    // square corner that is r_top already; on a narrow end (a hairpin corner) the anchors sit half the part's width off
    // the apex, and without this the top layers would have no body to start the webs from. A tip web's gap is the
    // clearance on its centre line (tip_clearance), wider than the gap at a corner: the body reaches 2 lines + 0.1
    // past that, and the web may cross it (tip_span, per site and web).
    const double                     need_across = st.gap + 2. * w + 0.1;
    std::vector<double>              site_top(plan.sites.size(), r_top);
    std::vector<std::vector<double>> tip_span(plan.sites.size());
    if (st.gap > EPSILON)
        for (size_t k = 0; k < plan.sites.size(); ++k) {
            tip_span[k].assign(plan.sites[k].webs.size(), 0.);
            for (size_t j = 0; j < plan.sites[k].webs.size(); ++j) {
                const BrimFinWeb &web   = plan.sites[k].webs[j];
                const double      depth = anchor_depth(layers.front().islands, web.anchor, web.dir, 2. * plan.sites[k].radius);
                site_top[k] = std::max(site_top[k], (web.anchor + web.dir * (depth + need_across) - plan.sites[k].centre).norm());
                if (web.tip) {
                    const double tip = tip_clearance(clip.front(), web.anchor, web.dir, back, 2. * plan.sites[k].radius);
                    site_top[k]      = std::max(site_top[k], (web.anchor + web.dir * (tip + 2. * w + 0.1) - plan.sites[k].centre).norm());
                    tip_span[k][j]   = std::max(st.gap, tip) + WEB_MAX_EXTRA_SPAN;
                }
            }
        }
    auto radius_at = [&](const BrimFinSite &site, size_t i) {
        const double rt = std::min(site.radius, site_top[size_t(&site - plan.sites.data())]);
        const double zb = layers[i].print_z - layers[i].height;
        const double t  = top_bottom > EPSILON ? std::clamp(zb / top_bottom, 0., 1.) : 0.;
        return site.radius - (site.radius - rt) * t;
    };

    // The part's first-layer outlines with their holes filled: a foot never fills a hole or a slot it reaches into.
    ExPolygons filled0;
    for (const ExPolygon &e : *layers.front().islands)
        filled0.emplace_back(e.contour);
    filled0 = union_ex(filled0);

    const std::vector<ExPolygons> keep_out = fins::grown_obstacles(n, obstacles, w);

    // A web is a fin-style tine: from half a line inside the body, across the gap, to the part's outline on that layer
    // (or web_gap short of it, or web_penetration into it), never wider than the gap plus WEB_MAX_EXTRA_SPAN.
    fins::FinSettings tine_st;
    tine_st.line_width = w;
    tine_st.gap        = st.gap;
    tine_st.tine_depth = st.web_gap > EPSILON ? -st.web_gap : st.web_penetration;
    const size_t beads = st.web_beads();

    for (const std::vector<size_t> &group : groups_of(plan.sites)) {
        if (throw_if_canceled)
            throw_if_canceled();
        auto band_at = [&](size_t i, ExPolygons &b) {
            if (i >= nf)
                return false;
            Polygons discs;
            for (size_t k : group)
                discs.push_back(circle(plan.sites[k].centre, radius_at(plan.sites[k], i)));
            b = diff_ex(union_(discs), filled0);
            return true;
        };
        // The foot with nothing else in the way, to see how much other support takes.
        double free_foot = 0.;
        {
            ExPolygons b;
            band_at(0, b);
            free_foot = area_mm2(diff_ex(b, clip[0]));
        }
        bool dropped = false;
        auto on_bed  = [&](ExPolygons &sec) {
            if (free_foot <= EPSILON || area_mm2(sec) < MIN_FOOT_SHARE * free_foot) {
                sec.clear();
                dropped = true;
            }
        };
        std::vector<ExPolygons> sections(n);
        auto on_layer = [&](size_t i, ExPolygons &sec) { sections[i] = sec; };
        fins::slice_band(layers, clip, keep_out, w, band_at, on_bed, on_layer);
        if (dropped || sections.front().empty()) {
            if (report != nullptr)
                report->fins_dropped += group.size();
            continue;
        }
        if (report != nullptr)
            report->fins_standing += group.size();

        for (size_t i = 0; i < nf; ++i) {
            if (sections[i].empty())
                break;
            expolygons_append(out[i].body, sections[i]);
            for (size_t k : group)
                for (size_t wi = 0; wi < plan.sites[k].webs.size(); ++wi) {
                    const BrimFinWeb &web      = plan.sites[k].webs[wi];
                    const double web_back = ray_start_back(layers[i].islands, web.anchor, web.dir, back);
                    for (size_t j = 0; j < beads; ++j) {
                        fins::Fin f;
                        f.dir          = web.dir;
                        const double o = (double(j) - 0.5 * double(beads - 1)) * w;
                        f.origin       = web.anchor - web.dir * web_back + f.perp() * o;
                        // Straight up to any height: the body, not the fin's outline, limits the web.
                        f.reach = f.edge = web_back + 2. * plan.sites[k].radius + 1.;
                        f.top_z          = std::numeric_limits<double>::max() / 4.;
                        Polyline  path;
                        ExPolygon area;
                        const bool made = web.tip ? make_tip_web(f, layers[i], sections[i], w, tine_st.tine_depth, tip_span[k][wi], path, area) :
                                                    fins::make_tine(f, layers[i], sections[i], tine_st, path, area);
                        if (! made ||
                            (! keep_out[i].empty() && ! intersection_ex(ExPolygons{ area }, keep_out[i]).empty())) {
                            if (report != nullptr)
                                ++report->webs_skipped;
                            continue;
                        }
                        out[i].tines.push_back(std::move(path));
                        out[i].tine_areas.push_back(std::move(area));
                        if (report != nullptr)
                            ++report->webs;
                    }
                }
        }
    }
    for (fins::FinSlice &s : out)
        if (s.body.size() > 1)
            s.body = union_ex(s.body);
    return out;
}

// --- export warning ------------------------------------------------------------------------------------------------

std::vector<std::string> objects_with_live_brim_fins(const Model &model, const DynamicPrintConfig &print_config)
{
    auto on = [](const ConfigOption *opt) { return opt != nullptr && opt->getInt() != 0; };
    std::vector<std::string> out;
    for (const ModelObject *obj : model.objects) {
        if (obj == nullptr)
            continue;
        const ConfigOption *own = obj->config.option("brim_fins");
        if (own != nullptr ? on(own) : on(print_config.option("brim_fins")))
            out.push_back(obj->name);
    }
    return out;
}

} // namespace brimfins

// --- live generation -----------------------------------------------------------------------------------------------

brimfins::BrimFinReport generate_brim_fins(PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    brimfins::BrimFinReport report;
    if (! object.has_brim_fins() || object.layers().empty())
        return report;
    // On a raft the fins would stand on the raft, and there is no brim either (has_brim() is false with a raft).
    if (object.has_raft()) {
        report.refused_raft = true;
        return report;
    }
    const std::vector<fins::FinLayer> layers = fins::layers_of(object);
    const brimfins::BrimFinSettings   st     = brimfins::settings_of(object);
    // Auto: the corners plus the Brim Ears points; Painted: the points only (BF-2).
    const brimfins::BrimFinPlan       plan   = brimfins::plan_brim_fins_of(object, layers, st, &report);
    if (report.points_skipped > 0)
        // The Brim Ears gizmo already marks points off the outline as invalid ears.
        BOOST_LOG_TRIVIAL(info) << "Brim fins: " << report.points_skipped << " Brim Ears point(s) farther from the outline than their radius, no fin";
    if (plan.sites.empty())
        return report;
    throw_if_canceled();

    // Keep out of everything else (D12): the support the generators made, the other add-ons, and support blockers.
    const size_t            n = layers.size();
    std::vector<ExPolygons> obstacles(n), painted;
    fins::fin_blockers(object, obstacles, painted);
    for (size_t i = 0; i < n; ++i) {
        const Layer &layer = *object.layers()[i];
        ExPolygons   o     = support_layer_util::support_coverage(object, layer.print_z - layer.height, layer.print_z);
        if (i < painted.size())
            expolygons_append(o, painted[i]);
        if (o.empty())
            continue;
        expolygons_append(o, obstacles[i]);
        obstacles[i] = union_ex(o);
    }

    std::vector<fins::FinSlice> slices = brimfins::brim_fin_slices(layers, st, plan, &obstacles, &report, throw_if_canceled);

    // The first layer's footprint, for the brim step's neighbour check, and how far the fins reach beyond the object.
    if (! slices.empty()) {
        ExPolygons foot = slices.front().body;
        expolygons_append(foot, slices.front().tine_areas);
        report.foot = union_ex(foot);
        BoundingBox part_bb, fin_bb;
        for (const ExPolygon &e : object.layers().front()->lslices)
            part_bb.merge(get_extents(e.contour));
        for (const ExPolygon &e : report.foot)
            fin_bb.merge(get_extents(e.contour));
        if (part_bb.defined && fin_bb.defined)
            report.beyond_footprint = unscaled(std::max<coord_t>({ coord_t(0), part_bb.min.x() - fin_bb.min.x(), part_bb.min.y() - fin_bb.min.y(),
                                                                   fin_bb.max.x() - part_bb.max.x(), fin_bb.max.y() - part_bb.max.y() }));
    }

    fins::emit_fin_slices(object, slices);

    BOOST_LOG_TRIVIAL(debug) << "Brim fins: " << report.corners << " corners, " << report.sites << " fins planned, " << report.fins_standing
                             << " standing, " << report.fins_dropped << " dropped, " << report.webs << " web beads, "
                             << report.webs_skipped << " web beads skipped";
    return report;
}

} // namespace Slic3r
