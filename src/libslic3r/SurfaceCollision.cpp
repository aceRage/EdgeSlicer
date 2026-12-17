#include "SurfaceCollision.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>

namespace Slic3r {
namespace SurfaceCollision {

namespace surface_collision_detail {

// Below this a triangle has no usable normal.
constexpr double DegenerateArea2 = 1e-12;
// Patches and segments smaller than this are point contacts and are dropped.
constexpr double MinPatchArea     = 1e-6;
constexpr double MinSegmentLength = 1e-6;

bool unit_normal(const Vec3d t[3], Vec3d &n)
{
    n = (t[1] - t[0]).cross(t[2] - t[0]);
    const double len = n.norm();
    if (len * len < DegenerateArea2)
        return false;
    n /= len;
    return true;
}

// World box of a local box (its 8 corners transformed).
BoundingBoxf3 transform_box(const Vec3d &mn, const Vec3d &mx, const Transform3d &trafo)
{
    BoundingBoxf3 out;
    for (int i = 0; i < 8; ++i) {
        const Vec3d corner((i & 1) ? mx.x() : mn.x(), (i & 2) ? mx.y() : mn.y(), (i & 4) ? mx.z() : mn.z());
        out.merge(Vec3d(trafo * corner));
    }
    return out;
}

Eigen::AlignedBox<float, 3> to_local_box(const BoundingBoxf3 &world, const Transform3d &world_to_local)
{
    const BoundingBoxf3 local = transform_box(world.min, world.max, world_to_local);
    // A hair larger, so float rounding never loses a triangle that touches the box.
    const Vec3d eps = Vec3d::Constant(1e-4 + 1e-6 * local.size().maxCoeff());
    return Eigen::AlignedBox<float, 3>((local.min - eps).cast<float>(), (local.max + eps).cast<float>());
}

bool boxes_overlap(const BoundingBoxf3 &a, const BoundingBoxf3 &b)
{
    return a.min.x() <= b.max.x() && b.min.x() <= a.max.x() && a.min.y() <= b.max.y() && b.min.y() <= a.max.y() &&
           a.min.z() <= b.max.z() && b.min.z() <= a.max.z();
}

BoundingBoxf3 triangle_box(const Vec3d t[3], double inflate)
{
    BoundingBoxf3 box;
    box.merge(t[0]);
    box.merge(t[1]);
    box.merge(t[2]);
    box.min -= Vec3d::Constant(inflate);
    box.max += Vec3d::Constant(inflate);
    return box;
}

void world_triangle(const indexed_triangle_set &its, size_t idx, const Transform3d &trafo, bool mirrored, Vec3d out[3])
{
    const stl_triangle_vertex_indices &f = its.indices[idx];
    for (int i = 0; i < 3; ++i)
        out[i] = trafo * its.vertices[f(i)].cast<double>();
    // A mirroring transform flips the winding; keep the normal pointing out.
    if (mirrored)
        std::swap(out[1], out[2]);
}

} // namespace surface_collision_detail
using namespace surface_collision_detail;

MeshIndex::MeshIndex(std::shared_ptr<const TriangleMesh> mesh) : m_mesh(std::move(mesh))
{
    if (!m_mesh)
        return;
    m_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(m_mesh->its.vertices, m_mesh->its.indices);
    for (const stl_vertex &v : m_mesh->its.vertices)
        m_bbox.merge(v.cast<double>());
}

double Result::contact_area() const
{
    double area = 0.;
    for (const Patch &p : patches)
        area += p.area;
    return area;
}

double Result::segment_length(bool crossing) const
{
    double len = 0.;
    for (const Segment &s : segments)
        if (s.crossing == crossing)
            len += s.length();
    return len;
}

bool test_triangles(const Vec3d a[3], const Vec3d b[3], const Params &params, std::vector<Segment> &segments, std::vector<Patch> &patches)
{
    Vec3d na, nb;
    if (!unit_normal(a, na) || !unit_normal(b, nb))
        return false;
    const double tol = params.tolerance;

    // Signed distances of A's corners to B's plane and of B's corners to A's plane
    // (positive = in front of the face, outside that part).
    double da[3], db[3];
    for (int i = 0; i < 3; ++i) {
        da[i] = nb.dot(a[i] - b[0]);
        db[i] = na.dot(b[i] - a[0]);
    }
    const auto all_beyond = [tol](const double d[3]) {
        return (d[0] > tol && d[1] > tol && d[2] > tol) || (d[0] < -tol && d[1] < -tol && d[2] < -tol);
    };
    if (all_beyond(da) || all_beyond(db))
        return false;

    const double cos_parallel = std::cos(params.parallel_angle_deg * PI / 180.);
    const double c            = na.dot(nb);
    if (std::abs(c) >= cos_parallel) {
        // Parallel faces. Facing the same way (two overlapping parts sharing a face plane): not a
        // contact, the crossing line on the neighbouring faces shows that overlap.
        if (c > 0.)
            return false;
        for (int i = 0; i < 3; ++i)
            if (std::abs(da[i]) > tol || std::abs(db[i]) > tol)
                return false;
        // Facing each other on one plane: A projected onto B's plane, clipped by B's three edges.
        std::vector<Vec3d> poly{ a[0] - da[0] * nb, a[1] - da[1] * nb, a[2] - da[2] * nb };
        std::vector<Vec3d> next;
        for (int e = 0; e < 3 && !poly.empty(); ++e) {
            const Vec3d &e0 = b[e];
            const Vec3d  m  = nb.cross(b[(e + 1) % 3] - e0).normalized(); // points into B
            next.clear();
            for (size_t k = 0; k < poly.size(); ++k) {
                const Vec3d &p  = poly[k];
                const Vec3d &q  = poly[(k + 1) % poly.size()];
                const double sp = m.dot(p - e0);
                const double sq = m.dot(q - e0);
                if (sp >= 0.)
                    next.push_back(p);
                if ((sp >= 0.) != (sq >= 0.))
                    next.push_back(p + (sp / (sp - sq)) * (q - p));
            }
            poly.swap(next);
        }
        if (poly.size() < 3)
            return false;
        Vec3d sum = Vec3d::Zero();
        for (size_t k = 1; k + 1 < poly.size(); ++k)
            sum += (poly[k] - poly[0]).cross(poly[k + 1] - poly[0]);
        const double area = 0.5 * std::abs(sum.dot(nb));
        if (area <= MinPatchArea)
            return false;
        Patch patch;
        patch.polygon = std::move(poly);
        patch.normal  = nb;
        patch.area    = area;
        patches.emplace_back(std::move(patch));
        return true;
    }

    // General position: where each triangle meets the other's plane (corners within the
    // tolerance count as on it), then the overlap of the two pieces along the common line.
    const auto plane_points = [tol](const Vec3d t[3], const double d[3], std::vector<Vec3d> &out) {
        for (int i = 0; i < 3; ++i) {
            if (std::abs(d[i]) <= tol)
                out.push_back(t[i]);
            const int j = (i + 1) % 3;
            if ((d[i] > tol && d[j] < -tol) || (d[i] < -tol && d[j] > tol))
                out.push_back(t[i] + (d[i] / (d[i] - d[j])) * (t[j] - t[i]));
        }
    };
    std::vector<Vec3d> pa, pb;
    pa.reserve(4);
    pb.reserve(4);
    plane_points(a, da, pa);
    plane_points(b, db, pb);
    if (pa.empty() || pb.empty())
        return false;

    const Vec3d dir = na.cross(nb).normalized();
    const auto  extent = [&dir](const std::vector<Vec3d> &pts, size_t &imin, size_t &imax) {
        imin = imax = 0;
        for (size_t k = 1; k < pts.size(); ++k) {
            if (dir.dot(pts[k]) < dir.dot(pts[imin]))
                imin = k;
            if (dir.dot(pts[k]) > dir.dot(pts[imax]))
                imax = k;
        }
    };
    size_t amin, amax, bmin, bmax;
    extent(pa, amin, amax);
    extent(pb, bmin, bmax);
    const double a_lo = dir.dot(pa[amin]), a_hi = dir.dot(pa[amax]);
    const double b_lo = dir.dot(pb[bmin]), b_hi = dir.dot(pb[bmax]);
    const double lo = std::max(a_lo, b_lo);
    const double hi = std::min(a_hi, b_hi);
    if (hi - lo < MinSegmentLength)
        // Apart along the line, or a point contact (not drawn).
        return false;

    Segment seg;
    seg.a        = a_lo >= b_lo ? pa[amin] : pb[bmin];
    seg.b        = a_hi <= b_hi ? pa[amax] : pb[bmax];
    seg.normal_a = na;
    seg.normal_b = nb;
    // Crossing: each triangle reaches more than the tolerance behind the other's face.
    seg.crossing = std::min({ da[0], da[1], da[2] }) < -tol && std::min({ db[0], db[1], db[2] }) < -tol;
    segments.emplace_back(seg);
    return true;
}

Result detect(const std::vector<Body> &bodies, const Params &params, const std::function<bool()> &cancel)
{
    Result      res;
    const double tol = params.tolerance;

    std::vector<BoundingBoxf3> world_boxes(bodies.size());
    std::vector<bool>          mirrored(bodies.size(), false);
    for (size_t i = 0; i < bodies.size(); ++i) {
        const Body &body = bodies[i];
        if (!body.index || !body.index->mesh() || body.index->its().indices.empty() || !body.index->bbox().defined)
            continue;
        world_boxes[i] = transform_box(body.index->bbox().min, body.index->bbox().max, body.trafo);
        world_boxes[i].min -= Vec3d::Constant(tol);
        world_boxes[i].max += Vec3d::Constant(tol);
        mirrored[i] = body.trafo.linear().determinant() < 0.;
    }

    size_t     polls = 0;
    const auto stop  = [&]() {
        if (cancel && (++polls & 255) == 0 && cancel())
            res.cancelled = true;
        return res.cancelled;
    };

    for (size_t i = 0; i < bodies.size() && !res.cancelled; ++i) {
        if (!world_boxes[i].defined)
            continue;
        for (size_t j = i + 1; j < bodies.size() && !res.cancelled; ++j) {
            if (!world_boxes[j].defined || !boxes_overlap(world_boxes[i], world_boxes[j]))
                continue;
            ++res.pairs_tested;
            // Walk the smaller mesh, query the larger one's tree.
            size_t ia = i, ib = j;
            if (bodies[ia].index->its().indices.size() > bodies[ib].index->its().indices.size())
                std::swap(ia, ib);
            const Body &A = bodies[ia];
            const Body &B = bodies[ib];

            BoundingBoxf3 overlap;
            overlap.min     = world_boxes[ia].min.cwiseMax(world_boxes[ib].min);
            overlap.max     = world_boxes[ia].max.cwiseMin(world_boxes[ib].max);
            overlap.defined = true;

            const Transform3d a_inv = A.trafo.inverse();
            const Transform3d b_inv = B.trafo.inverse();
            std::vector<size_t> a_candidates;
            AABBTreeIndirect::traverse(A.index->tree(), AABBTreeIndirect::intersecting(to_local_box(overlap, a_inv)),
                                       [&a_candidates](const AABBTreeIndirect::Tree3f::Node &node) {
                                           a_candidates.push_back(node.idx);
                                           return true;
                                       });

            Vec3d ta[3], tb[3];
            for (size_t idx_a : a_candidates) {
                if (stop())
                    break;
                world_triangle(A.index->its(), idx_a, A.trafo, mirrored[ia], ta);
                const BoundingBoxf3 box_a = triangle_box(ta, tol);
                if (!boxes_overlap(box_a, overlap))
                    continue;
                AABBTreeIndirect::traverse(B.index->tree(), AABBTreeIndirect::intersecting(to_local_box(box_a, b_inv)),
                                           [&](const AABBTreeIndirect::Tree3f::Node &node) {
                                               world_triangle(B.index->its(), node.idx, B.trafo, mirrored[ib], tb);
                                               if (!boxes_overlap(box_a, triangle_box(tb, 0.)))
                                                   return true;
                                               ++res.triangle_tests;
                                               const size_t nseg = res.segments.size();
                                               const size_t npat = res.patches.size();
                                               test_triangles(ta, tb, params, res.segments, res.patches);
                                               for (size_t k = nseg; k < res.segments.size(); ++k) {
                                                   res.segments[k].body_a = ia;
                                                   res.segments[k].body_b = ib;
                                               }
                                               for (size_t k = npat; k < res.patches.size(); ++k) {
                                                   res.patches[k].body_a = ia;
                                                   res.patches[k].body_b = ib;
                                               }
                                               return true;
                                           });
            }
        }
    }
    if (!res.cancelled)
        res.lines = chain_segments(res.segments, params);
    return res;
}

double SeamLine::length() const
{
    double len = 0.;
    for (size_t i = 0; i < edge_count(); ++i)
        len += (points[(i + 1) % points.size()] - points[i]).norm();
    return len;
}

double SeamLine::length(bool want_crossing) const
{
    double len = 0.;
    for (size_t i = 0; i < edge_count(); ++i)
        if (bool(crossing[i]) == want_crossing)
            len += (points[(i + 1) % points.size()] - points[i]).norm();
    return len;
}

void smooth_runs(std::vector<char> &crossing, const std::vector<double> &lengths, bool closed, double min_run)
{
    const size_t m = crossing.size();
    if (m == 0 || lengths.size() != m)
        return;
    struct Run
    {
        std::vector<size_t> edges;
        double              len = 0.;
    };
    for (;;) {
        std::vector<Run> runs;
        for (size_t i = 0; i < m; ++i) {
            if (runs.empty() || crossing[i] != crossing[runs.back().edges.back()])
                runs.emplace_back();
            runs.back().edges.push_back(i);
            runs.back().len += lengths[i];
        }
        // A closed line's last run continues into its first.
        if (closed && runs.size() > 1 && crossing.front() == crossing.back()) {
            runs.front().edges.insert(runs.front().edges.end(), runs.back().edges.begin(), runs.back().edges.end());
            runs.front().len += runs.back().len;
            runs.pop_back();
        }
        if (runs.size() <= 1)
            return;
        size_t shortest = 0;
        for (size_t r = 1; r < runs.size(); ++r)
            if (runs[r].len < runs[shortest].len)
                shortest = r;
        if (runs[shortest].len >= min_run)
            return;
        for (size_t e : runs[shortest].edges)
            crossing[e] = !crossing[e];
    }
}

namespace surface_collision_detail {

double point_segment_distance(const Vec3d &p, const Vec3d &a, const Vec3d &b)
{
    const Vec3d  ab = b - a;
    const double l2 = ab.squaredNorm();
    if (l2 <= 0.)
        return (p - a).norm();
    const double t = std::clamp((p - a).dot(ab) / l2, 0., 1.);
    return (p - (a + t * ab)).norm();
}

// Douglas-Peucker on pts[first..last] (indices), marking kept points.
void simplify_range(const std::vector<Vec3d> &pts, size_t first, size_t last, double tol, std::vector<char> &keep)
{
    if (last <= first + 1)
        return;
    double best = -1.;
    size_t at   = first;
    for (size_t i = first + 1; i < last; ++i) {
        const double d = point_segment_distance(pts[i], pts[first], pts[last]);
        if (d > best) {
            best = d;
            at   = i;
        }
    }
    if (best > tol) {
        keep[at] = 1;
        simplify_range(pts, first, at, tol, keep);
        simplify_range(pts, at, last, tol, keep);
    }
}

} // namespace surface_collision_detail

std::vector<SeamLine> chain_segments(const std::vector<Segment> &segments, const Params &params)
{
    std::vector<SeamLine> out;
    const double       weld = std::max(params.weld, 1e-9);

    // Per pair of bodies.
    std::map<std::pair<size_t, size_t>, std::vector<size_t>> groups;
    for (size_t i = 0; i < segments.size(); ++i)
        groups[{ segments[i].body_a, segments[i].body_b }].push_back(i);

    for (const auto &group : groups) {
        const size_t               body_a  = group.first.first;
        const size_t               body_b  = group.first.second;
        const std::vector<size_t> &members = group.second;
        // Weld the ends on a grid of cells one weld distance wide.
        std::vector<Vec3d>                                     verts;
        std::unordered_map<uint64_t, std::vector<int>>         grid;
        const auto cell = [weld](double v) { return int64_t(std::floor(v / weld)); };
        const auto key  = [](int64_t x, int64_t y, int64_t z) {
            return (uint64_t(x) * 73856093ull) ^ (uint64_t(y) * 19349663ull) ^ (uint64_t(z) * 83492791ull);
        };
        const auto vertex_id = [&](const Vec3d &p) {
            const int64_t cx = cell(p.x()), cy = cell(p.y()), cz = cell(p.z());
            for (int64_t dx = -1; dx <= 1; ++dx)
                for (int64_t dy = -1; dy <= 1; ++dy)
                    for (int64_t dz = -1; dz <= 1; ++dz)
                        if (auto it = grid.find(key(cx + dx, cy + dy, cz + dz)); it != grid.end())
                            for (int id : it->second)
                                if ((verts[id] - p).norm() <= weld)
                                    return id;
            const int id = int(verts.size());
            verts.push_back(p);
            grid[key(cx, cy, cz)].push_back(id);
            return id;
        };

        struct Edge
        {
            int  u, v;
            bool crossing;
        };
        std::vector<Edge>                            edges;
        std::map<std::pair<int, int>, size_t>        seen;
        for (size_t si : members) {
            const Segment &s = segments[si];
            const int      u = vertex_id(s.a);
            const int      v = vertex_id(s.b);
            if (u == v)
                continue;
            const std::pair<int, int> k = std::minmax(u, v);
            if (auto it = seen.find(k); it != seen.end()) {
                // Duplicate (two triangle pairs found the same piece): crossing wins.
                edges[it->second].crossing = edges[it->second].crossing || s.crossing;
                continue;
            }
            seen.emplace(k, edges.size());
            edges.push_back({ u, v, s.crossing });
        }

        std::vector<std::vector<size_t>> adjacent(verts.size());
        for (size_t e = 0; e < edges.size(); ++e) {
            adjacent[edges[e].u].push_back(e);
            adjacent[edges[e].v].push_back(e);
        }
        std::vector<char> used(edges.size(), 0);
        const auto other = [&edges](size_t e, int at) { return edges[e].u == at ? edges[e].v : edges[e].u; };

        // Walk from a vertex along unused edges, at a fork taking the straightest way on.
        const auto walk = [&](int start, size_t first_edge) {
            SeamLine line;
            line.body_a = body_a;
            line.body_b = body_b;
            line.points.push_back(verts[start]);
            int    at = start;
            size_t e  = first_edge;
            for (;;) {
                used[e]        = 1;
                const int next = other(e, at);
                line.crossing.push_back(edges[e].crossing ? 1 : 0);
                if (next == start) {
                    line.closed = true;
                    break;
                }
                line.points.push_back(verts[next]);
                const Vec3d dir  = (verts[next] - verts[at]).normalized();
                size_t      best = size_t(-1);
                double      best_dot = -2.;
                for (size_t cand : adjacent[next]) {
                    if (used[cand])
                        continue;
                    const double d = dir.dot((verts[other(cand, next)] - verts[next]).normalized());
                    if (d > best_dot) {
                        best_dot = d;
                        best     = cand;
                    }
                }
                if (best == size_t(-1))
                    break;
                at = next;
                e  = best;
            }
            return line;
        };

        std::vector<SeamLine> lines;
        // Open lines first: from ends and forks.
        for (int v = 0; v < int(verts.size()); ++v)
            if (adjacent[v].size() != 2)
                for (size_t e : adjacent[v])
                    if (!used[e])
                        lines.push_back(walk(v, e));
        // What is left are loops.
        for (size_t e = 0; e < edges.size(); ++e)
            if (!used[e])
                lines.push_back(walk(edges[e].u, e));

        for (SeamLine &line : lines) {
            const size_t       m = line.edge_count();
            std::vector<double> lengths(m);
            for (size_t i = 0; i < m; ++i)
                lengths[i] = (line.points[(i + 1) % line.points.size()] - line.points[i]).norm();
            smooth_runs(line.crossing, lengths, line.closed, params.min_run);

            // Simplify each run on its own, keeping the points where the kind changes.
            const size_t       n = line.points.size();
            std::vector<char> keep(n, 0);
            keep[0] = 1;
            if (!line.closed)
                keep[n - 1] = 1;
            for (size_t i = 1; i < m; ++i)
                if (line.crossing[i] != line.crossing[i - 1])
                    keep[i % n] = 1;
            if (line.closed && line.crossing.front() != line.crossing.back())
                keep[0] = 1;
            if (line.closed) {
                // A loop of one kind: also keep the point farthest from the start.
                size_t farthest = 0;
                for (size_t i = 1; i < n; ++i)
                    if ((line.points[i] - line.points[0]).squaredNorm() > (line.points[farthest] - line.points[0]).squaredNorm())
                        farthest = i;
                keep[farthest] = 1;
            }
            // Ranges between kept points (wrapping for a loop), simplified with an index map.
            std::vector<size_t> anchors;
            for (size_t i = 0; i < n; ++i)
                if (keep[i])
                    anchors.push_back(i);
            const size_t spans = line.closed ? anchors.size() : anchors.size() - 1;
            for (size_t a = 0; a < spans; ++a) {
                const size_t i0 = anchors[a];
                const size_t i1 = (a + 1 < anchors.size()) ? anchors[a + 1] : anchors[0] + n;
                std::vector<Vec3d> pts;
                for (size_t i = i0; i <= i1; ++i)
                    pts.push_back(line.points[i % n]);
                std::vector<char> k(pts.size(), 0);
                simplify_range(pts, 0, pts.size() - 1, params.simplify, k);
                for (size_t i = 1; i + 1 < pts.size(); ++i)
                    if (k[i])
                        keep[(i0 + i) % n] = 1;
            }
            SeamLine slim;
            slim.closed = line.closed;
            slim.body_a = line.body_a;
            slim.body_b = line.body_b;
            for (size_t i = 0; i < n; ++i)
                if (keep[i]) {
                    slim.points.push_back(line.points[i]);
                    // The kind of the edge leaving this point (runs are cut at kept points).
                    if (line.closed || i + 1 < n)
                        slim.crossing.push_back(line.crossing[i]);
                }
            if (!slim.closed && !slim.crossing.empty() && slim.crossing.size() == slim.points.size())
                slim.crossing.pop_back();
            if (slim.closed && slim.points.size() < 3)
                slim.closed = false, slim.crossing.resize(slim.points.size() > 0 ? slim.points.size() - 1 : 0);
            if (slim.points.size() >= 2)
                out.emplace_back(std::move(slim));
        }
    }
    return out;
}

} // namespace SurfaceCollision
} // namespace Slic3r
