#include "PaintedInsetColour.hpp"

#include "AABBTreeIndirect.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "PaintedInsetPockets.hpp"
#include "PaintedInsetSweep.hpp"
#include "Print.hpp"
#include "TriangleSelector.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>

namespace Slic3r {
namespace PaintedInset {

namespace {

// A painted spot smaller than this, in mm2, is an accident.
constexpr double COLOUR_SPECK = 0.0025;
// mm. How exact the outline of a layer is, and the paint in float.
constexpr double FLOOR_TOL = 0.03, PAINT_TOL = 0.005;
// mm. What is nearer to the painted face than this is that face itself.
constexpr double HELD_BACK_LEAST = 0.02;
// Painted faces that meet at less than this angle are a smooth surface: its floor has no gaps.
const double SMOOTH_COS = std::cos(PI / 6.);

// The colour paint of a part, by colour, with the triangle of the part each piece lies on.
struct ColourPaint
{
    struct Colour
    {
        size_t               state;
        indexed_triangle_set its; // as the part is modelled
        std::vector<int>     source;
    };
    std::vector<Colour> colours;

    explicit ColourPaint(const ModelVolume &volume)
    {
        const TriangleSelector::TriangleSplittingData &data = volume.mmu_segmentation_facets.get_data();
        TriangleSelector                               selector(volume.mesh());
        selector.deserialize(data, false);
        for (size_t state = 0; state < std::max<size_t>(data.used_states.size(), 1); ++state) {
            if (state > 0 && !data.used_states[state])
                continue;
            Colour colour;
            colour.state = state;
            colour.its   = selector.get_facets_strict(EnforcerBlockerType(state), &colour.source);
            if (!colour.its.indices.empty())
                colours.push_back(std::move(colour));
        }
    }
};

Polygon from_above(const std::array<Vec3d, 3> &v)
{
    Polygon out({ Point::new_scale(v[0].x(), v[0].y()), Point::new_scale(v[1].x(), v[1].y()), Point::new_scale(v[2].x(), v[2].y()) });
    out.make_counter_clockwise();
    return out;
}

// The face seen along its normal, or nearly so: along the axis it faces most.
Polygon along(const std::array<Vec3d, 3> &v, const Vec3d &normal)
{
    int away = 0;
    normal.cwiseAbs().maxCoeff(&away);
    const int x = (away + 1) % 3, y = (away + 2) % 3;
    Polygon   out({ Point::new_scale(v[0][x], v[0][y]), Point::new_scale(v[1][x], v[1][y]), Point::new_scale(v[2][x], v[2][y]) });
    out.make_counter_clockwise();
    return out;
}

double mm2_of(const Polygons &polygons)
{
    double sum = 0.;
    for (const Polygon &polygon : polygons)
        sum += polygon.area();
    return sum * SCALING_FACTOR * SCALING_FACTOR;
}

} // namespace

struct FloorPaint::Impl
{
    const ModelVolume                  *volume;
    Transform3d                         trafo;
    PaintedSurface                      surface;
    ColourPaint                         paint;
    // The sunk faces, each with its own three corners.
    indexed_triangle_set                its;
    AABBTreeIndirect::Tree3f            tree;
    std::vector<Vec3d>                  normals;
    std::vector<double>                 depths, slack, edge_wall;
    std::vector<char>                   held_back;
    // Whether an edge is one of the painted area. Edge k is from corner k to the next.
    std::vector<std::array<bool, 3>>    open;
    std::map<int, std::set<double>>     depths_of; // by triangle of the part
    std::map<int, Polygons>             sunk;      // the same, seen along its normal
    // The coloured pieces of the triangles they lie on.
    indexed_triangle_set                pieces;
    AABBTreeIndirect::Tree3f            pieces_tree;
    std::vector<int>                    colours;

    Impl(const ModelVolume &volume, const Transform3d &trafo) : volume(&volume), trafo(trafo), surface(volume.mesh().its, trafo), paint(volume) {}

    std::array<Vec3d, 3> placed(const indexed_triangle_set &some, size_t t) const
    {
        std::array<Vec3d, 3> v;
        for (int k = 0; k < 3; ++k)
            v[size_t(k)] = trafo * some.vertices[size_t(some.indices[t][k])].cast<double>();
        return v;
    }
};

FloorPaint::FloorPaint(const ModelVolume &volume, const Transform3d &trafo) : m(new Impl(volume, trafo)) {}
FloorPaint::~FloorPaint()                                 = default;
FloorPaint::FloorPaint(FloorPaint &&) noexcept            = default;
FloorPaint &FloorPaint::operator=(FloorPaint &&) noexcept = default;

void FloorPaint::add(const std::vector<SweepFace> &faces, const std::function<double(const SweepFace &)> &depth_of, double slack, bool held_back, double edge_wall)
{
    const auto edge = [](const SweepFace &face, int k) {
        const int a = face.id[size_t(k)], b = face.id[size_t((k + 1) % 3)];
        return std::pair<int, int>(std::min(a, b), std::max(a, b));
    };
    std::map<std::pair<int, int>, int> shared;
    for (const SweepFace &face : faces)
        for (int k = 0; k < 3; ++k)
            ++shared[edge(face, k)];
    for (const SweepFace &face : faces) {
        const double depth = depth_of(face);
        m->depths_of[face.source].insert(depth);
        m->sunk[face.source].push_back(along(face.v, face.normal));
        const int first = int(m->its.vertices.size());
        for (const Vec3d &v : face.v)
            m->its.vertices.push_back(v.cast<float>());
        m->its.indices.emplace_back(first, first + 1, first + 2);
        m->normals.push_back(face.normal);
        m->depths.push_back(depth);
        m->slack.push_back(slack);
        m->held_back.push_back(held_back);
        m->edge_wall.push_back(edge_wall);
        std::array<bool, 3> open;
        for (int k = 0; k < 3; ++k)
            open[size_t(k)] = shared[edge(face, k)] < 2;
        m->open.push_back(open);
    }
}

bool FloorPaint::finish()
{
    bool any = false;
    for (const ColourPaint::Colour &colour : m->paint.colours) {
        if (colour.state == 0)
            continue;
        for (size_t t = 0; t < colour.its.indices.size(); ++t) {
            const auto it = m->sunk.find(colour.source[t]);
            if (it == m->sunk.end())
                continue;
            const std::array<Vec3d, 3> v     = m->placed(colour.its, t);
            const int                  first = int(m->pieces.vertices.size());
            for (const Vec3d &p : v)
                m->pieces.vertices.push_back(p.cast<float>());
            m->pieces.indices.emplace_back(first, first + 1, first + 2);
            m->colours.push_back(int(colour.state));
            if (!any) {
                it->second = union_(it->second);
                any        = mm2_of(intersection(Polygons{ along(v, m->surface.face(colour.source[t]).normal) }, it->second)) > COLOUR_SPECK;
            }
        }
    }
    if (!m->its.indices.empty())
        m->tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(m->its.vertices, m->its.indices);
    if (!m->pieces.indices.empty())
        m->pieces_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(m->pieces.vertices, m->pieces.indices);
    return any;
}

FloorPaint::Spot FloorPaint::at(const Vec3d &point, const Vec3d *outward) const
{
    const Impl &s = *m;
    if (s.its.indices.empty() || s.pieces.indices.empty())
        return {};
    const Vec3f from = point.cast<float>();
    size_t      face = 0;
    Vec3f       on;
    if (AABBTreeIndirect::squared_distance_to_indexed_triangle_set(s.its.vertices, s.its.indices, s.tree, from, face, on) < 0.f)
        return {};
    const Vec3d  way      = on.cast<double>() - point;
    const double distance = way.norm(), depth = s.depths[face];
    const double tol      = std::max(FLOOR_TOL, 0.05 * depth) + s.slack[face];
    // A solid tells its floors from its walls by the way they face, so one that is held back can be at any depth.
    const double least    = outward == nullptr ? 0.6 * depth : s.held_back[face] ? HELD_BACK_LEAST : 0.4 * depth;
    if (distance > depth + tol || distance < least || distance <= 0.)
        return {};
    // Under the face itself, or in the gap between the ways two faces sink. Beyond the edge of the painted area is no floor.
    const double straight = way.dot(s.normals[face]) / distance;
    if (outward != nullptr) {
        if (outward->dot(s.normals[face]) > -0.6 || straight < 0.3)
            return {};
    } else if (straight >= 0.999) {
        // The wall beside it.
        if (distance < depth - tol)
            return {};
    } else {
        const auto &v = s.its.indices[face];
        for (int k = 0; k < 3; ++k)
            if (s.open[face][size_t(k)]) {
                const Vec3f a = s.its.vertices[size_t(v[k])], b = s.its.vertices[size_t(v[(k + 1) % 3])];
                const Vec3f edge = b - a;
                const float t    = std::clamp((on - a).dot(edge) / std::max(edge.squaredNorm(), 1e-12f), 0.f, 1.f);
                if ((a + t * edge - on).norm() < float(PAINT_TOL) && (straight < 0.95 || distance < depth - tol))
                    return {};
            }
        if (straight < 0.3)
            return {};
    }
    return this->colour_on(on);
}

FloorPaint::Spot FloorPaint::at_held_back(const Vec3d &point, const Vec2d &facing) const
{
    const Impl &s = *m;
    if (s.its.indices.empty() || s.pieces.indices.empty())
        return {};
    const auto nearest = [&s](const Vec3d &from, size_t &face, Vec3f &on) {
        return AABBTreeIndirect::squared_distance_to_indexed_triangle_set(s.its.vertices, s.its.indices, s.tree, Vec3f(from.cast<float>()), face, on);
    };
    size_t face = 0;
    Vec3f  on;
    if (nearest(point, face, on) < 0.f || !s.held_back[face])
        return {};
    const Vec3d  way      = on.cast<double>() - point, &normal = s.normals[face];
    const double distance = way.norm();
    if (distance < HELD_BACK_LEAST || distance > s.depths[face] || way.dot(normal) < 0.9 * distance)
        return {};
    // The floor faces the way the surface does, the walls to the left and right do not.
    const double flat = normal.head<2>().norm();
    if (flat < 0.05 || facing.dot(normal.head<2>()) < 0.5 * flat)
        return {};
    // On a slope the wall at the upper edge does as well, or in an overhang that at the lower one. It stands under the end of the paint.
    if (std::abs(normal.z()) > 0.05) {
        const double margin = s.edge_wall[face] + 0.25;
        const Vec2d  back   = normal.head<2>() * (-std::abs(normal.z()) / flat);
        const Vec3d  probe  = on.cast<double>() + margin * Vec3d(back.x(), back.y(), normal.z() > 0. ? flat : -flat);
        size_t       other  = 0;
        Vec3f        there;
        if (nearest(probe, other, there) > float(0.25 * margin * margin) || std::abs(s.depths[other] - s.depths[face]) > EPSILON)
            return {};
    }
    return this->colour_on(on);
}

FloorPaint::Spot FloorPaint::colour_on(const Vec3f &on) const
{
    const Impl &s     = *m;
    size_t      piece = 0;
    Vec3f       hit;
    const float off = AABBTreeIndirect::squared_distance_to_indexed_triangle_set(s.pieces.vertices, s.pieces.indices, s.pieces_tree, on, piece, hit);
    if (off < 0.f || off > float(PAINT_TOL * PAINT_TOL))
        return {};
    const auto &v = s.pieces.indices[piece];
    return { s.colours[piece], int(piece),
             0.5 * double((s.pieces.vertices[size_t(v[1])] - s.pieces.vertices[size_t(v[0])]).cross(s.pieces.vertices[size_t(v[2])] - s.pieces.vertices[size_t(v[0])]).norm()) };
}

std::map<size_t, indexed_triangle_set> FloorPaint::floors() const
{
    std::map<size_t, indexed_triangle_set> out;
    const indexed_triangle_set            &its      = m->volume->mesh().its;
    const bool                             mirrored = m->trafo.linear().determinant() < 0.;
    // The way the corners of the part's triangles sink: where the surface is smooth, neighbours share it.
    std::map<int, std::vector<int>> around; // by corner
    for (const auto &entry : m->depths_of)
        for (int k = 0; k < 3; ++k)
            around[its.indices[size_t(entry.first)][k]].push_back(entry.first);
    const auto way_of = [&](int triangle, int k) {
        const Vec3d normal = m->surface.face(triangle).normal;
        Vec3d       sum    = Vec3d::Zero();
        std::vector<Vec3d> smooth;
        for (int other : around[its.indices[size_t(triangle)][k]])
            if (const Vec3d n = m->surface.face(other).normal; n.dot(normal) > SMOOTH_COS) {
                smooth.push_back(n);
                sum += n;
            }
        sum.normalize();
        double mean = 0.;
        for (const Vec3d &n : smooth)
            mean += n.dot(sum);
        return Vec3d(sum * (double(smooth.size()) / mean));
    };
    std::map<int, std::array<Vec3d, 3>> ways;
    for (const auto &entry : m->depths_of)
        ways[entry.first] = { way_of(entry.first, 0), way_of(entry.first, 1), way_of(entry.first, 2) };

    for (const ColourPaint::Colour &colour : m->paint.colours) {
        indexed_triangle_set &floor = out[colour.state];
        for (size_t t = 0; t < colour.its.indices.size(); ++t) {
            const int  source = colour.source[t];
            const auto it     = m->depths_of.find(source);
            if (it == m->depths_of.end())
                continue;
            // The corners of the piece between those of the triangle it lies on.
            const std::array<Vec3d, 3>  v = m->placed(colour.its, t), whole = m->placed(its, size_t(source));
            const std::array<Vec3d, 3> &way = ways[source];
            const Vec3d                 u = whole[1] - whole[0], w = whole[2] - whole[0];
            const double                uu = u.dot(u), uw = u.dot(w), ww = w.dot(w), det = uu * ww - uw * uw;
            std::array<Vec3d, 3>        down;
            for (size_t k = 0; k < 3; ++k) {
                const Vec3d  p = v[k] - whole[0];
                const double b = det > 0. ? (ww * p.dot(u) - uw * p.dot(w)) / det : 0., c = det > 0. ? (uu * p.dot(w) - uw * p.dot(u)) / det : 0.;
                down[k]        = (1. - b - c) * way[0] + b * way[1] + c * way[2];
            }
            for (double depth : it->second) {
                const int first = int(floor.vertices.size());
                for (size_t k = 0; k < 3; ++k)
                    floor.vertices.push_back((v[k] - depth * down[k]).cast<float>());
                if (mirrored)
                    floor.indices.emplace_back(first, first + 2, first + 1);
                else
                    floor.indices.emplace_back(first, first + 1, first + 2);
            }
        }
    }
    return out;
}

const std::map<size_t, Polygons> &SunkColour::level_floors(size_t colour) const
{
    static const std::map<size_t, Polygons> none;
    const auto                              it = m_level_floors.find(colour);
    return it == m_level_floors.end() ? none : it->second;
}

const indexed_triangle_set &SunkColour::slope_floors(size_t colour) const
{
    static const indexed_triangle_set none;
    const auto                        it = m_slope_floors.find(colour);
    return it == m_slope_floors.end() ? none : it->second;
}

int SunkColour::at(const Vec3d &point, size_t layer, const Vec2d &facing) const
{
    for (const Slopes &part : m_slopes) {
        const auto       cuts = part.held_back.find(layer);
        FloorPaint::Spot spot = part.paint.at(point);
        if (spot.colour == 0 && cuts != part.held_back.end())
            spot = part.paint.at_held_back(point, facing);
        // The far side of a thin part, or of a hollow in it, is near to the painted surface as well. The pocket does not end there.
        if (spot.colour > 0 && (cuts == part.held_back.end() || cuts->second.distance_from_lines<false>(Vec2d(point.head<2>())) < FLOOR_TOL))
            return spot.colour;
    }
    return 0;
}

void SunkColour::fill_pockets(std::vector<std::vector<ExPolygons>> &colours) const
{
    for (size_t i = 0; i < std::min(colours.size(), m_cuts.size()); ++i) {
        std::vector<ExPolygons> &here = colours[i];
        if (m_cuts[i].empty() || std::all_of(here.begin(), here.end(), [](const ExPolygons &some) { return some.empty(); }))
            continue;
        // The outlines were simplified on the way: no hair of another colour may stay along the floor. Nor where the elephant foot
        // compensation is still to take something off the far side, and the pocket then ends that much sooner.
        const float more_by = scaled<float>(0.02 + (i < m_foot.size() ? m_foot[i] : 0.));
        Polygons claimed;
        for (size_t colour = 1; colour < here.size(); ++colour) {
            if (here[colour].empty())
                continue;
            ExPolygons more = intersection_ex(offset_ex(here[colour], more_by), m_cuts[i]);
            if (!more.empty() && !claimed.empty())
                more = diff_ex(more, claimed);
            if (more.empty())
                continue;
            polygons_append(claimed, to_polygons(more));
            append(more, here[colour]);
            here[colour] = closing_ex(more, scaled<float>(0.001));
        }
        ExPolygons rest = claimed.empty() ? union_ex(m_cuts[i]) : diff_ex(m_cuts[i], claimed);
        append(rest, here.front());
        here.front() = closing_ex(rest, scaled<float>(0.001));
    }
}

bool may_have_sunk_colour(const PrintObject &object)
{
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part() || !volume->is_inset_painted() || !volume->is_mm_painted())
            continue;
        std::set<int> sunk;
        for (const TriangleSelector::TriangleBitStreamMapping &triangle : volume->inset_facets.get_data().triangles_to_split)
            sunk.insert(triangle.triangle_idx);
        for (const TriangleSelector::TriangleBitStreamMapping &triangle : volume->mmu_segmentation_facets.get_data().triangles_to_split)
            if (sunk.count(triangle.triangle_idx) > 0)
                return true;
    }
    return false;
}

std::unique_ptr<SunkColour> SunkColour::find(const PrintObject &object, const Pockets &pockets, const std::vector<std::pair<size_t, ExPolygons>> &floors,
                                             std::vector<Polygons> cuts, const std::function<void()> &throw_on_cancel)
{
    std::unique_ptr<SunkColour> out(new SunkColour());
    out->m_cuts  = std::move(cuts);
    if (const PrintObjectConfig &config = object.config(); config.raft_layers.value == 0 && config.elefant_foot_compensation.value > 0.)
        for (int i = 0; i < config.elefant_foot_compensation_layers.value; ++i)
            out->m_foot.push_back(config.elefant_foot_compensation.value * (1. - double(i) / config.elefant_foot_compensation_layers.value));
    bool any     = false;

    std::map<size_t, ExPolygons> floors_by_layer;
    for (const auto &[layer, area] : floors)
        append(floors_by_layer[layer], area);
    double deepest = 0., highest = 0.;
    for (const LevelPocket &pocket : pockets.level)
        deepest = std::max(deepest, pocket.depth);
    for (const Layer *layer : object.layers())
        highest = std::max(highest, layer->height);

    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part() || !volume->is_inset_painted())
            continue;
        throw_on_cancel();
        const Transform3d           trafo    = object.trafo_centered() * volume->get_matrix();
        PaintedSurface              surface(volume->mesh().its, trafo);
        const ColourPaint           paint(*volume);
        const auto                  placed   = [&trafo](const indexed_triangle_set &some, size_t t) {
            std::array<Vec3d, 3> v;
            for (int k = 0; k < 3; ++k)
                v[size_t(k)] = trafo * some.vertices[size_t(some.indices[t][k])].cast<double>();
            return v;
        };

        // Pockets in level tops: straight down.
        if (!floors_by_layer.empty())
            for (const ColourPaint::Colour &colour : paint.colours) {
                std::map<size_t, Polygons> above;
                for (size_t t = 0; t < colour.its.indices.size(); ++t) {
                    if (surface.face(colour.source[t]).facing != Facing::Level)
                        continue;
                    const std::array<Vec3d, 3> v = placed(colour.its, t);
                    const double               z = (v[0].z() + v[1].z() + v[2].z()) / 3.;
                    for (auto it = floors_by_layer.begin(); it != floors_by_layer.end(); ++it) {
                        const double floor = object.get_layer(int(it->first))->print_z;
                        if (z > floor - EPSILON && z < floor + deepest + 2. * highest)
                            above[it->first].push_back(from_above(v));
                    }
                }
                for (const auto &[layer, some] : above) {
                    throw_on_cancel();
                    if (Polygons on_floor = intersection(some, to_polygons(floors_by_layer[layer])); !on_floor.empty()) {
                        any |= colour.state > 0 && mm2_of(on_floor) > COLOUR_SPECK;
                        polygons_append(out->m_level_floors[colour.state][layer], std::move(on_floor));
                    }
                }
            }

        // Slopes: along the way each face sinks.
        if (std::none_of(pockets.slopes.begin(), pockets.slopes.end(), [volume](const SlopePocket &pocket) { return pocket.volume == volume; }))
            continue;
        throw_on_cancel();
        FloorPaint floor(*volume, trafo);
        for (const SlopePocket &pocket : pockets.slopes)
            if (pocket.volume == volume)
                floor.add(pocket.faces, [&pocket](const SweepFace &face) { return pocket.depths[size_t(face.slot)]; }, 0., pocket.held_back, pocket.edge_wall);
        any |= floor.finish();
        for (auto &[colour, some] : floor.floors())
            its_merge(out->m_slope_floors[colour], some);
        std::map<size_t, Linesf> held_back;
        for (const SlopePocket &pocket : pockets.slopes)
            if (pocket.volume == volume && pocket.held_back)
                for (const auto &entry : pocket.cuts)
                    held_back[entry.first];
        for (const SlopePocket &pocket : pockets.slopes)
            if (pocket.volume == volume)
                for (const auto &[layer, cut] : pocket.cuts)
                    if (const auto it = held_back.find(layer); it != held_back.end())
                        append(it->second, to_unscaled_linesf(cut));
        Slopes slopes{ std::move(floor), {} };
        for (auto &[layer, lines] : held_back)
            slopes.held_back.emplace(layer, AABBTreeLines::LinesDistancer<Linef>(std::move(lines)));
        out->m_slopes.push_back(std::move(slopes));
    }
    if (!any)
        return nullptr;
    BOOST_LOG_TRIVIAL(debug) << "Painted insets: the colour goes down to the floors";
    return out;
}

} // namespace PaintedInset
} // namespace Slic3r
