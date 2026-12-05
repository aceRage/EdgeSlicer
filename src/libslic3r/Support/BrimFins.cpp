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
    const double need        = web_layout == WebLayout::Flank && gap > EPSILON ? std::hypot(flank_offset, need_across) : need_across;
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

    // The turn at each vertex (positive: convex on a CCW outline), and whether it is part of a rounding no rounder
    // than corner_radius: the radius a vertex stands for is its shorter side over its turn (a chord of a fillet of
    // radius r over the angle it spans is about r times that angle). A sharp corner between two long sides is not
    // part of a rounding; it is a corner on its own when it turns far enough.
    const double min_turn  = 0.5 * M_PI / 180.;
    const double threshold = std::max(1. * M_PI / 180., (180. - corner_angle_deg) * M_PI / 180.);
    const double rho_limit = corner_radius * 1.15 + 0.02;
    std::vector<double> turn(n, 0.);
    std::vector<char>   rounding(n, 0);
    for (size_t i = 0; i < n; ++i) {
        const Vec2d &a = e[prev(i)], &b = e[i];
        if (len[prev(i)] <= 0. || len[i] <= 0.)
            continue;
        turn[i] = std::atan2(cross2(a, b), a.dot(b));
        if (turn[i] > min_turn)
            rounding[i] = std::min(len[prev(i)], len[i]) / turn[i] <= rho_limit;
    }
    // Start the walk at a vertex that is not part of a rounding: an outline that is all rounding is round (or too small
    // to have sides) and has no corner.
    size_t start = n;
    for (size_t i = 0; i < n && start == n; ++i)
        if (! rounding[i])
            start = i;
    if (start == n)
        return out;

    auto add_corner = [&](size_t a, size_t b, size_t count) {
        double total = 0., span = 0.;
        for (size_t k = 0, i = a; k < count; ++k, i = next(i)) {
            total += turn[i];
            if (k + 1 < count)
                span += len[i];
        }
        if (total < threshold)
            return;
        // A run of rounding as long as the arc of radius corner_radius over that turn, no longer.
        if (count > 1 && span > corner_radius * total * 1.05 + 0.05)
            return;
        Corner c;
        c.turn    = total;
        c.in_dir  = e[prev(a)].normalized();
        c.out_dir = e[b].normalized();
        // Halfway along the run: the apex of a rounding too round to extend its sides to (a hairpin), and the corner's
        // place along the outline.
        double half = 0.5 * span, s_mid = s0[a];
        Vec2d  mid  = p[a];
        for (size_t k = 0, i = a; k + 1 < count; ++k, i = next(i)) {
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
    };

    for (size_t k = 0; k < n;) {
        const size_t i = (start + k) % n;
        if (rounding[i]) {
            // A run of rounding vertices.
            size_t count = 0, j = i;
            while (count < n && rounding[j]) {
                ++count;
                j = next(j);
            }
            add_corner(i, (i + count - 1) % n, count);
            k += count;
        } else {
            if (turn[i] >= threshold)
                add_corner(i, i, 1);
            ++k;
        }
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
    if (st.web_layout == WebLayout::Bisector)
        webs.push_back({ c.apex, c.bisector });
    else {
        // Square to each side, flank_offset back from the apex along it.
        webs.push_back({ c.apex - c.in_dir * st.flank_offset, outward(c.in_dir) });
        webs.push_back({ c.apex + c.out_dir * st.flank_offset, outward(c.out_dir) });
    }
    return webs;
}

} // namespace

BrimFinPlan plan_brim_fins(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &st, const std::vector<BrimFinSite> &sites,
                           BrimFinReport *report)
{
    BrimFinPlan   plan;
    BrimFinReport rep;
    // The fins stand on the bed: the first layer must be there.
    if (! st.enabled() || layers.empty() || layers.front().islands == nullptr || layers.front().islands->empty()) {
        if (report != nullptr)
            *report = rep;
        return plan;
    }
    for (const ExPolygon &island : *layers.front().islands) {
        Polygon contour = island.contour;
        if (! contour.is_counter_clockwise())
            contour.reverse();
        const std::vector<Corner> corners = detect_corners(contour, st.corner_angle, st.corner_radius);
        rep.corners += corners.size();
        if (corners.empty())
            continue;
        std::vector<size_t> chosen(corners.size());
        std::iota(chosen.begin(), chosen.end(), 0);
        if (st.count > 0 && corners.size() > size_t(st.count)) {
            // The corner farthest from the island's middle first (it lifts most), the rest spread evenly along the
            // outline from it, never by distance from one centre.
            const Vec2d c0 = unscaled(contour.centroid());
            size_t      far = 0;
            for (size_t i = 1; i < corners.size(); ++i)
                if ((corners[i].apex - c0).squaredNorm() > (corners[far].apex - c0).squaredNorm() + 1e-6)
                    far = i;
            std::vector<anchors::OutlineSpot> spots;
            spots.reserve(corners.size());
            for (const Corner &c : corners)
                spots.push_back({ Point(scaled(c.apex.x()), scaled(c.apex.y())), c.bisector, scaled<double>(c.s) });
            chosen = anchors::outline_pick(spots, double(contour.length()), spots[far].p, size_t(st.count), scaled<double>(0.1));
            std::sort(chosen.begin(), chosen.end());
        }
        for (size_t i : chosen) {
            BrimFinSite site;
            site.centre   = corners[i].apex;
            site.radius   = st.radius;
            site.bisector = corners[i].bisector;
            site.webs     = webs_for(corners[i], st);
            plan.sites.push_back(std::move(site));
        }
    }
    append(plan.sites, sites);
    rep.sites = plan.sites.size();
    if (report != nullptr)
        *report = rep;
    return plan;
}

// --- slicer --------------------------------------------------------------------------------------------------------

namespace {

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
    auto radius_at = [&](const BrimFinSite &site, size_t i) {
        const double rt = std::min(site.radius, r_top);
        const double zb = layers[i].print_z - layers[i].height;
        const double t  = top_bottom > EPSILON ? std::clamp(zb / top_bottom, 0., 1.) : 0.;
        return site.radius - (site.radius - rt) * t;
    };

    // The part's first-layer outlines with their holes filled: a foot never fills a hole or a slot it reaches into.
    ExPolygons filled0;
    for (const ExPolygon &e : *layers.front().islands)
        filled0.emplace_back(e.contour);
    filled0 = union_ex(filled0);

    const std::vector<ExPolygons> clip     = fins::part_clearance(layers, st.gap);
    const std::vector<ExPolygons> keep_out = fins::grown_obstacles(n, obstacles, w);

    // A web is a fin-style tine: from half a line inside the body, across the gap, to the part's outline on that layer
    // (or web_gap short of it, or web_penetration into it), never wider than the gap plus WEB_MAX_EXTRA_SPAN.
    fins::FinSettings tine_st;
    tine_st.line_width = w;
    tine_st.gap        = st.gap;
    tine_st.tine_depth = st.web_gap > EPSILON ? -st.web_gap : st.web_penetration;
    const size_t beads = st.web_beads();
    const double back  = 1. + st.corner_radius;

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
                for (const BrimFinWeb &web : plan.sites[k].webs)
                    for (size_t j = 0; j < beads; ++j) {
                        fins::Fin f;
                        f.dir          = web.dir;
                        const double o = (double(j) - 0.5 * double(beads - 1)) * w;
                        f.origin       = web.anchor - web.dir * back + f.perp() * o;
                        // Straight up to any height: the body, not the fin's outline, limits the web.
                        f.reach = f.edge = back + 2. * plan.sites[k].radius + 1.;
                        f.top_z          = std::numeric_limits<double>::max() / 4.;
                        Polyline  path;
                        ExPolygon area;
                        if (! fins::make_tine(f, layers[i], sections[i], tine_st, path, area) ||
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
    const brimfins::BrimFinPlan       plan   = brimfins::plan_brim_fins(layers, st, {}, &report);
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
