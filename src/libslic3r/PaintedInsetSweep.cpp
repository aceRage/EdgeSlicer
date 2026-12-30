#include "PaintedInsetSweep.hpp"

#include "ClipperUtils.hpp"
#include "Geometry.hpp"
#include "PaintedInset.hpp"
#include "admesh/stl.h"
#include "libslic3r.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>

namespace Slic3r {
namespace PaintedInset {

PaintedSurface::PaintedSurface(const indexed_triangle_set &its, const Transform3d &trafo)
    : m_its(its), m_trafo(trafo), m_sign(trafo.linear().determinant() < 0. ? -1. : 1.), m_faces(its.indices.size()), m_known(its.indices.size(), 0)
{
}

const PaintedSurface::Face &PaintedSurface::face(int triangle)
{
    // As for the resin wells: a top that rises by less than half a degree is level.
    static const double level_z = std::cos(Geometry::deg2rad(0.5));

    Face &out = m_faces[size_t(triangle)];
    if (!m_known[size_t(triangle)]) {
        Vec3d v[3];
        for (int k = 0; k < 3; ++k)
            v[k] = m_trafo * m_its.vertices[size_t(m_its.indices[size_t(triangle)][k])].cast<double>();
        const Vec3d  normal = m_sign * (v[1] - v[0]).cross(v[2] - v[0]);
        const double length = normal.norm();
        if (length > 0.) {
            out.normal = normal / length;
            out.facing = out.normal.z() >= level_z ? Facing::Level : out.normal.z() < UNDERSIDE_NORMAL_Z ? Facing::Underside : Facing::Slope;
        }
        m_known[size_t(triangle)] = 1;
    }
    return out;
}

std::vector<std::array<Vec3d, 3>> corner_normals(const std::vector<SweepFace> &faces)
{
    std::unordered_map<int, Vec3d> sums;
    sums.reserve(faces.size());
    for (const SweepFace &face : faces)
        for (int k = 0; k < 3; ++k) {
            // Weighed by the angle at the corner, so it does not matter how a flat piece is cut into triangles.
            const Vec3d  u     = face.v[(k + 1) % 3] - face.v[k], w = face.v[(k + 2) % 3] - face.v[k];
            const double angle = std::atan2(u.cross(w).norm(), u.dot(w));
            sums.try_emplace(face.id[k], Vec3d::Zero()).first->second += angle * face.normal;
        }
    std::vector<std::array<Vec3d, 3>> out(faces.size());
    for (size_t i = 0; i < faces.size(); ++i)
        for (int k = 0; k < 3; ++k) {
            const Vec3d &sum = sums.at(faces[i].id[k]);
            // Faces back to back have no common way in: each goes its own.
            const double length = sum.norm();
            out[i][k]           = length > 1e-3 && sum.dot(faces[i].normal) > 0.1 * length ? Vec3d(sum / length) : faces[i].normal;
        }
    return out;
}

std::vector<SweepEdge> open_edges(const std::vector<SweepFace> &faces)
{
    struct Use
    {
        size_t face;
        int    corner;
        int    count;
    };
    std::unordered_map<uint64_t, Use> uses;
    uses.reserve(faces.size() * 2);
    for (size_t i = 0; i < faces.size(); ++i)
        for (int k = 0; k < 3; ++k) {
            const uint32_t a  = uint32_t(faces[i].id[k]), b = uint32_t(faces[i].id[(k + 1) % 3]);
            const uint64_t key = (uint64_t(std::min(a, b)) << 32) | std::max(a, b);
            ++uses.try_emplace(key, Use{ i, k, 0 }).first->second.count;
        }
    std::vector<SweepEdge> out;
    // In the order of the faces, so the result does not depend on the hash.
    for (size_t i = 0; i < faces.size(); ++i)
        for (int k = 0; k < 3; ++k) {
            const SweepFace &face = faces[i];
            const uint32_t   a    = uint32_t(face.id[k]), b = uint32_t(face.id[(k + 1) % 3]);
            if (uses.at((uint64_t(std::min(a, b)) << 32) | std::max(a, b)).count != 1)
                continue;
            const Vec3d &from = face.v[k], &to = face.v[(k + 1) % 3];
            Vec3d        outward = (to - from).cross(face.normal);
            const double length  = outward.norm();
            if (length < 1e-9)
                continue;
            outward /= length;
            // Mirrored parts turn the triangles over.
            if (outward.dot(face.v[(k + 2) % 3] - from) > 0.)
                outward = -outward;
            out.push_back({ from, to, face.normal, outward, face.slot });
        }
    return out;
}

double ConvexSolid::min_z() const
{
    double z = points[0].z();
    for (int i = 1; i < num_points; ++i)
        z = std::min(z, points[i].z());
    return z;
}

double ConvexSolid::max_z() const
{
    double z = points[0].z();
    for (int i = 1; i < num_points; ++i)
        z = std::max(z, points[i].z());
    return z;
}

Polygon ConvexSolid::section(double z) const
{
    std::array<Vec2d, 12> hits;
    int                   count = 0;
    Vec2d                 centre = Vec2d::Zero();
    for (int e = 0; e < num_edges; ++e) {
        const Vec3d &a = points[size_t(edges[e][0])], &b = points[size_t(edges[e][1])];
        // Half open, so a corner right on the plane belongs to one side of it.
        if ((a.z() <= z) == (b.z() <= z))
            continue;
        const double t = (z - a.z()) / (b.z() - a.z());
        hits[count]    = a.head<2>() + t * (b.head<2>() - a.head<2>());
        centre += hits[count++];
    }
    Polygon out;
    if (count < 3)
        return out;
    centre /= double(count);
    std::array<std::pair<double, int>, 12> order;
    for (int i = 0; i < count; ++i)
        order[i] = { std::atan2(hits[i].y() - centre.y(), hits[i].x() - centre.x()), i };
    std::sort(order.begin(), order.begin() + count);
    out.points.reserve(size_t(count));
    for (int i = 0; i < count; ++i) {
        const Point p = Point::new_scale(hits[order[i].second].x(), hits[order[i].second].y());
        if (out.points.empty() || (p != out.points.back() && p != out.points.front()))
            out.points.push_back(p);
    }
    // Rounding can turn a sliver over, and that would cut a hole into what it overlaps.
    if (out.points.size() < 3 || out.area() <= 0.)
        out.points.clear();
    return out;
}

ConvexSolid prism(const SweepFace &face, double from, double to)
{
    ConvexSolid out;
    out.num_points = 6;
    out.num_edges  = 9;
    for (int k = 0; k < 3; ++k) {
        out.points[k]     = face.v[k] - from * face.normal;
        out.points[k + 3] = face.v[k] - to * face.normal;
        out.edges[k]      = { char(k), char((k + 1) % 3) };
        out.edges[k + 3]  = { char(k + 3), char((k + 1) % 3 + 3) };
        out.edges[k + 6]  = { char(k), char(k + 3) };
    }
    return out;
}

std::array<ConvexSolid, 3> skewed_prism(const SweepFace &face, const std::array<Vec3d, 3> &normals, double depth)
{
    // Split along the same diagonals as the neighbours do: by the order of the ids.
    std::array<int, 3> order{ 0, 1, 2 };
    std::sort(order.begin(), order.end(), [&face](int a, int b) { return face.id[a] < face.id[b]; });
    std::array<Vec3d, 6> p;
    for (int k = 0; k < 3; ++k) {
        p[k]     = face.v[order[k]];
        p[k + 3] = face.v[order[k]] - depth * normals[order[k]];
    }
    const auto tetrahedron = [&p](int a, int b, int c, int d) {
        ConvexSolid out;
        out.num_points = 4;
        out.num_edges  = 6;
        out.points[0] = p[a]; out.points[1] = p[b]; out.points[2] = p[c]; out.points[3] = p[d];
        int e = 0;
        for (char i = 0; i < 4; ++i)
            for (char j = char(i + 1); j < 4; ++j)
                out.edges[e++] = { i, j };
        return out;
    };
    return { tetrahedron(0, 1, 2, 3), tetrahedron(1, 2, 3, 4), tetrahedron(2, 3, 4, 5) };
}

ConvexSolid collar(const SweepEdge &edge, double width, double from, double to)
{
    ConvexSolid out;
    out.num_points = 8;
    out.num_edges  = 12;
    for (int k = 0; k < 2; ++k) {
        const Vec3d in = -(k == 0 ? from : to) * edge.normal;
        out.points[4 * k]     = edge.a + in;
        out.points[4 * k + 1] = edge.b + in;
        out.points[4 * k + 2] = edge.b + width * edge.outward + in;
        out.points[4 * k + 3] = edge.a + width * edge.outward + in;
    }
    for (int k = 0; k < 4; ++k) {
        out.edges[k]     = { char(k), char((k + 1) % 4) };
        out.edges[k + 4] = { char(k + 4), char((k + 1) % 4 + 4) };
        out.edges[k + 8] = { char(k), char(k + 4) };
    }
    return out;
}

std::vector<Polygons> sections(size_t num_items, const std::function<void(size_t, const AddSolid &)> &make, const std::vector<double> &heights,
                               const std::function<void()> &throw_on_cancel)
{
    std::vector<Polygons> out(heights.size());
    if (num_items == 0 || heights.empty())
        return out;
    // The heights each item reaches.
    std::vector<std::pair<uint32_t, uint32_t>> reach(num_items);
    const auto index = [&heights](double z) { return uint32_t(std::lower_bound(heights.begin(), heights.end(), z) - heights.begin()); };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, num_items, 1024), [&](const tbb::blocked_range<size_t> &range) {
        throw_on_cancel();
        for (size_t i = range.begin(); i < range.end(); ++i) {
            double lo = 0., hi = 0.;
            bool   any = false;
            make(i, [&](const ConvexSolid &solid) {
                lo  = any ? std::min(lo, solid.min_z()) : solid.min_z();
                hi  = any ? std::max(hi, solid.max_z()) : solid.max_z();
                any = true;
            });
            reach[i] = any ? std::make_pair(index(lo), index(hi)) : std::make_pair(uint32_t(0), uint32_t(0));
        }
    });
    std::vector<uint32_t> first(heights.size() + 1, 0);
    for (const auto &[lo, hi] : reach)
        for (uint32_t h = lo; h < hi; ++h)
            ++first[h + 1];
    for (size_t h = 0; h < heights.size(); ++h)
        first[h + 1] += first[h];
    std::vector<uint32_t> items(first.back()), next(first.begin(), first.end() - 1);
    for (uint32_t i = 0; i < uint32_t(num_items); ++i)
        for (uint32_t h = reach[i].first; h < reach[i].second; ++h)
            items[next[h]++] = i;
    tbb::parallel_for(tbb::blocked_range<size_t>(0, heights.size(), 1), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t h = range.begin(); h < range.end(); ++h) {
            // Joined at once: the pieces of fine paint take a hundred times the memory. A few hundred neighbours at a time: near the
            // top of a ball tens of thousands of slivers cross each other in one layer.
            constexpr uint32_t AT_ONCE = 512;
            const std::function<Polygons(uint32_t, uint32_t)> joined = [&](uint32_t from, uint32_t to) {
                Polygons all;
                if (to - from <= AT_ONCE) {
                    throw_on_cancel();
                    for (uint32_t k = from; k < to; ++k)
                        make(items[k], [&](const ConvexSolid &solid) {
                            if (Polygon cut = solid.section(heights[h]); !cut.empty())
                                all.push_back(std::move(cut));
                        });
                } else {
                    const uint32_t middle = from + (to - from) / 2;
                    Polygons       second;
                    tbb::parallel_invoke([&]() { all = joined(from, middle); }, [&]() { second = joined(middle, to); });
                    polygons_append(all, std::move(second));
                }
                return union_(all);
            };
            out[h] = joined(first[h], first[h + 1]);
        }
    });
    return out;
}

} // namespace PaintedInset
} // namespace Slic3r
