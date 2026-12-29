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
    for (int slot = 1; slot <= MAX_SLOTS; ++slot) {
        if (!selector.has_facets(EnforcerBlockerType(slot)))
            continue;
        // The corners are numbered alike for every slot.
        std::vector<int>           source;
        const indexed_triangle_set painted = selector.get_facets_strict(EnforcerBlockerType(slot), &source);
        for (size_t t = 0; t < painted.indices.size(); ++t) {
            const PaintedSurface::Face &from = surface.face(source[t]);
            if (from.normal == Vec3d::Zero())
                continue;
            SweepFace face;
            for (int k = 0; k < 3; ++k) {
                face.v[size_t(k)]  = trafo * painted.vertices[size_t(painted.indices[t][k])].cast<double>();
                face.id[size_t(k)] = painted.indices[t][k];
            }
            if (mirrored) {
                // Seen from outside the corners still go around counter-clockwise.
                std::swap(face.v[1], face.v[2]);
                std::swap(face.id[1], face.id[2]);
            }
            face.normal = from.normal;
            face.slot   = slot;
            faces.push_back(face);
            facing.push_back(from.facing);
        }
    }
    this->add(faces, facing);
}

// The inverse of the sum of n * n^T over faces with the normals n, along the directions they settle; `settled` projects on those.
static Matrix3d inverse_of(const Matrix3d &planes, double total, Matrix3d *settled = nullptr)
{
    Matrix3d inverse = Matrix3d::Zero();
    if (settled != nullptr)
        *settled = Matrix3d::Zero();
    Eigen::SelfAdjointEigenSolver<Matrix3d> solver;
    solver.computeDirect(planes);
    for (int e = 0; e < 3; ++e)
        // Faces less than about 16 degrees apart say nothing about the way along them.
        if (const double value = solver.eigenvalues()[e]; value > 0.02 * total) {
            const Matrix3d along = solver.eigenvectors().col(e) * solver.eigenvectors().col(e).transpose();
            inverse += along / value;
            if (settled != nullptr)
                *settled += along;
        }
    return inverse;
}

void Ghost::add(const std::vector<SweepFace> &faces, const std::vector<Facing> &facing)
{
    assert(faces.size() == facing.size());
    const int first = int(m_moves.size());
    // The corners in use, in the order they come, one for each slot.
    std::unordered_map<int, int> places;
    std::vector<Vec3d>           corners;
    std::vector<int>             slots, ids;
    const size_t                 first_face = m_faces.size();
    std::vector<Facing>          sinking;
    bool                         mixed = false;
    for (size_t f = 0; f < faces.size(); ++f) {
        SweepFace face = faces[f];
        assert(face.slot >= 1 && face.slot <= MAX_SLOTS);
        mixed = mixed || face.slot != faces.front().slot;
        for (int k = 0; k < 3; ++k) {
            const int id           = face.id[size_t(k)];
            const auto [it, added] = places.try_emplace(id * MAX_SLOTS + face.slot - 1, first + int(corners.size()));
            if (added) {
                corners.push_back(face.v[size_t(k)]);
                slots.push_back(face.slot);
                ids.push_back(id);
            }
            face.id[size_t(k)] = it->second;
        }
        if (facing[f] == Facing::Underside) {
            m_parts[index(face.slot)].undersides.push_back(face.id);
            m_has_undersides = true;
        } else {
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
            Move &move = m_moves[size_t(first) + i];
            move.slot  = slots[i];
            if (const double total = sums[i].planes.trace(); total > 0.) {
                const Matrix3d inverse = inverse_of(sums[i].planes, total);
                move.level             = inverse * sums[i].level;
                move.slope             = inverse * sums[i].slope;
            }
        }
    });
    // Where slots meet, the faces of the others say how far to go in the directions its own ones leave open: over an edge from one
    // slot to the other both end in the same point, and in the middle of a face each goes straight down by its own depth.
    if (mixed)
        for (size_t i = 0; i < corners.size(); ++i) {
            Matrix3d planes = Matrix3d::Zero();
            for (int slot = 1; slot <= MAX_SLOTS; ++slot)
                if (slot != slots[i])
                    if (const auto it = places.find(ids[i] * MAX_SLOTS + slot - 1); it != places.end())
                        planes += sums[size_t(it->second - first)].planes;
            const double total = planes.trace(), own = sums[i].planes.trace();
            if (total <= 0. || own <= 0.)
                continue;
            Matrix3d settled;
            inverse_of(sums[i].planes, own, &settled);
            const Matrix3d open  = Matrix3d::Identity() - settled;
            const Matrix3d solve = open * inverse_of(open * planes * open, total) * open;
            Move          &move  = m_moves[size_t(first) + i];
            const Vec3d    level = solve * planes * move.level, slope = solve * planes * move.slope;
            move.level -= level;
            move.slope -= slope;
            for (int slot = 1; slot <= MAX_SLOTS; ++slot)
                if (slot != slots[i])
                    if (const auto it = places.find(ids[i] * MAX_SLOTS + slot - 1); it != places.end()) {
                        const Sums &other = sums[size_t(it->second - first)];
                        for (const bool is_level : { true, false })
                            if (const Vec3d by = solve * (is_level ? other.level : other.slope); by.squaredNorm() > 1e-12)
                                m_more.push_back({ first + int(i), slot, is_level, by });
                    }
        }

    // The second half of the points moves up, so all triangles in it are numbered again.
    std::vector<Vec3d> tops(m_points.begin(), m_points.begin() + first);
    tops.insert(tops.end(), corners.begin(), corners.end());
    const int count = int(tops.size());
    m_points        = tops;
    m_points.insert(m_points.end(), tops.begin(), tops.end());
    const auto renumber = [first, count](Triangles &triangles) {
        for (auto &triangle : triangles)
            for (int &corner : triangle)
                corner += corner >= first ? count - first : 0;
    };
    for (Part &part : m_parts) {
        renumber(part.walls);
        part.floor.clear();
    }
    for (Steps &steps : m_steps)
        renumber(steps.triangles);
    for (const SweepFace &face : m_faces)
        m_parts[index(face.slot)].floor.push_back({ face.id[0] + count, face.id[1] + count, face.id[2] + count });

    // Walls along the edges that only one sinking face has, steps along those of two with different slots.
    struct Use
    {
        int uses{ 0 };
        int a{ 0 }, b{ 0 }, slot{ 0 }; // of the first face
    };
    std::unordered_map<uint64_t, Use> edges;
    const auto key = [](int a, int b) { return (uint64_t(uint32_t(std::min(a, b))) << 32) | uint32_t(std::max(a, b)); };
    const auto id  = [&ids, first](int corner) { return ids[size_t(corner - first)]; };
    edges.reserve(2 * (m_faces.size() - first_face));
    for (size_t f = first_face; f < m_faces.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            const int a = m_faces[f].id[size_t(k)], b = m_faces[f].id[size_t(k + 1) % 3];
            Use      &use = edges[key(id(a), id(b))];
            if (use.uses++ == 0) {
                use.a    = a;
                use.b    = b;
                use.slot = m_faces[f].slot;
            }
        }
    for (size_t f = first_face; f < m_faces.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            const int  a = m_faces[f].id[size_t(k)], b = m_faces[f].id[size_t(k + 1) % 3], slot = m_faces[f].slot;
            const Use &use = edges.at(key(id(a), id(b)));
            if (use.uses == 1) {
                // They face into the pocket.
                Triangles &walls = m_parts[index(slot)].walls;
                walls.push_back({ a, b, b + count });
                walls.push_back({ a, b + count, a + count });
            } else if (use.uses == 2 && use.slot != slot) {
                // The second face; the first one has the edge the other way around, or not where the mesh is turned inside out.
                const bool turned = id(use.a) == id(b);
                const int  c = turned ? use.b : use.a, d = turned ? use.a : use.b; // beside a and b
                const auto [low, high] = std::minmax(slot, use.slot);
                auto       steps       = std::find_if(m_steps.begin(), m_steps.end(), [low = low, high = high](const Steps &s) { return s.slot == low && s.other == high; });
                if (steps == m_steps.end())
                    steps = m_steps.insert(m_steps.end(), { low, high, {} });
                const std::array<int, 4> quad{ a + count, b + count, d + count, c + count };
                steps->triangles.push_back({ quad[0], quad[1], quad[2] });
                steps->triangles.push_back({ quad[0], quad[2], quad[3] });
                steps->triangles.push_back({ quad[2], quad[1], quad[0] });
                steps->triangles.push_back({ quad[3], quad[2], quad[0] });
            }
        }
}

void Ghost::set_depth(double level, double slope)
{
    SlotDepths depths;
    depths.fill({ level, slope });
    this->set_depth(depths);
}

void Ghost::set_depth(const SlotDepths &depths)
{
    const size_t count = m_moves.size();
    auto         more  = m_more.begin();
    for (size_t i = 0; i < count; ++i) {
        const SlotDepth &depth    = depths[index(m_moves[i].slot)];
        Vec3d            move     = depth.level * m_moves[i].level + depth.slope * m_moves[i].slope;
        double           furthest = std::max(depth.level, depth.slope);
        for (; more != m_more.end() && more->point == int(i); ++more) {
            const SlotDepth &other = depths[index(more->slot)];
            const double     by    = more->level ? other.level : other.slope;
            move += by * more->by;
            furthest = std::max(furthest, by);
        }
        furthest *= MAX_STRETCH;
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
    return was.depths != now.depths ? Change::Depth : Change::None;
}

Polygons Ghost::section(const Transform3d &to_plane, int slot) const
{
    if (this->floor(slot).empty())
        return {};
    const size_t       count = m_moves.size();
    std::vector<Vec3d> points(m_points.size());
    for (size_t i = 0; i < points.size(); ++i)
        points[i] = to_plane * m_points[i];
    // Only the ones that reach the plane.
    std::vector<const SweepFace *> across;
    for (const SweepFace &face : m_faces) {
        if (face.slot != slot)
            continue;
        bool above = false, below = false;
        for (int id : face.id)
            for (const Vec3d *p : { &points[size_t(id)], &points[size_t(id) + count] }) {
                above |= p->z() >= 0.;
                below |= p->z() <= 0.;
            }
        if (above && below)
            across.push_back(&face);
    }
    std::vector<Polygons> out = sections(across.size(), [&](size_t f, const AddSolid &add) {
        SweepFace            face = *across[f];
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
