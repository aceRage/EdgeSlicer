// Overhang fin walls (see FinWalls.hpp). The technique is Slant3D's designed-in supports, as specified by
// Support Fins (gittrahan/support-fins, printfins.com, MIT); this is an independent native implementation.

#include "FinWalls.hpp"

#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../Geometry.hpp"
#include "../Layer.hpp"
#include "../Print.hpp"
#include "SupportLayerAt.hpp"
#include "SupportOverhangDetect.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <set>
#include <tuple>

namespace Slic3r {

namespace fins {

// --- settings and overhangs -----------------------------------------------------------------------

static std::atomic<size_t> s_wall_plans{ 0 };
size_t wall_plan_count() { return s_wall_plans.load(); }

WallSettings WallSettings::from_config(const PrintObjectConfig &cfg, double support_line_width)
{
    WallSettings s;
    s.mode    = cfg.support_fin_walls.value;
    s.spacing = std::clamp(cfg.support_fin_wall_spacing.value, 3., 30.);
    s.cutouts = cfg.support_fin_wall_cutouts.value;
    s.fin     =FinSettings::from_config(cfg, support_line_width);
    return s;
}

WallSettings wall_settings_of(const PrintObject &object)
{
    return WallSettings::from_config(object.config(), support_material_flow(&object).width());
}

std::vector<double> overhang_offsets(const PrintObject &object)
{
    const PrintObjectConfig &cfg    = object.config();
    const double             th_rad = Geometry::deg2rad(normal_support_threshold_angle(cfg.support_threshold_angle.value));
    const size_t             n      = object.layers().size();
    std::vector<double>      out(n, 0.);
    for (size_t i = 1; i < n; ++i) {
        const Layer &layer = *object.layers()[i];
        const float  fw    = layer.regions().empty() ? scaled<float>(0.42) :
                                                       float(layer.regions().front()->flow(frExternalPerimeter).scaled_width());
        // No enforced layers: the walls follow the overhang rule only.
        out[i] = std::max(0., unscaled<double>(normal_support_lower_layer_offset(i, 0, th_rad, object.layers()[i - 1]->height, fw,
                                                                                  cfg.support_threshold_overlap)));
    }
    return out;
}

std::vector<double> overhang_offsets(const std::vector<FinLayer> &layers, double threshold_deg)
{
    std::vector<double> out(layers.size(), 0.);
    const double        t = std::tan(Geometry::deg2rad(std::clamp(threshold_deg, 1., 89.)));
    for (size_t i = 1; i < layers.size(); ++i)
        out[i] = layers[i - 1].height / t;
    return out;
}

static double min_area_scaled(double mm2) { return mm2 * sqr(scaled<double>(1.)); }

std::vector<ExPolygons> detect_overhangs(const std::vector<FinLayer> &layers, const std::vector<double> &offsets)
{
    const size_t            n = layers.size();
    std::vector<ExPolygons> out(n);
    const double            min_area = min_area_scaled(OVERHANG_MIN_AREA);
    for (size_t i = 1; i < n; ++i) {
        const ExPolygons *cur = layers[i].islands, *lower = layers[i - 1].islands;
        if (cur == nullptr || cur->empty())
            continue;
        const float d = scaled<float>(i < offsets.size() ? offsets[i] : 0.);
        ExPolygons  o;
        if (lower == nullptr || lower->empty())
            o = *cur;
        else if (d > 0.f) {
            // What sticks out past the grown layer below, grown back to the whole overhang (as the normal
            // supports do), so a slope's band is a layer step wide.
            o = diff_ex(*cur, offset_ex(*lower, d));
            if (! o.empty())
                o = intersection_ex(offset_ex(o, d), diff_ex(*cur, *lower));
        } else
            o = diff_ex(*cur, *lower);
        if (o.empty())
            continue;
        o.erase(std::remove_if(o.begin(), o.end(), [min_area](const ExPolygon &e) { return e.area() < min_area; }), o.end());
        out[i] = std::move(o);
    }
    return out;
}

// Area (scaled^2) weighted centroid of one outline, holes taken out, mm.
static Vec2d centroid_of(const ExPolygon &e, double &area)
{
    double a_sum = 0.;
    Vec2d  c_sum = Vec2d::Zero();
    auto   add   = [&](const Polygon &poly, double sign) {
        if (poly.size() < 3)
            return;
        const double a = sign * std::abs(poly.area());
        a_sum += a;
        c_sum += a * unscaled(poly.centroid());
    };
    add(e.contour, 1.);
    for (const Polygon &h : e.holes)
        add(h, -1.);
    area = a_sum;
    return std::abs(a_sum) > EPSILON ? Vec2d(c_sum / a_sum) : unscaled(e.contour.centroid());
}

static size_t uf_find(std::vector<size_t> &parent, size_t i)
{
    while (parent[i] != i)
        i = parent[i] = parent[parent[i]];
    return i;
}

static Point to_point(const Vec2d &v) { return Point(scaled<coord_t>(v.x()), scaled<coord_t>(v.y())); }

// Curved undersides: samples of the local downhill direction are taken this often along the part's edge, mm.
static constexpr double SLOPE_SAMPLE = 1.;

// The part's edge under one band of an overhang: points on the layer below's outline (every SLOPE_SAMPLE or less)
// where the band hangs from it, with the way the underside rises there (the outline's outward normal) and the
// length each point stands for.
static void add_slope_samples(const ExPolygons &lower, const ExPolygon &band, std::vector<Vec2d> &at, std::vector<Vec2d> &up,
                              std::vector<double> &weight)
{
    const ExPolygons grown = offset_ex(band, scaled<float>(0.1));
    if (grown.empty())
        return;
    const BoundingBox        bb = get_extents(grown);
    std::vector<BoundingBox> gbb;
    for (const ExPolygon &g : grown)
        gbb.push_back(get_extents(g.contour));
    auto inside = [&](const Point &pt) {
        for (size_t k = 0; k < grown.size(); ++k)
            if (gbb[k].contains(pt) && grown[k].contains(pt))
                return true;
        return false;
    };
    auto walk = [&](const Polygon &poly, bool hole) {
        if (poly.size() < 3)
            return;
        // The part on the left: a contour counter-clockwise, a hole clockwise.
        const bool flip = poly.is_counter_clockwise() == hole;
        for (size_t k = 0; k < poly.size(); ++k) {
            const Vec2d  a   = unscaled(poly.points[k]), b = unscaled(poly.points[(k + 1) % poly.size()]);
            const double len = (b - a).norm();
            if (len < EPSILON)
                continue;
            const Vec2d  d = (b - a) / len;
            const Vec2d  n = flip ? Vec2d(-d.y(), d.x()) : Vec2d(d.y(), -d.x());
            const size_t m = std::max<size_t>(1, size_t(std::ceil(len / SLOPE_SAMPLE)));
            for (size_t j = 0; j < m; ++j) {
                const Vec2d p  = a + d * (len * (double(j) + 0.5) / double(m));
                const Point pt = to_point(p);
                if (! bb.contains(pt) || ! inside(pt))
                    continue;
                at.push_back(p);
                up.push_back(n);
                weight.push_back(len / double(m));
            }
        }
    };
    for (const ExPolygon &e : lower) {
        if (! bb.overlap(get_extents(e.contour)))
            continue;
        walk(e.contour, false);
        for (const Polygon &h : e.holes)
            walk(h, true);
    }
}

// Curved (FinWalls.hpp, CURVED_MIN_SPREAD_DEG): the samples' directions spread wider than CURVED_MIN_SPREAD_DEG and
// most of them rise away from the region's centre.
static bool slope_is_curved(const std::vector<Vec2d> &at, const std::vector<Vec2d> &up, const std::vector<double> &weight, const Vec2d &centre)
{
    const size_t n = at.size();
    if (n < 3)
        return false;
    double total = 0., diverging = 0.;
    for (size_t i = 0; i < n; ++i) {
        total += weight[i];
        if ((at[i] - centre).dot(up[i]) > 0.)
            diverging += weight[i];
    }
    if (total <= EPSILON || diverging < CURVED_MIN_DIVERGING * total)
        return false;
    // The narrowest arc of directions that holds CURVED_SPREAD_SHARE of the edge.
    std::vector<std::pair<double, double>> dirs(n);
    for (size_t i = 0; i < n; ++i)
        dirs[i] = { std::atan2(up[i].y(), up[i].x()), weight[i] };
    std::sort(dirs.begin(), dirs.end());
    auto angle = [&](size_t k) { return dirs[k % n].first + (k >= n ? 2. * PI : 0.); };
    const double need = CURVED_SPREAD_SHARE * total;
    double       best = 2. * PI, sum = 0.;
    size_t       j    = 0;
    for (size_t i = 0; i < n; ++i) {
        if (j < i) {
            j   = i;
            sum = 0.;
        }
        while (sum < need - EPSILON && j < i + n)
            sum += dirs[(j++) % n].second;
        if (sum < need - EPSILON)
            break;
        best = std::min(best, angle(j - 1) - angle(i));
        sum -= dirs[i].second;
    }
    return best > Geometry::deg2rad(CURVED_MIN_SPREAD_DEG);
}

std::vector<OverhangRegion> overhang_regions(const std::vector<FinLayer> &layers, const std::vector<ExPolygons> &overhangs,
                                             const std::vector<double> &offsets)
{
    struct Piece
    {
        size_t             layer;
        const ExPolygon   *poly;
        BoundingBox        bb;
    };
    std::vector<Piece>  pieces;
    std::vector<size_t> layer_begin(overhangs.size() + 1, 0);
    for (size_t i = 0; i < overhangs.size(); ++i) {
        layer_begin[i] = pieces.size();
        for (const ExPolygon &e : overhangs[i])
            pieces.push_back({ i, &e, get_extents(e.contour) });
    }
    layer_begin[overhangs.size()] = pieces.size();
    std::vector<size_t> parent(pieces.size());
    std::iota(parent.begin(), parent.end(), size_t(0));

    // Join each piece with the pieces of the layer below that lie within the layer's offset (the strip
    // between two bands of a slope) and half a millimetre.
    for (size_t i = 1; i < overhangs.size(); ++i) {
        if (layer_begin[i] == layer_begin[i + 1] || layer_begin[i - 1] == layer_begin[i])
            continue;
        const coord_t grow = scaled<coord_t>((i < offsets.size() ? offsets[i] : 0.) + 0.5);
        for (size_t a = layer_begin[i]; a < layer_begin[i + 1]; ++a) {
            BoundingBox bb = pieces[a].bb;
            bb.offset(grow);
            ExPolygons grown;
            for (size_t b = layer_begin[i - 1]; b < layer_begin[i]; ++b) {
                if (! bb.overlap(pieces[b].bb))
                    continue;
                if (grown.empty())
                    grown = offset_ex(*pieces[a].poly, float(grow));
                if (! intersection_ex(grown, ExPolygons{ *pieces[b].poly }).empty())
                    parent[uf_find(parent, a)] = uf_find(parent, b);
            }
        }
    }

    std::vector<std::vector<size_t>> groups;
    {
        std::vector<long> group_of(pieces.size(), -1);
        for (size_t k = 0; k < pieces.size(); ++k) {
            const size_t r = uf_find(parent, k);
            if (group_of[r] < 0) {
                group_of[r] = long(groups.size());
                groups.emplace_back();
            }
            groups[size_t(group_of[r])].push_back(k);
        }
    }

    const double flat_tan = std::tan(Geometry::deg2rad(LEVEL_SLOPE_DEG));
    std::vector<OverhangRegion> out;
    out.reserve(groups.size());
    for (const std::vector<size_t> &g : groups) {
        OverhangRegion r;
        r.first = std::numeric_limits<size_t>::max();
        r.last  = 0;
        ExPolygons shadow;
        double     a_sum = 0., flat = 0., z_sum = 0.;
        Vec2d      c_sum = Vec2d::Zero();
        std::vector<std::tuple<double, double, Vec2d>> samples; // area, z, centroid
        for (const size_t k : g) {
            const Piece &p = pieces[k];
            r.first        = std::min(r.first, p.layer);
            r.last         = std::max(r.last, p.layer);
            shadow.push_back(*p.poly);
            double       a = 0.;
            const Vec2d  c = centroid_of(*p.poly, a);
            a              = unscaled(unscaled(std::abs(a)));
            const double z = layers[p.layer].print_z;
            samples.emplace_back(a, z, c);
            a_sum += a;
            z_sum += a * z;
            c_sum += a * c;
            // A band at least layer height / tan(10 degrees) wide is close to level: width ~ 2 area / perimeter.
            double perimeter = unscaled(p.poly->contour.length());
            for (const Polygon &h : p.poly->holes)
                perimeter += unscaled(h.length());
            if (perimeter > EPSILON && 2. * a / perimeter >= layers[p.layer].height / flat_tan - EPSILON)
                flat += a;
        }
        if (a_sum <= EPSILON)
            continue;
        r.shadow = union_ex(shadow);
        r.area   = a_sum;
        r.level  = r.last - r.first < 2 || flat > 0.5 * a_sum;
        if (! r.level) {
            // The way the underside rises: the drift of the overhang's centroid with height.
            const double z_mean = z_sum / a_sum;
            const Vec2d  c_mean = c_sum / a_sum;
            double       szz    = 0.;
            Vec2d        scz    = Vec2d::Zero();
            for (const auto &[a, z, c] : samples) {
                szz += a * sqr(z - z_mean);
                scz += a * (z - z_mean) * (c - c_mean);
            }
            const Vec2d drift = szz > EPSILON ? Vec2d(scz / szz) : Vec2d::Zero();
            if (drift.norm() < SLOPE_MIN_DRIFT)
                r.level = true;
            else
                r.uphill = drift.normalized();
            // The local downhill direction, from the part's edge under each band: does it vary (curved)?
            std::vector<double> weight;
            for (const size_t k : g) {
                const Piece &p = pieces[k];
                if (p.layer > 0 && layers[p.layer - 1].islands != nullptr && ! layers[p.layer - 1].islands->empty())
                    add_slope_samples(*layers[p.layer - 1].islands, *p.poly, r.slope_at, r.slope_up, weight);
            }
            r.curved = slope_is_curved(r.slope_at, r.slope_up, weight, c_mean);
            if (! r.curved) {
                r.slope_at = std::vector<Vec2d>();
                r.slope_up = std::vector<Vec2d>();
            }
        }
        out.push_back(std::move(r));
    }
    std::sort(out.begin(), out.end(), [](const OverhangRegion &a, const OverhangRegion &b) { return a.first < b.first; });
    return out;
}

// --- placement ------------------------------------------------------------------------------------

// The minor axis (unit) of the points' spread.
static Vec2d minor_axis_of(const ExPolygons &expolys)
{
    Vec2d  mean = Vec2d::Zero();
    size_t cnt  = 0;
    for (const ExPolygon &e : expolys)
        for (const Point &p : e.contour.points) {
            mean += unscaled(p);
            ++cnt;
        }
    if (cnt < 2)
        return Vec2d(0., 1.);
    mean /= double(cnt);
    double cxx = 0., cxy = 0., cyy = 0.;
    for (const ExPolygon &e : expolys)
        for (const Point &p : e.contour.points) {
            const Vec2d d = unscaled(p) - mean;
            cxx += d.x() * d.x();
            cxy += d.x() * d.y();
            cyy += d.y() * d.y();
        }
    const double theta = 0.5 * std::atan2(2. * cxy, cxx - cyy);
    return Vec2d(-std::sin(theta), std::cos(theta));
}

static bool extent_along(const ExPolygons &expolys, const Vec2d &dir, double &lo, double &hi)
{
    lo = std::numeric_limits<double>::max();
    hi = std::numeric_limits<double>::lowest();
    for (const ExPolygon &e : expolys)
        for (const Point &p : e.contour.points) {
            const double s = unscaled(p).dot(dir);
            lo = std::min(lo, s);
            hi = std::max(hi, s);
        }
    return lo <= hi;
}

// Rows along `along` across `area` at most `spacing` apart, each in the middle of its share of `cover`'s
// width across them; the pieces inside `area` at least WALL_MIN_LENGTH long.
static Polylines rows_across(const ExPolygons &cover, const ExPolygons &area, const Vec2d &along, double spacing,
                             double min_len = WALL_MIN_LENGTH)
{
    Polylines   out;
    const Vec2d across(-along.y(), along.x());
    double      lo, hi, alo, ahi;
    if (cover.empty() || area.empty() || ! extent_along(cover, across, lo, hi) || ! extent_along(area, along, alo, ahi))
        return out;
    const double span = hi - lo;
    const size_t k    = std::max<size_t>(1, size_t(std::ceil(span / spacing - EPSILON)));
    for (size_t j = 0; j < k; ++j) {
        const double s = lo + span * (double(j) + 0.5) / double(k);
        const Polyline line(to_point(across * s + along * (alo - 1.)), to_point(across * s + along * (ahi + 1.)));
        for (Polyline &pl : intersection_pl(Polylines{ line }, area)) {
            if (unscaled(pl.length()) < min_len)
                continue;
            // Oriented along `along`: the first point is the low end.
            if ((unscaled(pl.last_point()) - unscaled(pl.first_point())).dot(along) < 0.)
                pl.reverse();
            out.push_back(std::move(pl));
        }
    }
    return out;
}

// Curved undersides: straight rows that follow the local downhill direction (r.slope_at / slope_up), inside `area`.
// Seeds lie along the runs of `area`'s outline that face uphill (outward normal within CURVED_RIM_MAX_DEG of the local
// uphill direction), at most `spacing` apart along the rim and each in the middle of its share, as rows_across spaces
// rows. From each seed a row runs downhill, in the direction the underside rises at the seed, until it leaves `area`
// or the local direction turns more than CURVED_ROW_MAX_TURN_DEG from its own. Where rows converge (towards a cone's
// tip) each stops half the spacing short of a row kept before it, rows meeting head on a wall and CURVED_HEAD_ON_GAP
// apart; the rows are kept in a halving order (seed 0, then the middle, then the quarters...), so the rows that reach
// in are spread evenly round the rim. Rows end up `min_len` long or are dropped. Each row's first point is its downhill
// end (it faces the part, for the tines), its last point is at the rim.
static Polylines curved_rows(const OverhangRegion &r, const ExPolygons &area, const WallSettings &st, double min_len)
{
    Polylines out;
    if (area.empty() || r.slope_at.empty())
        return out;
    // The local uphill direction: that of the nearest sample.
    auto up_at = [&r](const Vec2d &p) {
        size_t best   = 0;
        double best_d = std::numeric_limits<double>::max();
        for (size_t k = 0; k < r.slope_at.size(); ++k) {
            const double d = (r.slope_at[k] - p).squaredNorm();
            if (d < best_d) {
                best_d = d;
                best   = k;
            }
        }
        return r.slope_up[best];
    };
    const double cos_rim  = std::cos(Geometry::deg2rad(CURVED_RIM_MAX_DEG));
    const double cos_turn = std::cos(Geometry::deg2rad(CURVED_ROW_MAX_TURN_DEG));

    // Seeds along the uphill runs of the outline.
    std::vector<Vec2d> seeds;
    auto outline = [&](const Polygon &poly, bool hole) {
        if (poly.size() < 3)
            return;
        struct Step { Vec2d a, b; double len; bool up; };
        std::vector<Step> steps;
        // `area` on the left: a contour counter-clockwise, a hole clockwise.
        const bool flip = poly.is_counter_clockwise() == hole;
        for (size_t k = 0; k < poly.size(); ++k) {
            const Vec2d  a   = unscaled(poly.points[k]), b = unscaled(poly.points[(k + 1) % poly.size()]);
            const double len = (b - a).norm();
            if (len < EPSILON)
                continue;
            const Vec2d  d = (b - a) / len;
            const Vec2d  n = flip ? Vec2d(-d.y(), d.x()) : Vec2d(d.y(), -d.x());
            const size_t m = std::max<size_t>(1, size_t(std::ceil(len / SLOPE_SAMPLE)));
            for (size_t j = 0; j < m; ++j) {
                const Vec2d p0 = a + d * (len * double(j) / double(m)), p1 = a + d * (len * double(j + 1) / double(m));
                steps.push_back({ p0, p1, len / double(m), n.dot(up_at(0.5 * (p0 + p1))) > cos_rim });
            }
        }
        if (steps.empty())
            return;
        // Start after a step that does not face uphill, so no run is cut in two; all round: one closed run.
        size_t start = 0;
        for (size_t k = 0; k < steps.size(); ++k)
            if (! steps[k].up) {
                start = k + 1;
                break;
            }
        std::vector<const Step *> run;
        auto finish = [&]() {
            double len = 0.;
            for (const Step *s : run)
                len += s->len;
            if (len > EPSILON) {
                const size_t k = std::max<size_t>(1, size_t(std::ceil(len / st.spacing - EPSILON)));
                size_t       at = 0;
                double       done = 0.;
                for (size_t j = 0; j < k; ++j) {
                    const double target = len * (double(j) + 0.5) / double(k);
                    while (at + 1 < run.size() && done + run[at]->len < target) {
                        done += run[at]->len;
                        ++at;
                    }
                    const Step  &s = *run[at];
                    const double t = std::clamp((target - done) / s.len, 0., 1.);
                    seeds.push_back(s.a + (s.b - s.a) * t);
                }
            }
            run.clear();
        };
        for (size_t k = 0; k < steps.size(); ++k) {
            const Step &s = steps[(start + k) % steps.size()];
            if (s.up)
                run.push_back(&s);
            else if (! run.empty())
                finish();
        }
        if (! run.empty())
            finish();
    };
    for (const ExPolygon &e : area) {
        outline(e.contour, false);
        for (const Polygon &h : e.holes)
            outline(h, true);
    }
    if (seeds.empty())
        return out;

    // Each seed's row, cast downhill.
    const BoundingBox bb    = get_extents(area);
    const double      reach = unscaled(bb.size().cast<double>().norm()) + 2.;
    struct Row { Polyline pl; Vec2d up; };
    std::vector<Row> rows;
    for (const Vec2d &s : seeds) {
        const Vec2d    up = up_at(s);
        const Polyline line(to_point(s + up), to_point(s - up * reach));
        const Polyline *pick = nullptr;
        double          best = 1.;
        const Polylines pieces = intersection_pl(Polylines{ line }, area);
        for (const Polyline &pl : pieces) {
            const double d = std::min((unscaled(pl.first_point()) - s).norm(), (unscaled(pl.last_point()) - s).norm());
            if (d < best) {
                best = d;
                pick = &pl;
            }
        }
        if (pick == nullptr)
            continue;
        Vec2d rim = unscaled(pick->first_point()), low = unscaled(pick->last_point());
        if ((low - s).norm() < (rim - s).norm())
            std::swap(rim, low);
        const double len = (low - rim).norm();
        if (len < min_len)
            continue;
        const Vec2d dir  = (low - rim) / len;
        double      stop = len;
        for (double t = 0.5; t < len; t += 0.5)
            if (up_at(rim + dir * t).dot(up) < cos_turn) {
                stop = t;
                break;
            }
        if (stop < min_len)
            continue;
        rows.push_back({ Polyline(to_point(rim + dir * stop), to_point(rim)), up });
    }

    // Converging rows: kept in a halving order, each cut back from the rows kept before it.
    std::vector<size_t> order(rows.size());
    std::iota(order.begin(), order.end(), size_t(0));
    size_t bits = 0;
    while ((size_t(1) << bits) < rows.size())
        ++bits;
    auto reversed = [bits](size_t j) {
        size_t v = 0;
        for (size_t b = 0; b < bits; ++b)
            if ((j >> b) & 1)
                v |= size_t(1) << (bits - 1 - b);
        return v;
    };
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return reversed(a) < reversed(b); });
    std::vector<bool> kept(rows.size(), false);
    const double      head_on = st.fin.thickness + CURVED_HEAD_ON_GAP;
    const double      tol     = scaled<double>(0.01);
    for (const size_t j : order) {
        Polyline pl = rows[j].pl;
        Polygons keep_out;
        for (size_t q = 0; q < rows.size(); ++q)
            if (kept[q])
                // Round ends: a row meeting another's end head on is kept off it too.
                polygons_append(keep_out, offset(rows[q].pl, scaled<float>(rows[q].up.dot(rows[j].up) < -0.7 ? head_on : 0.5 * st.spacing),
                                                 ClipperLib::jtRound, scaled<double>(0.01), ClipperLib::etOpenRound));
        if (! keep_out.empty()) {
            const Point     rim  = pl.last_point();
            const Polylines left = diff_pl(Polylines{ pl }, union_(keep_out));
            const Polyline *pick = nullptr;
            for (const Polyline &piece : left)
                if ((piece.first_point() - rim).cast<double>().norm() < tol || (piece.last_point() - rim).cast<double>().norm() < tol) {
                    pick = &piece;
                    break;
                }
            if (pick == nullptr)
                continue;
            Polyline cut = *pick;
            if ((cut.first_point() - rim).cast<double>().norm() < tol)
                cut.reverse();
            // Straight: from its new downhill end to the rim.
            pl = Polyline(cut.first_point(), rim);
        }
        if (unscaled(pl.length()) < min_len)
            continue;
        rows[j].pl = std::move(pl);
        kept[j]    = true;
    }
    for (size_t j = 0; j < rows.size(); ++j)
        if (kept[j])
            out.push_back(std::move(rows[j].pl));
    return out;
}

// Cuts a rim line into pieces of at most WALL_RIM_MAX_LENGTH that turn at most WALL_RIM_MAX_TURN_DEG,
// WALL_RIM_BREAK apart; a closed line starts with a break, so no piece closes on itself.
static void split_rim(const Polyline &line, bool closed, Polylines &out)
{
    if (line.points.size() < 2)
        return;
    const double max_turn = Geometry::deg2rad(WALL_RIM_MAX_TURN_DEG) + 1e-3;
    std::vector<Vec2d> piece;
    double piece_len = 0., turn = 0.;
    double brk       = closed ? WALL_RIM_BREAK : 0.;
    Vec2d  last_dir  = Vec2d::Zero();
    auto finish = [&]() {
        if (piece.size() >= 2 && piece_len >= WALL_MIN_LENGTH - EPSILON) {
            Polyline pl;
            for (const Vec2d &v : piece)
                pl.points.push_back(to_point(v));
            out.push_back(std::move(pl));
        }
        piece.clear();
        piece_len = 0.;
        turn      = 0.;
        brk       = WALL_RIM_BREAK;
    };
    for (size_t k = 1; k < line.points.size(); ++k) {
        Vec2d       a   = unscaled(line.points[k - 1]);
        const Vec2d b   = unscaled(line.points[k]);
        double      len = (b - a).norm();
        if (len < EPSILON)
            continue;
        const Vec2d d = (b - a) / len;
        if (! piece.empty() && last_dir.squaredNorm() > 0.) {
            turn += std::acos(std::clamp(last_dir.dot(d), -1., 1.));
            if (turn > max_turn)
                finish();
        }
        while (len > EPSILON) {
            if (brk > 0.) {
                const double step = std::min(brk, len);
                a += d * step;
                len -= step;
                brk -= step;
                continue;
            }
            if (piece.empty())
                piece.push_back(a);
            const double room = WALL_RIM_MAX_LENGTH - piece_len;
            if (len <= room) {
                piece.push_back(b);
                piece_len += len;
                len = 0.;
            } else {
                a += d * room;
                piece.push_back(a);
                piece_len += room;
                len -= room;
                finish();
            }
        }
        last_dir = d;
    }
    finish();
}

// The distance (mm) from `pt` to the polyline.
static double distance_mm(const Polyline &pl, const Point &pt)
{
    double d = std::numeric_limits<double>::max();
    if (pl.points.size() == 1)
        d = unscaled((pl.points.front() - pt).cast<double>().norm());
    for (const Line &l : pl.lines())
        d = std::min(d, unscaled(l.distance_to(pt)));
    return d;
}

// A wall under a fin spot painted on a downward face (D8): along the long axis of the part's outline at the
// underside's layer, at most the spacing long, half a wall inside that outline. False when the spot lies on no layer
// outline (painted on a face the slices do not have).
static bool painted_wall(const std::vector<FinLayer> &layers, const WallSettings &st, const stabilizers::PaintedSpot &spot, FinWall &w)
{
    const Vec2d pos(spot.pos.x(), spot.pos.y());
    const Point pt   = to_point(pos);
    const double half = 0.5 * st.fin.thickness;
    // The underside's layer: the first above the spot whose outline has the spot (within 1 mm).
    size_t L = layers.size();
    for (size_t i = 1; i < layers.size(); ++i) {
        if (layers[i].print_z <= spot.pos.z() + EPSILON)
            continue;
        if (layers[i].print_z > spot.pos.z() + 1. + layers[i].height)
            break;
        if (layers[i].islands != nullptr &&
            std::any_of(layers[i].islands->begin(), layers[i].islands->end(),
                        [&pt](const ExPolygon &e) { return e.contains(pt) || unscaled((e.point_projection(pt) - pt).cast<double>().norm()) < 1.; })) {
            L = i;
            break;
        }
    }
    if (L >= layers.size())
        return false;
    // The outline piece the spot is on.
    const ExPolygon *own = nullptr;
    double           best = std::numeric_limits<double>::max();
    for (const ExPolygon &e : *layers[L].islands) {
        const double d = e.contains(pt) ? 0. : unscaled((e.point_projection(pt) - pt).cast<double>().norm());
        if (d < best) {
            best = d;
            own  = &e;
        }
    }
    if (own == nullptr)
        return false;
    const Vec2d      n         = minor_axis_of(ExPolygons{ *own });
    const Vec2d      along(n.y(), -n.x());
    const double     half_len  = std::max(0.5 * st.spacing, 0.5 * WALL_MIN_LENGTH);
    const ExPolygons inside    = offset_ex(*own, -scaled<float>(half));
    const Polylines  pieces    = intersection_pl(Polylines{ Polyline(to_point(pos - along * half_len), to_point(pos + along * half_len)) }, inside);
    const Polyline  *pick      = nullptr;
    best = std::numeric_limits<double>::max();
    for (const Polyline &pl : pieces) {
        const double d = distance_mm(pl, pt);
        if (d < best && unscaled(pl.length()) >= 1.) {
            best = d;
            pick = &pl;
        }
    }
    if (pick == nullptr || best > 1.)
        return false;
    w.centre  = *pick;
    w.painted = true;
    w.spot    = spot.pos;
    w.top_z   = layers[L].print_z;
    return true;
}

void place_walls(const std::vector<FinLayer> &layers, const WallSettings &st, const std::vector<double> &offsets, WallPlan &plan,
                 const std::vector<stabilizers::PaintedSpot> *painted)
{
    plan.overhangs = detect_overhangs(layers, offsets);
    plan.regions   = overhang_regions(layers, plan.overhangs, offsets);
    if (! st.on())
        return;
    const double half  = 0.5 * st.fin.thickness;
    const bool   full  = st.mode == sfwFull;
    // Full keeps short walls under small overhangs.
    const double min_len = full ? WALL_MIN_LENGTH_FULL : WALL_MIN_LENGTH;
    double       top   = 0.;
    for (size_t ri = 0; ri < plan.regions.size(); ++ri) {
        const OverhangRegion &r = plan.regions[ri];
        // Too small to hold a wall.
        if (r.area < min_len * st.fin.thickness)
            continue;
        // Full stands walls on the part, so a wall could end up inside a hole or slot too narrow to pull it out of:
        // none under a ceiling whose free space under it has no WALL_SMALL_HOLE wide room on any layer, from the one
        // below the ceiling down to where that space closes (a bore's floor) or the bed. A bore is widest well below
        // the ceiling's first overhang layer, so every layer counts, not only the next one.
        if (full && r.first > 0) {
            const ExPolygons around = offset_ex(r.shadow, scaled<float>(WALL_SMALL_HOLE));
            bool             room   = false;
            for (size_t j = r.first; j-- > 0 && ! room;) {
                const ExPolygons open_space = layers[j].islands == nullptr || layers[j].islands->empty() ? around : diff_ex(around, *layers[j].islands);
                // The space under the ceiling closes here: a floor.
                if (intersection_ex(open_space, r.shadow).empty())
                    break;
                room = ! intersection_ex(opening_ex(open_space, scaled<float>(0.5 * WALL_SMALL_HOLE)), r.shadow).empty();
            }
            if (! room) {
                plan.regions[ri].small_hole = true;
                ++plan.report.small_holes;
                continue;
            }
        }
        ++plan.report.regions;
        const double top_z  = layers[r.last].print_z;
        auto add = [&](Polyline &&pl, bool rim, bool tined) {
            FinWall w;
            w.centre = std::move(pl);
            w.region = ri;
            w.rim    = rim;
            w.tined  = tined;
            w.top_z  = top_z;
            if (tined) {
                w.tine_from = r.first > 0 ? r.first - 1 : 0;
                w.tine_to   = r.last;
                top         = std::max(top, top_z);
            }
            plan.walls.push_back(std::move(w));
            ++(rim ? plan.report.rims : plan.report.rows);
        };
        // A curved underside: rows downhill along the local direction, their low ends at the part (tined). The shadow is
        // closed first (CURVED_SHADOW_CLOSING): on a steep cone a layer's band is a thin ring that can come out in
        // pieces, and the specks dropped would leave cracks that cut the rim and the rows short. When no row fits, the
        // region gets the placement it would have had otherwise and is not curved.
        if (r.curved) {
            Polylines curved = curved_rows(r, offset_ex(closing_ex(r.shadow, scaled<float>(CURVED_SHADOW_CLOSING)), -scaled<float>(half)), st, min_len);
            if (! curved.empty()) {
                ++plan.report.curved_regions;
                for (Polyline &pl : curved)
                    add(std::move(pl), false, true);
                continue;
            }
            plan.regions[ri].curved   = false;
            plan.regions[ri].slope_at = std::vector<Vec2d>();
            plan.regions[ri].slope_up = std::vector<Vec2d>();
        }
        if (r.level) {
            ++plan.report.level_regions;
            // The rim: the free edge, half a wall in. Not where the underside hangs from the part below it.
            const ExPolygons inset = offset_ex(r.shadow, -scaled<float>(half));
            Polylines        edge;
            for (const ExPolygon &e : inset) {
                edge.push_back(e.contour.split_at_first_point());
                for (const Polygon &h : e.holes)
                    edge.push_back(h.split_at_first_point());
            }
            const ExPolygons *below = r.first > 0 ? layers[r.first - 1].islands : nullptr;
            if (below != nullptr && ! below->empty()) {
                const double attach = (r.first < offsets.size() ? offsets[r.first] : 0.) + half + st.fin.gap + 1.;
                edge = diff_pl(edge, offset(*below, scaled<float>(attach)));
            }
            Polylines pieces;
            for (const Polyline &pl : edge)
                split_rim(pl, pl.points.size() > 2 && pl.first_point() == pl.last_point(), pieces);
            for (Polyline &pl : pieces)
                add(std::move(pl), true, false);
            // Rows along the long axis, wherever the underside is more than half the spacing from the rim.
            const ExPolygons interior = offset_ex(r.shadow, -scaled<float>(half + 0.5 * st.spacing));
            if (! interior.empty()) {
                const Vec2d      n     = minor_axis_of(r.shadow);
                const Vec2d      along(n.y(), -n.x());
                const ExPolygons area  = offset_ex(r.shadow, -scaled<float>(half + st.fin.thickness + WALL_ROW_RIM_CLEARANCE));
                for (Polyline &pl : rows_across(interior, area, along, st.spacing, min_len))
                    add(std::move(pl), false, false);
            }
        } else {
            // Rows downhill: their low ends meet the part under the slope, sideways, and take tines there.
            const ExPolygons area = offset_ex(r.shadow, -scaled<float>(half));
            for (Polyline &pl : rows_across(area, area, r.uphill, st.spacing, min_len))
                add(std::move(pl), false, true);
        }
    }
    // Fin spots painted on downward faces (D8): a wall under each, unless an automatic wall already stands within half
    // the spacing of it and reaches its height.
    if (painted != nullptr) {
        const size_t n_auto = plan.walls.size();
        for (const stabilizers::PaintedSpot &spot : *painted) {
            if (! is_downward_spot(spot))
                continue;
            ++plan.report.painted;
            const Point pt = to_point(Vec2d(spot.pos.x(), spot.pos.y()));
            if (std::any_of(plan.walls.begin(), plan.walls.begin() + n_auto, [&](const FinWall &w) {
                    return w.top_z >= spot.pos.z() - EPSILON && distance_mm(w.centre, pt) < 0.5 * st.spacing;
                })) {
                ++plan.report.painted_on_auto;
                continue;
            }
            FinWall w;
            w.region = plan.regions.size();
            if (! painted_wall(layers, st, spot, w)) {
                plan.report.painted_unreachable.push_back(spot.pos);
                continue;
            }
            plan.walls.push_back(std::move(w));
            ++plan.report.painted_placed;
        }
    }
    plan.tine_layers = top > 0. ? tine_layers(layers, st.fin, top) : std::vector<size_t>();
}

// --- slicing --------------------------------------------------------------------------------------

// A row as a fin, for make_tine: its centre line from 3 mm behind its first point (the part side), with no
// slope at its outer end.
static Fin row_fin(const FinWall &w)
{
    Fin         f;
    const Vec2d a = unscaled(w.centre.first_point()), b = unscaled(w.centre.last_point());
    const Vec2d d = b - a;
    f.dir         = d.norm() > EPSILON ? Vec2d(d.normalized()) : Vec2d(1., 0.);
    f.origin      = a - f.dir * 3.;
    f.reach       = d.norm() + 3.;
    f.edge        = f.reach;
    f.top_z       = std::numeric_limits<double>::max() / 4.;
    return f;
}

static double wall_half_at(const WallSettings &st, double z)
{
    return 0.5 * st.fin.thickness + std::clamp(FOOT_HEIGHT - z, 0., FOOT_GROWTH);
}

// --- cutouts --------------------------------------------------------------------------------------
//
// Diamond windows (support_fin_wall_cutouts, PR 4). The rails, posts, webs and roof rule follow Support Fins
// (gittrahan/support-fins, printfins.com, MIT), after Slant3D's designed-in supports; the layout and the code are
// EdgeSlicer's own. A wall is sliced solid first (slice_band: each layer stands on the one below, so a window cut there
// would become a slot open to the top); the windows are then taken out of the printed bodies only.

namespace {

// One wall's printed pieces on one object layer, held back until its windows are known.
struct CutPiece
{
    size_t     layer = 0;
    ExPolygons body;
    Polylines  tips;
    ExPolygons tip_area;
    bool       has_tine = false;
    Polyline   tine;
    ExPolygon  tine_area;
};

// A straight run of a wall's centre line: from `a` along unit `d`, `len` mm.
struct CutRun
{
    Vec2d  a;
    Vec2d  d;
    double len;
};

// A diamond window in a run's (s, z) plane: centre (sc, zc), half width hw along the run, half height hh.
struct CutWindow
{
    Vec2d  a;
    Vec2d  d;
    double sc, zc, hw, hh;
};

} // namespace

// The centre line cut where it turns more than CUTOUT_RUN_MAX_TURN_DEG from a run's first direction.
static std::vector<CutRun> straight_runs(const Polyline &pl)
{
    std::vector<CutRun> out;
    if (pl.points.size() < 2)
        return out;
    const double max_turn = Geometry::deg2rad(CUTOUT_RUN_MAX_TURN_DEG);
    size_t       start    = 0;
    Vec2d        d0       = Vec2d::Zero();
    auto close = [&](size_t end) {
        const Vec2d  a   = unscaled(pl.points[start]), b = unscaled(pl.points[end]);
        const double len = (b - a).norm();
        if (len > EPSILON)
            out.push_back({ a, Vec2d((b - a) / len), len });
    };
    for (size_t k = 1; k < pl.points.size(); ++k) {
        const Vec2d  seg = unscaled(pl.points[k]) - unscaled(pl.points[k - 1]);
        const double l   = seg.norm();
        if (l < EPSILON)
            continue;
        const Vec2d d = seg / l;
        if (d0.squaredNorm() == 0.)
            d0 = d;
        else if (std::acos(std::clamp(d0.dot(d), -1., 1.)) > max_turn) {
            close(k - 1);
            start = k - 1;
            d0    = d;
        }
    }
    close(pl.points.size() - 1);
    return out;
}

// The windows of one wall, laid out on its own height profile: per station along each run, the bottom and top of the
// contiguous solid body over it (layers in `pieces` order, which is bottom up).
static std::vector<CutWindow> diamond_windows(const std::vector<FinLayer> &layers, const Polyline &centre, const std::vector<CutPiece> &pieces)
{
    std::vector<CutWindow> out;
    if (pieces.empty())
        return out;
    const double tan_roof = std::tan(Geometry::deg2rad(CUTOUT_ROOF_DEG));
    std::vector<std::vector<BoundingBox>> bbs(pieces.size());
    for (size_t p = 0; p < pieces.size(); ++p)
        for (const ExPolygon &e : pieces[p].body)
            bbs[p].push_back(get_extents(e.contour));
    auto inside = [&](size_t p, const Point &pt) {
        for (size_t k = 0; k < pieces[p].body.size(); ++k)
            if (bbs[p][k].contains(pt) && pieces[p].body[k].contains(pt))
                return true;
        return false;
    };
    // Where the tines attach (their wall end) and their layer's bottom and top.
    struct TineAt { Vec2d p; double z0, z1; };
    std::vector<TineAt> tines;
    for (const CutPiece &pc : pieces)
        if (pc.has_tine && ! pc.tine.points.empty())
            tines.push_back({ unscaled(pc.tine.first_point()), layers[pc.layer].print_z - layers[pc.layer].height, layers[pc.layer].print_z });

    for (const CutRun &run : straight_runs(centre)) {
        // End posts at both ends of the run (a wall's ends, or a corner).
        const double room = run.len - 2. * CUTOUT_END_POST;
        if (room < CUTOUT_MIN_HOLE - EPSILON)
            continue;
        // The profile: zb[k] the bottom, zt[k] the top of the solid body over station k (-1: none).
        const size_t        ns = size_t(std::floor(run.len / CUTOUT_STATION)) + 1;
        std::vector<double> st_s(ns), zb(ns, -1.), zt(ns, -1.);
        for (size_t k = 0; k < ns; ++k) {
            st_s[k]        = std::min(run.len, double(k) * CUTOUT_STATION);
            const Point pt = to_point(run.a + run.d * st_s[k]);
            size_t      last  = 0;
            bool        found = false;
            for (size_t p = 0; p < pieces.size(); ++p) {
                const size_t li = pieces[p].layer;
                if (! inside(p, pt) || (found && li != last + 1)) {
                    if (found)
                        break;
                    continue;
                }
                if (! found)
                    zb[k] = layers[li].print_z - layers[li].height;
                zt[k] = layers[li].print_z;
                last  = li;
                found = true;
            }
        }
        // Columns: as many windows of at most CUTOUT_MAX_HOLE as fit along the run with CUTOUT_WEB between them.
        size_t cols  = std::max<size_t>(1, size_t(std::ceil((room + CUTOUT_WEB) / (CUTOUT_MAX_HOLE + CUTOUT_WEB) - EPSILON)));
        double width = (room + CUTOUT_WEB) / double(cols) - CUTOUT_WEB;
        if (width < CUTOUT_MIN_HOLE - EPSILON && cols > 1) {
            --cols;
            width = (room + CUTOUT_WEB) / double(cols) - CUTOUT_WEB;
        }
        width              = std::min(width, CUTOUT_MAX_HOLE);
        const double total = double(cols) * width + double(cols - 1) * CUTOUT_WEB;
        const double s0    = CUTOUT_END_POST + 0.5 * (room - total);
        for (size_t c = 0; c < cols; ++c) {
            const double sc = s0 + 0.5 * width + double(c) * (width + CUTOUT_WEB);
            // The widest window that fits this column, narrowed step by step down to CUTOUT_MIN_HOLE.
            for (double hw = 0.5 * width;;) {
                const double hh = hw * tan_roof;
                // Window centres zc that keep the rails over and under it at every station it spans, and the wall solid
                // beside it (the web or post) from a rail under its widest row to a rail over it.
                double lo = std::numeric_limits<double>::lowest(), hi = std::numeric_limits<double>::max();
                bool   ok = true;
                for (size_t k = 0; k < ns && ok; ++k) {
                    const double ds = std::abs(st_s[k] - sc);
                    if (ds > hw + CUTOUT_WEB + EPSILON)
                        continue;
                    if (zb[k] < 0.) {
                        ok = false;
                        break;
                    }
                    const double f = ds < hw ? hh * (1. - ds / hw) : 0.;
                    lo             = std::max(lo, zb[k] + CUTOUT_FOOT_RAIL + f);
                    hi             = std::min(hi, zt[k] - CUTOUT_TIP_RAIL - f);
                }
                if (ok && lo <= hi + EPSILON) {
                    // Stacked windows, CUTOUT_WEB apart, centred in the room.
                    const double pitch = 2. * hh + CUTOUT_WEB;
                    const size_t m     = size_t(std::floor(std::max(0., hi - lo) / pitch + EPSILON)) + 1;
                    const double z0    = lo + 0.5 * (std::max(0., hi - lo) - double(m - 1) * pitch);
                    for (size_t j = 0; j < m; ++j) {
                        const double zc = z0 + double(j) * pitch;
                        // Never where a tine attaches: no point of the window within a post's length along the wall and a
                        // rail's height of it (the tine is inside the window grown by that box).
                        const bool near_tine = std::any_of(tines.begin(), tines.end(), [&](const TineAt &t) {
                            const Vec2d  rel = t.p - run.a;
                            const double off = std::abs(rel.x() * run.d.y() - rel.y() * run.d.x());
                            if (off >= CUTOUT_END_POST)
                                return false;
                            const double ds = std::max(0., std::abs(rel.dot(run.d) - sc) - CUTOUT_END_POST);
                            const double dz = std::max(0., std::max(t.z0 - zc, zc - t.z1) - CUTOUT_TIP_RAIL);
                            return ds / hw + dz / hh < 1. + EPSILON;
                        });
                        if (! near_tine)
                            out.push_back({ run.a, run.d, sc, zc, hw, hh });
                    }
                    break;
                }
                if (hw <= 0.5 * CUTOUT_MIN_HOLE + EPSILON)
                    break;
                hw = std::max(0.5 * CUTOUT_MIN_HOLE, 0.85 * hw);
            }
        }
    }
    return out;
}

// What a window takes out of a layer: its width through the whole layer (the narrower of its widths at the layer's
// bottom and top, so the roof steps in by layer height / tan(CUTOUT_ROOF_DEG) per layer), across the wall by `reach`.
static ExPolygons window_cut(const CutWindow &win, const FinLayer &layer, double reach)
{
    const double z0 = layer.print_z - layer.height, z1 = layer.print_z;
    auto half_at = [&win](double z) { return win.hw * (1. - std::abs(z - win.zc) / win.hh); };
    const double half = std::min(half_at(z0), half_at(z1));
    if (half <= 0.005)
        return {};
    const Vec2d n(-win.d.y(), win.d.x());
    const Vec2d p0 = win.a + win.d * (win.sc - half), p1 = win.a + win.d * (win.sc + half);
    // Counter-clockwise: along d, then back on the left (n).
    return ExPolygons{ ExPolygon(Polygon({ to_point(p0 - n * reach), to_point(p1 - n * reach), to_point(p1 + n * reach), to_point(p0 + n * reach) })) };
}

std::vector<WallSlice> slice_walls(const std::vector<FinLayer> &layers, const WallSettings &st, const WallPlan &plan,
                                   const std::vector<ExPolygons> *obstacles, const std::vector<ExPolygons> *blockers,
                                   WallReport *report, const std::function<void()> &throw_if_canceled,
                                   const std::vector<ExPolygons> *clip_in)
{
    const size_t           n = layers.size();
    std::vector<WallSlice> out(n);
    if (plan.walls.empty())
        return out;
    const double w        = st.fin.line_width;
    const float  half_w   = scaled<float>(0.5 * w);
    const double min_area = sqr(scaled<double>(0.3));
    double       max_top  = 0.;
    for (const FinWall &wall : plan.walls)
        max_top = std::max(max_top, wall.top_z);

    // By the layers' bottoms: the space under a ceiling is the gap rounded up to whole layers (D6).
    std::vector<ExPolygons>        clip_own;
    if (clip_in == nullptr || clip_in->size() != n)
        clip_own = part_clearance(layers, st.fin.gap, true);
    const std::vector<ExPolygons> &clip     = clip_in != nullptr && clip_in->size() == n ? *clip_in : clip_own;
    const std::vector<ExPolygons> keep_out = grown_obstacles(n, obstacles, w);
    // The tip zone of a layer: what the part takes from a wall on the layers up to WALL_TIP_HEIGHT above it.
    std::vector<ExPolygons> tip_zone(n);
    for (size_t i = 0; i < n && layers[i].print_z <= max_top + EPSILON; ++i) {
        ExPolygons z;
        for (size_t k = i + 1; k < n && layers[k].print_z <= layers[i].print_z + WALL_TIP_HEIGHT + EPSILON; ++k)
            expolygons_append(z, clip[k]);
        if (! z.empty())
            tip_zone[i] = union_ex(z);
    }
    const std::set<size_t> tine_set(plan.tine_layers.begin(), plan.tine_layers.end());
    // Full: walls may start on the part's top a gap below (whole layers), not only on the bed.
    std::vector<ExPolygons>        tops_own;
    const bool                     full = st.mode == sfwFull;
    if (full && plan.standable.size() != n)
        tops_own = part_tops(layers, st.fin.gap);
    const std::vector<ExPolygons> *standable = ! full ? nullptr : plan.standable.size() == n ? &plan.standable : &tops_own;
    // Cutouts: a wall's pieces are held back until its windows are known (none: appended at once, as before).
    const bool             cut        = st.cutouts == sfwcDiamond;
    const double           cut_reach  = 0.5 * st.fin.thickness + FOOT_GROWTH + w;
    std::vector<CutPiece>  pieces;

    for (const FinWall &wall : plan.walls) {
        pieces.clear();
        if (throw_if_canceled)
            throw_if_canceled();
        // A painted support blocker anywhere along the wall removes it.
        if (blockers != nullptr) {
            bool blocked = false;
            for (size_t i = 0; i < n && i < blockers->size() && ! blocked; ++i) {
                if (layers[i].print_z > wall.top_z + EPSILON)
                    break;
                if (! (*blockers)[i].empty())
                    blocked = ! intersection_ex((*blockers)[i],
                                                union_ex(offset(wall.centre, scaled<float>(wall_half_at(st, layers[i].print_z) + st.fin.gap + w))))
                                    .empty();
            }
            if (blocked) {
                if (report != nullptr)
                    ++report->blocked;
                continue;
            }
        }
        const Fin tine_fin = wall.tined ? row_fin(wall) : Fin();
        // A painted wall must reach up to under its spot (the fins' rule: within 2 mm).
        bool reached = ! wall.painted;
        bool stood   = false;
        auto band_at = [&](size_t i, ExPolygons &b) {
            const double z = layers[i].print_z;
            if (z > wall.top_z + EPSILON)
                return false;
            b = union_ex(offset(wall.centre, scaled<float>(wall_half_at(st, z))));
            return ! b.empty();
        };
        auto on_layer = [&](size_t i, ExPolygons &sec) {
            WallSlice &o = out[i];
            // The top WALL_TIP_HEIGHT under the ceiling is one bead along the centre line.
            ExPolygons tip_part = tip_zone[i].empty() ? ExPolygons() : intersection_ex(sec, tip_zone[i]);
            ExPolygons body     = tip_part.empty() ? sec : diff_ex(sec, tip_zone[i]);
            // A body too thin for a loop (under 1.1 lines) would not print, so it is not there to stand on either.
            body = opening_ex(body, scaled<float>(0.55 * w));
            body.erase(std::remove_if(body.begin(), body.end(), [min_area](const ExPolygon &e) { return e.area() < min_area; }), body.end());
            Polylines  tips;
            ExPolygons tip_area;
            if (! tip_part.empty()) {
                // However short: the bead is the narrowed top the next layer stands on, so it grows to the full tip
                // height layer by layer instead of the wall end retreating ahead of a slope.
                tips = intersection_pl(Polylines{ wall.centre }, tip_part);
                tips.erase(std::remove_if(tips.begin(), tips.end(), [](const Polyline &p) { return unscaled(p.length()) < 0.05; }), tips.end());
                if (! tips.empty())
                    tip_area = intersection_ex(union_ex(offset(tips, half_w)), sec);
            }
            // What the next layer stands on: the body and the bead.
            sec = body;
            expolygons_append(sec, tip_area);
            if (sec.size() > 1)
                sec = union_ex(sec);
            if (sec.empty())
                return;
            // Its first section: on the bed (Auto: always layer 0), or on the part's top (Full).
            if (! stood) {
                stood = true;
                if (report != nullptr) {
                    ++report->walls_standing;
                    if (i > 0)
                        ++report->on_part;
                }
            }
            if (wall.painted && layers[i].print_z >= wall.spot.z() - 2. - EPSILON)
                reached = true;
            CutPiece *pc = nullptr;
            if (cut) {
                pieces.emplace_back();
                pc           = &pieces.back();
                pc->layer    = i;
                pc->body     = std::move(body);
                pc->tips     = std::move(tips);
                pc->tip_area = std::move(tip_area);
            } else {
                expolygons_append(o.body, std::move(body));
                polylines_append(o.tips, std::move(tips));
                expolygons_append(o.tip_areas, std::move(tip_area));
            }
            // End tines where a row meets the sloped underside sideways, on the part's own layers.
            if (wall.tined && i >= wall.tine_from && i <= wall.tine_to && tine_set.count(i) && ! sec.empty()) {
                Polyline  path;
                ExPolygon area;
                if (make_tine(tine_fin, layers[i], sec, st.fin, path, area)) {
                    if (! keep_out[i].empty() && ! intersection_ex(ExPolygons{ area }, keep_out[i]).empty()) {
                        if (report != nullptr)
                            ++report->tines_skipped;
                    } else {
                        if (pc != nullptr) {
                            pc->has_tine  = true;
                            pc->tine      = std::move(path);
                            pc->tine_area = std::move(area);
                        } else {
                            o.tines.push_back(std::move(path));
                            o.tine_areas.push_back(std::move(area));
                        }
                        if (report != nullptr)
                            ++report->tines;
                    }
                }
            }
        };
        slice_band(layers, clip, keep_out, w, band_at, nullptr, on_layer, standable);
        if (cut && ! pieces.empty()) {
            // The windows come out of the bodies only; the tips, tines and what each layer stood on stay solid.
            const std::vector<CutWindow> windows = diamond_windows(layers, wall.centre, pieces);
            if (report != nullptr && ! windows.empty()) {
                report->windows += windows.size();
                ++report->cut_walls;
            }
            for (CutPiece &p : pieces) {
                WallSlice &o = out[p.layer];
                if (! windows.empty() && ! p.body.empty()) {
                    ExPolygons cuts;
                    for (const CutWindow &win : windows)
                        expolygons_append(cuts, window_cut(win, layers[p.layer], cut_reach));
                    if (! cuts.empty()) {
                        ExPolygons taken = intersection_ex(p.body, cuts);
                        if (! taken.empty()) {
                            p.body = diff_ex(p.body, cuts);
                            expolygons_append(o.cuts, std::move(taken));
                        }
                    }
                }
                expolygons_append(o.body, std::move(p.body));
                polylines_append(o.tips, std::move(p.tips));
                expolygons_append(o.tip_areas, std::move(p.tip_area));
                if (p.has_tine) {
                    o.tines.push_back(std::move(p.tine));
                    o.tine_areas.push_back(std::move(p.tine_area));
                }
            }
        }
        if (! reached && report != nullptr)
            report->painted_unreachable.push_back(wall.spot);
    }
    for (WallSlice &s : out) {
        if (s.body.size() > 1)
            s.body = union_ex(s.body);
        if (s.tip_areas.size() > 1)
            s.tip_areas = union_ex(s.tip_areas);
        if (s.cuts.size() > 1)
            s.cuts = union_ex(s.cuts);
    }
    return out;
}

std::vector<ExPolygons> wall_footprints(const std::vector<WallSlice> &slices)
{
    std::vector<ExPolygons> out(slices.size());
    for (size_t i = 0; i < slices.size(); ++i) {
        const WallSlice &s = slices[i];
        if (s.body.empty() && s.tip_areas.empty() && s.tine_areas.empty() && s.cuts.empty())
            continue;
        ExPolygons f = s.body;
        expolygons_append(f, s.tip_areas);
        expolygons_append(f, s.tine_areas);
        // The windows count as wall: nothing else prints in them.
        expolygons_append(f, s.cuts);
        out[i] = union_ex(f);
    }
    return out;
}

std::vector<ExPolygons> part_tops(const std::vector<FinLayer> &layers, double gap)
{
    const size_t            n = layers.size();
    std::vector<ExPolygons> out(n);
    for (size_t i = 1; i < n; ++i) {
        const double bottom = layers[i].print_z - layers[i].height;
        // The highest layer whose top is at least the gap under this layer's bottom.
        size_t t = n;
        for (size_t j = i; j-- > 0;)
            if (layers[j].print_z <= bottom - gap + EPSILON) {
                t = j;
                break;
            }
        if (t >= n || layers[t].islands == nullptr || layers[t].islands->empty())
            continue;
        // Less what lies on it below layer i (layer i's own part is in the clearance already).
        ExPolygons above;
        for (size_t j = t + 1; j < i; ++j)
            if (layers[j].islands != nullptr)
                expolygons_append(above, *layers[j].islands);
        out[i] = above.empty() ? *layers[t].islands : diff_ex(*layers[t].islands, offset_ex(union_ex(above), scaled<float>(gap)));
    }
    return out;
}

std::vector<ExPolygons> held_areas(const std::vector<FinLayer> &layers, const WallSettings &st, const std::vector<WallSlice> &slices)
{
    const size_t                  n    = layers.size();
    std::vector<ExPolygons>       held(n);
    const std::vector<ExPolygons> foot = wall_footprints(slices);
    for (size_t i = 1; i < n && i < foot.size(); ++i) {
        const ExPolygons *cur = layers[i].islands, *lower = layers[i - 1].islands;
        if (cur == nullptr || cur->empty())
            continue;
        // The wall tops that stand under this layer's bottom by at most the gap and a layer.
        const double bottom = layers[i].print_z - layers[i].height;
        ExPolygons   close_by;
        for (size_t j = i; j-- > 0;) {
            if (layers[j].print_z < bottom - st.fin.gap - std::max(layers[i].height, layers[j].height) - EPSILON)
                break;
            expolygons_append(close_by, foot[j]);
        }
        if (close_by.empty())
            continue;
        // Everything past the layer below (the generators' overhangs lie inside it).
        const ExPolygons over = lower == nullptr || lower->empty() ? *cur : diff_ex(*cur, *lower);
        if (over.empty())
            continue;
        // Within half the spacing of a wall top, or within half the spacing of the part the underside hangs from and
        // the spacing of a wall top (it bridges from the part to the wall).
        const ExPolygons tops    = union_ex(close_by);
        ExPolygons       holders = offset_ex(tops, scaled<float>(0.5 * st.spacing));
        if (lower != nullptr && ! lower->empty())
            expolygons_append(holders, intersection_ex(offset_ex(*lower, scaled<float>(0.5 * st.spacing)), offset_ex(tops, scaled<float>(st.spacing))));
        held[i] = intersection_ex(over, union_ex(holders));
    }
    return held;
}

WallPlan plan_walls(const std::vector<FinLayer> &layers, const WallSettings &st, const std::vector<double> &offsets,
                    const std::vector<ExPolygons> *obstacles, const std::vector<ExPolygons> *blockers,
                    const std::function<void()> &throw_if_canceled,
                    const std::vector<stabilizers::PaintedSpot> *painted, const std::vector<ExPolygons> *fin_obstacles)
{
    WallPlan plan;
    if (! st.on() || layers.size() < 2)
        return plan;
    ++s_wall_plans;
    place_walls(layers, st, offsets, plan, painted);
    if (throw_if_canceled)
        throw_if_canceled();
    const size_t n = layers.size();
    plan.clip = part_clearance(layers, st.fin.gap, true);
    if (st.mode == sfwFull)
        plan.standable = part_tops(layers, st.fin.gap);
    // The edge fins on the same object are obstacles like the blocker volumes (one plan for both): count what they
    // take against the walls sliced without them.
    const bool with_fins = fin_obstacles != nullptr && std::any_of(fin_obstacles->begin(), fin_obstacles->end(), [](const ExPolygons &f) { return ! f.empty(); });
    std::vector<ExPolygons> all_obstacles;
    if (with_fins) {
        all_obstacles.assign(n, ExPolygons());
        for (size_t i = 0; i < n; ++i) {
            if (obstacles != nullptr && i < obstacles->size())
                all_obstacles[i] = (*obstacles)[i];
            if (i < fin_obstacles->size() && ! (*fin_obstacles)[i].empty()) {
                expolygons_append(all_obstacles[i], (*fin_obstacles)[i]);
                all_obstacles[i] = union_ex(all_obstacles[i]);
            }
        }
    }
    // The painted spots place_walls could not place stay reported whatever the slicing does.
    const std::vector<Vec3d> place_unreachable = plan.report.painted_unreachable;
    auto slice_all = [&]() {
        WallReport &r = plan.report;
        r.walls_standing = r.tines = r.tines_skipped = r.blocked = r.on_part = r.windows = r.cut_walls = 0;
        r.painted_unreachable = place_unreachable;
        if (with_fins) {
            WallReport free_report = r;
            free_report.painted_unreachable.clear();
            slice_walls(layers, st, plan, obstacles, blockers, &free_report, throw_if_canceled, &plan.clip);
            plan.slices = slice_walls(layers, st, plan, &all_obstacles, blockers, &r, throw_if_canceled, &plan.clip);
            r.walls_lost_to_fins = free_report.walls_standing > r.walls_standing ? free_report.walls_standing - r.walls_standing : 0;
            r.tines_lost_to_fins = free_report.tines > r.tines ? free_report.tines - r.tines : 0;
        } else
            plan.slices = slice_walls(layers, st, plan, obstacles, blockers, &r, throw_if_canceled, &plan.clip);
        plan.footprint = wall_footprints(plan.slices);
        plan.held      = held_areas(layers, st, plan.slices);
    };
    slice_all();
    const double min_area = min_area_scaled(OVERHANG_MIN_AREA);
    // What no wall holds on layer i.
    auto bare_at = [&](size_t i) {
        ExPolygons bare = i < plan.held.size() && ! plan.held[i].empty() ? diff_ex(plan.overhangs[i], plan.held[i]) : plan.overhangs[i];
        return opening_ex(bare, scaled<float>(0.1));
    };
    // Full: fill rows under what the first pass left bare, region by region (plain walls, as short as
    // WALL_MIN_LENGTH_FULL), then the plan is sliced again with them.
    if (st.mode == sfwFull) {
        const double half  = 0.5 * st.fin.thickness;
        const size_t before = plan.walls.size();
        for (size_t ri = 0; ri < plan.regions.size(); ++ri) {
            const OverhangRegion &r = plan.regions[ri];
            if (r.small_hole)
                continue;
            ExPolygons            bare;
            for (size_t i = r.first; i <= r.last && i < plan.overhangs.size(); ++i)
                if (! plan.overhangs[i].empty())
                    expolygons_append(bare, intersection_ex(bare_at(i), r.shadow));
            if (bare.empty())
                continue;
            bare = opening_ex(union_ex(bare), scaled<float>(0.5));
            double a = 0.;
            for (const ExPolygon &e : bare)
                a += e.area();
            if (a < WALL_MIN_LENGTH_FULL * st.fin.thickness * sqr(scaled<double>(1.)))
                continue;
            ExPolygons area = offset_ex(bare, -scaled<float>(half));
            // A curved region's rows converge, so the bare wedges between them reach close to their ends: fill rows keep
            // clear of them (curved regions only; the others as before).
            if (r.curved && ! area.empty()) {
                Polylines own;
                for (size_t k = 0; k < before; ++k)
                    if (plan.walls[k].region == ri)
                        own.push_back(plan.walls[k].centre);
                if (! own.empty())
                    area = diff_ex(area, offset(own, scaled<float>(st.fin.thickness + CURVED_HEAD_ON_GAP), ClipperLib::jtRound, scaled<double>(0.01),
                                                ClipperLib::etOpenRound));
            }
            if (area.empty())
                continue;
            const Vec2d n_axis = minor_axis_of(bare);
            const Vec2d along(n_axis.y(), -n_axis.x());
            for (Polyline &pl : rows_across(bare, area, along, st.spacing, WALL_MIN_LENGTH_FULL)) {
                FinWall w;
                w.centre = std::move(pl);
                w.region = ri;
                w.top_z  = layers[r.last].print_z;
                plan.walls.push_back(std::move(w));
                ++plan.report.fill_rows;
            }
        }
        if (plan.walls.size() > before) {
            if (throw_if_canceled)
                throw_if_canceled();
            slice_all();
        }
    }
    // What no wall holds.
    for (size_t i = 0; i < plan.overhangs.size(); ++i) {
        if (i < plan.held.size())
            for (const ExPolygon &e : plan.held[i])
                plan.report.held_area += unscaled(unscaled(e.area()));
        if (plan.overhangs[i].empty())
            continue;
        for (const ExPolygon &e : bare_at(i))
            if (e.area() >= min_area) {
                plan.report.bare_area += unscaled(unscaled(e.area()));
                if (plan.report.bare_z < 0.)
                    plan.report.bare_z = layers[i].print_z;
            }
    }
    return plan;
}

std::vector<FinSlice> to_fin_slices(std::vector<WallSlice> slices)
{
    std::vector<FinSlice> out(slices.size());
    for (size_t i = 0; i < slices.size(); ++i) {
        WallSlice &s   = slices[i];
        FinSlice  &f   = out[i];
        f.body         = std::move(s.body);
        f.tines        = std::move(s.tips);
        polylines_append(f.tines, std::move(s.tines));
        f.tine_areas   = std::move(s.tip_areas);
        expolygons_append(f.tine_areas, std::move(s.tine_areas));
    }
    return out;
}

std::shared_ptr<WallPlan> plan_fin_walls(const PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    if (! object.fin_walls_active())
        return nullptr;
    const std::vector<FinLayer> layers = layers_of(object);
    std::vector<ExPolygons>     volumes, painted;
    fin_blockers(object, volumes, painted);
    // Fin spots painted on downward faces ask for walls (D8), whether or not the edge fins are on.
    std::vector<stabilizers::PaintedSpot> spots = painted_fin_spots(object);
    spots.erase(std::remove_if(spots.begin(), spots.end(), [](const stabilizers::PaintedSpot &s) { return ! is_downward_spot(s); }), spots.end());
    // The edge fins' footprint, from the support step's one fin plan.
    const std::shared_ptr<const FinStepPlan> fin_step = object.fin_step_plan(throw_if_canceled);
    return std::make_shared<WallPlan>(plan_walls(layers, wall_settings_of(object), overhang_offsets(object), &volumes, &painted, throw_if_canceled,
                                                 &spots, fin_step != nullptr ? &fin_step->footprint : nullptr));
}

} // namespace fins

// --- live generation ------------------------------------------------------------------------------

fins::WallReport generate_fin_wall_supports(PrintObject &object, const std::function<void()> &throw_if_canceled)
{
    fins::WallReport report;
    if (! object.has_fin_walls() || object.layers().size() < 2)
        return report;
    // On a raft the walls would stand on the raft and the held areas would not match: refuse.
    if (object.has_raft()) {
        report.refused_raft = true;
        return report;
    }
    const std::shared_ptr<const fins::WallPlan> plan = object.fin_wall_plan();
    if (plan == nullptr)
        return report;
    report                  = plan->report;
    report.walls_standing   = 0;
    report.tines            = 0;
    report.tines_skipped    = 0;
    report.blocked          = 0;
    report.on_part          = 0;
    report.windows          = 0;
    report.cut_walls        = 0;
    report.painted_unreachable.clear();
    if (plan->walls.empty())
        return report;
    throw_if_canceled();

    const std::vector<fins::FinLayer> layers = fins::layers_of(object);
    const fins::WallSettings          st     = fins::wall_settings_of(object);
    const size_t                      n      = layers.size();
    // Keep out of: support blocker volumes, and every support layer whose Z range overlaps this object layer's
    // (the support generators' support was cut back from the walls already; what is left is the side
    // stabilizers and the edge fins).
    std::vector<ExPolygons> obstacles, blockers;
    fins::fin_blockers(object, obstacles, blockers);
    for (size_t i = 0; i < n; ++i) {
        const Layer &layer = *object.layers()[i];
        ExPolygons   o     = support_layer_util::support_coverage(object, layer.print_z - layer.height, layer.print_z);
        if (o.empty())
            continue;
        expolygons_append(o, obstacles[i]);
        obstacles[i] = union_ex(o);
    }
    // The edge fins print already (they are in support_coverage), so the walls keep out of them here too.
    std::vector<fins::WallSlice> slices = fins::slice_walls(layers, st, *plan, &obstacles, &blockers, &report, throw_if_canceled, &plan->clip);
    // What the other support took, against the plan (sliced with the blockers and the fins' footprint), plus what the
    // fins took at planning.
    report.walls_lost = (plan->report.walls_standing > report.walls_standing ? plan->report.walls_standing - report.walls_standing : 0) +
                        plan->report.walls_lost_to_fins;
    report.tines_lost = (plan->report.tines > report.tines ? plan->report.tines - report.tines : 0) + plan->report.tines_lost_to_fins;
    // The painted spots out of reach are the plan's (the live slicing only loses walls, counted above).
    report.painted_unreachable = plan->report.painted_unreachable;

    // How far the walls reach beyond the object's own footprint.
    {
        BoundingBox part_bb, wall_bb;
        for (const Layer *l : object.layers())
            for (const ExPolygon &e : l->lslices)
                part_bb.merge(get_extents(e.contour));
        for (const fins::WallSlice &s : slices)
            for (const ExPolygon &e : s.body)
                wall_bb.merge(get_extents(e.contour));
        if (part_bb.defined && wall_bb.defined)
            report.beyond_footprint = unscaled(std::max<coord_t>({ coord_t(0), part_bb.min.x() - wall_bb.min.x(), part_bb.min.y() - wall_bb.min.y(),
                                                                   wall_bb.max.x() - part_bb.max.x(), wall_bb.max.y() - part_bb.max.y() }));
    }

    std::vector<fins::FinSlice> fin_slices = fins::to_fin_slices(std::move(slices));
    fins::emit_fin_slices(object, fin_slices);

    BOOST_LOG_TRIVIAL(debug) << "Fin walls: " << report.regions << " overhang regions (" << report.level_regions << " level, " << report.curved_regions << " curved), " << report.rims
                             << " rim pieces, " << report.rows << " rows, " << report.walls_standing << " standing, " << report.tines << " tines, "
                             << report.tines_skipped << " tines skipped, " << report.blocked << " blocked, held " << report.held_area << " mm2, bare "
                             << report.bare_area << " mm2, " << report.on_part << " on the part, " << report.fill_rows << " fill rows, "
                             << report.small_holes << " small holes, " << report.windows << " windows in " << report.cut_walls << " walls";
    return report;
}

} // namespace Slic3r
