#include "PaintedInsetGhost.hpp"

#include "TriangleSelector.hpp"
#include "admesh/stl.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <Eigen/Eigenvalues>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace Slic3r {
namespace PaintedInset {

// A corner on an edge goes further than the depth, so that both faces end up at theirs. At most this many times the depth.
static constexpr double MAX_STRETCH = 2.5;

void Ghost::add(const TriangleSelector &selector, const indexed_triangle_set &its, const Transform3d &trafo)
{
    PaintedSurface         surface(its, trafo);
    const bool             mirrored = trafo.matrix().block<3, 3>(0, 0).determinant() < 0.;
    std::vector<SweepFace> faces;
    std::vector<Facing>    facing;
    int                    first_id = 0;
    for (int slot = 1; slot <= MAX_SLOTS; ++slot) {
        if (!selector.has_facets(EnforcerBlockerType(slot)))
            continue;
        std::vector<int>           source;
        const indexed_triangle_set painted = selector.get_facets_strict(EnforcerBlockerType(slot), &source);
        for (size_t t = 0; t < painted.indices.size(); ++t) {
            const PaintedSurface::Face &from = surface.face(source[t]);
            if (from.normal == Vec3d::Zero())
                continue;
            SweepFace face;
            for (int k = 0; k < 3; ++k) {
                face.v[size_t(k)]  = trafo * painted.vertices[size_t(painted.indices[t][k])].cast<double>();
                face.id[size_t(k)] = first_id + painted.indices[t][k];
            }
            if (mirrored) {
                // Seen from outside the corners still go around counter-clockwise.
                std::swap(face.v[1], face.v[2]);
                std::swap(face.id[1], face.id[2]);
            }
            face.normal = from.normal;
            faces.push_back(face);
            facing.push_back(from.facing);
        }
        first_id += int(painted.vertices.size());
    }
    this->add(faces, facing);
}

void Ghost::add(const std::vector<SweepFace> &faces, const std::vector<Facing> &facing)
{
    assert(faces.size() == facing.size());
    const int first = int(m_moves.size());
    // The corners in use, in the order they come.
    std::unordered_map<int, int> places;
    std::vector<Vec3d>           corners;
    const size_t                 first_face = m_faces.size();
    std::vector<Facing>          sinking;
    for (size_t f = 0; f < faces.size(); ++f) {
        SweepFace face = faces[f];
        for (int k = 0; k < 3; ++k) {
            const auto [it, added] = places.try_emplace(face.id[size_t(k)], first + int(corners.size()));
            if (added)
                corners.push_back(face.v[size_t(k)]);
            face.id[size_t(k)] = it->second;
        }
        if (facing[f] == Facing::Underside)
            m_undersides.push_back(face.id);
        else {
            m_faces.push_back(face);
            sinking.push_back(facing[f]);
        }
    }

    // Where a corner goes: as deep under each face that meets there as that face sinks, as near to that as it gets.
    struct Sums
    {
        Matrix3d planes{ Matrix3d::Zero() };
        Vec3d    level{ Vec3d::Zero() }, slope{ Vec3d::Zero() };
    };
    std::vector<Sums> sums(corners.size());
    for (size_t f = first_face; f < m_faces.size(); ++f) {
        const SweepFace &face = m_faces[f];
        for (int k = 0; k < 3; ++k) {
            const Vec3d  u      = face.v[size_t(k + 1) % 3] - face.v[size_t(k)], w = face.v[size_t(k + 2) % 3] - face.v[size_t(k)];
            const double weight = std::atan2(u.cross(w).norm(), u.dot(w));
            Sums        &sum    = sums[size_t(face.id[size_t(k)] - first)];
            sum.planes += weight * face.normal * face.normal.transpose();
            (sinking[f - first_face] == Facing::Level ? sum.level : sum.slope) -= weight * face.normal;
        }
    }
    m_moves.resize(size_t(first) + corners.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, corners.size(), 1024), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            const double total = sums[i].planes.trace();
            if (total <= 0.)
                continue;
            Eigen::SelfAdjointEigenSolver<Matrix3d> solver;
            solver.computeDirect(sums[i].planes);
            Matrix3d inverse = Matrix3d::Zero();
            for (int e = 0; e < 3; ++e)
                // Faces less than about 16 degrees apart say nothing about the way along them.
                if (const double value = solver.eigenvalues()[e]; value > 0.02 * total)
                    inverse += solver.eigenvectors().col(e) * solver.eigenvectors().col(e).transpose() / value;
            m_moves[size_t(first) + i] = { inverse * sums[i].level, inverse * sums[i].slope };
        }
    });

    // Walls along the edges that only one sinking face has.
    std::unordered_map<uint64_t, int> uses;
    const auto key = [](int a, int b) { return (uint64_t(uint32_t(std::min(a, b))) << 32) | uint32_t(std::max(a, b)); };
    uses.reserve(2 * (m_faces.size() - first_face));
    for (size_t f = first_face; f < m_faces.size(); ++f)
        for (int k = 0; k < 3; ++k)
            ++uses[key(m_faces[f].id[size_t(k)], m_faces[f].id[size_t(k + 1) % 3])];

    // The second half of the points moves up, so all triangles in it are numbered again.
    std::vector<Vec3d> tops(m_points.begin(), m_points.begin() + first);
    tops.insert(tops.end(), corners.begin(), corners.end());
    const int count = int(tops.size());
    m_points        = tops;
    m_points.insert(m_points.end(), tops.begin(), tops.end());
    for (auto &wall : m_walls)
        for (int &corner : wall)
            corner += corner >= first ? count - first : 0;
    m_floor.clear();
    m_floor.reserve(m_faces.size());
    for (const SweepFace &face : m_faces)
        m_floor.push_back({ face.id[0] + count, face.id[1] + count, face.id[2] + count });
    for (size_t f = first_face; f < m_faces.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            const int a = m_faces[f].id[size_t(k)], b = m_faces[f].id[size_t(k + 1) % 3];
            if (uses.at(key(a, b)) != 1)
                continue;
            // They face into the pocket.
            m_walls.push_back({ a, b, b + count });
            m_walls.push_back({ a, b + count, a + count });
        }
}

void Ghost::set_depth(double level, double slope)
{
    const double furthest = MAX_STRETCH * std::max(level, slope);
    const size_t count    = m_moves.size();
    for (size_t i = 0; i < count; ++i) {
        Vec3d        move   = level * m_moves[i].level + slope * m_moves[i].slope;
        const double length = move.norm();
        if (length > furthest)
            move *= furthest / length;
        m_points[count + i] = m_points[i] + move;
    }
}

Ghost::Change Ghost::change(const Key &was, const Key &now)
{
    if (was.paint != now.paint || was.trafo.matrix() != now.trafo.matrix())
        return Change::Paint;
    return was.level != now.level || was.slope != now.slope ? Change::Depth : Change::None;
}

Polygons Ghost::section(const Transform3d &to_plane) const
{
    const size_t       count = m_moves.size();
    std::vector<Vec3d> points(m_points.size());
    for (size_t i = 0; i < points.size(); ++i)
        points[i] = to_plane * m_points[i];
    // Only the ones that reach the plane.
    std::vector<size_t> across;
    for (size_t f = 0; f < m_faces.size(); ++f) {
        bool above = false, below = false;
        for (int id : m_faces[f].id)
            for (const Vec3d *p : { &points[size_t(id)], &points[size_t(id) + count] }) {
                above |= p->z() >= 0.;
                below |= p->z() <= 0.;
            }
        if (above && below)
            across.push_back(f);
    }
    std::vector<Polygons> out = sections(across.size(), [&](size_t f, const AddSolid &add) {
        SweepFace            face = m_faces[across[f]];
        std::array<Vec3d, 3> moves;
        for (size_t k = 0; k < 3; ++k) {
            face.v[k] = points[size_t(face.id[k])];
            moves[k]  = face.v[k] - points[size_t(face.id[k]) + count];
        }
        for (const ConvexSolid &solid : skewed_prism(face, moves, 1.))
            add(solid);
    }, { 0. }, []() {});
    return out.empty() ? Polygons() : std::move(out.front());
}

} // namespace PaintedInset
} // namespace Slic3r
