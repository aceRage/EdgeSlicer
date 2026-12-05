#include "SupportAnchors.hpp"

#include "SupportCommon.hpp"
#include "SupportLayerAt.hpp"
#include "SupportParameters.hpp"
#include "Stabilizers.hpp"

#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Flow.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"
#include "../TriangleSelector.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <limits>
#include <optional>

namespace Slic3r {
namespace anchors {

// --- pure helpers --------------------------------------------------------------------------------------------------

std::vector<size_t> farthest_point_pick(const Points &points, const std::vector<size_t> &layers, size_t primary,
                                        size_t count, double spacing, const std::function<bool(size_t)> &accept)
{
    std::vector<size_t> chosen;
    if (primary >= points.size() || count == 0)
        return chosen;
    chosen.push_back(primary);
    // Distance of every point to its nearest chosen point; -1 marks a point turned down by `accept`.
    std::vector<double> dist(points.size());
    for (size_t i = 0; i < points.size(); ++ i)
        dist[i] = (points[i] - points[primary]).cast<double>().norm();
    const double tie = scaled<double>(0.01);
    while (chosen.size() < count) {
        size_t best = size_t(-1);
        for (size_t i = 0; i < points.size(); ++ i) {
            if (dist[i] <= 0.)
                continue;
            if (best == size_t(-1) || dist[i] > dist[best] + tie) {
                best = i;
            } else if (dist[i] > dist[best] - tie) {
                // A tie: the primary's own layer first, then the lower index (already `best`).
                if (layers[i] == layers[primary] && layers[best] != layers[primary])
                    best = i;
            }
        }
        if (best == size_t(-1) || dist[best] < spacing)
            break;
        if (accept && ! accept(best)) {
            dist[best] = -1.;
            continue;
        }
        chosen.push_back(best);
        for (size_t i = 0; i < points.size(); ++ i)
            if (dist[i] > 0.)
                dist[i] = std::min(dist[i], (points[i] - points[best]).cast<double>().norm());
    }
    return chosen;
}

std::vector<OutlineSpot> outline_spots(const Polygon &contour, double step)
{
    std::vector<OutlineSpot> out;
    const size_t n = contour.points.size();
    if (n < 3 || step <= 0.)
        return out;
    // Outward normal of an edge e: (e.y, -e.x) on a counter-clockwise outline, the opposite on a clockwise one.
    const double sign = contour.is_counter_clockwise() ? 1. : -1.;
    double       s0   = 0.;          // outline length before the current edge
    double       next = 0.5 * step;  // where the next spot falls
    for (size_t i = 0; i < n; ++ i) {
        const Vec2d  a   = contour.points[i].cast<double>();
        const Vec2d  b   = contour.points[(i + 1) % n].cast<double>();
        const Vec2d  e   = b - a;
        const double len = e.norm();
        if (len <= 0.)
            continue;
        const Vec2d normal = Vec2d(e.y(), - e.x()) * (sign / len);
        for (; next < s0 + len; next += step)
            out.push_back({ (a + e * ((next - s0) / len)).cast<coord_t>(), normal, next });
        s0 += len;
    }
    return out;
}

std::vector<size_t> outline_pick(const std::vector<OutlineSpot> &spots, double length, const Point &target, size_t count,
                                 double spacing, const std::function<bool(size_t)> &accept)
{
    std::vector<size_t> chosen;
    if (spots.empty() || count == 0)
        return chosen;
    // -1 marks a spot turned down by `accept`.
    std::vector<double> dist(spots.size(), 0.);
    // The first: the spot nearest the target that takes a tine.
    std::vector<size_t> order(spots.size());
    for (size_t i = 0; i < order.size(); ++ i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return (spots[a].p - target).cast<double>().squaredNorm() < (spots[b].p - target).cast<double>().squaredNorm();
    });
    for (size_t k : order) {
        if (! accept || accept(k)) {
            chosen.push_back(k);
            break;
        }
        dist[k] = -1.;
    }
    if (chosen.empty())
        return chosen;
    auto along = [length](double a, double b) {
        const double d = std::abs(a - b);
        return length > 0. ? std::min(d, length - d) : d;
    };
    // As many as fit at the spacing round the outline, at most the count, in even slots from the first: each slot
    // takes the spot nearest it (within half a slot) that keeps the spacing to those chosen and takes a tine.
    const size_t n        = length > 0. ? std::min(count, std::max<size_t>(1, size_t(length / spacing + 1e-9))) : 1;
    const double interval = length / double(n);
    auto keeps_spacing = [&](size_t i) {
        for (size_t c : chosen)
            if (along(spots[i].s, spots[c].s) < spacing)
                return false;
        return true;
    };
    for (size_t k = 1; k < n; ++ k) {
        const double slot = std::fmod(spots[chosen.front()].s + double(k) * interval, length);
        std::vector<size_t> cands;
        for (size_t i = 0; i < spots.size(); ++ i)
            if (dist[i] >= 0. && along(spots[i].s, slot) < 0.5 * interval)
                cands.push_back(i);
        std::stable_sort(cands.begin(), cands.end(), [&](size_t a, size_t b) { return along(spots[a].s, slot) < along(spots[b].s, slot); });
        for (size_t i : cands) {
            if (! keeps_spacing(i))
                continue;
            if (! accept || accept(i)) {
                chosen.push_back(i);
                break;
            }
            dist[i] = -1.;
        }
    }
    // Slots no spot could fill (no support beside that stretch): the rest by farthest-point sampling along the outline.
    for (size_t i = 0; i < spots.size(); ++ i)
        if (dist[i] >= 0.) {
            dist[i] = std::numeric_limits<double>::max();
            for (size_t c : chosen)
                dist[i] = std::min(dist[i], along(spots[i].s, spots[c].s));
        }
    while (chosen.size() < n) {
        size_t best = size_t(-1);
        for (size_t i = 0; i < spots.size(); ++ i)
            if (dist[i] > 0. && (best == size_t(-1) || dist[i] > dist[best]))
                best = i;
        if (best == size_t(-1) || dist[best] < spacing)
            break;
        if (accept && ! accept(best)) {
            dist[best] = -1.;
            continue;
        }
        chosen.push_back(best);
        for (size_t i = 0; i < spots.size(); ++ i)
            if (dist[i] > 0.)
                dist[i] = std::min(dist[i], along(spots[i].s, spots[best].s));
    }
    return chosen;
}

Point deepest_point(const ExPolygon &island)
{
    const BoundingBox bb = get_extents(island);
    double     lo = 0., hi = 0.5 * double(std::max(bb.size().x(), bb.size().y()));
    ExPolygons best { island };
    for (int i = 0; i < 24 && hi - lo > scaled<double>(0.002); ++ i) {
        const double mid = 0.5 * (lo + hi);
        ExPolygons   o   = offset_ex(island, -float(mid));
        if (o.empty())
            hi = mid;
        else {
            lo   = mid;
            best = std::move(o);
        }
    }
    const ExPolygon &core = *std::max_element(best.begin(), best.end(),
                                              [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
    const Point c = get_extents(core).center();
    if (core.contains(c))
        return c;
    const Point centroid = core.contour.centroid();
    return core.contains(centroid) ? centroid : core.contour.points.front();
}

double extruded_volume(const ExtrusionEntitiesPtr &entities)
{
    double v = 0.;
    for (const ExtrusionEntity *ee : entities)
        v += ee->total_volume();
    return v;
}

void tine_extrusions(const ExPolygons &area, const Flow &flow, ExtrusionEntitiesPtr &out)
{
    const float  half_w  = 0.5f * float(flow.scaled_width());
    const float  spacing = float(flow.scaled_spacing());
    const double h       = flow.height();
    for (const ExPolygon &piece : area) {
        const double piece_area = unscaled<double>(unscaled<double>(piece.area()));
        if (piece_area < 0.01)
            continue;
        // Concentric loops from the outside in, the fins' wall pattern.
        Polygons loops;
        for (Polygons loop = offset(piece, -half_w); ! loop.empty();) {
            Polygons next = offset(loop, -spacing);
            append(loops, std::move(loop));
            loop = std::move(next);
        }
        // A loop too short to print as one (its centreline under ANCHOR_MIN_LOOP_LENGTH) goes: what it would have
        // laid is the dot below.
        loops.erase(std::remove_if(loops.begin(), loops.end(),
                                   [](const Polygon &p) { return unscaled<double>(p.length()) < ANCHOR_MIN_LOOP_LENGTH; }),
                    loops.end());
        ExtrusionEntitiesPtr ents;
        if (! loops.empty()) {
            extrusion_entities_append_loops(ents, std::move(loops), erSupportMaterialInterface, flow.mm3_per_mm(), flow.width(), flow.height());
        } else {
            // Under one loop: one stroke through the piece's middle along its longer side, of the piece's length less a
            // line width (the bead's round ends cover that), at least ANCHOR_MIN_STROKE.
            const BoundingBox bb  = get_extents(piece);
            const Point       c   = deepest_point(piece);
            const bool        hor = bb.size().x() >= bb.size().y();
            const double      len = std::max(scaled<double>(ANCHOR_MIN_STROKE),
                                             double(hor ? bb.size().x() : bb.size().y()) - double(flow.scaled_width()));
            const Point       d   = hor ? Point(coord_t(0.5 * len), 0) : Point(0, coord_t(0.5 * len));
            Polylines         stroke { Polyline(Point(c.x() - d.x(), c.y() - d.y()), Point(c.x() + d.x(), c.y() + d.y())) };
            extrusion_entities_append_paths(ents, std::move(stroke), erSupportMaterialInterface, flow.mm3_per_mm(), flow.width(), flow.height());
        }
        // A dot (one loop or one stroke) lays the slab's volume: a tip of 0.8 mm with a 0.42 mm line is one loop of
        // 0.38 mm centreline, about 1.2 mm long, which by its nominal flow lays 0.09 mm3 of the disc's 0.10.
        if (ents.size() == 1) {
            const double len = ents.front()->total_volume() / flow.mm3_per_mm();
            if (len > 0.) {
                const double target = piece_area * h / len;
                const double mm3    = std::clamp(target, 0.8 * flow.mm3_per_mm(), 1.25 * flow.mm3_per_mm());
                if (auto *loop = dynamic_cast<ExtrusionLoop*>(ents.front()))
                    for (ExtrusionPath &p : loop->paths)
                        p.mm3_per_mm = mm3;
                else if (auto *path = dynamic_cast<ExtrusionPath*>(ents.front()))
                    path->mm3_per_mm = mm3;
            }
        }
        append(out, std::move(ents));
    }
}

// --- sites -----------------------------------------------------------------------------------------------------------

static double slices_area(const Layer &layer) { return unscaled<double>(unscaled<double>(area(layer.lslices))); }

SiteKind auto_site_kind(const PrintObject &object)
{
    const auto layers = object.layers();
    if (layers.empty())
        return SiteKind::None;
    if (object.floating_gap().has_value())
        return SiteKind::Floating;
    // A point or a sliver on the bed (D3 b): under 25 mm2 and under 10 % of the object's largest slice. An empty first
    // layer of an object resting on the bed (a sphere's pole) is the extreme case.
    size_t first = 0;
    while (first < layers.size() && layers[first]->lslices.empty())
        ++ first;
    if (first == layers.size())
        return SiteKind::None;
    const double contact = first == 0 ? slices_area(*layers.front()) : 0.;
    double       largest = 0.;
    for (const Layer *l : layers)
        largest = std::max(largest, slices_area(*l));
    return contact < ANCHOR_MIN_BED_CONTACT && contact < ANCHOR_MIN_BED_SHARE * largest ? SiteKind::Contact : SiteKind::None;
}

namespace {

// Lazily computed support coverage per object layer Z range.
class CoverageCache
{
public:
    explicit CoverageCache(const PrintObject &object) : m_object(object), m_cov(object.layers().size()) {}
    const ExPolygons &at(size_t idx)
    {
        if (! m_cov[idx]) {
            const Layer &l = *m_object.layers()[idx];
            m_cov[idx]     = support_layer_util::support_coverage(m_object, l.bottom_z(), l.print_z);
        }
        return *m_cov[idx];
    }
    bool contains(size_t idx, const Point &p)
    {
        for (const ExPolygon &e : this->at(idx))
            if (e.contains(p))
                return true;
        return false;
    }

private:
    const PrintObject                      &m_object;
    std::vector<std::optional<ExPolygons>>  m_cov;
};

// The top slab layer for a tine holding up object layer `base`: `gap_layers` object layers below base - 1.
std::optional<size_t> top_slab_layer(size_t base, size_t gap_layers)
{
    if (base < 1 + gap_layers)
        return std::nullopt;
    return base - 1 - gap_layers;
}

// support_anchor_gap rounded up to whole object layers, counted down from under `base`.
size_t gap_in_layers(const PrintObject &object, size_t base, double gap)
{
    size_t n   = 0;
    double acc = 0.;
    for (size_t i = base; i > 0 && acc < gap - EPSILON; --i, ++n)
        acc += object.layers()[i - 1]->height;
    return n;
}

Polygon disc(const Point &c, double diameter)
{
    Polygon p = make_circle_num_segments(scaled<double>(0.5 * diameter), 32);
    p.translate(c);
    return p;
}

struct Candidate
{
    Point  p;
    size_t layer;
};

} // namespace

// --- painted sites -------------------------------------------------------------------------------------------------

std::vector<PaintedSite> painted_anchor_sites(const PrintObject &object)
{
    std::vector<PaintedSite> out;
    if (object.model_object() == nullptr)
        return out;
    const auto layers = object.layers();
    if (layers.empty())
        return out;
    const std::vector<stabilizers::PaintedPatch> patches =
        stabilizers::painted_patches(*object.model_object(), object.trafo_centered(), EnforcerBlockerType::ANCHOR);
    for (const stabilizers::PaintedPatch &patch : patches) {
        PaintedSite site;
        site.z_min = std::numeric_limits<double>::max();
        for (const stabilizers::PaintedTriangle &t : patch)
            site.z_min = std::min({ site.z_min, t.a.z(), t.b.z(), t.c.z() });
        // The steep part (SA-3): asks for horizontal tines.
        {
            Vec3d  sum_c = Vec3d::Zero(), sum_n = Vec3d::Zero();
            double sum_a = 0.;
            site.side_zmin = std::numeric_limits<double>::max();
            site.side_zmax = std::numeric_limits<double>::lowest();
            for (const stabilizers::PaintedTriangle &t : patch) {
                if (t.normal.z() <= - ANCHOR_DOWN_FACING)
                    continue;
                sum_c += (t.a + t.b + t.c) / 3. * t.area;
                sum_n += t.normal * t.area;
                sum_a += t.area;
                site.side_zmin = std::min({ site.side_zmin, t.a.z(), t.b.z(), t.c.z() });
                site.side_zmax = std::max({ site.side_zmax, t.a.z(), t.b.z(), t.c.z() });
            }
            const Vec2d n2(sum_n.x(), sum_n.y());
            if (sum_a > 0. && n2.norm() > EPSILON) {
                site.side        = true;
                site.side_pos    = sum_c / sum_a;
                site.side_normal = n2.normalized();
            }
        }
        for (size_t i = 0; i < layers.size(); ++ i) {
            const Layer &l = *layers[i];
            if (l.lslices.empty())
                continue;
            // The underside new on layer i lies between the slicing planes of layer i - 1 and layer i.
            const double lo = i == 0 ? std::numeric_limits<double>::lowest() : layers[i - 1]->slice_z;
            const double hi = l.slice_z;
            Polygons proj;
            for (const stabilizers::PaintedTriangle &t : patch) {
                if (t.normal.z() > - ANCHOR_DOWN_FACING)
                    continue;
                const double zmin = std::min({ t.a.z(), t.b.z(), t.c.z() });
                const double zmax = std::max({ t.a.z(), t.b.z(), t.c.z() });
                if (zmax < lo - EPSILON || zmin > hi + EPSILON)
                    continue;
                Polygon p({ Point::new_scale(t.a.x(), t.a.y()), Point::new_scale(t.b.x(), t.b.y()), Point::new_scale(t.c.x(), t.c.y()) });
                if (p.area() < 0.)
                    p.reverse();
                if (p.area() > 0.)
                    proj.push_back(std::move(p));
            }
            if (proj.empty())
                continue;
            const ExPolygons under = i == 0 || layers[i - 1]->lslices.empty() ? l.lslices : diff_ex(l.lslices, layers[i - 1]->lslices);
            // The projection of a facet split by the brush can be a sliver that only grazes the underside it paints:
            // grow it by a hair so it meets it.
            ExPolygons f = intersection_ex(under, offset(union_(proj), float(scaled<double>(ANCHOR_PAINT_GROW))));
            if (! f.empty())
                site.field.emplace_back(i, std::move(f));
        }
        out.push_back(std::move(site));
    }
    return out;
}

AnchorPlan plan_support_anchors(const PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    return plan_support_anchors(object, object.config(), throw_if_canceled);
}

AnchorPlan plan_support_anchors(const PrintObject &object, const PrintObjectConfig &cfg, const std::function<void()> &throw_if_canceled)
{
    AnchorPlan plan;
    const SupportAnchorsMode mode = cfg.support_anchors.value;
    if (mode == samOff || ! object.has_support())
        return plan;
    const auto layers = object.layers();
    if (layers.size() < 2)
        return plan;
    // Auto: the automatic site (if the bed does not hold the object) plus the painted patches; Painted: the patches only.
    if (mode == samAuto)
        plan.kind = auto_site_kind(object);
    const std::vector<PaintedSite> painted = painted_anchor_sites(object);
    if (plan.kind == SiteKind::None && painted.empty())
        return plan;

    const double tip      = cfg.support_anchor_tip_diameter.value;
    const double spacing  = std::max(cfg.support_anchor_spacing.value, 2. * tip);
    const size_t count    = size_t(std::max(1, cfg.support_anchor_count.value));
    const float  xy_clear = float(scaled<double>(cfg.support_object_xy_distance.value));
    const double top_z    = cfg.support_top_z_distance.value;
    const double gap      = cfg.support_anchor_gap.value;
    const SupportAnchorDirection direction = cfg.support_anchor_direction.value;
    // Design 2.4: a gap equal to or larger than the top Z distance leaves no room for a vertical tine (stated, not left to
    // the coverage test, which sparse support at the tip layer could pass). Horizontal tines keep their own sideways gap.
    const bool want_vertical   = direction != sadHorizontal && gap < top_z - EPSILON;
    const bool want_horizontal = direction != sadVertical;

    size_t first = 0;
    while (first < layers.size() && layers[first]->lslices.empty())
        ++ first;
    if (first + 1 >= layers.size())
        return plan;

    CoverageCache cov(object);
    plan.gap_layers = gap_in_layers(object, first + 1, gap);

    // Candidates on a grid aligned to the bed, inside `area` (an underside on layer i) inset by the tip radius, where
    // support stands under the tip within the scan range and none prints at the tip already. `keep_small`: an area the
    // inset removes (a small painted patch) is used as it is.
    const coord_t step = coord_t(scaled<double>(std::clamp(spacing / 4., 0.5, 2.)));
    auto field_candidates = [&](size_t i, const ExPolygons &area, bool keep_small, std::vector<Candidate> &out) {
        if (throw_if_canceled)
            throw_if_canceled();
        const std::optional<size_t> t = top_slab_layer(i, gap_in_layers(object, i, gap));
        if (! t || area.empty())
            return;
        ExPolygons under = offset_ex(area, -float(scaled<double>(0.5 * tip)));
        if (under.empty()) {
            if (! keep_small)
                return;
            under = area;
        }
        const double h    = layers[*t]->height;
        const size_t scan = size_t(std::ceil(top_z / h - EPSILON)) + ANCHOR_SCAN_EXTRA_LAYERS;
        ExPolygons   below;
        for (size_t j = *t; j > 0 && *t - j < scan; --j)
            expolygons_append(below, cov.at(j - 1));
        if (below.empty())
            return;
        ExPolygons blocked = cov.at(*t);
        expolygons_append(blocked, offset_ex(layers[*t]->lslices, xy_clear));
        const ExPolygons field = diff_ex(intersection_ex(under, union_ex(below)), blocked);
        for (const ExPolygon &e : field) {
            const BoundingBox bb  = get_extents(e);
            size_t            got = 0;
            for (coord_t y = (bb.min.y() / step) * step; y <= bb.max.y(); y += step)
                for (coord_t x = (bb.min.x() / step) * step; x <= bb.max.x(); x += step)
                    if (Point p(x, y); e.contains(p, false)) {
                        out.push_back({ p, i });
                        ++ got;
                    }
            if (got == 0)
                out.push_back({ deepest_point(e), i });
        }
    };

    // Support groups (K > 1): who claims the surface a tine holds decides its filament (design 3).
    std::vector<PrintObject::SupportGroup> groups = object.support_groups();
    std::vector<std::vector<Polygons>>     claims;
    if (groups.size() > 1) {
        const PrintObjectConfig shared_cfg = support_shared_config(object, groups);
        const SupportParameters shared_params(object, shared_cfg);
        claims = support_group_claims(object, groups, shared_params);
    }
    const int object_iface = cfg.support_interface_filament.value;
    auto filament_at = [&](const Point &p, size_t layer, bool &group_bucket) {
        group_bucket = false;
        if (claims.empty())
            return object_iface;
        size_t g = 0;
        for (size_t k = 1; k < claims.size() && k < groups.size(); ++ k)
            if (layer < claims[k].size())
                for (const Polygon &poly : claims[k][layer])
                    if (poly.contains(p)) {
                        g = k;
                        break;
                    }
        const int f = groups[g].config.support_interface_filament.value;
        group_bucket = g > 0 && f > 0 && f != object_iface;
        return group_bucket ? f : object_iface;
    };

    // One tine at `p` holding layer `base`, or nothing when no support stands under its tip or the tip is cut away.
    auto build = [&](const Point &p, size_t base) -> std::optional<Tine> {
        const size_t g = gap_in_layers(object, base, gap);
        const std::optional<size_t> t = top_slab_layer(base, g);
        if (! t || cov.contains(*t, p))
            return std::nullopt;
        const size_t scan = size_t(std::ceil(top_z / layers[*t]->height - EPSILON)) + ANCHOR_SCAN_EXTRA_LAYERS;
        std::optional<size_t> support_top;
        for (size_t j = *t; j > 0 && *t - j < scan; --j)
            if (cov.contains(j - 1, p)) {
                support_top = j - 1;
                break;
            }
        if (! support_top)
            return std::nullopt;
        Tine tine;
        tine.point      = p;
        tine.base_layer = base;
        tine.gap_layers = g;
        double grow = 0.;
        for (size_t m = *t; m > *support_top; --m) {
            const double d    = std::min(std::max(ANCHOR_SHAFT_DIAMETER, tip), tip + 2. * grow);
            const Polygon c   = disc(p, d);
            ExPolygons    clr = offset_ex(layers[m]->lslices, xy_clear);
            expolygons_append(clr, cov.at(m));
            ExPolygons slab = diff_ex(ExPolygons{ ExPolygon(c) }, clr);
            if (m == *t && area(slab) < ANCHOR_TIP_MIN_SHARE * c.area()) {
                // A floating island narrower than the tip (a cone or horn point): the support under the wider layers
                // above may reach round it, leaving only its XY clearance hole free under the point. That hole is the
                // tine; anywhere else a cut tip is dropped.
                bool narrow = false;
                if (plan.kind == SiteKind::Floating && base == first)
                    for (const ExPolygon &e : layers[base]->lslices)
                        narrow |= e.contains(p) && e.area() < c.area();
                ExPolygons keep;
                if (narrow)
                    for (ExPolygon &e : slab)
                        if (e.contains(p))
                            keep.push_back(std::move(e));
                if (keep.empty())
                    return std::nullopt;
                slab = std::move(keep);
            }
            // A lower slab's piece cut to a sliver by the clearance would get a stroke reaching past it: drop pieces
            // under half a tip's disc.
            if (m != *t)
                slab.erase(std::remove_if(slab.begin(), slab.end(), [&](const ExPolygon &e) {
                               return e.area() < ANCHOR_TIP_MIN_SHARE * disc(p, tip).area(); }),
                           slab.end());
            if (! slab.empty())
                tine.slabs.emplace_back(m, std::move(slab));
            grow += layers[m]->height;
        }
        tine.filament = filament_at(p, base, tine.group_bucket);
        return tine;
    };

    // A painted pick within the spacing of a tine of another site, on about the same height, is left out (an automatic
    // site and a patch painted over it do not double up).
    auto crowded = [&](const Point &p, size_t base, size_t site) {
        const double z = layers[base]->bottom_z();
        for (const Tine &t : plan.tines)
            if (t.site != site && std::abs(layers[t.base_layer]->bottom_z() - z) < ANCHOR_FIELD_HEIGHT &&
                (t.point - p).cast<double>().norm() < scaled<double>(spacing))
                return true;
        return false;
    };

    // Set when a pick was left out for crowding: a patch painted over another site's tines is served by them.
    bool crowded_hit = false;

    // The tines of one site: the primary (the target itself when `target_first` and the support reaches it, else the
    // candidate nearest the target on the lowest layer with candidates), then the rest by farthest-point sampling from
    // it; a pick that cannot take a tine is left out and the sampling goes on without it. Returns the tines made.
    auto plan_site = [&](size_t s, const Point &target, size_t target_layer, bool target_first, bool painted_site,
                         const std::vector<Candidate> &sc) -> size_t {
        if (throw_if_canceled)
            throw_if_canceled();
        const size_t before = plan.tines.size();
        auto make = [&](const Point &p, size_t base) -> std::optional<Tine> {
            if (painted_site && crowded(p, base, s)) {
                crowded_hit = true;
                return std::nullopt;
            }
            std::optional<Tine> t = build(p, base);
            if (t) {
                t->site    = s;
                t->painted = painted_site;
            }
            return t;
        };
        std::optional<Tine> primary;
        Point  primary_pt    = target;
        size_t primary_layer = target_layer;
        if (target_first)
            primary = make(target, target_layer);
        if (! primary && ! sc.empty()) {
            size_t lowest = std::numeric_limits<size_t>::max();
            for (const Candidate &c : sc)
                lowest = std::min(lowest, c.layer);
            std::vector<size_t> order;
            for (size_t c = 0; c < sc.size(); ++ c)
                if (sc[c].layer == lowest)
                    order.push_back(c);
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return (sc[a].p - target).cast<double>().squaredNorm() < (sc[b].p - target).cast<double>().squaredNorm();
            });
            for (size_t k = 0; ! primary && k < order.size(); ++ k) {
                primary = make(sc[order[k]].p, sc[order[k]].layer);
                if (! primary)
                    ++ plan.dropped;
                else {
                    primary_pt    = sc[order[k]].p;
                    primary_layer = sc[order[k]].layer;
                }
            }
        }
        if (! primary)
            return 0;
        plan.tines.push_back(std::move(*primary));
        if (count > 1 && ! sc.empty()) {
            Points              pts { primary_pt };
            std::vector<size_t> lay { primary_layer };
            for (const Candidate &c : sc) {
                pts.push_back(c.p);
                lay.push_back(c.layer);
            }
            farthest_point_pick(pts, lay, 0, count, scaled<double>(spacing), [&](size_t idx) {
                std::optional<Tine> t = make(pts[idx], lay[idx]);
                if (! t) {
                    ++ plan.dropped;
                    return false;
                }
                plan.tines.push_back(std::move(*t));
                return true;
            });
        }
        return plan.tines.size() - before;
    };

    // --- horizontal tines (SA-3, design 2.2) ---
    // A bead on layer i from the part's wall at `q` outwards along `dir` (unit) into the support beside it: it starts a
    // quarter line inside the support and ends the sideways gap (exact, at most the XY distance) short of the wall, its
    // edge on the wall at gap 0. Along its length it lies under layer i + 1, touching it. Nothing when no support stands
    // within reach, the support already touches the wall, or the bead would cross the part.
    const double xy_dist   = cfg.support_object_xy_distance.value;
    const double side_gap  = std::clamp(gap, 0., xy_dist);
    const double reach     = xy_dist + ANCHOR_SIDE_REACH;
    auto bead = [&](size_t i, const Point &q, const Vec2d &dir, size_t s, bool painted_site) -> std::optional<Tine> {
        const ExPolygons &support = cov.at(i);
        if (support.empty())
            return std::nullopt;
        const double w  = support_material_interface_flow(&object, cfg, float(layers[i]->height)).scaled_width();
        const Vec2d  qd = q.cast<double>();
        std::optional<double> enter;
        for (double t = 0.; t <= scaled<double>(reach); t += scaled<double>(0.05)) {
            const Point p = (qd + dir * t).cast<coord_t>();
            for (const ExPolygon &e : support)
                if (e.contains(p)) {
                    enter = t;
                    break;
                }
            if (enter)
                break;
        }
        if (! enter)
            return std::nullopt;
        const double t_end = scaled<double>(side_gap) + 0.5 * w;
        if (*enter + 0.25 * w <= t_end)
            return std::nullopt;
        // Support standing just the XY distance off a wall met square on (0.35 mm beside a 45 degree side) leaves a bead
        // shorter than a stroke: it reaches a little deeper into the support instead.
        const double t_start = std::max(*enter + 0.25 * w, t_end + scaled<double>(ANCHOR_MIN_STROKE));
        const Polyline centre(Point((qd + dir * t_end).cast<coord_t>()), Point((qd + dir * t_start).cast<coord_t>()));
        if (! intersection_pl(Polylines{ centre }, offset(layers[i]->lslices, - float(scaled<double>(0.01)))).empty())
            return std::nullopt;
        Tine tine;
        tine.point      = q;
        tine.base_layer = i;
        tine.site       = s;
        tine.painted    = painted_site;
        tine.horizontal = true;
        Polylines pls;
        if (scaled<double>(tip) >= 2. * w) {
            // Two beads side by side, one line apart.
            const Vec2d side = Vec2d(- dir.y(), dir.x()) * (0.5 * w);
            for (const double k : { -1., 1. }) {
                Polyline pl = centre;
                pl.translate(Point((side * k).cast<coord_t>()));
                pls.push_back(std::move(pl));
            }
        } else
            pls.push_back(centre);
        tine.beads.emplace_back(i, std::move(pls));
        tine.filament = filament_at(q, i, tine.group_bucket);
        return tine;
    };

    // Horizontal tines from the point `c`: on each layer from `from` up (at most ANCHOR_SIDE_SCAN_HEIGHT), the island
    // holding `c` gets up to `count` beads spread along its outline at the spacing (measured along it), the first
    // nearest `c`, each straight out from the wall; until ANCHOR_SIDE_LAYERS layers have some. Spots where no bead can
    // be made (no support within reach) are passed over, so the count is not spent on them. Returns the tines made.
    auto plan_side = [&](size_t s, const Point &c, size_t from, bool painted_site) -> size_t {
        if (throw_if_canceled)
            throw_if_canceled();
        size_t made = 0, layers_done = 0;
        const double z_lim = layers[from]->bottom_z() + ANCHOR_SIDE_SCAN_HEIGHT;
        const double step  = scaled<double>(std::clamp(spacing / 10., 0.25, 0.5));
        for (size_t i = from; i < layers.size() && layers[i]->bottom_z() < z_lim && layers_done < ANCHOR_SIDE_LAYERS; ++ i) {
            const ExPolygon *island = nullptr;
            for (const ExPolygon &e : layers[i]->lslices)
                if (e.contains(c)) {
                    island = &e;
                    break;
                }
            if (island == nullptr || cov.at(i).empty())
                continue;
            const std::vector<OutlineSpot> spots = outline_spots(island->contour, step);
            size_t here = 0;
            outline_pick(spots, double(island->contour.length()), c, count, scaled<double>(spacing), [&](size_t k) {
                const Point &q = spots[k].p;
                if (painted_site && crowded(q, i, s)) {
                    crowded_hit = true;
                    return false;
                }
                std::optional<Tine> tine = bead(i, q, spots[k].normal, s, painted_site);
                if (! tine)
                    return false;
                plan.tines.push_back(std::move(*tine));
                ++ here;
                return true;
            });
            if (here > 0) {
                made += here;
                ++ layers_done;
            }
        }
        return made;
    };

    auto painted_site_crowded = [&](const Point &q, size_t i, size_t s) {
        if (crowded(q, i, s)) {
            crowded_hit = true;
            return true;
        }
        return false;
    };

    // A painted steep side: a bead from the wall nearest the paint along the paint's own outward normal, on up to
    // ANCHOR_SIDE_LAYERS layers within the painted height.
    auto plan_painted_side = [&](size_t s, const PaintedSite &ps) -> size_t {
        size_t made = 0, layers_done = 0;
        const Point spot = Point::new_scale(ps.side_pos.x(), ps.side_pos.y());
        for (size_t i = 0; i < layers.size() && layers_done < ANCHOR_SIDE_LAYERS; ++ i) {
            const Layer &l = *layers[i];
            if (l.slice_z < ps.side_zmin - l.height || l.slice_z > ps.side_zmax + l.height || l.lslices.empty())
                continue;
            // The wall point nearest the paint.
            Point  q;
            double bd = std::numeric_limits<double>::max();
            for (const ExPolygon &e : l.lslices) {
                const Point pr = e.contour.point_projection(spot);
                const double d = (pr - spot).cast<double>().squaredNorm();
                if (d < bd) {
                    bd = d;
                    q  = pr;
                }
            }
            if (painted_site_crowded(q, i, s))
                continue;
            if (std::optional<Tine> tine = bead(i, q, ps.side_normal, s, true)) {
                plan.tines.push_back(std::move(*tine));
                ++ made;
                ++ layers_done;
            }
        }
        return made;
    };

    // --- the automatic site (Auto) ---
    if (plan.kind != SiteKind::None) {
        // The field's layers: the floating object's first layer and the layers just above it; for a bed contact the
        // layers above the contact (the contact itself has no support under it). A tine never holds object layer 0
        // (its tip layer would be under the object's first layer, where only the bed or a raft is), so no tine stands
        // between a raft and the part (D9) by construction.
        const size_t field_lo = plan.kind == SiteKind::Floating ? first : first + 1;
        size_t       field_hi = field_lo;
        while (field_hi + 1 < layers.size() && layers[field_hi + 1]->bottom_z() < layers[field_lo]->bottom_z() + ANCHOR_FIELD_HEIGHT - EPSILON)
            ++ field_hi;
        plan.gap_layers = gap_in_layers(object, field_lo, gap);
        std::vector<Candidate> cands;
        if (want_vertical)
            for (size_t i = field_lo; i <= field_hi; ++ i)
                field_candidates(i, i == first ? layers[i]->lslices : diff_ex(layers[i]->lslices, layers[i - 1]->lslices), false, cands);

        // The sites and their targets.
        struct Site { Point target; size_t layer; };
        std::vector<Site> sites;
        if (plan.kind == SiteKind::Floating) {
            for (const ExPolygon &island : layers[first]->lslices)
                sites.push_back({ deepest_point(island), first });
        } else {
            // The bed contact's middle.
            const ExPolygons &contact = layers[first]->lslices;
            const ExPolygon  &big     = *std::max_element(contact.begin(), contact.end(),
                                                          [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
            sites.push_back({ deepest_point(big), first });
        }
        // Each candidate joins the site whose target is nearest (XY).
        std::vector<std::vector<Candidate>> site_cands(sites.size());
        for (const Candidate &c : cands) {
            size_t best = 0;
            double bd   = std::numeric_limits<double>::max();
            for (size_t s = 0; s < sites.size(); ++ s) {
                const double d = (c.p - sites[s].target).cast<double>().squaredNorm();
                if (d < bd) {
                    bd   = d;
                    best = s;
                }
            }
            site_cands[best].push_back(c);
        }
        // A floating island narrower than the tip (a horn or cone point) has no candidates; its primary (the island's
        // own deepest point) is still tried.
        if (want_vertical)
            for (size_t s = 0; s < sites.size(); ++ s)
                if (! site_cands[s].empty() || plan.kind == SiteKind::Floating)
                    plan_site(s, sites[s].target, sites[s].layer, plan.kind == SiteKind::Floating, false, site_cands[s]);
        // Horizontal tines round each site's target, from the floating island's first layer or from the layer above a
        // bed contact (the contact layer itself stands on the bed).
        if (want_horizontal) {
            size_t side = 0;
            for (size_t s = 0; s < sites.size(); ++ s)
                side += plan_side(s, sites[s].target, field_lo, false);
            plan.no_side = side == 0;
        }
        plan.sites = sites.size();
    }

    // --- the painted patches (Auto and Painted) ---
    for (const PaintedSite &ps : painted) {
        const size_t s = plan.sites ++;
        std::vector<Candidate> sc;
        if (want_vertical)
            for (const auto &[i, f] : ps.field)
                field_candidates(i, f, true, sc);
        size_t made = 0;
        crowded_hit = false;
        if (! ps.field.empty()) {
            // The target: the point farthest inside the patch's underside on its lowest layer.
            const ExPolygons &low = ps.field.front().second;
            const ExPolygon  &big = *std::max_element(low.begin(), low.end(),
                                                      [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
            const Point target = deepest_point(big);
            if (want_vertical)
                made += plan_site(s, target, ps.field.front().first, true, true, sc);
            if (want_horizontal)
                made += plan_side(s, target, ps.field.front().first, true);
        }
        // A painted steep side asks for a horizontal tine whatever the direction says (design 2.3).
        if (ps.side)
            made += plan_painted_side(s, ps);
        if (made == 0 && ! crowded_hit) {
            if (plan.painted_unreachable ++ == 0)
                plan.first_unreachable_z = ps.field.empty() ? (ps.side ? ps.side_zmin : ps.z_min) : layers[ps.field.front().first]->bottom_z();
        }
    }
    return plan;
}

// --- emission ----------------------------------------------------------------------------------------------------------

AnchorReport generate_support_anchors(PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    AnchorReport report;
    const AnchorPlan plan = plan_support_anchors(object, throw_if_canceled);
    report.sites   = plan.sites;
    report.dropped = plan.dropped;
    report.tines   = plan.tines.size();
    report.painted_unreachable = plan.painted_unreachable;
    report.first_unreachable_z = plan.first_unreachable_z;
    report.no_side = plan.no_side;
    for (const Tine &t : plan.tines)
        report.horizontal += t.horizontal ? 1 : 0;
    if (plan.tines.empty())
        return report;

    // The slabs per (object layer, bucket): bucket -1 = support_fills, else the 0-based extruder of a group's pinned
    // interface filament. Overlapping shafts of neighbouring tines are merged.
    // Horizontal tines' beads likewise.
    std::map<std::pair<size_t, int>, ExPolygons> slabs;
    std::map<std::pair<size_t, int>, Polylines>  beads;
    for (const Tine &t : plan.tines) {
        const int bucket = t.group_bucket ? t.filament - 1 : -1;
        for (const auto &[layer, area] : t.slabs)
            expolygons_append(slabs[{ layer, bucket }], area);
        for (const auto &[layer, pls] : t.beads) {
            append(beads[{ layer, bucket }], pls);
            slabs[{ layer, bucket }];
        }
    }

    bool inserted = false;
    for (auto &[key, area] : slabs) {
        const auto [layer_idx, bucket] = key;
        const Layer &layer = *object.layers()[layer_idx];
        ExPolygons   merged = union_ex(area);
        // The interface flow of the bucket's filament (a group's own config for a group bucket).
        PrintObjectConfig cfg = object.config();
        if (bucket >= 0)
            cfg.support_interface_filament.value = bucket + 1;
        const Flow flow = support_material_interface_flow(&object, cfg, float(layer.height));
        auto *coll = new ExtrusionEntityCollection();
        tine_extrusions(merged, flow, coll->entities);
        if (auto it = beads.find(key); it != beads.end() && ! it->second.empty()) {
            // The beads print as plain interface lines; their footprint joins the layer's islands.
            expolygons_append(merged, union_ex(offset(it->second, 0.5f * float(flow.scaled_width()))));
            extrusion_entities_append_paths(coll->entities, Polylines(it->second), erSupportMaterialInterface, flow.mm3_per_mm(),
                                            flow.width(), flow.height());
        }
        if (coll->entities.empty()) {
            delete coll;
            continue;
        }
        SupportLayer *sl = support_layer_util::support_layer_at(object, layer, inserted);
        if (bucket < 0)
            sl->support_fills.entities.push_back(coll);
        else
            sl->interface_by_extruder[unsigned(bucket)].entities.push_back(coll);
        if (sl->support_type == stInnerTree)
            expolygons_append(sl->lslices, merged);
        expolygons_append(sl->support_islands, std::move(merged));
    }
    if (inserted)
        support_layer_util::relink_support_layers(object);

    // D7: a tip touching the part (gap 0) welds when it prints in the part's own material type, or in whatever
    // filament is loaded when no interface filament is set (flush into support may then repaint it to any filament).
    {
        const PrintConfig &pcfg = object.print()->config();
        const bool matching = object.config().support_filament_matching.value;
        std::vector<std::string> part_types;
        for (unsigned int e : object.object_extruders())
            if (e < pcfg.filament_type.values.size())
                part_types.push_back(pcfg.filament_type.get_at(e));
        for (const Tine &t : plan.tines) {
            if (t.gap_layers > 0)
                continue;
            // No interface filament set, or support filament matching on (it moves interface paths, tines included, to
            // the object's own filaments after this pass): the tine may print in any of the object's filaments.
            if (t.filament <= 0 || matching) {
                report.weld = report.weld_any_filament = true;
                continue;
            }
            const size_t e = size_t(t.filament - 1);
            if (e >= pcfg.filament_type.values.size())
                continue;
            const bool soluble = e < pcfg.filament_soluble.values.size() && pcfg.filament_soluble.get_at(e);
            if (! soluble && std::find(part_types.begin(), part_types.end(), pcfg.filament_type.get_at(e)) != part_types.end())
                report.weld = true;
        }
    }
    return report;
}

std::vector<std::string> objects_with_live_anchors(const Model &model, const DynamicPrintConfig &print_config)
{
    auto on = [](const ConfigOption *opt) { return opt != nullptr && opt->getInt() != 0; };
    std::vector<std::string> out;
    for (const ModelObject *obj : model.objects) {
        if (obj == nullptr)
            continue;
        const ConfigOption *opt     = obj->config.option("support_anchors");
        const ConfigOption *support = obj->config.option("enable_support");
        if (on(opt != nullptr ? opt : print_config.option("support_anchors")) &&
            on(support != nullptr ? support : print_config.option("enable_support")))
            out.push_back(obj->name);
    }
    return out;
}

} // namespace anchors
} // namespace Slic3r
