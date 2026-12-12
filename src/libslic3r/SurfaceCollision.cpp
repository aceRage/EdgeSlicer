#include "SurfaceCollision.hpp"

#include <algorithm>
#include <cmath>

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
    return res;
}

} // namespace SurfaceCollision
} // namespace Slic3r
