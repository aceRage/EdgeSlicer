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
// keep-connected rule returns it.
// R7b (owner's hand test 2026-12-03: bands and wraps were refused, and Show cut ran through the body behind them):
//   - a region facing several ways is split into patches by normal (each within a cone of its mean), each projected
//     along its own mean direction, and the prisms are united; with a given direction (View, X, Y, Z) the facets facing
//     it go along it and only the rest along their own; when nothing projects, the region falls back to the nearest skin;
//   - each patch's prism starts 1 mm in front of the patch (not in front of the whole part) and is cut to a height field
//     `Floor` behind the skin along its direction, so the piece is at most Floor deep behind its own paint; other shells
//     of the part are taken out of the claim.
#include "PaintSplit.hpp"
#include "ClipperUtils.hpp"
#include "ExPolygon.hpp"
#include "TriangleMesh.hpp"
#include "BoundingBox.hpp"
#include "ColorSplitInternal.hpp"

#include <manifold/manifold.h>
#include <manifold/polygon.h>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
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

namespace {

// A patch of the region projected along one direction (R7b).
struct PspjPatch
{
    std::vector<int> facets;                // region.surface facet ids: its own first, then the overlap into its neighbours
    size_t           n_own{ 0 };            // facets[0, n_own) are the patch's own
    Vec3d            nsum{ Vec3d::Zero() }; // area-weighted outward normal sum
    double           area{ 0. };
    Vec3d            dir{ Vec3d::Zero() };  // unit, into the part
    bool             own{ false };          // along its own mean direction (not the given or the region's)
    bool             dead{ false };
    bool             island{ false };       // no neighbour to join
};

// The solids of one patch: the prism over its smoothed silhouette (front 1 mm before its shallowest point, flat floor
// `depth` behind its deepest, or through `mesh`) and, with a depth, the "within depth behind the skin" solid: a height
// field over the silhouette's box at the skin's first hit along v plus the depth, closed in front. The claim is their
// intersection, so its floor follows the skin `depth` behind it instead of lying behind the deepest painted point.
struct PspjPatchSolids
{
    indexed_triangle_set prism, bound;
    size_t               outline{ 0 };
    double               draft_used{ 0. };
    bool                 draft_clamped{ false };
    bool                 smooth_reduced{ false };
};

void pspj_fail(const char* why, int comp, size_t patch)
{
    BOOST_LOG_TRIVIAL(warning) << "Paint split Projected: region " << comp + 1 << ", patch " << patch + 1 << ": " << why;
}

bool pspj_patch_solids(const indexed_triangle_set& mesh, const PaintSplitRegion& region, const PspjPatch& patch,
                       const std::vector<char>& on_edge, const PaintSplitSkinParams& params, int comp, size_t pidx, PspjPatchSolids& out)
{
    const Vec3d v = patch.dir;
    Vec3d       u = std::abs(v.x()) < 0.9 ? Vec3d::UnitX().cross(v) : Vec3d::UnitY().cross(v);
    u.normalize();
    const Vec3d w = v.cross(u);
    const indexed_triangle_set& S = region.surface;

    Vec3d  origin = Vec3d::Zero();
    size_t nsel   = 0;
    for (int f : patch.facets)
        for (int k = 0; k < 3; ++k)
            origin += S.vertices[S.indices[size_t(f)][k]].cast<double>(), ++nsel;
    if (nsel == 0)
        return false;
    origin /= double(nsel);
    auto uvt = [&](const Vec3f& pf) {
        const Vec3d p = pf.cast<double>() - origin;
        return Vec3d(p.dot(u), p.dot(w), p.dot(v));
    };

    // ---- The silhouette (back faces too, so a patch wrapping over a chin still gives its whole outline).
    double             t_min = std::numeric_limits<double>::max(), t_max = -std::numeric_limits<double>::max();
    Polygons           tris;
    std::vector<Point> centroids;
    for (size_t fi = 0; fi < patch.facets.size(); ++fi) {
        const int f = patch.facets[fi];
        Polygon   tri;
        Vec3d     c = Vec3d::Zero();
        for (int k = 0; k < 3; ++k) {
            const Vec3d q = uvt(S.vertices[S.indices[size_t(f)][k]]);
            t_min         = std::min(t_min, q.z());
            t_max         = std::max(t_max, q.z());
            c += q / 3.;
            tri.points.emplace_back(coord_t(std::llround(scale_(q.x()))), coord_t(std::llround(scale_(q.y()))));
        }
        const double a = tri.area();
        if (std::abs(a) < 1.) // under 1e-12 mm2: edge-on
            continue;
        if (a < 0.)
            tri.reverse();
        tris.push_back(std::move(tri));
        if (fi < patch.n_own) // the smoothing must keep the patch's own paint; the overlap may go
            centroids.emplace_back(coord_t(std::llround(scale_(c.x()))), coord_t(std::llround(scale_(c.y()))));
    }
    const ExPolygons raw = union_ex(tris, ClipperLib::pftNonZero);
    tris.clear();
    if (pspj_area(raw) < scale_(scale_(0.01))) {
        pspj_fail("edge-on along its direction", comp, pidx);
        return false;
    }
    // The smoothing may not eat the patch: a narrow patch (a stripe, a band's sub-patch) keeps at least 90 % of its
    // facets' centroids inside the outline, else the radius is halved (down to the raw silhouette).
    ExPolygons outline;
    {
        const size_t stride = std::max<size_t>(1, centroids.size() / 2000);
        double       s      = std::max(0., params.proj_smooth);
        for (;;) {
            outline   = pspj_smooth(raw, s);
            size_t in = 0, all = 0;
            for (size_t k = 0; k < centroids.size(); k += stride) {
                ++all;
                for (const ExPolygon& e : outline)
                    if (e.contains(centroids[k])) {
                        ++in;
                        break;
                    }
            }
            if (s <= 0. || (all > 0 && double(in) >= 0.9 * double(all) && pspj_area(outline) >= scale_(scale_(0.01))))
                break;
            out.smooth_reduced = true;
            s                  = s < 0.1 ? 0. : 0.5 * s;
        }
    }
    if (pspj_area(outline) < scale_(scale_(0.01))) {
        pspj_fail("nothing left of the outline", comp, pidx);
        return false;
    }

    // ---- The prism's ends along v: just in front of the patch, and the floor behind it (or through the part).
    double tb1 = -std::numeric_limits<double>::max();
    for (const Vec3f& p : mesh.vertices)
        tb1 = std::max(tb1, (p.cast<double>() - origin).dot(v));
    const double depth   = params.proj_depth;
    const double t_front = t_min - 1.;
    // (With a depth, the height field below bounds the claim; the prism's own floor lies half a millimetre past it so the
    // two never share a plane.)
    const double t_floor = depth > 0. ? t_max + depth + 0.5 : std::max(tb1, t_max) + 1.;
    if (t_floor <= t_front + 1e-3) {
        pspj_fail("no depth", comp, pidx);
        return false;
    }
    // The draft leans the walls about the depth where the silhouette meets the skin: the mean depth of the patch's
    // facets on the region's edge (its shallowest point when the patch has none).
    double t_ref = 0.;
    size_t n_ref = 0;
    for (int f : patch.facets)
        if (on_edge[size_t(f)])
            for (int k = 0; k < 3; ++k)
                t_ref += uvt(S.vertices[S.indices[size_t(f)][k]]).z(), ++n_ref;
    t_ref = n_ref > 0 ? t_ref / double(n_ref) : t_min;
    t_ref = std::clamp(t_ref, t_front, t_floor);

    std::vector<std::vector<Vec2d>> straight, floor;
    double                          draft = std::clamp(params.proj_draft_deg, 0., 30.);
    pspj_offset_rings(outline, 0., straight);
    for (int attempt = 0;; ++attempt) {
        const double tn = std::tan(draft * PI / 180.);
        if (draft == 0. || pspj_offset_rings(outline, -(t_floor - t_ref) * tn, floor))
            break;
        out.draft_clamped = true;
        draft             = attempt >= 5 ? 0. : 0.5 * draft;
    }
    if (draft == 0.)
        floor = straight;
    out.draft_used = draft;
    struct Level { double t; const std::vector<std::vector<Vec2d>>* rings; };
    std::vector<Level> levels{ { t_front, &straight } };
    if (draft > 0. && t_ref > t_front + 1e-3 && t_ref < t_floor - 1e-3)
        levels.push_back({ t_ref, &straight });
    levels.push_back({ t_floor, &floor });

    indexed_triangle_set&         its = out.prism;
    std::vector<std::vector<int>> first(levels.size()); // [level][ring]
    for (size_t r = 0; r < straight.size(); ++r) {
        for (size_t l = 0; l < levels.size(); ++l) {
            first[l].push_back(int(its.vertices.size()));
            for (const Vec2d& p : (*levels[l].rings)[r])
                its.vertices.push_back((origin + p.x() * u + p.y() * w + levels[l].t * v).cast<float>());
        }
        out.outline += straight[r].size();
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
        return false;
    }
    its.indices.insert(its.indices.end(), cap.begin(), cap.end()); // the floor faces +v
    cap.clear();
    if (!pspj_triangulate(straight, first.front(), cap)) {
        its.clear();
        return false;
    }
    for (const Vec3i32& t : cap)
        its.indices.emplace_back(t[0], t[2], t[1]); // the front faces -v
    if (its_volume(its) < 0.)
        its_flip_triangles(its);
    if (depth <= 0.)
        return true;

    // ---- The depth bound: the skin's first hit along v on a grid over the outline's box, plus the depth.
    double umin = std::numeric_limits<double>::max(), umax = -umin, wmin = umin, wmax = -umin;
    for (const auto& r : straight)
        for (const Vec2d& p : r)
            umin = std::min(umin, p.x()), umax = std::max(umax, p.x()), wmin = std::min(wmin, p.y()), wmax = std::max(wmax, p.y());
    double h = 0.5;
    while (((umax - umin) / h + 5.) * ((wmax - wmin) / h + 5.) > 250000.)
        h *= 1.5;
    umin -= 2. * h, wmin -= 2. * h, umax += 2. * h, wmax += 2. * h;
    const int           nx  = int(std::ceil((umax - umin) / h)) + 1, ny = int(std::ceil((wmax - wmin) / h)) + 1;
    const double        inf = std::numeric_limits<double>::max();
    std::vector<double> H(size_t(nx) * size_t(ny), inf);
    for (int f : patch.facets) {
        const Vec3i32& t   = S.indices[size_t(f)];
        const Vec3d    a   = uvt(S.vertices[t[0]]), b = uvt(S.vertices[t[1]]), c = uvt(S.vertices[t[2]]);
        const double   det = (b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y());
        if (std::abs(det) < 1e-12)
            continue;
        const int i0 = std::max(0, int(std::floor((std::min({ a.x(), b.x(), c.x() }) - umin) / h)));
        const int i1 = std::min(nx - 1, int(std::ceil((std::max({ a.x(), b.x(), c.x() }) - umin) / h)));
        const int j0 = std::max(0, int(std::floor((std::min({ a.y(), b.y(), c.y() }) - wmin) / h)));
        const int j1 = std::min(ny - 1, int(std::ceil((std::max({ a.y(), b.y(), c.y() }) - wmin) / h)));
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) {
                const double x  = umin + i * h, y = wmin + j * h;
                const double l1 = ((x - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (y - a.y())) / det;
                const double l2 = ((b.x() - a.x()) * (y - a.y()) - (x - a.x()) * (b.y() - a.y())) / det;
                const double l0 = 1. - l1 - l2;
                if (l0 < -1e-9 || l1 < -1e-9 || l2 < -1e-9)
                    continue;
                double& hv = H[size_t(j) * size_t(nx) + size_t(i)];
                hv         = std::min(hv, l0 * a.z() + l1 * b.z() + l2 * c.z());
            }
    }
    // Nodes the patch does not cover (notches of the paint's staircase the smoothed outline takes in, the rim) take the
    // part's own skin there: its first front-facing hit along v near the patch's depth. Copying a painted neighbour's
    // depth instead would put the floor deeper than Floor behind a steep skin.
    {
        std::vector<double> H2(H.size(), inf);
        const double        lo = t_front - 1., hi = t_max + depth;
        for (size_t f = 0; f < S.indices.size(); ++f) {
            const Vec3i32& t = S.indices[f];
            const Vec3d    a = uvt(S.vertices[t[0]]), b = uvt(S.vertices[t[1]]), c = uvt(S.vertices[t[2]]);
            if (std::max({ a.z(), b.z(), c.z() }) < lo || std::min({ a.z(), b.z(), c.z() }) > hi)
                continue;
            const double det = (b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y());
            // Facing -v (towards where the prism comes from) is clockwise in the right-handed (u, w, v): edge-on or
            // facing away is skipped.
            if (det >= -1e-12)
                continue;
            if (std::max({ a.x(), b.x(), c.x() }) < umin || std::min({ a.x(), b.x(), c.x() }) > umax ||
                std::max({ a.y(), b.y(), c.y() }) < wmin || std::min({ a.y(), b.y(), c.y() }) > wmax)
                continue;
            const int i0 = std::max(0, int(std::floor((std::min({ a.x(), b.x(), c.x() }) - umin) / h)));
            const int i1 = std::min(nx - 1, int(std::ceil((std::max({ a.x(), b.x(), c.x() }) - umin) / h)));
            const int j0 = std::max(0, int(std::floor((std::min({ a.y(), b.y(), c.y() }) - wmin) / h)));
            const int j1 = std::min(ny - 1, int(std::ceil((std::max({ a.y(), b.y(), c.y() }) - wmin) / h)));
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i) {
                    const size_t k = size_t(j) * size_t(nx) + size_t(i);
                    if (H[k] < inf)
                        continue;
                    const double x  = umin + i * h, y = wmin + j * h;
                    const double l1 = ((x - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (y - a.y())) / det;
                    const double l2 = ((b.x() - a.x()) * (y - a.y()) - (x - a.x()) * (b.y() - a.y())) / det;
                    const double l0 = 1. - l1 - l2;
                    if (l0 < -1e-9 || l1 < -1e-9 || l2 < -1e-9)
                        continue;
                    const double z = l0 * a.z() + l1 * b.z() + l2 * c.z();
                    if (z >= lo && z <= hi)
                        H2[k] = std::min(H2[k], z);
                }
        }
        for (size_t k = 0; k < H.size(); ++k)
            if (H[k] == inf && H2[k] < inf)
                H[k] = H2[k];
    }
    // Nodes still without a depth (no skin there within reach) take their nearest set node's (a breadth-first fill).
    {
        std::vector<size_t> cur, next;
        for (size_t k = 0; k < H.size(); ++k)
            if (H[k] < inf)
                cur.push_back(k);
        if (cur.empty()) {
            pspj_fail("no skin on the depth grid", comp, pidx);
            return false;
        }
        const int di[4] = { 1, -1, 0, 0 }, dj[4] = { 0, 0, 1, -1 };
        while (!cur.empty()) {
            next.clear();
            for (size_t k : cur) {
                const int i = int(k % size_t(nx)), j = int(k / size_t(nx));
                for (int d = 0; d < 4; ++d) {
                    const int ii = i + di[d], jj = j + dj[d];
                    if (ii < 0 || jj < 0 || ii >= nx || jj >= ny)
                        continue;
                    const size_t kk = size_t(jj) * size_t(nx) + size_t(ii);
                    if (H[kk] == inf) {
                        H[kk] = H[k];
                        next.push_back(kk);
                    }
                }
            }
            cur.swap(next);
        }
    }
    indexed_triangle_set& bd = out.bound;
    auto at = [&](double x, double y, double t) { return Vec3f((origin + x * u + y * w + t * v).cast<float>()); };
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i)
            bd.vertices.push_back(at(umin + i * h, wmin + j * h, H[size_t(j) * size_t(nx) + size_t(i)] + depth));
    auto id = [nx](int i, int j) { return j * nx + i; };
    for (int j = 0; j + 1 < ny; ++j)
        for (int i = 0; i + 1 < nx; ++i) {
            bd.indices.emplace_back(id(i, j), id(i + 1, j), id(i + 1, j + 1));
            bd.indices.emplace_back(id(i, j), id(i + 1, j + 1), id(i, j + 1));
        }
    // The border ring (counter-clockwise in (u, w)), its copy on a plane in front, the walls between and a fan in front.
    std::vector<int> ring;
    for (int i = 0; i < nx; ++i)
        ring.push_back(id(i, 0));
    for (int j = 1; j < ny; ++j)
        ring.push_back(id(nx - 1, j));
    for (int i = nx - 2; i >= 0; --i)
        ring.push_back(id(i, ny - 1));
    for (int j = ny - 2; j >= 1; --j)
        ring.push_back(id(0, j));
    const double t_cap = t_front - 1.;
    const int    f0    = int(bd.vertices.size());
    for (int k : ring)
        bd.vertices.push_back(at(umin + (k % nx) * h, wmin + (k / nx) * h, t_cap));
    const int center = int(bd.vertices.size());
    bd.vertices.push_back(at(0.5 * (umin + umax), 0.5 * (wmin + wmax), t_cap));
    const int nr = int(ring.size());
    for (int k = 0; k < nr; ++k) {
        const int kn = (k + 1) % nr;
        const int fi = f0 + k, fj = f0 + kn, bi = ring[size_t(k)], bj = ring[size_t(kn)];
        bd.indices.emplace_back(fi, fj, bj);
        bd.indices.emplace_back(fi, bj, bi);
        bd.indices.emplace_back(center, fj, fi);
    }
    if (its_volume(bd) < 0.)
        its_flip_triangles(bd);
    return true;
}

// Per vertex of `mesh`, its shell (connected through triangles); `count` shells.
std::vector<int> pspj_shells(const indexed_triangle_set& mesh, int& count)
{
    std::vector<int> parent(mesh.vertices.size());
    std::iota(parent.begin(), parent.end(), 0);
    auto find = [&parent](int x) {
        while (parent[size_t(x)] != x)
            x = parent[size_t(x)] = parent[size_t(parent[size_t(x)])];
        return x;
    };
    for (const Vec3i32& t : mesh.indices)
        for (int k = 1; k < 3; ++k) {
            const int a = find(t[0]), b = find(t[k]);
            if (a != b)
                parent[size_t(std::max(a, b))] = std::min(a, b);
        }
    std::vector<int> id(mesh.vertices.size(), -1), out(mesh.vertices.size());
    count = 0;
    for (size_t i = 0; i < parent.size(); ++i) {
        const int r = find(int(i));
        if (id[size_t(r)] < 0)
            id[size_t(r)] = count++;
        out[i] = id[size_t(r)];
    }
    return out;
}

} // namespace

PaintSplitClaim paint_split_projected_cutter(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                             const PaintSplitSkinParams& params)
{
    PaintSplitClaim out;
    if (region.error != PaintSplitError::None || comp < 0 || size_t(comp) >= region.num_components() || mesh.indices.empty())
        return out;
    PaintSplitClaimStats& st       = out.stats;
    const auto            t0       = PspjClock::now();
    auto                  canceled = [&params]() { return params.cancel != nullptr && params.cancel->load(std::memory_order_relaxed); };

    // ---- The component's facets, their normals and areas, and their neighbours within the component.
    const indexed_triangle_set& S = region.surface;
    std::vector<int>            F;
    for (size_t f = 0; f < S.indices.size(); ++f)
        if (region.facet_comp[f] == comp)
            F.push_back(int(f));
    if (F.empty()) {
        out.error = PaintSplitError::EdgeOn;
        return out;
    }
    const size_t        nF = F.size();
    std::vector<Vec3d>  N(nF);
    std::vector<double> A(nF);
    double              total_area = 0.;
    for (size_t i = 0; i < nF; ++i) {
        const Vec3i32& t = S.indices[size_t(F[i])];
        const Vec3d    c = (S.vertices[t[1]] - S.vertices[t[0]]).cast<double>().cross((S.vertices[t[2]] - S.vertices[t[0]]).cast<double>());
        A[i]             = 0.5 * c.norm();
        N[i]             = A[i] > 1e-14 ? Vec3d(c.normalized()) : Vec3d::Zero();
        total_area += A[i];
    }
    std::vector<std::array<int, 3>> adj(nF, std::array<int, 3>{ -1, -1, -1 });
    {
        std::unordered_map<uint64_t, int> edges;
        edges.reserve(nF * 2);
        for (size_t i = 0; i < nF; ++i) {
            const Vec3i32& t = S.indices[size_t(F[i])];
            for (int k = 0; k < 3; ++k) {
                const uint32_t a = uint32_t(t[k]), b = uint32_t(t[(k + 1) % 3]);
                const uint64_t key = (uint64_t(std::min(a, b)) << 32) | uint64_t(std::max(a, b));
                auto [it, ins]     = edges.emplace(key, int(i * 3 + size_t(k)));
                if (!ins && it->second >= 0) {
                    const int j = it->second / 3, kj = it->second % 3;
                    adj[i][size_t(k)]          = j;
                    adj[size_t(j)][size_t(kj)] = int(i);
                    it->second                 = -1;
                }
            }
        }
    }
    std::vector<char> on_edge(S.indices.size(), 0);
    for (size_t i = 0; i < nF; ++i)
        if (adj[i][0] < 0 || adj[i][1] < 0 || adj[i][2] < 0)
            on_edge[size_t(F[i])] = 1;

    // ---- The patches (R7b). A given direction projects the facets facing it along it (each connected run a patch).
    // Without one, a region whose facets nearly all face its mean normal is one patch along it (a badge, a face). What is
    // left (a band, a wrap, the far side of a given view) grows into patches whose facets lie within the cone of their
    // running mean normal, each projected along its own mean direction.
    std::vector<PspjPatch> patches;
    std::vector<int>       patch_of(nF, -1);
    const bool             given = params.proj_dir.squaredNorm() > 1e-18;
    Vec3d                  vmain = Vec3d::Zero();
    auto grow = [&](size_t seed, const std::function<bool(size_t, const PspjPatch&)>& accept, PspjPatch& p) {
        const int           pid = int(patches.size());
        std::vector<size_t> stack{ seed };
        patch_of[seed] = pid;
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            p.facets.push_back(F[i]);
            p.nsum += A[i] * N[i];
            p.area += A[i];
            for (int j : adj[i])
                if (j >= 0 && patch_of[size_t(j)] < 0 && accept(size_t(j), p)) {
                    patch_of[size_t(j)] = pid;
                    stack.push_back(size_t(j));
                }
        }
    };
    if (given) {
        Vec3d        v        = params.proj_dir.normalized();
        const double cos_view = std::cos(std::clamp(params.proj_view_cone, 0., 89.) * PI / 180.);
        auto         facing   = [&](const Vec3d& d) {
            double a = 0.;
            for (size_t i = 0; i < nF; ++i)
                if (N[i].dot(-d) >= cos_view)
                    a += A[i];
            return a;
        };
        // An axis is a line: the sense that faces more of the region. The view keeps the camera's sense, unless nothing
        // faces it (a region on the far side).
        const double a_fwd = facing(v), a_back = facing(-v);
        if ((!params.proj_dir_signed && a_back > a_fwd) || (params.proj_dir_signed && a_fwd <= 0. && a_back > 0.))
            v = -v;
        vmain = v;
        for (size_t i = 0; i < nF; ++i)
            if (patch_of[i] < 0 && N[i].dot(-v) >= cos_view) {
                PspjPatch p;
                p.dir = v;
                grow(i, [&](size_t j, const PspjPatch&) { return N[j].dot(-v) >= cos_view; }, p);
                patches.push_back(std::move(p));
            }
    } else {
        double      coherence = 0.;
        const Vec3d n         = paint_split_region_normal(region, comp, &coherence);
        if (n.squaredNorm() > 0.) {
            double back = 0.;
            for (size_t i = 0; i < nF; ++i)
                if (N[i].dot(n) < std::cos(80. * PI / 180.))
                    back += A[i];
            if (back <= 0.02 * total_area) {
                PspjPatch p;
                p.dir = -n;
                for (size_t i = 0; i < nF; ++i)
                    patch_of[i] = 0, p.facets.push_back(F[i]), p.nsum += A[i] * N[i], p.area += A[i];
                patches.push_back(std::move(p));
                vmain = -n;
            }
        }
    }
    {
        const double cos_cone = std::cos(std::clamp(params.proj_patch_cone, 5., 85.) * PI / 180.);
        // Seeds in order of area, largest first, so a patch starts from a solid facet rather than a sliver.
        std::vector<size_t> order(nF);
        std::iota(order.begin(), order.end(), size_t(0));
        std::sort(order.begin(), order.end(), [&A](size_t a, size_t b) { return A[a] > A[b]; });
        for (size_t i : order)
            if (patch_of[i] < 0) {
                PspjPatch p;
                p.own = true;
                grow(i, [&](size_t j, const PspjPatch& q) {
                    const double l = q.nsum.norm();
                    return l > 1e-12 && N[j].dot(q.nsum / l) >= cos_cone;
                }, p);
                patches.push_back(std::move(p));
            }
    }
    // Small patches join the neighbour whose direction suits them best (a speck cannot carry a prism of its own).
    for (;;) {
        size_t small = size_t(-1);
        size_t alive = 0;
        for (size_t p = 0; p < patches.size(); ++p)
            if (!patches[p].dead) {
                ++alive;
                if (!patches[p].island && patches[p].area < params.proj_min_patch && (small == size_t(-1) || patches[p].area < patches[small].area))
                    small = p;
            }
        if (small == size_t(-1) || alive < 2)
            break;
        const Vec3d ns       = patches[small].nsum.norm() > 1e-12 ? Vec3d(patches[small].nsum.normalized()) : Vec3d::Zero();
        int         best     = -1;
        double      best_dot = -2.;
        for (size_t i = 0; i < nF; ++i)
            if (patch_of[i] == int(small))
                for (int j : adj[i])
                    if (j >= 0 && patch_of[size_t(j)] != int(small)) {
                        const PspjPatch& q  = patches[size_t(patch_of[size_t(j)])];
                        const Vec3d      qn = q.own ? (q.nsum.norm() > 1e-12 ? Vec3d(q.nsum.normalized()) : Vec3d::Zero()) : Vec3d(-q.dir);
                        const double     d  = ns.dot(qn);
                        if (d > best_dot)
                            best_dot = d, best = patch_of[size_t(j)];
                    }
        if (best < 0) {
            patches[small].island = true; // no neighbour: it stays a patch of its own
            continue;
        }
        PspjPatch& q = patches[size_t(best)];
        for (size_t i = 0; i < nF; ++i)
            if (patch_of[i] == int(small))
                patch_of[i] = best;
        q.facets.insert(q.facets.end(), patches[small].facets.begin(), patches[small].facets.end());
        q.nsum += patches[small].nsum;
        q.area += patches[small].area;
        patches[small].dead = true;
        patches[small].facets.clear();
    }
    for (PspjPatch& p : patches)
        if (!p.dead && p.own)
            p.dir = p.nsum.norm() > 1e-12 ? Vec3d(-p.nsum.normalized()) : Vec3d::Zero();
    // Neighbouring own-direction patches whose directions nearly agree join, as long as every facet of the pair still
    // faces the joint direction (within 80 degrees): fewer patches, fewer creases where their prisms meet.
    {
        const double     cos_join = std::cos(30. * PI / 180.), cos_face = std::cos(80. * PI / 180.);
        std::vector<int> local(S.indices.size(), -1);
        for (size_t k = 0; k < nF; ++k)
            local[size_t(F[k])] = int(k);
        for (bool joined = true; joined;) {
            joined = false;
            // The pairs of neighbouring own-direction patches, each tried once per round, closest directions first.
            std::vector<std::pair<int, int>> pairs;
            for (size_t k = 0; k < nF; ++k)
                for (int j : adj[k])
                    if (j >= 0 && patch_of[k] >= 0 && patch_of[size_t(j)] >= 0 && patch_of[k] < patch_of[size_t(j)])
                        pairs.emplace_back(patch_of[k], patch_of[size_t(j)]);
            std::sort(pairs.begin(), pairs.end());
            pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
            std::sort(pairs.begin(), pairs.end(), [&patches](const std::pair<int, int>& x, const std::pair<int, int>& y) {
                return patches[size_t(x.first)].dir.dot(patches[size_t(x.second)].dir) > patches[size_t(y.first)].dir.dot(patches[size_t(y.second)].dir);
            });
            std::vector<char> touched(patches.size(), 0);
            for (const auto& [pa, pb] : pairs) {
                PspjPatch &A_ = patches[size_t(pa)], &B_ = patches[size_t(pb)];
                if (touched[size_t(pa)] || touched[size_t(pb)] || A_.dead || B_.dead || !A_.own || !B_.own || A_.dir.dot(B_.dir) < cos_join)
                    continue;
                const Vec3d nsum = A_.nsum + B_.nsum;
                if (nsum.norm() < 1e-12)
                    continue;
                const Vec3d nm   = nsum.normalized();
                bool        fits = true;
                for (const PspjPatch* P : { &A_, &B_ })
                    for (size_t q = 0; q < P->facets.size() && fits; ++q)
                        fits = N[size_t(local[size_t(P->facets[q])])].dot(nm) >= cos_face;
                if (!fits)
                    continue;
                for (int f : B_.facets)
                    patch_of[size_t(local[size_t(f)])] = pa;
                A_.facets.insert(A_.facets.end(), B_.facets.begin(), B_.facets.end());
                A_.nsum = nsum;
                A_.area += B_.area;
                A_.dir  = -nm;
                B_.dead = true;
                B_.facets.clear();
                touched[size_t(pa)] = touched[size_t(pb)] = 1;
                joined                                     = true;
            }
        }
    }
    // Each patch overlaps its neighbours by the smoothing radius and a millimetre, so the smoothed outlines of two
    // neighbouring patches still meet under the paint (a strip of paint between them would otherwise stay on the body).
    {
        std::vector<Vec3d> cen(nF);
        for (size_t i = 0; i < nF; ++i) {
            const Vec3i32& t = S.indices[size_t(F[i])];
            cen[i]           = (S.vertices[t[0]] + S.vertices[t[1]] + S.vertices[t[2]]).cast<double>() / 3.;
        }
        const double margin = std::max(0., params.proj_smooth) + 1.;
        std::vector<int> seen(nF, -1);
        for (size_t p = 0; p < patches.size(); ++p) {
            PspjPatch& P = patches[p];
            if (P.dead)
                continue;
            P.n_own = P.facets.size();
            // Breadth-first into the other patches from this one's border facets, within `margin` of the border facet
            // the walk started from.
            std::vector<std::pair<size_t, size_t>> stack; // (facet, the border facet it came from)
            for (size_t i = 0; i < nF; ++i)
                if (patch_of[i] == int(p))
                    for (int j : adj[i])
                        if (j >= 0 && patch_of[size_t(j)] != int(p) && seen[size_t(j)] != int(p)) {
                            seen[size_t(j)] = int(p);
                            stack.emplace_back(size_t(j), i);
                        }
            while (!stack.empty()) {
                const auto [k, src] = stack.back();
                stack.pop_back();
                if ((cen[k] - cen[src]).norm() > margin)
                    continue;
                P.facets.push_back(F[k]);
                for (int j : adj[k])
                    if (j >= 0 && patch_of[size_t(j)] != int(p) && seen[size_t(j)] != int(p)) {
                        seen[size_t(j)] = int(p);
                        stack.emplace_back(size_t(j), src);
                    }
            }
        }
    }
    patches.erase(std::remove_if(patches.begin(), patches.end(), [](const PspjPatch& p) { return p.dead || p.dir.squaredNorm() == 0.; }),
                  patches.end());
    if (patches.empty() || patches.size() > size_t(std::max(1, params.proj_max_patches))) {
        BOOST_LOG_TRIVIAL(warning) << "Paint split Projected: region " << comp + 1 << ": " << patches.size() << " patches";
        out.error = PaintSplitError::EdgeOn;
        return out;
    }
    st.setup_s    = pspj_secs(t0);
    const auto t1 = PspjClock::now();

    // ---- Each patch's solids; their union, kept to the shells the paint is on.
    std::vector<PspjPatchSolids> solids(patches.size());
    std::vector<char>            ok(patches.size(), 0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, patches.size(), 1), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t p = r.begin(); p < r.end(); ++p)
            if (!canceled())
                ok[p] = pspj_patch_solids(mesh, region, patches[p], on_edge, params, comp, p, solids[p]) ? 1 : 0;
    });
    if (canceled())
        return out;
    double lost        = 0.;
    st.proj_draft_used = std::clamp(params.proj_draft_deg, 0., 30.);
    for (size_t p = 0; p < patches.size(); ++p) {
        if (!ok[p]) {
            lost += patches[p].area;
            continue;
        }
        st.proj_patches += 1;
        st.proj_patches_own += patches[p].own ? 1 : 0;
        st.proj_smooth_reduced += solids[p].smooth_reduced ? 1 : 0;
        st.proj_outline += solids[p].outline;
        st.proj_draft_clamped = st.proj_draft_clamped || solids[p].draft_clamped;
        st.proj_draft_used    = std::min(st.proj_draft_used, solids[p].draft_used);
        st.proj_dirs.push_back(patches[p].dir);
    }
    // A patch the projection lost leaves its paint on the body: more than a tenth of the region is a failed projection.
    if (st.proj_patches == 0 || lost > 0.1 * total_area) {
        BOOST_LOG_TRIVIAL(warning) << "Paint split Projected: region " << comp + 1 << ": " << lost << " of " << total_area
                                   << " mm2 could not be projected";
        out.error = PaintSplitError::EdgeOn;
        st        = PaintSplitClaimStats();
        return out;
    }
    if (given)
        st.proj_dir = vmain;
    else {
        size_t best = patches.size();
        for (size_t p = 0; p < patches.size(); ++p)
            if (ok[p] && (best == patches.size() || patches[p].area > patches[best].area))
                best = p;
        st.proj_dir = patches[best].dir;
    }
    try {
        manifold::ExecutionContext      ctx;
        std::vector<manifold::Manifold> parts;
        for (size_t p = 0; p < patches.size(); ++p) {
            if (!ok[p])
                continue;
            manifold::Manifold P = ColorSplitDetail::to_manifold64(solids[p].prism, ctx);
            if (P.Status() != manifold::Manifold::Error::NoError || P.IsEmpty())
                throw std::runtime_error("a patch prism is not a solid");
            if (!solids[p].bound.indices.empty()) {
                const manifold::Manifold B = ColorSplitDetail::to_manifold64(solids[p].bound, ctx);
                if (B.Status() != manifold::Manifold::Error::NoError || B.IsEmpty())
                    throw std::runtime_error("a patch depth bound is not a solid");
                P = P ^ B;
            }
            if (!P.IsEmpty())
                parts.push_back(std::move(P));
        }
        if (parts.empty())
            throw std::runtime_error("every patch solid is empty");
        manifold::Manifold C = parts.size() == 1 ? parts.front() : manifold::Manifold::BatchBoolean(parts, manifold::OpType::Add);
        // Other shells of the part (a sack fused to the body, a separate blob in front) are never cut: they are taken out
        // of the claim. A shell is the paint's when a sampled region vertex's nearest part vertex lies on it.
        int                    nshells = 0;
        const std::vector<int> shell   = pspj_shells(mesh, nshells);
        if (nshells > 1) {
            std::vector<char> own(size_t(nshells), 0);
            const size_t      stride = std::max<size_t>(1, nF / 256);
            for (size_t i = 0; i < nF; i += stride) {
                const Vec3f q    = S.vertices[S.indices[size_t(F[i])][0]];
                size_t      best = 0;
                float       bdst = std::numeric_limits<float>::max();
                for (size_t k = 0; k < mesh.vertices.size(); ++k) {
                    const float d = (mesh.vertices[k] - q).squaredNorm();
                    if (d < bdst)
                        bdst = d, best = k;
                }
                own[size_t(shell[best])] = 1;
            }
            const manifold::Box        cb = C.BoundingBox();
            std::vector<BoundingBoxf3> sb(static_cast<size_t>(nshells));
            for (size_t k = 0; k < mesh.vertices.size(); ++k)
                sb[size_t(shell[k])].merge(mesh.vertices[k].cast<double>());
            indexed_triangle_set others;
            std::vector<int>     remap(mesh.vertices.size(), -1);
            for (const Vec3i32& t : mesh.indices) {
                const int sh = shell[size_t(t[0])];
                if (own[size_t(sh)])
                    continue;
                const BoundingBoxf3& b = sb[size_t(sh)];
                if (b.max.x() < cb.min.x || b.min.x() > cb.max.x || b.max.y() < cb.min.y || b.min.y() > cb.max.y || b.max.z() < cb.min.z ||
                    b.min.z() > cb.max.z)
                    continue;
                Vec3i32 nt;
                for (int k = 0; k < 3; ++k) {
                    int& r = remap[size_t(t[k])];
                    if (r < 0)
                        r = int(others.vertices.size()), others.vertices.push_back(mesh.vertices[size_t(t[k])]);
                    nt[k] = r;
                }
                others.indices.push_back(nt);
            }
            if (!others.indices.empty()) {
                const manifold::Manifold O = ColorSplitDetail::to_manifold64(others, ctx);
                if (O.Status() == manifold::Manifold::Error::NoError && !O.IsEmpty())
                    C = C - O;
            }
        }
        if (C.Status() != manifold::Manifold::Error::NoError || C.IsEmpty() || C.Volume() < 1e-3)
            throw std::runtime_error("the union is empty");
        out.mesh = ColorSplitDetail::from_manifold(C);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "Paint split Projected: region " << comp + 1 << ": " << e.what();
        out.mesh.clear();
        out.error = PaintSplitError::EdgeOn;
        st        = PaintSplitClaimStats();
        return out;
    }
    st.triangles = out.mesh.indices.size();
    st.mesh_s    = pspj_secs(t1);
    BOOST_LOG_TRIVIAL(info) << "Paint split Projected: region " << comp + 1 << ", " << st.proj_patches << " patch(es) (" << st.proj_patches_own
                            << " along their own direction), main direction " << st.proj_dir.transpose() << ", " << st.proj_outline
                            << " outline vertices, floor " << (params.proj_depth > 0. ? params.proj_depth : -1.) << " mm behind the paint, draft "
                            << st.proj_draft_used << " deg, " << st.triangles << " triangles, " << st.setup_s + st.mesh_s << " s";
    return out;
}

} // namespace Slic3r
