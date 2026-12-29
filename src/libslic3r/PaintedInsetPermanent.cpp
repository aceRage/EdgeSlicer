#include "PaintedInsetPermanent.hpp"

#include "AABBTreeIndirect.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "Exception.hpp"
#include "ExPolygon.hpp"
#include "I18N.hpp"
#include "MeshBoolean.hpp"
#include "Model.hpp"
#include "PaintTransfer.hpp"
#include "PaintedInset.hpp"
#include "PaintedInsetColour.hpp"
#include "PaintedInsetPockets.hpp"
#include "PaintedInsetSweep.hpp"
#include "PartMeshReplace.hpp"
#include "Print.hpp"
#include "PrintConfig.hpp"
#include "ResinWells.hpp"
#include "Thread.hpp"
#include "TriangleSelector.hpp"
#include "format.hpp"

#include <Eigen/SVD>
#include <boost/log/trivial.hpp>
#include <manifold/manifold.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r {
namespace PaintedInset {

namespace {

using manifold::Manifold;
using manifold::OpType;
using Cancel = std::function<void()>;

// Something Manifold would not do. The user gets one plain line for all of these.
struct BooleanFailed : std::exception
{};

// The pockets start this far above the painted surface and end this far beyond the edges of the part, mm: faces that lie in each
// other leave hairs behind.
constexpr double SKIN = 0.01;
// What is kept back layer by layer, and what goes in addition, is this much larger, mm, so the layers hold together. Not the same
// for both, or they would end in one plane where they meet.
constexpr double KEEP_OVERLAP = 0.007;
constexpr double MORE_OVERLAP = 0.003;
// Paint cuts a flat face into thousands of splinters. In a solid they are made one again, mm: a boolean with a part of a few large
// triangles took minutes and many GB with them.
constexpr double FLAT = 0.0001;
// Pieces of one pocket on both sides of a fold go over it by this much, mm.
constexpr double FOLD_OVERLAP = 0.002;
// Faces up to 15 degrees apart are one curved surface.
const double     SMOOTH_COS = std::cos(PI / 12.);
// Differences to the sliced layers up to twice this wide are rounding: paint edges are smoothed by less.
const float      NOISE = scaled<float>(0.05);

manifold::vec3 to_vec3(const Vec3d &p) { return manifold::vec3(p.x(), p.y(), p.z()); }

manifold::mat3x4 to_mat(const Transform3d &t)
{
    return manifold::mat3x4(to_vec3(t.matrix().block<3, 1>(0, 0)), to_vec3(t.matrix().block<3, 1>(0, 1)), to_vec3(t.matrix().block<3, 1>(0, 2)),
                            to_vec3(t.matrix().block<3, 1>(0, 3)));
}

const Manifold &checked(const Manifold &solid)
{
    if (solid.Status() != Manifold::Error::NoError) {
        BOOST_LOG_TRIVIAL(warning) << "Painted insets, apply: Manifold status " << int(solid.Status());
        throw BooleanFailed();
    }
    return solid;
}

// In small lots, so it can be stopped.
Manifold joined(std::vector<Manifold> solids, const Cancel &cancel)
{
    constexpr size_t LOT = 64;
    while (solids.size() > 1) {
        std::vector<Manifold> next;
        for (size_t i = 0; i < solids.size(); i += LOT) {
            cancel();
            next.push_back(checked(Manifold::BatchBoolean({ solids.begin() + i, solids.begin() + std::min(i + LOT, solids.size()) }, OpType::Add)));
        }
        solids = std::move(next);
    }
    return solids.empty() ? Manifold() : solids.front();
}

// The outlines stretched from `low` to `high`.
Manifold column(const ExPolygons &area, double low, double high)
{
    manifold::Polygons contours;
    const auto         add = [&contours](const Polygon &polygon) {
        manifold::SimplePolygon out;
        out.reserve(polygon.size());
        for (const Point &p : polygon.points)
            out.emplace_back(unscale<double>(p.x()), unscale<double>(p.y()));
        contours.push_back(std::move(out));
    };
    for (const ExPolygon &e : area) {
        add(e.contour);
        for (const Polygon &hole : e.holes)
            add(hole);
    }
    return contours.empty() ? Manifold() : Manifold::Extrude(contours, high - low).Translate(manifold::vec3(0., 0., low));
}

ExPolygons section(const Manifold &solid, double z)
{
    Polygons out;
    for (const manifold::SimplePolygon &contour : solid.Slice(z)) {
        Polygon polygon;
        polygon.points.reserve(contour.size());
        for (const manifold::vec2 &p : contour)
            polygon.points.push_back(Point::new_scale(p.x, p.y));
        out.push_back(std::move(polygon));
    }
    return union_ex(out);
}

manifold::MeshGL mesh_of(const indexed_triangle_set &its)
{
    manifold::MeshGL out;
    out.numProp = 3;
    out.vertProperties.reserve(3 * its.vertices.size());
    for (const stl_vertex &v : its.vertices)
        out.vertProperties.insert(out.vertProperties.end(), { v.x(), v.y(), v.z() });
    out.triVerts.reserve(3 * its.indices.size());
    for (const stl_triangle_vertex_indices &t : its.indices)
        out.triVerts.insert(out.triVerts.end(), { uint32_t(t[0]), uint32_t(t[1]), uint32_t(t[2]) });
    // Corners that are only written down several times.
    out.Merge();
    return out;
}

indexed_triangle_set its_of(const Manifold &solid)
{
    const manifold::MeshGL mesh = solid.GetMeshGL();
    indexed_triangle_set   out;
    const size_t           stride = std::max<size_t>(3, mesh.numProp);
    for (size_t i = 0; i + stride <= mesh.vertProperties.size(); i += stride)
        out.vertices.emplace_back(mesh.vertProperties[i], mesh.vertProperties[i + 1], mesh.vertProperties[i + 2]);
    for (size_t i = 0; i + 2 < mesh.triVerts.size(); i += 3)
        out.indices.emplace_back(int(mesh.triVerts[i]), int(mesh.triVerts[i + 1]), int(mesh.triVerts[i + 2]));
    return out;
}

ExPolygons without_noise(const ExPolygons &in, float half = NOISE) { return in.empty() ? in : opening_ex(in, half); }

struct UnionFind
{
    explicit UnionFind(size_t count) : parent(count) { std::iota(parent.begin(), parent.end(), size_t(0)); }
    size_t find(size_t i)
    {
        while (parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    }
    void                unite(size_t a, size_t b) { parent[find(b)] = find(a); }
    std::vector<size_t> parent;
};

// The surface of a part as it stands on the plate, to find out where it ends.
class PartSurface
{
public:
    PartSurface(const ModelVolume &volume, const Transform3d &trafo)
    {
        const indexed_triangle_set &its = volume.mesh().its;
        m_indices                       = its.indices;
        m_vertices.reserve(its.vertices.size());
        for (const stl_vertex &v : its.vertices)
            m_vertices.push_back(trafo * v.cast<double>());
        m_sign = trafo.linear().determinant() < 0. ? -1. : 1.;
        m_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(m_vertices, m_indices);
    }
    // Whether the surface turns down at an edge of a painted face: beyond it there is air.
    bool ends_at(const Vec3d &point, const Vec3d &outward) const
    {
        for (size_t t : AABBTreeIndirect::all_triangles_in_radius(m_vertices, m_indices, m_tree, point, 0.002 * 0.002)) {
            const Vec3d &a = m_vertices[size_t(m_indices[t][0])], &b = m_vertices[size_t(m_indices[t][1])], &c = m_vertices[size_t(m_indices[t][2])];
            const Vec3d  n = m_sign * (b - a).cross(c - a);
            if (n.dot(outward) > 0.05 * n.norm())
                return true;
        }
        return false;
    }

private:
    std::vector<Vec3d>                       m_vertices;
    std::vector<stl_triangle_vertex_indices> m_indices;
    AABBTreeIndirect::Tree3d                 m_tree;
    double                                   m_sign{ 1. };
};

// The painted faces of a stroke pushed in, as solids: along the normal of each face, so the depth is exact, with the gap filled that
// this leaves at an inside corner.
class StrokeSweep
{
public:
    StrokeSweep(const SlopePocket &pocket, const PartSurface &surface, const Cancel &cancel);
    std::vector<Manifold> solids();

private:
    static constexpr size_t NONE = std::numeric_limits<size_t>::max();

    double depth(size_t f) const { return m_depths[size_t(m_faces[f].slot)]; }
    // The corner `k` of a face, and the direction away from it across its edge from `k` on.
    const Vec3d &corner(size_t f, size_t k) const { return m_faces[f].v[k % 3]; }
    Vec3d        outward(size_t f, size_t k) const
    {
        const Vec3d edge = corner(f, k + 1) - corner(f, k), to_third = corner(f, k + 2) - corner(f, k);
        const Vec3d out = edge.cross(m_faces[f].normal);
        return (out.dot(to_third) > 0. ? Vec3d(-out) : out).normalized();
    }
    bool smooth(size_t f, size_t g) const { return m_faces[f].normal.dot(m_faces[g].normal) > SMOOTH_COS; }

    // How the edges of a set of faces end.
    enum class End {
        Inside, // the set goes on
        Border, // paint ends, or paint that is less deep begins
        Beyond, // the part turns away: a little further out there is air, or another pocket
        Corner, // more paint, up a wall
    };
    End  end_of(size_t f, size_t k, const std::vector<char> &in_set) const;
    void add_plane(const std::vector<size_t> &set, double depth, std::vector<Manifold> &out);
    void add_shells(const std::vector<size_t> &set, double depth, std::vector<Manifold> &out);
    // One such piece. None if its floor runs into itself, in the faces `folded`.
    std::optional<Manifold> shell(const std::vector<size_t> &piece, double depth, std::vector<size_t> &folded) const;
    // Its faces in one plane that hang together.
    std::vector<std::vector<size_t>> flat_pieces(const std::vector<size_t> &piece) const;
    // Such a flat one, straight down.
    void add_flat(const std::vector<size_t> &flat, double depth, std::vector<Manifold> &out) const;
    void add_corners(std::vector<Manifold> &out);

    const Cancel                         &m_cancel;
    std::vector<SweepFace>                m_faces; // the first m_count of them go down
    size_t                                m_count;
    std::array<double, MAX_SLOTS + 1>     m_depths;
    std::vector<std::array<size_t, 3>>    m_beside; // the face across each edge
    std::vector<std::array<char, 3>>      m_ends;   // the part ends at this open edge
    std::vector<Vec3d>                    m_down;   // of each corner of each face: how it moves for 1 mm of depth, times -1
    std::vector<char>                     m_in_set;
};

StrokeSweep::StrokeSweep(const SlopePocket &pocket, const PartSurface &surface, const Cancel &cancel)
    : m_cancel(cancel), m_faces(pocket.faces), m_count(pocket.faces.size()), m_depths(pocket.depths)
{
    m_faces.insert(m_faces.end(), pocket.tops.begin(), pocket.tops.end());
    const size_t n = m_faces.size();
    m_beside.assign(n, { NONE, NONE, NONE });
    m_ends.assign(n, { 0, 0, 0 });
    m_in_set.assign(n, 0);

    struct Edge
    {
        int    low, high;
        size_t face, k;
    };
    std::vector<Edge> edges;
    edges.reserve(3 * n);
    for (size_t f = 0; f < n; ++f)
        for (size_t k = 0; k < 3; ++k) {
            const auto [low, high] = std::minmax(m_faces[f].id[k], m_faces[f].id[(k + 1) % 3]);
            edges.push_back({ low, high, f, k });
        }
    std::sort(edges.begin(), edges.end(), [](const Edge &a, const Edge &b) { return std::tie(a.low, a.high, a.face) < std::tie(b.low, b.high, b.face); });
    UnionFind fans(3 * n);
    for (size_t i = 0; i < edges.size();) {
        size_t end = i + 1;
        while (end < edges.size() && edges[end].low == edges[i].low && edges[end].high == edges[i].high)
            ++end;
        if (end == i + 2) {
            const Edge &a = edges[i], &b = edges[i + 1];
            m_beside[a.face][a.k] = b.face;
            m_beside[b.face][b.k] = a.face;
            if (smooth(a.face, b.face))
                for (size_t p : { a.k, (a.k + 1) % 3 })
                    for (size_t q : { b.k, (b.k + 1) % 3 })
                        if (m_faces[a.face].id[p] == m_faces[b.face].id[q])
                            fans.unite(3 * a.face + p, 3 * b.face + q);
        }
        i = end;
    }
    for (size_t f = 0; f < m_count; ++f)
        for (size_t k = 0; k < 3; ++k)
            if (m_beside[f][k] == NONE)
                m_ends[f][k] = surface.ends_at(0.5 * (corner(f, k) + corner(f, k + 1)), outward(f, k));
    m_cancel();

    // Each corner moves so that the faces around it, on average, move by the depth.
    std::vector<Vec3d>  sum(3 * n, Vec3d::Zero());
    std::vector<double> weights(3 * n, 0.), reach(3 * n, 0.);
    const auto          angle = [this](size_t f, size_t k) {
        const Vec3d a = corner(f, k + 1) - corner(f, k), b = corner(f, k + 2) - corner(f, k);
        return std::max(1e-6, std::atan2(a.cross(b).norm(), a.dot(b)));
    };
    for (size_t f = 0; f < n; ++f)
        for (size_t k = 0; k < 3; ++k)
            sum[fans.find(3 * f + k)] += angle(f, k) * m_faces[f].normal;
    for (Vec3d &v : sum)
        if (v != Vec3d::Zero())
            v.normalize();
    for (size_t f = 0; f < n; ++f)
        for (size_t k = 0; k < 3; ++k) {
            const size_t root = fans.find(3 * f + k);
            weights[root] += angle(f, k);
            reach[root] += angle(f, k) * sum[root].dot(m_faces[f].normal);
        }
    m_down.resize(3 * n);
    for (size_t c = 0; c < 3 * n; ++c) {
        const size_t root = fans.find(c);
        m_down[c]         = sum[root] / std::clamp(reach[root] / weights[root], 0.9, 1.);
    }
}

StrokeSweep::End StrokeSweep::end_of(size_t f, size_t k, const std::vector<char> &in_set) const
{
    const size_t g = m_beside[f][k];
    if (g == NONE)
        return m_ends[f][k] ? End::Beyond : End::Border;
    if (smooth(f, g))
        return in_set[g] ? End::Inside : End::Border;
    return m_faces[g].normal.dot(outward(f, k)) > 0. ? End::Beyond : End::Corner;
}

// Faces in one plane: their outline, with the edge of the paint as smooth as the slicer makes it.
void StrokeSweep::add_plane(const std::vector<size_t> &set, double depth, std::vector<Manifold> &out)
{
    const Vec3d normal = m_faces[set.front()].normal, origin = m_faces[set.front()].v[0];
    const Vec3d u = (std::abs(normal.z()) < 0.9 ? Vec3d::UnitZ() : Vec3d::UnitX()).cross(normal).normalized(), v = normal.cross(u);
    const auto  flat = [&](const Vec3d &p) { return Point::new_scale(u.dot(p - origin), v.dot(p - origin)); };
    Polygons    triangles, thin, wide;
    bool        border = false;
    const auto  add    = [&flat](Polygons &to, const std::vector<Vec3d> &points) {
        Polygon polygon;
        for (const Vec3d &p : points)
            polygon.points.push_back(flat(p));
        if (polygon.area() != 0.) {
            polygon.make_counter_clockwise();
            to.push_back(std::move(polygon));
        }
    };
    for (size_t f : set) {
        add(triangles, { corner(f, 0), corner(f, 1), corner(f, 2) });
        for (size_t k = 0; k < 3; ++k) {
            const End end = end_of(f, k, m_in_set);
            border |= end == End::Border;
            if (end != End::Beyond && end != End::Corner)
                continue;
            const Vec3d a = corner(f, k), b = corner(f, k + 1), side = outward(f, k), along = (b - a).normalized();
            if (end == End::Beyond)
                add(thin, { a - SKIN * (along + side), b + SKIN * (along - side), b + SKIN * (along + side), a - SKIN * (along - side) });
            constexpr double WIDE = 3. * SMOOTHING_MM;
            add(wide, { a - WIDE * along, b + WIDE * along, b + WIDE * (along + side), a - WIDE * (along - side) });
        }
    }
    ExPolygons area = closing_ex(union_ex(triangles), scaled<float>(0.001));
    if (border) {
        // What goes on around the corner is no edge of the paint.
        const ExPolygons around = diff_ex(wide, area);
        ExPolygons       whole  = area;
        append(whole, around);
        const float smooth = scaled<float>(SMOOTHING_MM);
        area               = diff_ex(opening_ex(closing_ex(union_ex(whole), smooth), smooth), around);
        area               = expolygons_simplify(area, scaled<double>(0.002));
    }
    if (area.empty())
        return;
    if (!thin.empty()) {
        append(area, intersection_ex(union_ex(thin), offset_ex(area, scaled<float>(3. * SKIN))));
        area = union_ex(area);
    }
    Transform3d place = Transform3d::Identity();
    place.matrix().block<3, 1>(0, 0) = u;
    place.matrix().block<3, 1>(0, 1) = v;
    place.matrix().block<3, 1>(0, 2) = normal;
    place.matrix().block<3, 1>(0, 3) = origin;
    out.push_back(column(area, -depth, SKIN).Transform(to_mat(place)));
}

// A curved surface: the triangles moved out by the skin and in by the depth, and a wall around them.
void StrokeSweep::add_shells(const std::vector<size_t> &set, double depth, std::vector<Manifold> &out)
{
    // Pieces that look one way, so they cannot run into themselves.
    static const double CONE = std::cos(PI / 4.5);
    std::map<size_t, size_t>         piece_of;
    std::vector<std::vector<size_t>> pieces;
    for (size_t seed : set) {
        if (piece_of.count(seed))
            continue;
        std::vector<size_t> piece{ seed };
        piece_of[seed] = pieces.size();
        for (size_t i = 0; i < piece.size(); ++i)
            for (size_t k = 0; k < 3; ++k)
                if (const size_t g = m_beside[piece[i]][k]; g != NONE && m_in_set[g] && smooth(piece[i], g) && !piece_of.count(g) &&
                    m_faces[g].normal.dot(m_faces[seed].normal) > CONE) {
                    piece_of[g] = pieces.size();
                    piece.push_back(g);
                }
        pieces.push_back(std::move(piece));
    }
    for (const std::vector<size_t> &piece : pieces) {
        m_cancel();
        std::vector<size_t> folded;
        if (std::optional<Manifold> solid = shell(piece, depth, folded)) {
            out.push_back(std::move(*solid));
            continue;
        }
        // At a fold between two flat faces the floor moves sideways, past paint that is cut finer than that. Such flat faces go down
        // one by one, each in one piece.
        const std::set<size_t> bad(folded.begin(), folded.end());
        std::vector<size_t>    rest;
        std::vector<std::vector<size_t>> flats;
        for (std::vector<size_t> &flat : flat_pieces(piece))
            if (bad.empty() || std::any_of(flat.begin(), flat.end(), [&bad](size_t f) { return bad.count(f) > 0; }))
                flats.push_back(std::move(flat));
            else
                append(rest, std::move(flat));
        if (!rest.empty()) {
            if (std::optional<Manifold> solid = shell(rest, depth, folded))
                out.push_back(std::move(*solid));
            else
                append(flats, flat_pieces(rest));
        }
        for (const std::vector<size_t> &flat : flats) {
            m_cancel();
            add_flat(flat, depth, out);
        }
    }
}

std::vector<std::vector<size_t>> StrokeSweep::flat_pieces(const std::vector<size_t> &piece) const
{
    std::set<size_t>                 left(piece.begin(), piece.end());
    std::vector<std::vector<size_t>> out;
    for (size_t seed : piece) {
        if (left.erase(seed) == 0)
            continue;
        std::vector<size_t> flat{ seed };
        for (size_t i = 0; i < flat.size(); ++i)
            for (size_t g : m_beside[flat[i]])
                if (g != NONE && m_faces[g].normal.dot(m_faces[seed].normal) > 1. - 1e-6 && left.erase(g) > 0)
                    flat.push_back(g);
        out.push_back(std::move(flat));
    }
    return out;
}

void StrokeSweep::add_flat(const std::vector<size_t> &flat, double depth, std::vector<Manifold> &out) const
{
    const std::set<size_t> own(flat.begin(), flat.end());
    const Vec3d normal = m_faces[flat.front()].normal, origin = m_faces[flat.front()].v[0];
    const Vec3d u = (std::abs(normal.z()) < 0.9 ? Vec3d::UnitZ() : Vec3d::UnitX()).cross(normal).normalized(), v = normal.cross(u);
    Polygons    triangles, thin;
    const auto  add = [&](Polygons &to, const std::vector<Vec3d> &points) {
        Polygon polygon;
        for (const Vec3d &p : points)
            polygon.points.push_back(Point::new_scale(u.dot(p - origin), v.dot(p - origin)));
        if (polygon.area() != 0.) {
            polygon.make_counter_clockwise();
            to.push_back(std::move(polygon));
        }
    };
    // Where the surface bends inwards to another face there is a gap between the two that go straight down. One wedge for a whole fold.
    struct Fold
    {
        Vec3d                                  from, along, other; // `other`: the normal beyond it
        std::vector<std::pair<double, size_t>> corners; // how far along, and which one: 3 * face + corner
    };
    std::vector<Fold> folds;
    for (size_t f : flat) {
        add(triangles, { corner(f, 0), corner(f, 1), corner(f, 2) });
        for (size_t k = 0; k < 3; ++k) {
            const size_t g = m_beside[f][k];
            if (g != NONE && own.count(g))
                continue;
            const End end = end_of(f, k, m_in_set);
            if (end != End::Beyond && end != End::Inside)
                continue;
            const Vec3d a = corner(f, k), b = corner(f, k + 1), side = outward(f, k), along = (b - a).normalized();
            const double by = end == End::Beyond ? SKIN : FOLD_OVERLAP;
            add(thin, { a - by * (along + side), b + by * (along - side), b + by * (along + side), a - by * (along - side) });
            if (end != End::Inside || m_faces[g].normal.dot(side) > -1e-4)
                continue;
            // The same plane beyond it, and on one line.
            const Vec3d &other = m_faces[g].normal;
            auto         it    = std::find_if(folds.begin(), folds.end(), [&](const Fold &fold) {
                return fold.other.dot(other) > 1. - 1e-6 && (a - fold.from).cross(fold.along).norm() < 0.001 && (b - fold.from).cross(fold.along).norm() < 0.001;
            });
            if (it == folds.end())
                it = folds.insert(it, { a, along, other, {} });
            Fold &fold = *it;
            fold.corners.emplace_back((a - fold.from).dot(fold.along), 3 * f + k);
            fold.corners.emplace_back((b - fold.from).dot(fold.along), 3 * f + (k + 1) % 3);
        }
    }
    ExPolygons area = closing_ex(union_ex(triangles), scaled<float>(0.001));
    if (!thin.empty()) {
        append(area, intersection_ex(union_ex(thin), offset_ex(area, scaled<float>(3. * SKIN))));
        area = union_ex(area);
    }
    area = expolygons_simplify(area, scaled<double>(FLAT));
    if (area.empty())
        return;
    Transform3d place = Transform3d::Identity();
    place.matrix().block<3, 1>(0, 0) = u;
    place.matrix().block<3, 1>(0, 1) = v;
    place.matrix().block<3, 1>(0, 2) = normal;
    place.matrix().block<3, 1>(0, 3) = origin;
    out.push_back(column(area, -depth, SKIN).Transform(to_mat(place)));
    for (Fold &fold : folds) {
        const Vec3d &other = fold.other, middle = (normal + other) / (1. + normal.dot(other));
        std::sort(fold.corners.begin(), fold.corners.end());
        // Stretches of it: paint can leave a gap.
        for (size_t i = 0; i + 1 < fold.corners.size();) {
            size_t j = i + 1;
            // Every edge gives two corners, and those of neighbours are at one place.
            while (j + 2 < fold.corners.size() && fold.corners[j + 1].first - fold.corners[j].first < 1e-4)
                j += 2;
            std::vector<manifold::vec3> points;
            for (size_t c : { fold.corners[i].second, fold.corners[j].second }) {
                const Vec3d &p = corner(c / 3, c % 3);
                // Up to where the two floors meet, and at the ends as deep as the faces around that corner go together.
                for (const Vec3d &q : { Vec3d(p + SKIN * middle), Vec3d(p - depth * normal), Vec3d(p - depth * other), Vec3d(p - depth * middle), Vec3d(p - depth * m_down[c]) })
                    points.push_back(to_vec3(q));
            }
            if (Manifold solid = Manifold::Hull(points); solid.Status() == Manifold::Error::NoError && !solid.IsEmpty())
                out.push_back(std::move(solid));
            i = j + 1;
        }
    }
}

std::optional<Manifold> StrokeSweep::shell(const std::vector<size_t> &piece, double depth, std::vector<size_t> &folded) const
{
    folded.clear();
    std::map<size_t, size_t> place;
    for (size_t i = 0; i < piece.size(); ++i)
        place[piece[i]] = i;
    const auto beside = [&](size_t f, size_t k) {
        const size_t g = m_beside[f][k];
        return g != NONE && smooth(f, g) && place.count(g) ? g : NONE;
    };
    // Corners that hang together through the piece are one: where it only touches itself in a point there are two.
    UnionFind corners(3 * piece.size());
    for (size_t i = 0; i < piece.size(); ++i)
        for (size_t k = 0; k < 3; ++k)
            if (const size_t g = beside(piece[i], k); g != NONE)
                for (size_t mine : { k, (k + 1) % 3 })
                    for (size_t q = 0; q < 3; ++q)
                        if (m_faces[g].id[q] == m_faces[piece[i]].id[mine])
                            corners.unite(3 * i + mine, 3 * place[g] + q);
    // How far each corner moves sideways: the edges where the part ends go out by the skin. Those to the next piece as well, or
    // the two would only touch. The others stay.
    std::map<size_t, std::vector<std::pair<Vec3d, double>>> moves;
    for (size_t i = 0; i < piece.size(); ++i)
        for (size_t k = 0; k < 3; ++k)
            if (beside(piece[i], k) == NONE) {
                const End    end = end_of(piece[i], k, m_in_set);
                const double by  = end == End::Beyond || end == End::Inside ? SKIN : 0.;
                for (size_t c : { k, (k + 1) % 3 })
                    moves[corners.find(3 * i + c)].emplace_back(outward(piece[i], k), by);
            }
    std::map<size_t, uint64_t> number;
    manifold::MeshGL64         mesh;
    mesh.numProp = 3;
    const auto vertex = [&](size_t i, size_t k) {
        const size_t root        = corners.find(3 * i + k);
        const auto [it, added]   = number.emplace(root, number.size());
        if (added) {
            Vec3d move = Vec3d::Zero();
            if (const auto found = moves.find(root); found != moves.end()) {
                const auto &[one, by_one] = found->second.front();
                const auto &[two, by_two] = found->second.back();
                const double along        = one.dot(two);
                if (std::abs(along) > 0.98)
                    move = std::max(by_one, by_two) * one;
                else {
                    const double det = 1. - along * along;
                    move             = (by_one - along * by_two) / det * one + (by_two - along * by_one) / det * two;
                    if (move.norm() > 4. * SKIN)
                        move *= 4. * SKIN / move.norm();
                }
            }
            const Vec3d &down = m_down[3 * piece[i] + k];
            for (const Vec3d &q : { Vec3d(corner(piece[i], k) + SKIN * down + move), Vec3d(corner(piece[i], k) - depth * down + move) })
                mesh.vertProperties.insert(mesh.vertProperties.end(), { q.x(), q.y(), q.z() });
        }
        return 2 * it->second;
    };
    const auto at   = [&mesh](uint64_t i) { return Vec3d(mesh.vertProperties[3 * i], mesh.vertProperties[3 * i + 1], mesh.vertProperties[3 * i + 2]); };
    const auto tri  = [&mesh](uint64_t a, uint64_t b, uint64_t c) { mesh.triVerts.insert(mesh.triVerts.end(), { a, b, c }); };
    for (size_t i = 0; i < piece.size(); ++i) {
        const size_t           f      = piece[i];
        std::array<uint64_t, 3> c     = { vertex(i, 0), vertex(i, 1), vertex(i, 2) };
        // Mirrored parts turn the triangles over.
        const bool turned = (corner(f, 1) - corner(f, 0)).cross(corner(f, 2) - corner(f, 0)).dot(m_faces[f].normal) < 0.;
        const std::array<size_t, 3> order = turned ? std::array<size_t, 3>{ 0, 2, 1 } : std::array<size_t, 3>{ 0, 1, 2 };
        tri(c[order[0]], c[order[1]], c[order[2]]);
        tri(c[order[0]] + 1, c[order[2]] + 1, c[order[1]] + 1);
        // Rounder than it is deep: the floor would be inside out.
        const Vec3d floor = (at(c[order[1]] + 1) - at(c[order[0]] + 1)).cross(at(c[order[2]] + 1) - at(c[order[0]] + 1));
        if (floor.dot(m_faces[f].normal) < 0.)
            folded.push_back(f);
        for (size_t k = 0; k < 3; ++k)
            if (beside(f, k) == NONE) {
                const uint64_t a = c[turned ? (k + 1) % 3 : k], b = c[turned ? k : (k + 1) % 3];
                tri(a, a + 1, b + 1);
                tri(a, b + 1, b);
            }
    }
    if (!folded.empty())
        return {};
    const Manifold solid(mesh);
    if (solid.Status() != Manifold::Error::NoError)
        return {};
    return solid.Simplify(FLAT);
}

// At an inside corner the two pockets go apart from each other. What lies between them goes as well.
void StrokeSweep::add_corners(std::vector<Manifold> &out)
{
    const std::vector<std::array<Vec3d, 3>> middle = corner_normals(m_faces);
    for (size_t f = 0; f < m_count; ++f)
        for (size_t k = 0; k < 3; ++k) {
            const size_t g = m_beside[f][k];
            if (g == NONE || (g < f && g < m_count) || smooth(f, g) || m_faces[g].normal.dot(outward(f, k)) >= 0.)
                continue;
            std::vector<manifold::vec3> points;
            for (size_t c : { k, (k + 1) % 3 }) {
                size_t q = 0;
                while (q < 2 && m_faces[g].id[q] != m_faces[f].id[c])
                    ++q;
                const Vec3d &p = corner(f, c);
                points.push_back(to_vec3(p));
                points.push_back(to_vec3(p - std::min(depth(f), depth(g)) * middle[f][c]));
                // A little into both, so nothing stays between them.
                size_t across = 0;
                while (across < 2 && m_beside[g][across] != f)
                    ++across;
                const Vec3d in_f = p - 0.02 * outward(f, k), in_g = p - 0.02 * outward(g, across);
                points.push_back(to_vec3(in_f));
                points.push_back(to_vec3(in_g));
                points.push_back(to_vec3(in_f - depth(f) * m_down[3 * f + c]));
                points.push_back(to_vec3(in_g - depth(g) * m_down[3 * g + q]));
            }
            if (Manifold solid = Manifold::Hull(points); solid.Status() == Manifold::Error::NoError && !solid.IsEmpty())
                out.push_back(std::move(solid));
        }
}

std::vector<Manifold> StrokeSweep::solids()
{
    UnionFind surfaces(m_count);
    for (size_t f = 0; f < m_count; ++f)
        for (size_t g : m_beside[f])
            if (g != NONE && g < m_count && smooth(f, g))
                surfaces.unite(f, g);
    std::map<size_t, std::vector<size_t>> by_surface;
    for (size_t f = 0; f < m_count; ++f)
        by_surface[surfaces.find(f)].push_back(f);
    std::vector<Manifold> out;
    for (const auto &[root, faces] : by_surface) {
        m_cancel();
        const Vec3d &normal = m_faces[faces.front()].normal;
        const bool   plane  = std::all_of(faces.begin(), faces.end(), [&](size_t f) { return m_faces[f].normal.dot(normal) > 1. - 1e-9; });
        std::set<double> depths;
        for (size_t f : faces)
            depths.insert(depth(f));
        // Each depth with all that is deeper, so nothing is left between two of them.
        for (double d : depths) {
            std::vector<size_t> set;
            for (size_t f : faces)
                if (depth(f) >= d)
                    set.push_back(f);
            for (size_t f : set)
                m_in_set[f] = 1;
            if (plane)
                add_plane(set, d, out);
            else
                add_shells(set, d, out);
            for (size_t f : set)
                m_in_set[f] = 0;
        }
    }
    add_corners(out);
    return out;
}

// The wall that is kept where the part ends beside a pocket ("Keep a wall at the edge"), as one clean solid. The slicer makes it on
// every layer, by moving the outline there into the part. That is the same as moving the faces of the part that stand beside the
// pocket, on the level and square to them.
class EdgeWalls
{
public:
    EdgeWalls(const ModelObject &object, const Transform3d &trafo);
    std::vector<Manifold> solids(const SlopePocket &pocket, const std::vector<Pockets::LayerOutline> &layers, const Cancel &cancel) const;

private:
    const Vec3d &corner(size_t t, size_t k) const { return m_vertices[size_t(m_indices[t][int(k % 3)])]; }
    // Where the face looks on the level, zero for one that lies nearly flat: above and below that there are layers, no wall.
    Vec3d aside(size_t t) const
    {
        const Vec3d level(m_normals[t].x(), m_normals[t].y(), 0.);
        const double length = level.norm();
        return length < 0.1 ? Vec3d(Vec3d::Zero()) : Vec3d(level / length);
    }

    std::vector<Vec3d>                       m_vertices;
    std::vector<stl_triangle_vertex_indices> m_indices;
    std::vector<Vec3d>                       m_normals; // away from the plastic
    std::vector<Vec3i32>                     m_beside;
    std::vector<size_t>                      m_surface; // the same number for faces that are one curved surface
    AABBTreeIndirect::Tree3d                 m_tree;
};

EdgeWalls::EdgeWalls(const ModelObject &object, const Transform3d &trafo)
{
    for (const ModelVolume *volume : object.volumes) {
        if (!volume->is_model_part() && !volume->is_negative_volume())
            continue;
        const indexed_triangle_set &its    = volume->mesh().its;
        const Transform3d           place  = trafo * volume->get_matrix();
        const double                sign   = (place.linear().determinant() < 0.) == volume->is_model_part() ? -1. : 1.;
        const int                   vertex = int(m_vertices.size()), triangle = int(m_indices.size());
        for (const stl_vertex &v : its.vertices)
            m_vertices.push_back(place * v.cast<double>());
        for (const stl_triangle_vertex_indices &t : its.indices)
            m_indices.push_back(t + stl_triangle_vertex_indices(vertex, vertex, vertex));
        for (const Vec3i32 &n : its_face_neighbors(its))
            m_beside.push_back(Vec3i32(n[0] < 0 ? -1 : n[0] + triangle, n[1] < 0 ? -1 : n[1] + triangle, n[2] < 0 ? -1 : n[2] + triangle));
        for (size_t t = size_t(triangle); t < m_indices.size(); ++t)
            m_normals.push_back(sign * (corner(t, 1) - corner(t, 0)).cross(corner(t, 2) - corner(t, 0)).normalized());
    }
    UnionFind surfaces(m_indices.size());
    for (size_t t = 0; t < m_indices.size(); ++t)
        for (int k = 0; k < 3; ++k)
            if (const int next = m_beside[t][k]; next >= 0 && m_normals[t].dot(m_normals[size_t(next)]) > SMOOTH_COS)
                surfaces.unite(t, size_t(next));
    m_surface.resize(m_indices.size());
    for (size_t t = 0; t < m_indices.size(); ++t)
        m_surface[t] = surfaces.find(t);
    m_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(m_vertices, m_indices);
}

std::vector<Manifold> EdgeWalls::solids(const SlopePocket &pocket, const std::vector<Pockets::LayerOutline> &layers, const Cancel &cancel) const
{
    std::vector<Manifold> out;
    if (pocket.wall <= 0.)
        return out;
    // The faces that go down beside an edge of the paint. Closer to the surface than CLOSE it is a face that only goes on, a little
    // round; one that turns away for good is this deep at least, or looks elsewhere.
    constexpr double CLOSE = 0.015, DEEP = 0.3, ELSEWHERE = 0.7;
    // The painted surface itself, where it is curved tightly, turns away as well.
    constexpr double         AWAY = 0.3;
    // A face inside of another part of the object is no side.
    const auto               open = [&layers](const Vec3d &p) {
        const auto layer = std::lower_bound(layers.begin(), layers.end(), p.z(), [](const Pockets::LayerOutline &l, double z) { return l.print_z < z; });
        if (layer == layers.end())
            return true;
        const Point at = Point::new_scale(p.x(), p.y());
        return std::none_of(layer->outline.begin(), layer->outline.end(), [&at](const ExPolygon &e) { return e.contains(at); });
    };
    // Nor is a face that is painted too.
    std::vector<Vec3d>                       painted_points;
    std::vector<stl_triangle_vertex_indices> painted_faces;
    for (const std::vector<SweepFace> *some : { &pocket.faces, &pocket.tops })
        for (const SweepFace &face : *some) {
            const int first = int(painted_points.size());
            painted_points.insert(painted_points.end(), { face.v[0], face.v[1], face.v[2] });
            painted_faces.emplace_back(first, first + 1, first + 2);
        }
    const auto painted_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(painted_points, painted_faces);
    const auto is_painted   = [&](const Vec3d &p) {
        return !AABBTreeIndirect::all_triangles_in_radius(painted_points, painted_faces, painted_tree, p, 0.005 * 0.005).empty();
    };
    std::map<size_t, size_t> number;
    std::vector<size_t>      faces;
    std::set<size_t>         near_by; // only close to the ends of an edge
    size_t                   seen = 0;
    for (const SweepEdge &edge : open_edges(pocket.faces)) {
        if (++seen % 256 == 0)
            cancel();
        const double to     = std::max(pocket.depths[size_t(edge.slot)], 0.65) + pocket.wall;
        const Vec3d  along  = (edge.b - edge.a).normalized();
        const double length = (edge.b - edge.a).norm();
        // Below the edge, on both sides of it, and a little longer than it is.
        const Vec3d  middle = 0.5 * (edge.a + edge.b) - 0.5 * to * edge.normal;
        const double reach  = Vec3d(0.5 * length + pocket.wall, to, 0.5 * to).norm();
        std::set<size_t> own;
        for (size_t t : AABBTreeIndirect::all_triangles_in_radius(m_vertices, m_indices, m_tree, Vec3d(0.5 * (edge.a + edge.b)), 0.002 * 0.002))
            if (m_normals[t].dot(edge.normal) > SMOOTH_COS)
                own.insert(m_surface[t]);
        for (size_t t : AABBTreeIndirect::all_triangles_in_radius(m_vertices, m_indices, m_tree, middle, reach * reach)) {
            if (number.count(t) || aside(t) == Vec3d::Zero() || (own.count(m_surface[t]) && m_normals[t].dot(edge.normal) > AWAY))
                continue;
            std::vector<Vec3d> piece;
            for (size_t k = 0; k < 3; ++k) {
                const Vec3d p = corner(t, k) - edge.a;
                piece.emplace_back(p.dot(along), p.dot(edge.outward), -p.dot(edge.normal));
            }
            // How much of the piece is over the edge itself.
            const auto over_it = [&piece, length]() {
                double low = length, high = 0.;
                for (const Vec3d &p : piece) {
                    low  = std::min(low, p.x());
                    high = std::max(high, p.x());
                }
                return std::min(high, length) - std::max(low, 0.);
            };
            const auto cut_off = [&piece](int axis, double side, double at) {
                std::vector<Vec3d> rest;
                for (size_t k = 0; k < piece.size(); ++k) {
                    const Vec3d &a = piece[k], &b = piece[(k + 1) % piece.size()];
                    const double from = side * (a[axis] - at), until = side * (b[axis] - at);
                    if (from <= 0.)
                        rest.push_back(a);
                    if ((from < 0. && until > 0.) || (from > 0. && until < 0.))
                        rest.push_back(a + from / (from - until) * (b - a));
                }
                piece = std::move(rest);
            };
            cut_off(0, -1., -pocket.wall);
            cut_off(0, 1., length + pocket.wall);
            cut_off(1, -1., -to);
            cut_off(1, 1., pocket.wall);
            cut_off(2, -1., CLOSE);
            cut_off(2, 1., to);
            if (piece.size() < 3)
                continue;
            const double deepest = std::max_element(piece.begin(), piece.end(), [](const Vec3d &a, const Vec3d &b) { return a.z() < b.z(); })->z();
            if (deepest < DEEP && m_normals[t].dot(edge.normal) > ELSEWHERE)
                continue;
            Vec3d centre = Vec3d::Zero();
            for (const Vec3d &p : piece)
                centre += p / double(piece.size());
            const Vec3d at = edge.a + centre.x() * along + centre.y() * edge.outward - centre.z() * edge.normal;
            if (!open(at + 0.1 * aside(t)) || is_painted(at))
                continue;
            if (over_it() < std::min(0.01, 0.25 * length)) {
                near_by.insert(t);
                continue;
            }
            number.emplace(t, faces.size());
            faces.push_back(t);
        }
    }
    // A wall goes on past the end of the paint, in the same plane.
    const auto same_plane = [this](size_t s, size_t t) { return m_normals[s].dot(m_normals[t]) > 1. - 1e-9; };
    for (size_t i = 0; i < faces.size(); ++i)
        for (int k = 0; k < 3; ++k)
            if (const int next = m_beside[faces[i]][k]; next >= 0 && near_by.count(size_t(next)) && same_plane(faces[i], size_t(next)) && !number.count(size_t(next))) {
                number.emplace(size_t(next), faces.size());
                faces.push_back(size_t(next));
            }
    // Those in one plane make one solid.
    const auto beside = [&](size_t i, size_t k) {
        const int t = m_beside[faces[i]][int(k)];
        return t < 0 ? number.end() : number.find(size_t(t));
    };
    UnionFind planes(faces.size());
    for (size_t i = 0; i < faces.size(); ++i)
        for (size_t k = 0; k < 3; ++k)
            if (const auto it = beside(i, k); it != number.end() && same_plane(faces[i], it->first))
                planes.unite(i, it->second);
    std::map<size_t, std::vector<size_t>> by_plane;
    for (size_t i = 0; i < faces.size(); ++i)
        by_plane[planes.find(i)].push_back(i);
    // Not only touching the air.
    constexpr double PAD = 0.05;
    for (const auto &[root, members] : by_plane) {
        cancel();
        const Vec3d &normal = m_normals[faces[root]], &origin = corner(faces[root], 0);
        const Vec3d  side = aside(faces[root]), u = Vec3d::UnitZ().cross(normal).normalized(), v = normal.cross(u);
        Polygons     area;
        const auto   add = [&](const std::vector<Vec3d> &points) {
            Polygon polygon;
            for (const Vec3d &p : points)
                polygon.points.push_back(Point::new_scale(u.dot(p - origin), v.dot(p - origin)));
            if (polygon.area() != 0.) {
                polygon.make_counter_clockwise();
                area.push_back(std::move(polygon));
            }
        };
        for (size_t i : members) {
            const size_t t = faces[i];
            add({ corner(t, 0), corner(t, 1), corner(t, 2) });
            // Where the next face comes towards this one the two walls meet in a corner of their own. Where it turns away they overlap.
            for (size_t k = 0; k < 3; ++k) {
                const int next = m_beside[t][int(k)];
                if (next < 0)
                    continue;
                const Vec3d &a = corner(t, k), &b = corner(t, k + 1), &third = corner(t, k + 2);
                const Vec3d  across = (corner(size_t(next), 0) + corner(size_t(next), 1) + corner(size_t(next), 2)) / 3.;
                const Vec3d  other  = aside(size_t(next));
                if (normal.dot(across - a) < 1e-6 || other == Vec3d::Zero() || other.dot(side) < -0.9)
                    continue;
                // The tangent of half the angle between them.
                const double by = std::min(2.5, side.cross(other).norm() / (1. + side.dot(other))) * pocket.wall;
                const Vec3d  on = (u.dot(0.5 * (a + b) - third) > 0. ? by : -by) * u;
                // Level edges have nothing beside them.
                if (std::abs((b - a).normalized().dot(u)) < 1. - 1e-6)
                    add({ a, b, b + on, a + on });
            }
        }
        const ExPolygons outline = closing_ex(union_ex(area), scaled<float>(0.001));
        if (outline.empty())
            continue;
        Transform3d place = Transform3d::Identity();
        place.matrix().block<3, 1>(0, 0) = u;
        place.matrix().block<3, 1>(0, 1) = v;
        place.matrix().block<3, 1>(0, 2) = -(pocket.wall + PAD) * side;
        place.matrix().block<3, 1>(0, 3) = origin + PAD * side;
        out.push_back(column(outline, 0., 1.).Transform(to_mat(place)));
    }
    return out;
}

// Shapes on some layers, as solids. Layers that have the same one share it, so upright walls are not cut up.
class Slabs
{
public:
    void add(double low, double high, ExPolygons area)
    {
        if (area.empty())
            return;
        if (!m_slabs.empty() && std::abs(m_slabs.back().high - low) < EPSILON && same(m_slabs.back().area, area))
            m_slabs.back().high = high;
        else
            m_slabs.push_back({ low, high, expolygons_simplify(area, scaled<double>(0.002)) });
    }
    bool                  empty() const { return m_slabs.empty(); }
    // `overlap` larger on all sides, mm: what is on two layers and only meets along a line is one piece then, not two that touch.
    std::vector<Manifold> solids(double overlap = 0.) const
    {
        std::vector<Manifold> out;
        for (const Slab &slab : m_slabs)
            out.push_back(column(overlap > 0. ? offset_ex(slab.area, scaled<float>(overlap)) : slab.area, slab.low - overlap, slab.high + overlap));
        return out;
    }

private:
    struct Slab
    {
        double     low, high;
        ExPolygons area;
    };
    static bool same(const ExPolygons &a, const ExPolygons &b)
    {
        const float hair = scaled<float>(0.01);
        return opening_ex(diff_ex(a, b), hair).empty() && opening_ex(diff_ex(b, a), hair).empty();
    }
    std::vector<Slab> m_slabs;
};

// The solid with what the slicer kept back put back, and with what it took beyond that: edge walls, the material between two
// pockets, floors, and strips too thin to print.
Manifold as_sliced(Manifold solid, const SlopePocket &pocket, const Pockets &pockets, const Cancel &cancel)
{
    const manifold::Box box = solid.BoundingBox();
    // On a gentle slope the outline moves sideways within a layer.
    double sideways = 0.;
    for (const SweepFace &face : pocket.faces)
        sideways = std::max(sideways, std::abs(face.normal.z()) / std::max(0.05, std::hypot(face.normal.x(), face.normal.y())));

    struct Seen
    {
        size_t     layer;
        bool       any;
        ExPolygons keep, more;
    };
    std::vector<Seen> seen;
    for (size_t i = 0; i < pockets.layers.size(); ++i) {
        const Pockets::LayerOutline &layer = pockets.layers[i];
        if (layer.print_z < box.min.z || layer.bottom_z > box.max.z)
            continue;
        cancel();
        Seen             here{ i };
        const ExPolygons whole = section(solid, layer.slice_z);
        here.any               = !whole.empty();
        const auto it          = pocket.cuts.find(i);
        if (here.any) {
            here.keep = without_noise(diff_ex(intersection_ex(whole, layer.outline), layer.cut));
            if (!here.keep.empty()) {
                // The nearest decides about what lies beyond the outline at this height, but not above or below it.
                const double reach = std::clamp(0.5 * (layer.print_z - layer.bottom_z) * sideways, 0.1, 3.);
                const float  step  = scaled<float>(std::max(0.02, reach / 12.));
                const BoundingBox around = get_extents(here.keep).inflated(scaled<coord_t>(reach + 1.));
                ExPolygons   cut   = intersection_ex(layer.cut, Polygons{ around.polygon() });
                for (double left = scaled<double>(reach); left > 0.5 * step; left -= step) {
                    here.keep = diff_ex(offset_ex(here.keep, step), cut);
                    cut       = diff_ex(offset_ex(cut, step), here.keep);
                }
            }
        }
        if (it != pocket.cuts.end()) {
            const ExPolygons more = without_noise(diff_ex(intersection_ex(it->second, layer.outline), whole));
            if (!more.empty())
                // Not by half of a usual layer: at 45 degrees that would end on the floor of the pocket.
                here.more = diff_ex(offset_ex(more, scaled<float>(0.113)), diff_ex(layer.outline, it->second));
        }
        seen.push_back(std::move(here));
    }
    Slabs keep, more;
    for (size_t s = 0; s < seen.size(); ++s) {
        const Pockets::LayerOutline &layer = pockets.layers[seen[s].layer];
        // The solid can start or end between two slicing heights: what is beside it decides there.
        ExPolygons kept = seen[s].keep;
        if (!seen[s].any && s + 1 < seen.size())
            append(kept, seen[s + 1].keep);
        if (!seen[s].any && s > 0)
            append(kept, seen[s - 1].keep);
        const bool lowest = s == 0, highest = s + 1 == seen.size();
        keep.add(lowest ? std::min(layer.bottom_z, box.min.z) - 1. : layer.bottom_z, highest ? std::max(layer.print_z, box.max.z) + 1. : layer.print_z,
                 seen[s].any ? std::move(kept) : union_ex(kept));
        more.add(layer.bottom_z, layer.print_z, std::move(seen[s].more));
    }
    if (!more.empty())
        solid = checked(solid + joined(more.solids(MORE_OVERLAP), cancel));
    if (!keep.empty())
        solid = checked(solid - joined(keep.solids(KEEP_OVERLAP), cancel));
    return solid;
}

Manifold level_solid(const LevelPocket &pocket, const Pockets &pockets, const Cancel &cancel)
{
    // Where the pocket is open to the side it goes a little into the air.
    Polygons part;
    for (size_t i = pocket.bottom; i <= pocket.top; ++i)
        if (i == pocket.bottom || !(pockets.layers[i].outline == pockets.layers[i - 1].outline))
            polygons_append(part, to_polygons(pockets.layers[i].outline));
    const auto with_air = [&part](const ExPolygons &area) {
        ExPolygons out = diff_ex(offset_ex(area, scaled<float>(0.05)), part);
        append(out, area);
        // The two only touch.
        return closing_ex(out, scaled<float>(0.002));
    };
    // Parallel to the painted face, which can be up to half a degree off level.
    Transform3d  tilt  = Transform3d::Identity();
    const double x     = -pocket.normal.x() / pocket.normal.z(), y = -pocket.normal.y() / pocket.normal.z();
    tilt.matrix()(2, 0) = x;
    tilt.matrix()(2, 1) = y;
    tilt.matrix()(2, 3) = pocket.point.z() - x * pocket.point.x() - y * pocket.point.y();
    Manifold solid = column(with_air(pocket.area), -pocket.depth, SKIN).Transform(to_mat(tilt));
    if (pocket.wider.empty())
        return checked(solid);
    Slabs more;
    for (const auto &[i, wider] : pocket.wider) {
        const Pockets::LayerOutline &layer  = pockets.layers[i];
        const ExPolygons             strips = opening_ex(diff_ex(wider, pocket.area), scaled<float>(0.01));
        // Not below the floor, which lies where it was asked for and not between two layers.
        const double low = std::max(layer.bottom_z, pocket.point.z() - pocket.depth);
        if (!strips.empty() && low < layer.print_z)
            more.add(low, layer.print_z, diff_ex(offset_ex(strips, scaled<float>(0.1)), diff_ex(layer.outline, wider)));
    }
    return more.empty() ? checked(solid) : checked(solid + joined(more.solids(), cancel));
}

// Slices the object as the print would, without what changes its outlines afterwards.
Pockets find_pockets(const ModelObject &object, const DynamicPrintConfig &config, const Cancel &cancel)
{
    DynamicPrintConfig plain = config;
    plain.set_key_value("raft_layers", new ConfigOptionInt(0));
    plain.set_key_value("spiral_mode", new ConfigOptionBool(false));
    std::vector<std::string> outlines{ "elefant_foot_compensation", "xy_contour_compensation", "xy_hole_compensation" };
    for (const std::string &key : outlines)
        plain.set_key_value(key, new ConfigOptionFloat(0.));
    plain.set_key_value("hole_to_polyhole", new ConfigOptionBool(false));
    for (const char *key : { "filament_shrink", "filament_shrinkage_compensation_z" })
        if (auto *shrink = plain.option<ConfigOptionPercents>(key))
            for (double &percent : shrink->values)
                percent = 100.;
    outlines.insert(outlines.end(), { "raft_layers", "spiral_mode", "hole_to_polyhole" });

    Model        model;
    ModelObject &copy = *model.add_object(object);
    while (copy.instances.size() > 1)
        copy.delete_last_instance();
    copy.printable                                  = true;
    copy.instances.front()->printable               = true;
    copy.instances.front()->print_volume_state      = ModelInstancePVS_Inside;
    const auto forget = [&outlines](ModelConfigObject &some) {
        for (const std::string &key : outlines)
            some.erase(key);
    };
    forget(copy.config);
    for (ModelVolume *volume : copy.volumes) {
        forget(volume->config);
        // Colour only divides the outlines.
        volume->mmu_segmentation_facets.reset();
        volume->fuzzy_skin_facets.reset();
    }
    Print print;
    print.set_status_silent();
    print.apply(model, plain);
    if (print.objects().empty())
        return {};
    PrintObject &sliced = *print.get_object(0);
    // On a thread of its own, so it can be stopped.
    std::packaged_task<Pockets()> task([&sliced]() { return sliced.find_painted_inset_pockets(); });
    std::future<Pockets>          found  = task.get_future();
    boost::thread                 worker = create_thread([&task]() { task(); });
    try {
        while (found.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
            cancel();
    } catch (...) {
        print.cancel();
        worker.join();
        throw;
    }
    worker.join();
    Pockets out = found.get();
    // The print has a copy of the model, which goes with it.
    const auto original = [&object, &volumes = sliced.model_object()->volumes](const ModelVolume *volume) -> const ModelVolume * {
        const auto it = std::find(volumes.begin(), volumes.end(), volume);
        return it == volumes.end() ? nullptr : object.volumes[size_t(it - volumes.begin())];
    };
    for (LevelPocket &pocket : out.level)
        pocket.volume = original(pocket.volume);
    for (SlopePocket &pocket : out.slopes)
        pocket.volume = original(pocket.volume);
    return out;
}

// All copies share one mesh, so a pocket must have the same depth in each of them.
bool copies_agree(const ModelObject &object)
{
    const Matrix3d first = object.instances.front()->get_matrix().linear();
    return std::all_of(object.instances.begin() + 1, object.instances.end(), [&first](const ModelInstance *instance) {
        const Matrix3d turn = instance->get_matrix().linear() * first.inverse();
        return (turn.transpose() * turn - Matrix3d::Identity()).norm() < 1e-4 && (turn * Vec3d::UnitZ() - Vec3d::UnitZ()).norm() < 1e-4;
    });
}

// The names of the paint that lies on the areas that go down and is of no use on their floors. Colour paint goes along.
std::vector<std::string> paint_lost(const ModelVolume &volume)
{
    std::vector<std::string> out;
    const std::vector<std::pair<const FacetsAnnotation *, std::string>> kinds{
        // TRN One of a list of kinds of painting: "Other painting on the sunk areas is removed: support, seam."
        { &volume.supported_facets, _u8L("support") },
        { &volume.seam_facets, _u8L("seam") },
        { &volume.fuzzy_skin_facets, _u8L("fuzzy skin") },
        // The floor of a pocket prints closed, so it stays closed.
        { &volume.open_top_facets, _u8L("no top layers") },
    };
    if (std::all_of(kinds.begin(), kinds.end(), [](const auto &kind) { return kind.first->empty(); }))
        return out;
    TriangleSelector inset(volume.mesh());
    inset.deserialize(volume.inset_facets.get_data(), false);
    // One point of each painted triangle.
    std::map<int, std::vector<Vec3f>> points;
    for (int slot = 1; slot <= MAX_SLOTS; ++slot) {
        std::vector<int>           source;
        const indexed_triangle_set its = inset.get_facets_strict(EnforcerBlockerType(slot), &source);
        for (size_t t = 0; t < its.indices.size(); ++t)
            points[source[t]].push_back((its.vertices[size_t(its.indices[t][0])] + its.vertices[size_t(its.indices[t][1])] + its.vertices[size_t(its.indices[t][2])]) / 3.f);
    }
    const auto holds = [](const indexed_triangle_set &its, const stl_triangle_vertex_indices &t, const Vec3f &p) {
        const Vec3d a = its.vertices[size_t(t[0])].cast<double>(), b = its.vertices[size_t(t[1])].cast<double>(), c = its.vertices[size_t(t[2])].cast<double>();
        const Vec3d q = p.cast<double>(), n = (b - a).cross(c - a);
        return n.dot((b - a).cross(q - a)) >= 0. && n.dot((c - b).cross(q - b)) >= 0. && n.dot((a - c).cross(q - c)) >= 0.;
    };
    for (const auto &[facets, name] : kinds) {
        if (facets->empty())
            continue;
        TriangleSelector other(volume.mesh());
        other.deserialize(facets->get_data(), false);
        bool lost = false;
        for (int state = 1; state < int(EnforcerBlockerType::ExtruderMax) + 1 && !lost; ++state) {
            if (!facets->has_facets(volume, EnforcerBlockerType(state)))
                continue;
            std::vector<int>           source;
            const indexed_triangle_set its = other.get_facets_strict(EnforcerBlockerType(state), &source);
            for (size_t t = 0; t < its.indices.size() && !lost; ++t)
                if (const auto it = points.find(source[t]); it != points.end())
                    lost = std::any_of(it->second.begin(), it->second.end(), [&](const Vec3f &p) { return holds(its, its.indices[t], p); });
        }
        if (lost)
            out.push_back(name);
    }
    return out;
}

// The colour paint above the floors of the pockets.
std::vector<FloorPaint> floor_paint(const Pockets &pockets, const std::function<bool(const ModelVolume *)> &is_chosen, const Cancel &cancel)
{
    std::map<const ModelVolume *, FloorPaint> by_part;
    const auto of = [&](const ModelVolume *volume) -> FloorPaint * {
        if (!is_chosen(volume) || !volume->is_mm_painted())
            return nullptr;
        auto it = by_part.find(volume);
        if (it == by_part.end())
            it = by_part.emplace(volume, FloorPaint(*volume, pockets.trafo * volume->get_matrix())).first;
        return &it->second;
    };
    double highest = 0.;
    for (const Pockets::LayerOutline &layer : pockets.layers)
        highest = std::max(highest, layer.print_z - layer.bottom_z);
    for (const LevelPocket &pocket : pockets.level)
        if (FloorPaint *paint = of(pocket.volume))
            // One that is not flat has a floor by layers.
            paint->add(pocket.faces, [&pocket](const SweepFace &) { return pocket.depth; }, highest);
    for (const SlopePocket &pocket : pockets.slopes)
        if (FloorPaint *paint = of(pocket.volume))
            paint->add(pocket.faces, [&pocket](const SweepFace &face) { return pocket.depths[size_t(face.slot)]; }, 0., pocket.held_back, pocket.edge_wall);
    std::vector<FloorPaint> out;
    for (auto &entry : by_part) {
        cancel();
        if (entry.second.finish())
            out.push_back(std::move(entry.second));
    }
    return out;
}

// How finely the border of a painting is followed on a new mesh, in the coordinates of a part: 0.02 mm on the plate. The brushes paint
// in steps of 0.05 mm; finer ones only make the slicer slow.
float border_step(const Transform3d &trafo) { return float(0.02 / std::max(1e-6, trafo.linear().colwise().norm().maxCoeff())); }

// That paint on the solid of the pockets, in the coordinates of a part. `trafo`: from there to the plate.
TriangleSelector::TriangleSplittingData paint_floors(const TriangleMesh &pocket, const Transform3d &trafo, const std::vector<FloorPaint> &floors)
{
    const indexed_triangle_set &its  = pocket.its;
    const double                sign = trafo.linear().determinant() < 0. ? -1. : 1.;
    const float                 to_part = float(std::pow(std::abs(trafo.linear().determinant()), -2. / 3.));
    std::vector<Vec3d>          outward(its.indices.size(), Vec3d::Zero());
    for (size_t t = 0; t < its.indices.size(); ++t) {
        const Vec3d a = trafo * its.vertices[size_t(its.indices[t][0])].cast<double>(), b = trafo * its.vertices[size_t(its.indices[t][1])].cast<double>(),
                    c = trafo * its.vertices[size_t(its.indices[t][2])].cast<double>();
        const Vec3d n = sign * (b - a).cross(c - a);
        if (const double size = n.norm(); size > 0.)
            outward[t] = n / size;
    }
    TriangleSelector selector(pocket);
    selector.resample_facets([&](const Vec3f &point, int facet) {
        TriangleSelector::SampledState out;
        const Vec3d                    on_plate = trafo * point.cast<double>();
        for (size_t k = 0; k < floors.size(); ++k)
            if (const FloorPaint::Spot spot = floors[k].at(on_plate, &outward[size_t(facet)]); spot.colour > 0) {
                out.state     = EnforcerBlockerType(spot.colour);
                out.leaf      = (int64_t(k) << 32) | int64_t(spot.piece);
                out.leaf_area = float(spot.area) * to_part;
                break;
            }
        return out;
    }, border_step(trafo), nullptr, true);
    return selector.serialize();
}

// The part, one closed solid. None if it is not closed.
std::optional<Manifold> part_solid(const indexed_triangle_set &its, const Cancel &cancel)
{
    Manifold solid(mesh_of(its));
    if (solid.Status() != Manifold::Error::NoError || solid.IsEmpty())
        return {};
    if (solid.Volume() < 0.) {
        indexed_triangle_set turned = its;
        its_flip_triangles(turned);
        solid = Manifold(mesh_of(turned));
    }
    // Shells that run into each other are joined, as the slicer does. Cavities stay.
    std::vector<Manifold> shells = solid.Decompose();
    if (shells.size() > 1 && std::all_of(shells.begin(), shells.end(), [](const Manifold &shell) { return shell.Volume() > 0.; }))
        solid = joined(std::move(shells), cancel);
    return solid;
}

// A boolean can leave specks loose or as bubbles, where a wall was just missed.
Manifold without_specks(const Manifold &solid, double speck)
{
    std::vector<Manifold> pieces = solid.Decompose();
    if (pieces.size() < 2)
        return solid;
    const auto is_speck = [speck](const Manifold &piece) { return std::abs(piece.Volume()) < speck; };
    if (std::none_of(pieces.begin(), pieces.end(), is_speck))
        return solid;
    indexed_triangle_set all;
    for (const Manifold &piece : pieces)
        if (!is_speck(piece))
            its_merge(all, its_of(piece));
    return Manifold(mesh_of(all));
}

// The corners at both ends of an edge shorter than `reach` made one, without the triangles that go with it.
indexed_triangle_set welded(const indexed_triangle_set &its, double reach)
{
    UnionFind corners(its.vertices.size());
    for (const stl_triangle_vertex_indices &t : its.indices)
        for (int k = 0; k < 3; ++k)
            if ((its.vertices[size_t(t[k])] - its.vertices[size_t(t[(k + 1) % 3])]).cast<double>().squaredNorm() < reach * reach)
                corners.unite(size_t(t[k]), size_t(t[(k + 1) % 3]));
    indexed_triangle_set out;
    std::vector<int>     number(its.vertices.size(), -1);
    const auto           place = [&](int v) {
        const size_t root = corners.find(size_t(v));
        if (number[root] < 0) {
            number[root] = int(out.vertices.size());
            out.vertices.push_back(its.vertices[root]);
        }
        return number[root];
    };
    for (const stl_triangle_vertex_indices &t : its.indices) {
        const stl_triangle_vertex_indices moved(place(t[0]), place(t[1]), place(t[2]));
        if (moved[0] != moved[1] && moved[1] != moved[2] && moved[2] != moved[0])
            out.indices.push_back(moved);
    }
    return out;
}

// The places where two triangles come closer than `reach`.
void add_contacts(const indexed_triangle_set &its, size_t one, size_t two, double reach, std::vector<Vec3d> &out)
{
    std::array<Vec3d, 3> a, b;
    for (int k = 0; k < 3; ++k) {
        a[size_t(k)] = its.vertices[size_t(its.indices[one][k])].cast<double>();
        b[size_t(k)] = its.vertices[size_t(its.indices[two][k])].cast<double>();
    }
    const auto corners = [&out, reach](const std::array<Vec3d, 3> &of, const std::array<Vec3d, 3> &to) {
        for (const Vec3d &p : of)
            if ((AABBTreeIndirect::detail::closest_point_to_triangle<Vec3d>(p, to[0], to[1], to[2]) - p).squaredNorm() < reach * reach)
                out.push_back(p);
    };
    corners(a, b);
    corners(b, a);
    // Where an edge goes through the other triangle, or passes one of its edges.
    const auto through = [&out](const std::array<Vec3d, 3> &of, const std::array<Vec3d, 3> &to) {
        const Vec3d normal = (to[1] - to[0]).cross(to[2] - to[0]);
        for (size_t k = 0; k < 3; ++k) {
            const Vec3d &p = of[k], &q = of[(k + 1) % 3];
            const double from = normal.dot(p - to[0]), until = normal.dot(q - to[0]);
            if ((from > 0.) == (until > 0.) || from == until)
                continue;
            const Vec3d x    = p + from / (from - until) * (q - p);
            bool        both = true;
            for (size_t e = 0; e < 3; ++e)
                both &= normal.dot((to[(e + 1) % 3] - to[e]).cross(x - to[e])) >= 0.;
            if (both)
                out.push_back(x);
        }
    };
    through(a, b);
    through(b, a);
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j) {
            const Vec3d  u = a[(i + 1) % 3] - a[i], v = b[(j + 1) % 3] - b[j], w = a[i] - b[j];
            const double uu = u.dot(u), uv = u.dot(v), vv = v.dot(v), det = uu * vv - uv * uv;
            // Next to each other along a line: its ends are corners.
            if (det <= 1e-9 * uu * vv)
                continue;
            const double s = (uv * v.dot(w) - vv * u.dot(w)) / det, t = (uu * v.dot(w) - uv * u.dot(w)) / det;
            if (s < 0. || s > 1. || t < 0. || t > 1.)
                continue;
            const Vec3d p = a[i] + s * u, q = b[j] + t * v;
            if ((p - q).squaredNorm() < reach * reach)
                out.push_back(0.5 * (p + q));
        }
}

// The mesh of a cut part. Where a pocket only just meets a face, or two pockets meet in a corner of the paint, the boolean leaves
// triangles smaller than the numbers of a mesh are exact, and faces that touch along a line. The first are left out; along the second
// goes a notch of a few hundredths of a mm, none for `rounds` below zero.
Parted clean_mesh(Manifold solid, const Matrix3d &to_mesh, int rounds, const Cancel &cancel)
{
    // A part can be stretched along one axis, and a notch must be as small there. How much, without the turn of the part.
    const Eigen::JacobiSVD<Matrix3d> svd(to_mesh, Eigen::ComputeFullU | Eigen::ComputeFullV);
    const Matrix3d stretch   = svd.matrixU() * svd.singularValues().asDiagonal() * svd.matrixU().transpose();
    const double   tolerance = 0.001 * svd.singularValues()[2];
    const double   speck     = 0.01 * svd.singularValues().prod();
    // At an angle to everything, so a notch makes no new faces that touch.
    const Matrix3d turn = (Eigen::AngleAxisd(0.61, Vec3d::UnitZ()) * Eigen::AngleAxisd(0.47, Vec3d::UnitX()) * Eigen::AngleAxisd(0.29, Vec3d::UnitY())).toRotationMatrix();
    Parted         first;
    int            notches = 0;
    for (int round = 0;; ++round) {
        cancel();
        indexed_triangle_set its = its_of(checked(solid.Simplify(tolerance)));
        // Simplify() keeps edges that are only a little longer than nothing.
        if (const Manifold tidy(mesh_of(welded(its, tolerance))); tidy.Status() == Manifold::Error::NoError && !tidy.IsEmpty())
            its = its_of(tidy);
        if (rounds < 0)
            return { std::move(its), 0, false };
        cancel();
        const auto crossing = MeshBoolean::cgal::self_intersections(its);
        if (crossing && crossing->empty())
            return { std::move(its), notches, false };
        if (round == 0)
            first = { its, 0, true };
        if (!crossing) {
            BOOST_LOG_TRIVIAL(warning) << "Painted insets, apply: the mesh could not be checked, round " << round;
            return first;
        }
        BOOST_LOG_TRIVIAL(info) << "Painted insets, apply: " << crossing->size() << " pairs of triangles touch, round " << round;
        // A notch can leave a few new contacts at its own edges, fewer each time.
        if (round >= rounds || crossing->size() > 50000) {
            BOOST_LOG_TRIVIAL(warning) << "Painted insets, apply: some triangles still touch";
            return first;
        }
        const double          size = 0.01 + 0.003 * std::min(round, 8);
        std::vector<Manifold> cuts;
        std::vector<Vec3d>    contacts;
        for (const auto &[one, two] : *crossing) {
            cancel();
            contacts.clear();
            add_contacts(its, one, two, 3. * tolerance, contacts);
            std::vector<manifold::vec3> points;
            for (const Vec3d &p : contacts)
                for (int corner = 0; corner < 8; ++corner)
                    points.push_back(to_vec3(p + size * (stretch * (turn * Vec3d(corner & 1 ? 1. : -1., corner & 2 ? 1. : -1., corner & 4 ? 1. : -1.)))));
            if (points.empty())
                continue;
            if (Manifold cut = Manifold::Hull(points); cut.Status() == Manifold::Error::NoError && !cut.IsEmpty())
                cuts.push_back(std::move(cut));
        }
        if (cuts.empty())
            return first;
        notches += int(cuts.size());
        const Manifold whole(mesh_of(its));
        const Manifold left = whole - joined(std::move(cuts), cancel);
        if (whole.Status() != Manifold::Error::NoError || left.Status() != Manifold::Error::NoError || left.IsEmpty())
            return first;
        solid = without_specks(left, speck);
    }
}

Permanent failed(std::string why)
{
    Permanent out;
    out.error = std::move(why);
    return out;
}

} // namespace

Parted part_contacts(const indexed_triangle_set &its, const Matrix3d &to_mesh, int rounds, const std::function<void()> &throw_on_cancel)
{
    return clean_mesh(checked(Manifold(mesh_of(its))), to_mesh, rounds, throw_on_cancel ? throw_on_cancel : Cancel([]() {}));
}

bool can_make_permanent(const ModelObject &object) { return object.is_inset_painted(); }

Permanent make_permanent(const ModelObject &object, const DynamicPrintConfig &config, const PermanentOptions &options)
{
    const Cancel cancel   = [&options]() { if (options.throw_on_cancel) options.throw_on_cancel(); };
    const auto   progress = [&options](int percent) { if (options.progress) options.progress(percent); };

    std::vector<char> chosen(object.volumes.size(), 0);
    for (size_t v = 0; v < object.volumes.size(); ++v)
        chosen[v] = object.volumes[v]->is_model_part() && object.volumes[v]->is_inset_painted() &&
            (options.parts.empty() || std::find(options.parts.begin(), options.parts.end(), object.volumes[v]->id()) != options.parts.end());
    if (std::none_of(chosen.begin(), chosen.end(), [](char c) { return c != 0; }) || object.instances.empty())
        return failed(_u8L("There is no painted inset to apply."));
    if (!copies_agree(object))
        return failed(_u8L("The copies of this object are scaled or tilted differently, so one mesh cannot hold the pockets of all of them. "
                           "Make them separate objects first."));
    const std::string not_closed = _u8L("The mesh of this part is not a closed solid. Repair it first.");

    Permanent out;
    try {
        progress(5);
        const Pockets pockets = find_pockets(object, config, cancel);
        cancel();
        progress(30);
        const auto   is_chosen = [&](const ModelVolume *volume) {
            const auto it = std::find(object.volumes.begin(), object.volumes.end(), volume);
            return it != object.volumes.end() && chosen[size_t(it - object.volumes.begin())];
        };

        std::map<const ModelVolume *, std::unique_ptr<PartSurface>> surfaces;
        // One solid for each depth slot that has level tops, and one for each stroke on slopes.
        std::map<std::pair<const ModelVolume *, int>, std::vector<Manifold>> level;
        for (const LevelPocket &pocket : pockets.level)
            if (is_chosen(pocket.volume)) {
                cancel();
                level[{ pocket.volume, pocket.slot }].push_back(level_solid(pocket, pockets, cancel));
            }
        std::unique_ptr<EdgeWalls> edge_walls;
        std::vector<Manifold>      solids;
        for (auto &[key, some] : level)
            solids.push_back(joined(std::move(some), cancel));
        size_t done = 0;
        for (const SlopePocket &pocket : pockets.slopes) {
            progress(30 + int(40 * done++ / pockets.slopes.size()));
            if (!is_chosen(pocket.volume))
                continue;
            std::unique_ptr<PartSurface> &surface = surfaces[pocket.volume];
            if (surface == nullptr)
                surface = std::make_unique<PartSurface>(*pocket.volume, pockets.trafo * pocket.volume->get_matrix());
            Manifold swept = joined(StrokeSweep(pocket, *surface, cancel).solids(), cancel);
            if (pocket.wall > 0.) {
                if (edge_walls == nullptr)
                    edge_walls = std::make_unique<EdgeWalls>(object, pockets.trafo);
                if (std::vector<Manifold> walls = edge_walls->solids(pocket, pockets.layers, cancel); !walls.empty())
                    swept = checked(swept - joined(std::move(walls), cancel));
            }
            solids.push_back(as_sliced(std::move(swept), pocket, pockets, cancel));
        }
        const Manifold all = joined(std::move(solids), cancel);
        if (all.IsEmpty()) {
            const std::string reasons = pockets.summary.reasons();
            return failed(reasons.empty() ? _u8L("No painted inset can be made on this object. Change the depth or the paint.") :
                                            // TRN %1% lists the areas left out, e.g. "2 too narrow, 1 on an underside".
                                            Slic3r::format(_u8L("No painted inset can be made on this object (%1%). Change the depth or the paint."), reasons));
        }

        progress(70);
        const std::vector<FloorPaint> floors = floor_paint(pockets, is_chosen, cancel);
        bool any_made = false, others = false;
        for (size_t v = 0; v < object.volumes.size(); ++v) {
            const ModelVolume &volume = *object.volumes[v];
            if (!volume.is_model_part() || volume.mesh().empty())
                continue;
            cancel();
            progress(70 + int(25 * v / object.volumes.size()));
            // In the coordinates of the part, so what the pockets do not touch stays as it is.
            const Transform3d trafo = pockets.trafo * volume.get_matrix();
            const double      scale = std::abs(trafo.linear().determinant());
            if (scale < 1e-12)
                continue;
            if (!chosen[v]) {
                BoundingBoxf3      box  = volume.mesh().transformed_bounding_box(trafo);
                const manifold::Box pocket_box = all.BoundingBox();
                if (!box.intersects(BoundingBoxf3(Vec3d(pocket_box.min.x, pocket_box.min.y, pocket_box.min.z), Vec3d(pocket_box.max.x, pocket_box.max.y, pocket_box.max.z))))
                    continue;
            }
            const Manifold                pocket = checked(all.Transform(to_mat(trafo.inverse())));
            const std::optional<Manifold> part   = part_solid(volume.mesh().its, cancel);
            if (!part)
                return failed(not_closed);
            const auto     only_skin = [](const Manifold &some) { return 2. * some.Volume() < 3. * SKIN * some.SurfaceArea(); };
            const auto [gone, left] = part->Split(pocket);
            checked(gone);
            const double   taken = gone.Volume() * scale;
            // A part that is only touched has nothing thicker than the skin taken off it.
            if (gone.IsEmpty() || (!chosen[v] && only_skin(gone.Transform(to_mat(trafo))))) {
                if (chosen[v])
                    out.parts.push_back({ v, true, volume.mesh(), {}, 0. });
                continue;
            }
            cancel();
            const Manifold rest = without_specks(checked(left), 0.01 / scale);
            if (rest.Status() != Manifold::Error::NoError)
                throw BooleanFailed();
            if (rest.IsEmpty() || rest.Volume() <= 0.)
                return failed(_u8L("Nothing of the part would be left."));
            Permanent::Part done_part;
            done_part.volume = v;
            done_part.made   = chosen[v] != 0;
            // A part that ran into itself before stays as it is there.
            Parted cleaned    = clean_mesh(rest, trafo.linear().inverse(), MeshBoolean::cgal::does_self_intersect(volume.mesh()) ? -1 : std::max(0, options.rounds), cancel);
            done_part.mesh    = TriangleMesh(std::move(cleaned.its));
            done_part.notches = cleaned.notches;
            done_part.touches = cleaned.touches;
            done_part.pocket = TriangleMesh(its_of(pocket));
            if (!floors.empty()) {
                cancel();
                done_part.colour = paint_floors(done_part.pocket, trafo, floors);
            }
            done_part.removed = taken;
            if (done_part.mesh.stats().open_edges > 0)
                throw BooleanFailed();
            any_made |= chosen[v] != 0;
            others |= !chosen[v];
            out.parts.push_back(std::move(done_part));
        }
        if (!any_made)
            return failed(_u8L("No painted inset can be made on this object. Change the depth or the paint."));

        out.made = pockets.summary.made;
        // The counts are those of the whole object.
        if (std::all_of(object.volumes.begin(), object.volumes.end(), [&](const ModelVolume *volume) { return !volume->is_inset_painted() || is_chosen(volume); })) {
            if (const int held_back = pockets.summary.shallower + pockets.summary.trimmed; held_back > 0)
                // TRN %1% is a count of painted insets.
                out.differences.push_back(Slic3r::format(_u8L("Insets less deep than set, because the part is too thin there: %1%."), held_back));
            if (pockets.summary.left_out() > 0)
                // TRN %1% is a count of painted areas, %2% the reasons with their counts, e.g. "2 too narrow".
                out.differences.push_back(Slic3r::format(_u8L("Painted areas that got no inset and lost their paint: %1% (%2%)."),
                                                         pockets.summary.left_out(), pockets.summary.reasons()));
        }
        if (config.has("spiral_mode") && config.opt_bool("spiral_mode"))
            out.differences.push_back(_u8L("With spiral vase on, a print has no painted insets. The mesh has them."));
        std::vector<std::string> lost;
        for (size_t v = 0; v < object.volumes.size(); ++v)
            if (chosen[v])
                for (const std::string &kind : paint_lost(*object.volumes[v]))
                    if (std::find(lost.begin(), lost.end(), kind) == lost.end())
                        lost.push_back(kind);
        if (!lost.empty()) {
            std::string names;
            for (const std::string &kind : lost)
                names += (names.empty() ? "" : ", ") + kind;
            // TRN %1% is a list of kinds of painting, e.g. "support, seam".
            out.differences.push_back(Slic3r::format(_u8L("Other painting on the sunk areas was removed: %1%."), names));
        }
        if (others)
            out.differences.push_back(_u8L("The insets go through other parts of the object, as in the print. Those were cut too."));
        if (std::any_of(out.parts.begin(), out.parts.end(), [&object](const Permanent::Part &part) {
                const ModelVolume &volume = *object.volumes[part.volume];
                return !part.pocket.empty() && (volume.text_configuration || volume.emboss_shape);
            }))
            out.differences.push_back(_u8L("The text or SVG of a cut part can no longer be edited."));
        if (std::any_of(out.parts.begin(), out.parts.end(), [](const Permanent::Part &part) { return part.touches; }))
            out.warning = _u8L("The cut mesh may touch itself in a few places, which other programs can report as an error.");
        cancel();
        progress(100);
    } catch (const BooleanFailed &) {
        return failed(_u8L("The pockets could not be cut into this mesh. Repairing the mesh or a slightly different depth may help."));
    } catch (const SlicingError &error) {
        return failed(error.what());
    }
    return out;
}

void apply_permanent(ModelObject &object, const Permanent &result)
{
    if (!result.ok() || result.parts.empty())
        return;
    // The parts as they were, for their painting.
    Model        model;
    ModelObject &before = *model.add_object(object);
    for (const Permanent::Part &part : result.parts) {
        if (part.volume >= object.volumes.size())
            continue;
        ModelVolume &volume = *object.volumes[part.volume];
        if (!part.pocket.empty()) {
            const ModelVolume &was = *before.volumes[part.volume];
            replace_part_mesh(volume, TriangleMesh(part.mesh));
            volume.text_configuration.reset();
            volume.emboss_shape.reset();
            volume.source = ModelVolume::Source();
            ModelVolume *pocket = before.add_volume(TriangleMesh(part.pocket), ModelVolumeType::MODEL_PART, false);
            pocket->set_transformation(volume.get_transformation());
            const int      filament = PaintTransfer::effective_filament(was);
            unsigned       layers   = PaintTransfer::ALL_LAYERS;
            if (part.made)
                layers &= ~unsigned(PaintTransfer::LAYER_INSET);
            // The colour goes down to the floors.
            if (!part.colour.triangles_to_split.empty())
                pocket->mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(part.colour));
            // Without any there the colours come from the airbrush, which has put them back already.
            else if (volume.airbrush_field)
                layers &= ~unsigned(PaintTransfer::LAYER_COLOUR);
            if (PaintTransfer::has_painting(was) || PaintTransfer::has_painting(*pocket)) {
                PaintTransfer::Transfer transfer({ { &was, was.get_matrix(), filament, false }, { pocket, was.get_matrix(), filament, false } });
                PaintTransfer::Options  how;
                how.edge_limit = border_step((object.instances.empty() ? Transform3d::Identity() : object.instances.front()->get_matrix()) * was.get_matrix());
                how.halve_long = true;
                transfer.set_options(how);
                transfer.to(volume, volume.get_matrix(), filament, nullptr, layers);
            }
        }
        if (part.made)
            volume.inset_facets.reset();
    }
    // They count for the whole object.
    if (!object.is_inset_painted()) {
        for (int slot = 1; slot <= MAX_SLOTS; ++slot)
            object.config.erase(depth_key(slot));
        object.config.erase("inset_edge_wall");
    }
}

} // namespace PaintedInset
} // namespace Slic3r
