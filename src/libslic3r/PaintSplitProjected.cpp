// Paint Split R7 (tests/design_paint_split.md sections 3.3c, 4.3c and 9): the Projected style.
//
// The nearest-skin claim's wall starts ON the paint line, which runs along the painted triangles' edges, and inside it
// follows the bisector of two triangulated skins: it inherits both staircases (section 9.2). The Projected style does not
// start from the paint line at all. It takes the region's silhouette along one direction, smooths that outline in 2D
// (a closing, an opening and a curve smoothing, so the paint's staircase and anything narrower than the smoothing go) and
// extrudes it into a prism from outside the part to a flat floor behind the paint:
//   - the walls are ruled along the direction, so they are as smooth as the 2D outline, at any mesh resolution;
//   - the floor is flat, a face to key against (and later to stand connectors on);
//   - the cost is a 2D union and one prism, well under a second.
// What it gives up: the wall meets the skin where the smoothed silhouette does, not on the paint line, and any skin
// inside the silhouette (under a nose, the back of an ear in front of the face) goes with the piece unless the
// keep-connected rule returns it. It cannot part a band or a region fused round a neighbour (EdgeOn, or a prism through
// the neighbour): those stay with the nearest skin.
#include "PaintSplit.hpp"
#include "ClipperUtils.hpp"
#include "ExPolygon.hpp"
#include "TriangleMesh.hpp"

#include <manifold/polygon.h>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>

namespace Slic3r {

namespace {

using PspjClock = std::chrono::steady_clock;
double pspj_secs(PspjClock::time_point t0) { return std::chrono::duration<double>(PspjClock::now() - t0).count(); }

// A closed ring (mm), resampled to about `h` along its length (at least 8 points).
std::vector<Vec2d> pspj_resample(const std::vector<Vec2d>& ring, double h)
{
    const size_t n = ring.size();
    if (n < 3)
        return ring;
    double len = 0.;
    for (size_t i = 0; i < n; ++i)
        len += (ring[(i + 1) % n] - ring[i]).norm();
    const size_t m    = std::max<size_t>(8, size_t(std::ceil(len / std::max(h, 1e-3))));
    const double step = len / double(m);
    std::vector<Vec2d> out;
    out.reserve(m);
    size_t seg = 0;
    double seg_start = 0., seg_len = (ring[1 % n] - ring[0]).norm();
    for (size_t k = 0; k < m; ++k) {
        const double s = double(k) * step;
        while (seg + 1 < n && seg_start + seg_len < s) {
            seg_start += seg_len;
            ++seg;
            seg_len = (ring[(seg + 1) % n] - ring[seg]).norm();
        }
        const double t = seg_len > 1e-12 ? std::clamp((s - seg_start) / seg_len, 0., 1.) : 0.;
        out.push_back(ring[seg] + t * (ring[(seg + 1) % n] - ring[seg]));
    }
    return out;
}

// Taubin smoothing of a closed ring: shrink-free, so the outline keeps its size while its wiggles go.
void pspj_taubin(std::vector<Vec2d>& ring, int passes)
{
    const size_t n = ring.size();
    if (n < 4)
        return;
    std::vector<Vec2d> tmp(n);
    for (int p = 0; p < 2 * passes; ++p) {
        const double f = (p % 2) == 0 ? 0.5 : -0.53;
        for (size_t i = 0; i < n; ++i) {
            const Vec2d avg = 0.5 * (ring[(i + n - 1) % n] + ring[(i + 1) % n]);
            tmp[i]          = ring[i] + f * (avg - ring[i]);
        }
        ring.swap(tmp);
    }
}

std::vector<Vec2d> pspj_ring_mm(const Polygon& poly)
{
    std::vector<Vec2d> out;
    out.reserve(poly.points.size());
    for (const Point& p : poly.points)
        out.emplace_back(unscale<double>(p.x()), unscale<double>(p.y()));
    return out;
}

Polygon pspj_ring_scaled(const std::vector<Vec2d>& ring)
{
    Polygon out;
    out.points.reserve(ring.size());
    for (const Vec2d& p : ring) {
        const Point q(coord_t(std::llround(scale_(p.x()))), coord_t(std::llround(scale_(p.y()))));
        if (out.points.empty() || q != out.points.back())
            out.points.push_back(q);
    }
    if (out.points.size() > 1 && out.points.front() == out.points.back())
        out.points.pop_back();
    return out;
}

double pspj_area(const ExPolygons& ex)
{
    double a = 0.;
    for (const ExPolygon& e : ex)
        a += e.area();
    return a;
}

size_t pspj_rings(const ExPolygons& ex)
{
    size_t n = 0;
    for (const ExPolygon& e : ex)
        n += 1 + e.holes.size();
    return n;
}

// The silhouette's outline smoothed by `s` mm: a closing (fills notches and the gaps between painted strokes), an opening
// (drops spurs and slivers), then every ring resampled and Taubin-smoothed so the round joins' facets and what is left of
// the staircase go too. Islands under pi s^2 are dropped.
ExPolygons pspj_smooth(const ExPolygons& in, double s)
{
    if (s <= 0.)
        return in;
    const float  d   = float(scale_(s));
    const double arc = scale_(std::clamp(0.02 * s, 0.002, 0.02));
    ExPolygons   ex  = offset2_ex(in, d, -d, ClipperLib::jtRound, arc);
    ex               = offset2_ex(ex, -d, d, ClipperLib::jtRound, arc);
    const double h      = std::clamp(0.25 * s, 0.05, 0.5);
    // Taubin passes of a resampled ring act like a Gaussian of sigma about h sqrt(passes / 2): (2 s / h)^2 passes make it
    // about 1.4 s, so wiggles shorter than a few s go while the outline keeps its size.
    const int    passes = std::clamp(int(std::lround(4. * s * s / (h * h))), 4, 400);
    Polygons     rings;
    for (const ExPolygon& e : ex) {
        if (e.area() < scale_(scale_(PI * s * s)))
            continue;
        auto add = [&](const Polygon& poly) {
            std::vector<Vec2d> r = pspj_resample(pspj_ring_mm(poly), h);
            pspj_taubin(r, passes);
            Polygon q = pspj_ring_scaled(r);
            if (q.points.size() >= 3)
                rings.push_back(std::move(q));
        };
        add(e.contour);
        for (const Polygon& hole : e.holes)
            add(hole);
    }
    // The contours keep their counter-clockwise turn and the holes their clockwise one, so a non-zero union rebuilds the
    // same nesting and removes any crossing the smoothing made.
    return union_ex(rings, ClipperLib::pftNonZero);
}

// The rings of `ex`, moved by `off` mm along each vertex's outward normal (away from the material: positive grows the
// outline). Returns false when the moved outline is no longer simple (it turned over or two rings met).
bool pspj_offset_rings(const ExPolygons& ex, double off, std::vector<std::vector<Vec2d>>& out)
{
    out.clear();
    Polygons moved;
    for (const ExPolygon& e : ex) {
        auto one = [&](const Polygon& poly) {
            const std::vector<Vec2d> r = pspj_ring_mm(poly);
            const size_t             n = r.size();
            std::vector<Vec2d>       m = r;
            for (size_t i = 0; i < n && off != 0.; ++i) {
                const Vec2d a = r[(i + n - 1) % n], b = r[i], c = r[(i + 1) % n];
                Vec2d       t0 = (b - a), t1 = (c - b);
                if (t0.squaredNorm() < 1e-24)
                    t0 = t1;
                if (t1.squaredNorm() < 1e-24)
                    t1 = t0;
                if (t0.squaredNorm() < 1e-24)
                    continue;
                t0.normalize();
                t1.normalize();
                // Right of the travel is away from the material for both a counter-clockwise contour and a clockwise hole.
                Vec2d       nrm = Vec2d(t0.y(), -t0.x()) + Vec2d(t1.y(), -t1.x());
                const double l  = nrm.norm();
                nrm             = l > 1e-9 ? Vec2d(nrm / l) : Vec2d(t1.y(), -t1.x());
                // Miter length, limited so a sharp corner cannot shoot out.
                const double c_half = std::max(0.5, nrm.dot(Vec2d(t1.y(), -t1.x())));
                m[i]                = b + (off / c_half) * nrm;
            }
            out.push_back(m);
            moved.push_back(pspj_ring_scaled(m));
        };
        one(e.contour);
        for (const Polygon& h : e.holes)
            one(h);
    }
    if (off == 0.)
        return true;
    // No edge turned round: an offset larger than the outline's radius of curvature folds it locally (a swallowtail),
    // which the ring count below cannot see.
    {
        size_t k = 0;
        for (const ExPolygon& e : ex) {
            auto same_way = [&](const Polygon& poly, const std::vector<Vec2d>& m) {
                const std::vector<Vec2d> r = pspj_ring_mm(poly);
                for (size_t i = 0; i < r.size(); ++i) {
                    const size_t j = (i + 1) % r.size();
                    if ((m[j] - m[i]).dot(r[j] - r[i]) <= 0.)
                        return false;
                }
                return true;
            };
            if (!same_way(e.contour, out[k++]))
                return false;
            for (const Polygon& h : e.holes)
                if (!same_way(h, out[k++]))
                    return false;
        }
    }
    // Simple: the moved rings union to the same number of rings, and every ring keeps its turn.
    const ExPolygons check = union_ex(moved, ClipperLib::pftNonZero);
    if (pspj_rings(check) != pspj_rings(ex) || check.size() != ex.size())
        return false;
    size_t k = 0;
    for (const ExPolygon& e : ex) {
        if (moved[k++].is_counter_clockwise() != e.contour.is_counter_clockwise())
            return false;
        for (const Polygon& h : e.holes)
            if (moved[k++].is_counter_clockwise() != h.is_counter_clockwise())
                return false;
    }
    return true;
}

// The caps' triangles over rings (2D positions, global vertex indices), by Manifold's indexed triangulation, so no vertex
// is added or moved. Counter-clockwise triangles (the +direction side).
bool pspj_triangulate(const std::vector<std::vector<Vec2d>>& rings, const std::vector<int>& first, std::vector<Vec3i32>& tris)
{
    manifold::PolygonsIdx polys;
    for (size_t r = 0; r < rings.size(); ++r) {
        manifold::SimplePolygonIdx p;
        for (size_t i = 0; i < rings[r].size(); ++i)
            p.push_back({ manifold::vec2(rings[r][i].x(), rings[r][i].y()), first[r] + int(i) });
        polys.push_back(std::move(p));
    }
    try {
        const std::vector<manifold::ivec3> t = manifold::TriangulateIdx(polys);
        for (const manifold::ivec3& v : t)
            tris.emplace_back(v[0], v[1], v[2]);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "Paint split Projected: the cap could not be triangulated: " << e.what();
        return false;
    }
    return true;
}

} // namespace

Vec3d paint_split_region_normal(const PaintSplitRegion& region, int comp, double* coherence)
{
    Vec3d  sum  = Vec3d::Zero();
    double area = 0.;
    for (size_t f = 0; f < region.surface.indices.size(); ++f) {
        if (region.facet_comp[f] != comp)
            continue;
        const Vec3i32& t = region.surface.indices[f];
        const Vec3d    a = region.surface.vertices[t[0]].cast<double>(), b = region.surface.vertices[t[1]].cast<double>(),
                    c = region.surface.vertices[t[2]].cast<double>();
        const Vec3d n = (b - a).cross(c - a); // twice the area, outward
        sum += n;
        area += n.norm();
    }
    if (coherence != nullptr)
        *coherence = area > 0. ? sum.norm() / area : 0.;
    return sum.norm() > 1e-12 ? Vec3d(sum.normalized()) : Vec3d::Zero();
}

PaintSplitClaim paint_split_projected_cutter(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                             const PaintSplitSkinParams& params)
{
    PaintSplitClaim out;
    if (region.error != PaintSplitError::None || comp < 0 || size_t(comp) >= region.num_components() || mesh.indices.empty())
        return out;
    PaintSplitClaimStats& st = out.stats;
    const auto            t0 = PspjClock::now();

    // ---- The direction: given, or against the region's mean normal. A region facing every way (a band, a wrap) has no
    // one direction to be pushed out along.
    Vec3d v = params.proj_dir;
    if (v.squaredNorm() < 1e-18) {
        double     coherence = 0.;
        const Vec3d n        = paint_split_region_normal(region, comp, &coherence);
        if (coherence < 0.25 || n.squaredNorm() == 0.) {
            out.error = PaintSplitError::EdgeOn;
            return out;
        }
        v = -n;
    } else if (const Vec3d n = paint_split_region_normal(region, comp); n.dot(v) > 0.)
        // A given direction is a line, not a sense (an axis, or the view of a region on the far side): it runs INTO the
        // part, against the region's mean normal.
        v = -v;
    v.normalize();
    st.proj_dir = v;
    // A right-handed frame (u, w, v): a counter-clockwise outline in (u, w) faces +v.
    Vec3d u = std::abs(v.x()) < 0.9 ? Vec3d::UnitX().cross(v) : Vec3d::UnitY().cross(v);
    u.normalize();
    const Vec3d w = v.cross(u);

    // ---- The silhouette: every selected facet projected onto the plane square to v, united. Back faces too, so a region
    // wrapping over a chin still gives its whole outline.
    Vec3d  origin = Vec3d::Zero();
    size_t nsel   = 0;
    double t_min = std::numeric_limits<double>::max(), t_max = -std::numeric_limits<double>::max();
    for (size_t f = 0; f < region.surface.indices.size(); ++f)
        if (region.facet_comp[f] == comp)
            for (int k = 0; k < 3; ++k) {
                const Vec3d p = region.surface.vertices[region.surface.indices[f][k]].cast<double>();
                origin += p;
                ++nsel;
            }
    if (nsel == 0)
        return out;
    origin /= double(nsel);
    Polygons tris;
    for (size_t f = 0; f < region.surface.indices.size(); ++f) {
        if (region.facet_comp[f] != comp)
            continue;
        Polygon tri;
        for (int k = 0; k < 3; ++k) {
            const Vec3d p = region.surface.vertices[region.surface.indices[f][k]].cast<double>() - origin;
            const double t = p.dot(v);
            t_min = std::min(t_min, t);
            t_max = std::max(t_max, t);
            tri.points.emplace_back(coord_t(std::llround(scale_(p.dot(u)))), coord_t(std::llround(scale_(p.dot(w)))));
        }
        const double a = tri.area();
        if (std::abs(a) < 1.) // under 1e-12 mm2: edge-on
            continue;
        if (a < 0.)
            tri.reverse();
        tris.push_back(std::move(tri));
    }
    ExPolygons outline = union_ex(tris, ClipperLib::pftNonZero);
    tris.clear();
    const double s = std::max(0., params.proj_smooth);
    outline        = pspj_smooth(outline, s);
    if (pspj_area(outline) < scale_(scale_(1.))) { // under 1 mm2: nothing to push out
        out.error = PaintSplitError::EdgeOn;
        return out;
    }
    st.setup_s = pspj_secs(t0);
    const auto t1 = PspjClock::now();

    // ---- The prism's ends along v: in front of the whole part, and the floor behind the paint (or behind the part).
    double tb0 = std::numeric_limits<double>::max(), tb1 = -std::numeric_limits<double>::max();
    for (const Vec3f& p : mesh.vertices) {
        const double t = (p.cast<double>() - origin).dot(v);
        tb0            = std::min(tb0, t);
        tb1            = std::max(tb1, t);
    }
    const double t_front = std::min(tb0, t_min) - 1.;
    const double t_floor = params.proj_depth > 0. ? std::min(t_max + params.proj_depth, tb1 + 1.) : tb1 + 1.;
    if (t_floor <= t_front + 1e-3) {
        out.error = PaintSplitError::EdgeOn;
        return out;
    }
    // The draft leans the walls about the depth where the silhouette meets the skin: the mean depth of the region's edges.
    double t_ref = 0.;
    size_t n_ref = 0;
    if (size_t(comp) < region.loops.size())
        for (const PaintSplitLoop& loop : region.loops[size_t(comp)])
            for (const DrawCutSample& sm : loop.pts)
                t_ref += (sm.pos - origin).dot(v), ++n_ref;
    t_ref = n_ref > 0 ? t_ref / double(n_ref) : t_min;
    t_ref = std::clamp(t_ref, t_front, t_floor);

    // The walls run straight along v from in front of the part to t_ref, and from there lean inward by the draft down to
    // the floor (a draft from the front of the part would grow the outline by centimetres there and fold it).
    std::vector<std::vector<Vec2d>> straight, floor;
    double draft = std::clamp(params.proj_draft_deg, 0., 30.);
    pspj_offset_rings(outline, 0., straight);
    for (int attempt = 0;; ++attempt) {
        const double tn = std::tan(draft * PI / 180.);
        if (draft == 0. || pspj_offset_rings(outline, -(t_floor - t_ref) * tn, floor))
            break;
        st.proj_draft_clamped = true;
        draft                 = attempt >= 5 ? 0. : 0.5 * draft;
    }
    if (draft == 0.)
        floor = straight;
    st.proj_draft_used = draft;
    // The levels along v: front, (t_ref with a draft), floor.
    struct Level { double t; const std::vector<std::vector<Vec2d>>* rings; };
    std::vector<Level> levels{ { t_front, &straight } };
    if (draft > 0. && t_ref > t_front + 1e-3 && t_ref < t_floor - 1e-3)
        levels.push_back({ t_ref, &straight });
    levels.push_back({ t_floor, &floor });

    // ---- The mesh: per ring one loop per level, the walls between consecutive levels, and both caps.
    indexed_triangle_set&         its = out.mesh;
    std::vector<std::vector<int>> first(levels.size()); // [level][ring]
    for (size_t r = 0; r < straight.size(); ++r) {
        for (size_t l = 0; l < levels.size(); ++l) {
            first[l].push_back(int(its.vertices.size()));
            for (const Vec2d& p : (*levels[l].rings)[r])
                its.vertices.push_back((origin + p.x() * u + p.y() * w + levels[l].t * v).cast<float>());
        }
        st.proj_outline += straight[r].size();
    }
    for (size_t r = 0; r < straight.size(); ++r) {
        const int n = int(straight[r].size());
        for (size_t l = 0; l + 1 < levels.size(); ++l)
            for (int i = 0; i < n; ++i) {
                const int j  = (i + 1) % n;
                const int fi = first[l][r] + i, fj = first[l][r] + j, bi = first[l + 1][r] + i, bj = first[l + 1][r] + j;
                // Outward: (along the ring) x (along v) points away from the material.
                its.indices.emplace_back(fi, fj, bj);
                its.indices.emplace_back(fi, bj, bi);
            }
    }
    std::vector<Vec3i32> cap;
    if (!pspj_triangulate(floor, first.back(), cap)) {
        its.clear();
        return out;
    }
    its.indices.insert(its.indices.end(), cap.begin(), cap.end()); // the floor faces +v
    cap.clear();
    if (!pspj_triangulate(straight, first.front(), cap)) {
        its.clear();
        return out;
    }
    for (const Vec3i32& t : cap)
        its.indices.emplace_back(t[0], t[2], t[1]); // the front faces -v
    if (its_volume(its) < 0.)
        its_flip_triangles(its);
    st.triangles = its.indices.size();
    st.mesh_s    = pspj_secs(t1);
    BOOST_LOG_TRIVIAL(info) << "Paint split Projected: region " << comp + 1 << ", direction " << v.transpose() << ", "
                            << st.proj_outline << " outline vertices, floor " << (params.proj_depth > 0. ? params.proj_depth : -1.)
                            << " mm behind the paint, draft " << draft << " deg, " << st.triangles << " triangles, "
                            << st.setup_s + st.mesh_s << " s";
    return out;
}

} // namespace Slic3r
