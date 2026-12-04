#include "SupportAnchors.hpp"

#include "SupportCommon.hpp"
#include "SupportLayerAt.hpp"
#include "SupportParameters.hpp"

#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Flow.hpp"
#include "../Layer.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"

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

AnchorPlan plan_support_anchors(const PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    AnchorPlan plan;
    const PrintObjectConfig &cfg = object.config();
    if (cfg.support_anchors.value == samOff || ! object.has_support())
        return plan;
    const auto layers = object.layers();
    if (layers.size() < 2)
        return plan;
    plan.kind = auto_site_kind(object);
    if (plan.kind == SiteKind::None)
        return plan;

    const double tip      = cfg.support_anchor_tip_diameter.value;
    const double spacing  = std::max(cfg.support_anchor_spacing.value, 2. * tip);
    const size_t count    = size_t(std::max(1, cfg.support_anchor_count.value));
    const float  xy_clear = float(scaled<double>(cfg.support_object_xy_distance.value));
    const double top_z    = cfg.support_top_z_distance.value;
    // Design 2.4: a gap equal to or larger than the top Z distance leaves no room for a tine (stated, not left to the
    // coverage test, which sparse support at the tip layer could pass).
    if (cfg.support_anchor_gap.value >= top_z - EPSILON)
        return plan;

    size_t first = 0;
    while (first < layers.size() && layers[first]->lslices.empty())
        ++ first;
    if (first + 1 >= layers.size())
        return plan;
    // The field's layers: the floating object's first layer and the layers just above it; for a bed contact the
    // layers above the contact (the contact itself has no support under it). A tine never holds object layer 0 (its tip
    // layer would be under the object's first layer, where only the bed or a raft is), so no tine stands between a
    // raft and the part (D9) by construction.
    const size_t field_lo = plan.kind == SiteKind::Floating ? first : first + 1;
    size_t       field_hi = field_lo;
    while (field_hi + 1 < layers.size() && layers[field_hi + 1]->bottom_z() < layers[field_lo]->bottom_z() + ANCHOR_FIELD_HEIGHT - EPSILON)
        ++ field_hi;

    CoverageCache cov(object);
    plan.gap_layers = gap_in_layers(object, field_lo, cfg.support_anchor_gap.value);

    // Candidates on a grid aligned to the bed, inside each field layer's underside, inset by the tip radius, where
    // support stands under the tip within the scan range and none prints at the tip already.
    const coord_t step = coord_t(scaled<double>(std::clamp(spacing / 4., 0.5, 2.)));
    std::vector<Candidate> cands;
    for (size_t i = field_lo; i <= field_hi; ++ i) {
        if (throw_if_canceled)
            throw_if_canceled();
        const size_t g = gap_in_layers(object, i, cfg.support_anchor_gap.value);
        const std::optional<size_t> t = top_slab_layer(i, g);
        if (! t)
            continue;
        ExPolygons under = i == first ? layers[i]->lslices : diff_ex(layers[i]->lslices, layers[i - 1]->lslices);
        if (under.empty())
            continue;
        under = offset_ex(under, -float(scaled<double>(0.5 * tip)));
        if (under.empty())
            continue;
        const double h     = layers[*t]->height;
        const size_t scan  = size_t(std::ceil(top_z / h - EPSILON)) + ANCHOR_SCAN_EXTRA_LAYERS;
        ExPolygons   below;
        for (size_t j = *t; j > 0 && *t - j < scan; --j)
            expolygons_append(below, cov.at(j - 1));
        if (below.empty())
            continue;
        ExPolygons blocked = cov.at(*t);
        expolygons_append(blocked, offset_ex(layers[*t]->lslices, xy_clear));
        const ExPolygons field = diff_ex(intersection_ex(under, union_ex(below)), blocked);
        for (const ExPolygon &e : field) {
            const BoundingBox bb  = get_extents(e);
            size_t            got = 0;
            for (coord_t y = (bb.min.y() / step) * step; y <= bb.max.y(); y += step)
                for (coord_t x = (bb.min.x() / step) * step; x <= bb.max.x(); x += step)
                    if (Point p(x, y); e.contains(p, false)) {
                        cands.push_back({ p, i });
                        ++ got;
                    }
            if (got == 0)
                cands.push_back({ deepest_point(e), i });
        }
    }
    // A floating island narrower than the tip (a horn or cone point) has no candidates; its primary (the island's own
    // deepest point) is still tried below, so only a bed contact gives up here.
    if (cands.empty() && plan.kind != SiteKind::Floating)
        return plan;

    // The sites and their primary points.
    struct Site { Point target; size_t layer; };
    std::vector<Site> sites;
    if (plan.kind == SiteKind::Floating) {
        for (const ExPolygon &island : layers[first]->lslices)
            sites.push_back({ deepest_point(island), first });
    } else {
        // The bed contact's middle (or the lowest field layer's when the first layer is empty).
        const ExPolygons &contact = layers[first]->lslices;
        const ExPolygon  &big     = *std::max_element(contact.begin(), contact.end(),
                                                      [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
        sites.push_back({ deepest_point(big), first });
    }
    plan.sites = sites.size();

    // Each candidate joins the site whose target is nearest (XY).
    std::vector<std::vector<size_t>> site_cands(sites.size());
    for (size_t c = 0; c < cands.size(); ++ c) {
        size_t best = 0;
        double bd   = std::numeric_limits<double>::max();
        for (size_t s = 0; s < sites.size(); ++ s) {
            const double d = (cands[c].p - sites[s].target).cast<double>().squaredNorm();
            if (d < bd) {
                bd   = d;
                best = s;
            }
        }
        site_cands[best].push_back(c);
    }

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
        const size_t g = gap_in_layers(object, base, cfg.support_anchor_gap.value);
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

    for (size_t s = 0; s < sites.size(); ++ s) {
        std::vector<size_t> &sc = site_cands[s];
        if (sc.empty() && plan.kind != SiteKind::Floating)
            continue;
        if (throw_if_canceled)
            throw_if_canceled();
        // The primary: the candidate nearest the site's target on its lowest layer with candidates (a floating
        // island's middle; the supported underside nearest a bed contact).
        size_t lowest = std::numeric_limits<size_t>::max();
        for (size_t c : sc)
            lowest = std::min(lowest, cands[c].layer);
        std::vector<size_t> order;
        for (size_t c : sc)
            if (cands[c].layer == lowest)
                order.push_back(c);
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return (cands[a].p - sites[s].target).cast<double>().squaredNorm() < (cands[b].p - sites[s].target).cast<double>().squaredNorm();
        });
        // Floating island: its target itself is the primary when the support reaches it.
        std::optional<Tine> primary;
        if (plan.kind == SiteKind::Floating)
            primary = build(sites[s].target, sites[s].layer);
        Point primary_pt = sites[s].target;
        size_t primary_layer = sites[s].layer;
        for (size_t k = 0; ! primary && k < order.size(); ++ k) {
            primary = build(cands[order[k]].p, cands[order[k]].layer);
            if (! primary)
                ++ plan.dropped;
            else {
                primary_pt    = cands[order[k]].p;
                primary_layer = cands[order[k]].layer;
            }
        }
        if (! primary)
            continue;
        primary->site = s;
        plan.tines.push_back(std::move(*primary));
        if (count <= 1)
            continue;
        // The rest by farthest-point sampling from the primary; a pick that cannot take a tine is left out and the
        // sampling goes on without it.
        Points              pts { primary_pt };
        std::vector<size_t> lay { primary_layer };
        for (size_t c : sc) {
            pts.push_back(cands[c].p);
            lay.push_back(cands[c].layer);
        }
        farthest_point_pick(pts, lay, 0, count, scaled<double>(spacing), [&](size_t idx) {
            std::optional<Tine> t = build(pts[idx], lay[idx]);
            if (! t) {
                ++ plan.dropped;
                return false;
            }
            t->site = s;
            plan.tines.push_back(std::move(*t));
            return true;
        });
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
    if (plan.tines.empty())
        return report;

    // The slabs per (object layer, bucket): bucket -1 = support_fills, else the 0-based extruder of a group's pinned
    // interface filament. Overlapping shafts of neighbouring tines are merged.
    std::map<std::pair<size_t, int>, ExPolygons> slabs;
    for (const Tine &t : plan.tines)
        for (const auto &[layer, area] : t.slabs)
            expolygons_append(slabs[{ layer, t.group_bucket ? t.filament - 1 : -1 }], area);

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
    if (plan.gap_layers == 0) {
        const PrintConfig &pcfg = object.print()->config();
        const bool matching = object.config().support_filament_matching.value;
        std::vector<std::string> part_types;
        for (unsigned int e : object.object_extruders())
            if (e < pcfg.filament_type.values.size())
                part_types.push_back(pcfg.filament_type.get_at(e));
        for (const Tine &t : plan.tines) {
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
