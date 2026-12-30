#include "PaintedInset.hpp"

#include "AABBTreeLines.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "Exception.hpp"
#include "Flow.hpp"
#include "Geometry.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "LayerCuts.hpp"
#include "LocalesUtils.hpp"
#include "Model.hpp"
#include "PaintedInsetColour.hpp"
#include "PaintedInsetPockets.hpp"
#include "PaintedInsetSweep.hpp"
#include "Print.hpp"
#include "ResinWells.hpp"
#include "TriangleMeshSlicer.hpp"
#include "TriangleSelector.hpp"
#include "format.hpp"

#include <boost/log/trivial.hpp>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace Slic3r {

std::string PaintedInsetSummary::reasons() const
{
    std::string out;
    auto        add = [&out](int count, const std::string &text) {
        if (count > 0)
            out += (out.empty() ? "" : ", ") + Slic3r::format(text, count);
    };
    // TRN Painted insets: why painted areas were left out. %1% is a count.
    add(too_thin, _u8L("%1% where the part is too thin"));
    // TRN Painted insets: why painted areas were left out. %1% is a count.
    add(too_narrow, _u8L("%1% too narrow"));
    // TRN Painted insets: why painted areas were left out. %1% is a count.
    add(covered, _u8L("%1% covered by another part"));
    // TRN Painted insets: why painted areas were left out. %1% is a count.
    add(underside, _u8L("%1% on an underside"));
    return out;
}

std::string PaintedInsetSummary::notice() const
{
    if (!enabled)
        return {};
    if (vase)
        return _u8L("Spiral vase: painted insets are not made.");
    std::string out;
    if (left_out() > 0 || shallower > 0 || trimmed > 0 || unsealed > 0) {
        // TRN Painted insets: start of a line like "Painted insets: 5 made, 1 shallower (0.4 mm), 2 left out (2 too narrow)."
        out = Slic3r::format(_u8L("Painted insets: %1% made"), made);
        if (shallower > 0) {
            const std::string low  = PaintedInset::mm_text(shallow_min);
            const std::string high = PaintedInset::mm_text(shallow_max);
            // TRN %1% is a count of painted areas, %2% their depth in mm, e.g. "0.4" or "0.2-0.4".
            out += ", " + Slic3r::format(_u8L("%1% shallower (%2% mm)"), shallower, low == high ? low : low + "-" + high);
        }
        if (trimmed > 0)
            // TRN %1% is a count of painted areas.
            out += ", " + Slic3r::format(_u8L("%1% cut only where the part is thick enough"), trimmed);
        if (unsealed > 0)
            // TRN %1% is a count of painted areas. "Seal for resin" is on for the object and cannot close these.
            out += ", " + Slic3r::format(_u8L("%1% not sealed for resin (on a slope or side)"), unsealed);
        if (left_out() > 0)
            // TRN %1% is a count of painted areas, %2% the reasons with their counts.
            out += ", " + Slic3r::format(_u8L("%1% left out (%2%)"), left_out(), reasons());
        out += ".";
    }
    if (zaa_off || curved_tops_off || offset_layers_off) {
        std::string names;
        auto        add = [&names](bool on, const std::string &name) {
            if (on)
                names += (names.empty() ? "" : ", ") + name;
        };
        add(zaa_off, _u8L("Z contouring"));
        add(curved_tops_off, _u8L("Curved tops"));
        add(offset_layers_off, _u8L("Offset layers"));
        // TRN %1% is a list of setting names, e.g. "Z contouring, Offset layers".
        out += (out.empty() ? "" : " ") + Slic3r::format(_u8L("Off for this object because it has painted insets: %1%."), names);
    }
    return out;
}

namespace PaintedInset {

std::string mm_text(double mm) { return float_to_string_decimal_point(std::round(mm * 100.) / 100.); }

const char *depth_key(int slot)
{
    static constexpr const char *keys[MAX_SLOTS] = { "inset_depth", "inset_depth_2", "inset_depth_3", "inset_depth_4" };
    return keys[std::clamp(slot, 1, MAX_SLOTS) - 1];
}

// The least depth of the first slot is the least of all.
double depth_of_slot(double own, double first) { return own > 0. ? std::max(own, 0.05) : first; }

double depth_of_slot(const PrintObjectConfig &config, int slot)
{
    const double own = slot == 2 ? config.inset_depth_2.value : slot == 3 ? config.inset_depth_3.value : slot == 4 ? config.inset_depth_4.value : 0.;
    return depth_of_slot(own, config.inset_depth.value);
}

Depth round_depth(double depth, double layer_height)
{
    if (layer_height <= 0.)
        return {};
    // The small extra keeps half layers rounding up: 0.3 / 0.2 is a hair under 1.5.
    const int layers = std::max(1, int(std::floor(depth / layer_height + 0.5 + 1e-6)));
    return { layers, layers * layer_height };
}

Depth round_depth(double depth, const std::vector<double> &heights_down)
{
    Depth  best;
    double total = 0.;
    for (size_t i = 0; i < heights_down.size(); ++i) {
        const double before = total;
        total += heights_down[i];
        if (i > 0 && depth - before < (total - depth) - 2e-6 * heights_down[i])
            break;
        best = { int(i) + 1, total };
        if (total >= depth)
            break;
    }
    return best;
}

namespace {

const float TOL = scaled<float>(0.5 * ResinWells::TOLERANCE_MM);
// Slivers left by rounding, thinner than twice this.
const float NOISE = scaled<float>(0.02);

double sum_area(const ExPolygons &expolygons)
{
    return std::accumulate(expolygons.begin(), expolygons.end(), 0., [](double a, const ExPolygon &e) { return a + e.area(); });
}

// Opening and closing for painted outlines. A mitred offset shoots out of the sharp notches the brush leaves, up to three times
// the distance, so the first offset is round. The second is mitred and clipped to where it started: real corners stay sharp.
const double ARC = scaled<double>(0.002);

ExPolygons opened(const ExPolygons &in, float delta)
{
    const ExPolygons inner = offset_ex(in, -delta, jtRound, ARC);
    return inner.empty() ? inner : intersection_ex(offset_ex(inner, delta), in);
}

ExPolygons closed(const ExPolygons &in, float delta)
{
    return in.empty() ? in : union_ex(offset_ex(offset_ex(in, delta, jtRound, ARC), -delta), in);
}

ExPolygons smoothed(const Polygons &painted)
{
    const float smooth = scaled<float>(SMOOTHING_MM);
    return opened(closed(union_ex(painted), smooth), smooth);
}

// How far the outline of a layer can lie from the surface of the model.
double outline_shift(const PrintObjectConfig &config)
{
    return std::max(std::abs(config.xy_contour_compensation.value), std::abs(config.xy_hole_compensation.value));
}

// Faces whose normals are further apart than this (the cosine) look away from each other: two sides of a wall, or of an edge sharper
// than 75 degrees. Pockets in them never meet. Around a blunter edge they do, and the edge moves in.
constexpr double BACK_TO_BACK = -0.26;

// Faces that look about the same way, within 15 degrees up and around.
int direction_key(const Vec3d &normal)
{
    const int around = int(std::floor((std::atan2(normal.y(), normal.x()) / (2. * PI) + 1.) * 24. + 0.5)) % 24;
    const int up     = int(std::floor(std::asin(std::clamp(normal.z(), -1., 1.)) * 12. / PI + 0.5));
    // Level ones look the same way all around.
    return 24 * (up + 6) + (std::abs(up) == 6 ? 0 : around);
}

// What is left of the pockets `whole` after something was taken off, without pieces that no longer reach the air in front of them:
// they would be closed holes in the part. `front` overlaps the pockets that reach it.
ExPolygons still_open(ExPolygons left, const ExPolygons &whole, const Polygons &front)
{
    if (left.empty())
        return left;
    ExPolygons open;
    for (const ExPolygon &pocket : whole)
        if (!intersection_ex(ExPolygons{ pocket }, front).empty())
            open.push_back(pocket);
    left.erase(std::remove_if(left.begin(), left.end(), [&](const ExPolygon &piece) {
        return intersection_ex(ExPolygons{ piece }, front).empty() && !intersection_ex(ExPolygons{ piece }, open).empty();
    }), left.end());
    return left;
}

struct UnionFind
{
    explicit UnionFind(size_t count) : parent(count) { std::iota(parent.begin(), parent.end(), 0); }
    int find(int i)
    {
        while (parent[size_t(i)] != i)
            i = parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
        return i;
    }
    // The first one's root stays.
    void unite(int a, int b) { parent[size_t(find(b))] = find(a); }

    std::vector<int> parent;
};

} // namespace

// A triangle of a level top as the slicer sees it: from above, with the height of each corner.
struct TopFace
{
    std::array<Vec2d, 3>  at;
    std::array<double, 3> z;

    double low() const { return std::min({ z[0], z[1], z[2] }); }
    double high() const { return std::max({ z[0], z[1], z[2] }); }
};

// One connected painted area of one part, all of it facing the same way and painted with one depth slot.
struct Patch
{
    int                    slot{ 1 };
    Facing                 facing{ Facing::Level };
    // Patches whose paint touches, whatever their slots: one stroke of the brush can go over an edge. Undersides stand alone.
    int                    stroke{ 0 };
    // Those of them that face the same way and touch.
    int                    region{ 0 };
    double                 area{ 0. };  // mm2, on the surface
    // What a brush stroke spills over an edge, or an eraser leaves behind, is no request. On a level top it is sunk if it can be,
    // else it is ignored.
    bool                   speck{ false };
    // The painted triangles, none for undersides. Level ones also as the slicer sees them.
    std::vector<SweepFace> faces;
    std::vector<TopFace>   tops;
    // The whole level top of the model that a level patch lies on, if that is not all at one height. Up to half a degree off level
    // it can still cross a few layers.
    std::shared_ptr<const std::vector<TopFace>> tilted;
    const ModelVolume     *volume{ nullptr };
};

namespace {

Polygons seen_from_above(const std::vector<SweepFace> &faces)
{
    Polygons out;
    out.reserve(faces.size());
    for (const SweepFace &face : faces) {
        const auto &v = face.v;
        Polygon triangle({ Point::new_scale(v[0].x(), v[0].y()), Point::new_scale(v[1].x(), v[1].y()), Point::new_scale(v[2].x(), v[2].y()) });
        triangle.make_counter_clockwise();
        out.push_back(std::move(triangle));
    }
    return out;
}

// The outlines of triangles that lie side by side. An edge that two of them share is there once each way, and both go: what the rest goes
// around stays the same. A union of the triangles of a finely brushed top took minutes.
Polygons outlines(const Polygons &triangles)
{
    struct Edge
    {
        Point from, to; // in this order
        int   count;    // times this way less times the other way
    };
    const auto before = [](const Point &a, const Point &b) { return a.x() < b.x() || (a.x() == b.x() && a.y() < b.y()); };
    std::vector<Edge> edges;
    edges.reserve(3 * triangles.size());
    for (const Polygon &triangle : triangles)
        for (size_t k = 0; k < triangle.size(); ++k) {
            const Point &a = triangle.points[k], &b = triangle.points[(k + 1) % triangle.size()];
            if (before(a, b))
                edges.push_back({ a, b, 1 });
            else if (a != b)
                edges.push_back({ b, a, -1 });
        }
    tbb::parallel_sort(edges.begin(), edges.end(), [&before](const Edge &a, const Edge &b) { return a.from == b.from ? before(a.to, b.to) : before(a.from, b.from); });
    std::vector<std::pair<Point, Point>> left;
    for (size_t i = 0, j; i < edges.size(); i = j) {
        int count = 0;
        for (j = i; j < edges.size() && edges[j].from == edges[i].from && edges[j].to == edges[i].to; ++j)
            count += edges[j].count;
        const auto edge = count > 0 ? std::make_pair(edges[i].from, edges[i].to) : std::make_pair(edges[i].to, edges[i].from);
        left.insert(left.end(), size_t(std::abs(count)), edge);
    }
    edges = {};
    // As many edges end in a point as start there, so a walk along them always comes back to where it began.
    std::sort(left.begin(), left.end(), [&before](const auto &a, const auto &b) { return a.first == b.first ? before(a.second, b.second) : before(a.first, b.first); });
    const auto first_from = [&left, &before](const Point &p) {
        return size_t(std::lower_bound(left.begin(), left.end(), p, [&before](const auto &edge, const Point &q) { return before(edge.first, q); }) - left.begin());
    };
    std::vector<size_t> used(left.size(), 0); // at the first edge from a point: how many of its edges are used
    Polygons            out;
    for (size_t i = 0; i < left.size(); ++i) {
        const Point start = left[i].first;
        const size_t group = first_from(start);
        if (group + used[group] > i)
            continue;
        Polygon outline;
        for (size_t at = group;;) {
            const auto &[from, to] = left[at + used[at]++];
            outline.points.push_back(from);
            if (to == start)
                break;
            at = first_from(to);
        }
        out.push_back(std::move(outline));
    }
    return out;
}

TopFace top_face(const indexed_triangle_set &its, const stl_triangle_vertex_indices &face, const Transform3d &trafo, const std::vector<stl_vertex> &sliced)
{
    TopFace out;
    for (int k = 0; k < 3; ++k) {
        out.at[size_t(k)] = to_2d(Vec3d(trafo * its.vertices[size_t(face[k])].cast<double>()));
        out.z[size_t(k)]  = double(sliced[size_t(face[k])].z());
    }
    return out;
}

// The part of a triangle between two heights.
Polygon between_heights(const TopFace &face, double low, double high)
{
    std::vector<std::pair<Vec2d, double>> points;
    for (size_t k = 0; k < 3; ++k)
        points.emplace_back(face.at[k], face.z[k]);
    for (const auto &[limit, sign] : { std::pair<double, double>(low, 1.), std::pair<double, double>(high, -1.) }) {
        std::vector<std::pair<Vec2d, double>> kept;
        for (size_t k = 0; k < points.size(); ++k) {
            const auto  &a = points[k], &b = points[(k + 1) % points.size()];
            const double da = sign * (a.second - limit), db = sign * (b.second - limit);
            if (da >= 0.)
                kept.push_back(a);
            if ((da > 0. && db < 0.) || (da < 0. && db > 0.)) {
                const double t = da / (da - db);
                kept.emplace_back(a.first + t * (b.first - a.first), limit);
            }
        }
        points = std::move(kept);
    }
    Polygon out;
    for (const auto &point : points)
        out.points.push_back(Point::new_scale(point.first.x(), point.first.y()));
    out.remove_duplicate_points();
    if (out.size() < 3)
        return {};
    out.make_counter_clockwise();
    return out;
}

// The level tops of a part that are not all at one height, by the triangles of the part that belong to them.
class TiltedTops
{
public:
    TiltedTops(const indexed_triangle_set &its, const Transform3d &trafo, PaintedSurface &surface) : m_its(its), m_tops(its.vertices.size())
    {
        const std::vector<stl_vertex> sliced = transform_mesh_vertices_for_slicing(its, trafo);
        for (size_t t = 0; t < its.indices.size(); ++t)
            if (surface.face(int(t)).facing == Facing::Level)
                for (int k = 1; k < 3; ++k)
                    m_tops.unite(its.indices[t][0], its.indices[t][k]);
        std::map<int, std::vector<TopFace>> faces;
        for (size_t t = 0; t < its.indices.size(); ++t)
            if (surface.face(int(t)).facing == Facing::Level)
                faces[m_tops.find(its.indices[t][0])].push_back(top_face(its, its.indices[t], trafo, sliced));
        for (auto &[top, some] : faces) {
            double low = some.front().low(), high = low;
            for (const TopFace &face : some) {
                low  = std::min(low, face.low());
                high = std::max(high, face.high());
            }
            if (high - low > 2. * EPSILON)
                m_tilted[top] = std::make_shared<const std::vector<TopFace>>(std::move(some));
        }
    }
    std::shared_ptr<const std::vector<TopFace>> of(int triangle)
    {
        const auto it = m_tilted.find(m_tops.find(m_its.indices[size_t(triangle)][0]));
        return it == m_tilted.end() ? nullptr : it->second;
    }

private:
    const indexed_triangle_set                                 &m_its;
    UnionFind                                                   m_tops;
    std::map<int, std::shared_ptr<const std::vector<TopFace>>>  m_tilted;
};

// The painted areas of the object, in its print coordinates. `paint`: the layer of paint, with the states 1 to `slots_used`.
std::vector<Patch> collect_patches(const PrintObject &object, const std::function<void()> &cancel,
                                   FacetsAnnotation ModelVolume::*paint = &ModelVolume::inset_facets, int slots_used = MAX_SLOTS)
{
    std::vector<Patch> out;
    int                first_id = 0; // of the corners of this volume
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part() || (volume->*paint).empty() || volume->mesh().empty())
            continue;
        const Transform3d           trafo = object.trafo_centered() * volume->get_matrix();
        const indexed_triangle_set &its   = volume->mesh().its;
        TriangleSelector            selector(volume->mesh());
        selector.deserialize((volume->*paint).get_data(), false);
        PaintedSurface              surface(its, trafo);
        // The triangles of each slot. Their corners are numbered alike, so paint of two slots that touches shares them.
        struct Painted
        {
            int                  slot;
            indexed_triangle_set its;
            std::vector<int>     source;
        };
        std::vector<Painted> slots;
        for (int slot = 1; slot <= slots_used; ++slot) {
            cancel();
            if (!(volume->*paint).has_facets(*volume, EnforcerBlockerType(slot)))
                continue;
            Painted some{ slot, {}, {} };
            some.its = selector.get_facets_strict(EnforcerBlockerType(slot), &some.source);
            if (!some.its.indices.empty())
                slots.push_back(std::move(some));
        }
        if (slots.empty())
            continue;
        const std::vector<stl_vertex> sliced = transform_mesh_vertices_for_slicing(slots.front().its, trafo);
        // Patches: painted triangles of a slot that share a corner and face the same way. Regions: the same, whatever the slot.
        // Strokes: the same, however they face.
        const int  num_vertices = int(slots.front().its.vertices.size());
        UnionFind  same_facing(size_t(num_vertices) * 3), touching(size_t(num_vertices) * 2);
        const auto node        = [num_vertices](int vertex, Facing f) { return vertex + num_vertices * int(f); };
        const auto stroke_node = [num_vertices](int vertex, Facing f) { return vertex + (f == Facing::Underside ? num_vertices : 0); };
        for (const Painted &some : slots)
            for (size_t t = 0; t < some.its.indices.size(); ++t) {
                const stl_triangle_vertex_indices &face = some.its.indices[t];
                const Facing                       f    = surface.face(some.source[t]).facing;
                for (int k = 1; k < 3; ++k) {
                    same_facing.unite(node(face[0], f), node(face[k], f));
                    touching.unite(stroke_node(face[0], f), stroke_node(face[k], f));
                }
            }
        std::unique_ptr<TiltedTops> tilted;
        for (const auto &[slot, painted, source] : slots) {
            cancel();
            // With one slot its patches are the regions.
            std::unique_ptr<UnionFind> own;
            if (slots.size() > 1) {
                own = std::make_unique<UnionFind>(size_t(num_vertices) * 3);
                for (size_t t = 0; t < painted.indices.size(); ++t)
                    for (int k = 1; k < 3; ++k) {
                        const Facing f = surface.face(source[t]).facing;
                        own->unite(node(painted.indices[t][0], f), node(painted.indices[t][k], f));
                    }
            }
            UnionFind            &patches = own ? *own : same_facing;
            std::map<int, size_t> patch_of;
            for (size_t t = 0; t < painted.indices.size(); ++t) {
                const stl_triangle_vertex_indices &face = painted.indices[t];
                const PaintedSurface::Face        &s    = surface.face(source[t]);
                const auto [it, added]                  = patch_of.emplace(patches.find(node(face[0], s.facing)), out.size());
                if (added) {
                    out.emplace_back();
                    out.back().slot   = slot;
                    out.back().facing = s.facing;
                    out.back().stroke = 2 * first_id + touching.find(stroke_node(face[0], s.facing));
                    out.back().region = 3 * first_id + same_facing.find(node(face[0], s.facing));
                    out.back().volume = volume;
                }
                Patch    &patch = out[it->second];
                SweepFace swept;
                for (int k = 0; k < 3; ++k) {
                    swept.v[size_t(k)]  = trafo * painted.vertices[size_t(face[k])].cast<double>();
                    swept.id[size_t(k)] = first_id + face[k];
                }
                patch.area += 0.5 * (swept.v[1] - swept.v[0]).cross(swept.v[2] - swept.v[0]).norm();
                if (s.facing == Facing::Underside || s.normal == Vec3d::Zero())
                    continue;
                swept.normal = s.normal;
                swept.slot   = slot;
                swept.source = source[t];
                patch.faces.push_back(swept);
                if (s.facing == Facing::Level) {
                    if (patch.tops.empty()) {
                        if (tilted == nullptr)
                            tilted = std::make_unique<TiltedTops>(its, trafo, surface);
                        patch.tilted = tilted->of(source[t]);
                    }
                    patch.tops.push_back(top_face(painted, face, trafo, sliced));
                }
            }
        }
        first_id += num_vertices;
    }
    return out;
}

// How many layers are sliced at or below a height: the last of them has a face there as its top.
size_t layers_below(const std::vector<float> &slice_z, double z)
{
    return size_t(std::upper_bound(slice_z.begin(), slice_z.end(), float(z)) - slice_z.begin());
}

// Whether some of the triangles are the top of another layer than others.
bool in_steps(const std::vector<TopFace> &faces, const std::vector<float> &slice_z)
{
    double low = faces.front().low(), high = low;
    for (const TopFace &face : faces) {
        low  = std::min(low, face.low());
        high = std::max(high, face.high());
    }
    return high - low > 2. * EPSILON && layers_below(slice_z, low + EPSILON) < layers_below(slice_z, high - EPSILON);
}

// The painted triangles of a level patch by the layer they are the top of. One that is a little off level can be the top of
// several: each gets the part between its slicing plane and the next.
std::map<size_t, Polygons> tops_by_layer(const Patch &patch, const std::vector<float> &slice_z)
{
    const Polygons             triangles = seen_from_above(patch.faces);
    std::map<size_t, Polygons> out;
    for (size_t t = 0; t < triangles.size(); ++t) {
        const TopFace &face = patch.tops[t];
        double         low = face.low(), high = face.high();
        // The slicer's own rule and rounding, as for the resin wells: a face right on a slicing plane counts for both layers. Only
        // one of them has it exposed.
        const bool     flat = high - low < EPSILON;
        if (flat)
            low = high = (face.z[0] + face.z[1] + face.z[2]) / 3.;
        const size_t last = layers_below(slice_z, high + EPSILON);
        if (last == 0)
            continue;
        const size_t first = std::max<size_t>(layers_below(slice_z, low - EPSILON), 1);
        for (size_t i = first; i <= last; ++i)
            if (flat || (first == last && low >= double(slice_z[0])))
                out[i - 1].push_back(triangles[t]);
            else if (Polygon part = between_heights(face, double(slice_z[i - 1]) - EPSILON, i < slice_z.size() ? double(slice_z[i]) + EPSILON : high); !part.empty())
                out[i - 1].push_back(std::move(part));
    }
    return out;
}

// What became of the paint of a patch, or of a whole stroke.
struct Outcome
{
    enum class Reason { None, TooNarrow, TooThin, Covered };

    bool   made{ false };
    bool   trimmed{ false };
    bool   shallower{ false };
    double shallow_min{ 0. }, shallow_max{ 0. }; // mm
    Reason reason{ Reason::None };               // why nothing was made
    double area{ 0. };                           // mm2 painted
    // Level patches: sunk by all that was asked for.
    bool   full() const { return made && !trimmed && !shallower; }

    void add_shallow(double low, double high)
    {
        shallow_min = shallower ? std::min(shallow_min, low) : low;
        shallow_max = shallower ? std::max(shallow_max, high) : high;
        shallower   = true;
    }
};

// Several parts of one stroke, to be counted as one.
Outcome joined(const std::vector<Outcome> &parts)
{
    Outcome out;
    for (const Outcome &part : parts) {
        out.made    |= part.made;
        out.trimmed |= part.trimmed;
        if (part.shallower)
            out.add_shallow(part.shallow_min, part.shallow_max);
        if (part.reason != Outcome::Reason::None && part.area > out.area) {
            out.reason = part.reason;
            out.area   = part.area;
        }
    }
    // Part of the stroke has been left standing because the part is too thin there.
    if (out.made)
        for (const Outcome &part : parts)
            out.trimmed |= part.reason == Outcome::Reason::TooThin;
    return out;
}

// What one patch takes out of the layers from `top` down.
struct Pocket
{
    size_t     patch{ 0 };
    size_t     top{ 0 };
    Depth      depth;
    ExPolygons area;
    bool       held_back{ false }; // less deep than asked
    // The same, or one layer up where the top is a little off level and a strip of that layer goes with this pocket.
    size_t     up_to{ 0 };
    // The top of the model it is in, if that is the top of several layers.
    const std::vector<TopFace> *tilted{ nullptr };

    size_t bottom() const { return top + 1 - size_t(depth.layers); }
};

size_t lowest_bottom(const std::vector<Pocket> &pockets, size_t none)
{
    for (const Pocket &pocket : pockets)
        none = std::min(none, pocket.bottom());
    return none;
}

} // namespace

// How deep the pockets go, once that is decided. Objects with colour paint are cut twice: first to tell the colours where the floors will
// be, then for good, when the elephant foot compensation and the like have changed the outlines a little. A search for the depth can end
// elsewhere the second time, and the floor is not where the colour is.
struct DepthChoice
{
    struct Level
    {
        int  layers{ 0 }; // 0: too thin at any depth
        bool trimmed{ false };
    };
    struct Slope
    {
        std::array<double, MAX_SLOTS + 1> depths{}; // mm by slot
        Outcome                           outcome;
    };
    std::map<std::pair<size_t, size_t>, Level> levels; // by patch and top layer
    std::map<int, Slope>                       slopes; // by stroke
};

namespace {

// Works out what to take out of each layer of an object that is sliced already, and changes nothing itself.
class Cutter
{
public:
    Cutter(const PrintObject &object, const std::vector<Patch> &patches, std::function<void()> cancel)
        : cuts(object.layer_count())
        , outcomes(patches.size())
        , m_object(object)
        , m_config(object.config())
        , m_patches(patches)
        , m_cancel(std::move(cancel))
        , m_num_layers(object.layer_count())
        , m_slice_z(zs_from_layers(object.layers()))
        , m_outline(m_num_layers)
        , m_outline_known(m_num_layers, 0)
        , m_keep_wall(object.config().inset_edge_wall.value)
        , m_outline_lines(m_num_layers)
    {}

    // Level tops: straight pockets, whole layers deep.
    void cut_level_tops();
    // Slopes and side faces, one stroke at a time. After the level tops.
    void cut_slopes();
    // Last: joins what goes out of a layer, with no more points than the slicer leaves on the outline of a part. Paint has a corner
    // every few hundredths of a mm. Before the slices of the layer are changed.
    void join_cuts(size_t i, double tolerance);
    // What goes out of `whole`, the outline of layer i before the elephant foot compensation took up to `foot` mm off it: the cut,
    // and the strip that would stay in front of a pocket that is open to the side. After join_cuts().
    Polygons cut_with_foot(size_t i, const ExPolygons &whole, double foot);
    // The strokes with a pocket on a slope or side in a region that asks for resin wells: that of the part, or of a modifier in it.
    // Before the slices are changed.
    std::set<int> slope_strokes_with_wells() const;
    // The pockets are written down here, if anybody asks for them.
    Pockets *written{ nullptr };
    // What was decided. With `decided` the depths are those: a pocket that would now come too near to the far side of the part is trimmed
    // there, as one is that fits at no depth.
    DepthChoice        choice;
    const DepthChoice *decided{ nullptr };
    // Last of all: the layers they were cut into.
    void write_layers();

    // What to take out of each layer. Whatever makes pockets adds to it.
    std::vector<Polygons>                      cuts;
    // Of each patch; empty for specks and undersides. The slopes of a stroke stand under the first of them.
    std::vector<Outcome>                       outcomes;
    // The floors of the pockets in level tops, with the layer each is the top of.
    std::vector<std::pair<size_t, ExPolygons>> floors;

private:
    // The outline of a layer as it was sliced, all parts together: parts that touch are one shape.
    const ExPolygons &outline_of(size_t i)
    {
        if (!m_outline_known[i]) {
            Polygons all;
            for (const LayerRegion *layerm : m_object.get_layer(int(i))->regions())
                polygons_append(all, to_polygons(layerm->slices.surfaces));
            if (!all.empty())
                m_outline[i] = closing_ex(all, TOL);
            m_outline_known[i] = 1;
        }
        return m_outline[i];
    }
    coord_t line_width(size_t i) const
    {
        coord_t width = 0;
        for (const LayerRegion *layerm : m_object.get_layer(int(i))->regions())
            if (!layerm->slices.empty())
                width = std::max(width, layerm->flow(frExternalPerimeter).scaled_width());
        return width;
    }
    // The wall kept along the outside and around holes: two lines.
    coord_t edge_wall(size_t i) const
    {
        coord_t width = 0;
        for (const LayerRegion *layerm : m_object.get_layer(int(i))->regions())
            if (!layerm->slices.empty())
                width = std::max(width, ResinWells::wall_width(layerm->flow(frExternalPerimeter), layerm->flow(frPerimeter), 2));
        return width;
    }

    // A level top of the model that is the top of several layers, being a little off level.
    using Tilted = std::vector<TopFace>;
    // The outline of a layer as if such a top reached it everywhere: where it drops below the layer there is no edge.
    const ExPolygons &outline_under(size_t i, const Tilted *tilted);

    // Where a pocket of `depth` layers below the level top of layer `top` may go: inside the edge wall if there is one, and on a
    // floor.
    struct Room
    {
        ExPolygons walls, floor;
    };
    const Room &room_of(size_t top, int depth, const Tilted *tilted);

    // The painted faces of a stroke that are part of the surface of the object: not under another part, not cut off by a negative
    // one.
    std::vector<SweepFace> visible(const std::vector<SweepFace> &faces, const ModelVolume *volume);

    // What the slopes of a stroke take out of the layers from `first` on.
    struct Sweep
    {
        size_t                  first{ 0 };
        std::vector<ExPolygons> cuts;
        double                  volume{ 0. }; // mm3
        double                  asked{ 0. };  // before anything was kept back
        double                  kept{ 0. };   // of that, to leave the part thick enough
        double                  shut{ 0. };   // and what the edge wall alone closes off
        bool                    split{ false }; // it would have cut something off
    };
    // How deep each slot goes, mm.
    using Depths = std::array<double, MAX_SLOTS + 1>;
    // `faces` go down by the depth of their slot, `tops` are the level tops of the stroke that have.
    Sweep sweep(const std::vector<SweepFace> &faces, const std::vector<SweepFace> &tops, int stroke, const Depths &depths);

    const PrintObject           &m_object;
    const PrintObjectConfig     &m_config;
    const std::vector<Patch>    &m_patches;
    const std::function<void()>  m_cancel;
    const size_t                 m_num_layers;
    const std::vector<float>     m_slice_z;
    std::vector<ExPolygons>      m_outline;
    std::vector<char>            m_outline_known;
    const bool                   m_keep_wall;
    std::map<std::tuple<const Tilted *, size_t, int>, Room> m_rooms;
    std::map<std::pair<const Tilted *, size_t>, ExPolygons> m_outline_under;
    // The pockets in level tops by layer, with the stroke they belong to, and what earlier strokes took out of slopes.
    struct Taken
    {
        int         stroke;
        BoundingBox box;
        Polygons    area;
    };
    std::map<size_t, std::vector<Taken>> m_level_cuts, m_slope_cuts;
    static void add_taken(std::map<size_t, std::vector<Taken>> &taken, size_t layer, int stroke, const Polygons &area)
    {
        taken[layer].push_back({ stroke, get_extents(area), area });
    }
    // The model parts and negative parts with their boxes, a little larger.
    std::vector<std::pair<const ModelVolume *, BoundingBoxf3>> m_volume_boxes;
    // The outlines of the layers, for telling what lies inside.
    std::vector<std::unique_ptr<AABBTreeLines::LinesDistancer<Linef>>> m_outline_lines;
};

const ExPolygons &Cutter::outline_under(size_t i, const Tilted *tilted)
{
    if (tilted == nullptr)
        return outline_of(i);
    const auto [it, added] = m_outline_under.try_emplace({ tilted, i });
    if (added) {
        const double z = double(m_slice_z[i]);
        Polygons     all;
        for (const TopFace &face : *tilted)
            if (const double low = face.low(); low < z)
                if (Polygon part = between_heights(face, low - EPSILON, z + EPSILON); !part.empty())
                    all.push_back(std::move(part));
        if (all.empty())
            it->second = outline_of(i);
        else {
            polygons_append(all, to_polygons(outline_of(i)));
            it->second = closing_ex(all, TOL);
        }
    }
    return it->second;
}

const Cutter::Room &Cutter::room_of(size_t top, int depth, const Tilted *tilted)
{
    const auto [it, added] = m_rooms.try_emplace({ tilted, top, depth });
    Room &room             = it->second;
    if (!added)
        return room;
    m_cancel();
    const size_t bottom = top + 1 - size_t(depth);
    // The narrowest outline over the height of the pocket.
    ExPolygons narrowest = outline_under(top, tilted);
    coord_t    wall      = 0;
    for (size_t i = bottom; i <= top; ++i) {
        if (i < top && !(outline_under(i, tilted) == outline_under(i + 1, tilted)))
            narrowest = intersection_ex(narrowest, outline_under(i, tilted));
        if (m_keep_wall)
            wall = std::max(wall, edge_wall(i));
    }
    room.walls = m_keep_wall ? offset_ex(narrowest, -float(wall)) : outline_under(top, tilted);
    if (int(bottom) >= MIN_FLOOR_LAYERS) {
        room.floor = outline_of(bottom - 1);
        for (int k = 2; k <= MIN_FLOOR_LAYERS; ++k)
            if (!(outline_of(bottom - size_t(k)) == outline_of(bottom - size_t(k) + 1)))
                room.floor = intersection_ex(room.floor, outline_of(bottom - size_t(k)));
    }
    return room;
}

// Whether the painted faces hold a spot `width` (mm) across, in their own plane. Curved paint is looked at from several sides, each
// showing what is turned away by up to 45 degrees, so paint that runs around a corner is seen whole from one of them.
bool holds_spot(const std::vector<SweepFace> &faces, double width)
{
    static const std::vector<Vec3d> views = []() {
        std::vector<Vec3d> out{ Vec3d::UnitZ() };
        for (int k = 0; k < 16; ++k) {
            const double angle = k * PI / 8.;
            out.emplace_back(std::cos(angle), std::sin(angle), 0.);
            if (k % 2 == 0)
                for (double z : { 1., -1. })
                    out.push_back(Vec3d(std::cos(angle), std::sin(angle), z).normalized());
        }
        return out;
    }();
    // The faces by the way they look, so most views are told by a few additions.
    std::map<int, std::pair<Vec3d, std::vector<const SweepFace *>>> alike;
    for (const SweepFace &face : faces) {
        const double area = 0.5 * (face.v[1] - face.v[0]).cross(face.v[2] - face.v[0]).norm();
        auto        &entry = alike.try_emplace(direction_key(face.normal), Vec3d::Zero(), std::vector<const SweepFace *>()).first->second;
        entry.first += area * face.normal;
        entry.second.push_back(&face);
    }
    std::vector<std::pair<double, size_t>> order;
    for (size_t v = 0; v < views.size(); ++v) {
        double seen = 0.;
        for (const auto &[key, entry] : alike)
            if (const double facing = entry.first.dot(views[v]); facing > 0.7 * entry.first.norm())
                seen += facing;
        if (seen > 0.)
            order.emplace_back(-seen, v);
    }
    std::sort(order.begin(), order.end());
    const auto looks = [&](const Vec3d &normal) {
        const Vec3d u = normal.unitOrthogonal(), w = normal.cross(u);
        Polygons    flat;
        for (const SweepFace &face : faces) {
            if (face.normal.dot(normal) < 0.7)
                continue;
            Polygon triangle;
            for (const Vec3d &v : face.v)
                triangle.points.push_back(Point::new_scale(v.dot(u), v.dot(w)));
            triangle.make_counter_clockwise();
            flat.push_back(std::move(triangle));
        }
        return !flat.empty() && !offset_ex(smoothed(flat), -0.49f * scaled<float>(width)).empty();
    };
    // Flat paint is seen as it is.
    if (alike.size() == 1 && looks(alike.begin()->second.first.normalized()))
        return true;
    return std::any_of(order.begin(), order.end(), [&](const auto &view) { return looks(views[view.second]); });
}

std::vector<SweepFace> Cutter::visible(const std::vector<SweepFace> &faces, const ModelVolume *volume)
{
    // Only another part can lie on a face, or cut it off.
    if (m_volume_boxes.empty())
        for (const ModelVolume *other : m_object.model_object()->volumes)
            if (other->is_model_part() || other->is_negative_volume()) {
                m_volume_boxes.emplace_back(other, other->mesh().transformed_bounding_box(m_object.trafo_centered() * other->get_matrix()));
                m_volume_boxes.back().second.offset(0.5);
            }
    BoundingBoxf3 painted;
    for (const SweepFace &face : faces)
        for (const Vec3d &p : face.v)
            painted.merge(p);
    std::vector<BoundingBoxf3> others;
    for (const auto &[other, box] : m_volume_boxes)
        if (other != volume && box.intersects(painted))
            others.push_back(box);
    if (others.empty())
        return faces;
    const auto near_other = [&others](const std::array<Vec3d, 3> &v) {
        BoundingBoxf3 box;
        for (const Vec3d &p : v)
            box.merge(p);
        return std::any_of(others.begin(), others.end(), [&box](const BoundingBoxf3 &other) { return other.intersects(box); });
    };
    if (std::none_of(faces.begin(), faces.end(), [&near_other](const SweepFace &face) { return near_other(face.v); }))
        return faces;

    const double height  = m_object.get_layer(int(m_num_layers) - 1)->height;
    const double shifted = outline_shift(m_config);
    const double foot = std::max(0., m_config.elefant_foot_compensation.value), foot_height = m_config.elefant_foot_compensation_layers.value * height;
    const auto   inside  = [this](const Vec3d &p, double z) {
        // The layer whose slicing plane is nearest.
        const size_t above = size_t(std::lower_bound(m_slice_z.begin(), m_slice_z.end(), float(z)) - m_slice_z.begin());
        const size_t i     = above == 0 ? 0 : above == m_num_layers || z - m_slice_z[above - 1] < m_slice_z[above] - z ? above - 1 : above;
        std::unique_ptr<AABBTreeLines::LinesDistancer<Linef>> &lines = m_outline_lines[i];
        if (lines == nullptr)
            lines = std::make_unique<AABBTreeLines::LinesDistancer<Linef>>(to_unscaled_linesf(outline_of(i)));
        if (const int side = lines->outside(p.head<2>()); side != 0)
            return side < 0;
        const Point at = Point::new_scale(p.x(), p.y());
        return std::any_of(outline_of(i).begin(), outline_of(i).end(), [&at](const ExPolygon &e) { return e.contains(at); });
    };
    const double top     = m_slice_z.back() + 0.5 * height;
    const auto   is_open = [&](const Vec3d &p, const Vec3d &normal) {
        if (normal.z() > 0.7) {
            // Air above, part below.
            const double up = p.z() + 1.5 * height, down = p.z() - 1.5 * height;
            return (up > top || !inside(p, up)) && (down < 0. || inside(p, down));
        }
        // The outline of the layer lies up to half a layer away on a slope.
        const double flat = normal.head<2>().norm();
        const Vec3d  out  = Vec3d(normal.x(), normal.y(), 0.) / flat * (0.15 + shifted + (p.z() < foot_height ? foot : 0.) + 0.5 * height * std::abs(normal.z()) / flat);
        const double z    = std::clamp(p.z(), 0., top);
        return !inside(p + out, z) && inside(p - out, z);
    };

    // Small enough to follow the outline of a part that stands on the face, within reason on a large one.
    double area = 0.;
    for (const SweepFace &face : faces)
        area += 0.5 * (face.v[1] - face.v[0]).cross(face.v[2] - face.v[0]).norm();
    const double coarse = std::max(0.5, std::sqrt(area / 50000.)), fine = 0.2 * coarse;

    int next_id = 0;
    for (const SweepFace &face : faces)
        next_id = std::max({ next_id, face.id[0] + 1, face.id[1] + 1, face.id[2] + 1 });
    std::map<std::pair<int, int>, int> middles;
    std::vector<SweepFace>             out, todo;
    for (const SweepFace &start : faces) {
        if (!near_other(start.v)) {
            out.push_back(start);
            continue;
        }
        todo.assign(1, start);
        for (size_t count = 0; !todo.empty(); ++count) {
            if (count % 1024 == 0)
                m_cancel();
            const SweepFace face = todo.back();
            todo.pop_back();
            int    longest = 0;
            double length  = 0.;
            for (int k = 0; k < 3; ++k)
                if (const double l = (face.v[(k + 1) % 3] - face.v[k]).norm(); l > length) {
                    length  = l;
                    longest = k;
                }
            const bool close = near_other(face.v);
            if (!close || length <= coarse) {
                const Vec3d centre = (face.v[0] + face.v[1] + face.v[2]) / 3.;
                const bool  open   = !close || is_open(centre, face.normal);
                bool        same   = true;
                if (close && length > fine)
                    for (const Vec3d &corner : face.v)
                        same = same && is_open(centre + 0.8 * (corner - centre), face.normal) == open;
                if (same) {
                    if (open)
                        out.push_back(face);
                    continue;
                }
            }
            // In two across the longest edge. The neighbour across it gets the same corner.
            const int a = longest, b = (longest + 1) % 3;
            const auto [middle, added] = middles.try_emplace(std::minmax(face.id[a], face.id[b]), next_id);
            next_id += added ? 1 : 0;
            SweepFace half[2] = { face, face };
            half[0].v[b] = half[1].v[a] = 0.5 * (face.v[a] + face.v[b]);
            half[0].id[b] = half[1].id[a] = middle->second;
            todo.push_back(half[0]);
            todo.push_back(half[1]);
        }
    }
    return out;
}

Cutter::Sweep Cutter::sweep(const std::vector<SweepFace> &faces, const std::vector<SweepFace> &tops, int stroke, const Depths &depths)
{
    Sweep out;
    const auto depth_of = [&depths](const SweepFace &face) { return depths[size_t(face.slot)]; };
    // The greatest and the least depth in the stroke: how far to look, and how thin a pocket can be.
    double depth = 0., least = std::numeric_limits<double>::max();
    for (const std::vector<SweepFace> *some : { &faces, &tops })
        for (const SweepFace &face : *some) {
            depth = std::max(depth, depth_of(face));
            least = std::min(least, depth_of(face));
        }
    double low = faces.front().v[0].z(), high = low, height = 0.;
    for (const SweepFace &face : faces)
        for (const Vec3d &v : face.v) {
            low  = std::min(low, v.z());
            high = std::max(high, v.z());
        }
    // The widest line and wall, and the highest layer: they only say how far to look, except for the wall that is kept.
    coord_t line = 0, wall = 0;
    const auto layer_at = [this](double z) { return int(std::upper_bound(m_slice_z.begin(), m_slice_z.end(), float(z)) - m_slice_z.begin()); };
    for (int i = std::max(0, layer_at(low - depth) - 1); i < std::min(int(m_num_layers), layer_at(high) + 1); ++i) {
        line   = std::max(line, line_width(size_t(i)));
        wall   = std::max(wall, edge_wall(size_t(i)));
        height = std::max(height, double(m_object.get_layer(i)->height));
    }
    if (line == 0)
        return out;
    const double line_mm = unscale<double>(line), wall_mm = unscale<double>(wall);
    const double shifted = outline_shift(m_config);
    // The outline lies this far outside of the painted face at most.
    const double skin    = 0.05 + shifted;
    // Air closer to the face than this is the air in front of it.
    const double front   = 0.15 + shifted + std::max(0., m_config.elefant_foot_compensation.value);
    // As close to the face and to its end as air there is told from a face that goes on, also if that is round.
    constexpr double NEAR_FACE = 0.015, NEAR_END = 0.3;
    // Air thinner than this is an edge of the paint that is not exact, or a slot that prints shut. The look goes as much further.
    const double slot    = 0.3;
    // What must stay behind a pocket: three layers below it, two lines beside it.
    const auto   behind  = [&](const SweepFace &face) {
        const double up = std::abs(face.normal.z());
        return MIN_FLOOR_LAYERS * height * up + wall_mm * std::sqrt(std::max(0., 1. - up * up)) + slot;
    };
    const double deepest = depth + MIN_FLOOR_LAYERS * height + wall_mm + slot;
    const double beyond  = std::max(wall_mm, MIN_FLOOR_LAYERS * height); // width of the collars

    // The layers in reach, and layers of air below the bed and above the object.
    const int first = low - deepest < height ? -MIN_FLOOR_LAYERS : std::max(0, layer_at(low - deepest) - 1);
    const int last  = std::min(int(m_num_layers) - 1 + MIN_FLOOR_LAYERS, layer_at(high + std::max(deepest, 1.5 * depth)) + MIN_FLOOR_LAYERS);
    const int count = last - first + 1;
    std::vector<double> heights;
    for (int i = first; i <= last; ++i)
        heights.push_back(i < 0 ? (i + 0.5) * height : i < int(m_num_layers) ? double(m_slice_z[size_t(i)]) : m_slice_z.back() + (i + 1 - int(m_num_layers)) * height);
    // The least depth is as thin as the noise of the outlines: slivers are told from it by less.
    const float crumb = std::min(TOL, scaled<float>(0.2 * least));
    const auto is_layer = [this, first](int k) { return first + k >= 0 && first + k < int(m_num_layers); };
    // The outline of each layer around the stroke: the rest of a large part, and of a thousand other strokes, does not matter.
    BoundingBox around;
    for (const SweepFace &face : faces)
        for (const Vec3d &v : face.v)
            around.merge(Point::new_scale(v.x(), v.y()));
    around.offset(scaled<double>(deepest + beyond + 4. * line_mm + 1.));
    std::vector<ExPolygons> outlines;
    outlines.resize(size_t(count));
    tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
        for (int k = range.begin(); k < range.end(); ++k)
            if (is_layer(k)) {
                const ExPolygons &whole = outline_of(size_t(first + k));
                outlines[size_t(k)]     = around.contains(get_extents(whole)) ? whole : intersection_ex(whole, Polygons{ around.polygon() });
            }
    });
    // What earlier pockets took out of a layer there. Those in level tops of this stroke are told apart.
    const auto taken = [&around](const std::map<size_t, std::vector<Taken>> &all, size_t layer, const auto &which) {
        Polygons out;
        if (const auto it = all.find(layer); it != all.end())
            for (const Taken &one : it->second)
                if (which(one.stroke) && one.box.overlap(around))
                    polygons_append(out, one.area);
        return out;
    };
    const auto any_stroke = [](int) { return true; };

    // Paint on both sides of a wall, or of a sharp edge: the later side leaves room for the earlier one. The faces by the way they look.
    struct Side
    {
        std::vector<size_t>   faces;
        Vec3d                 normal{ Vec3d::Zero() };
        std::vector<Vec3d>    normals;         // those of its faces, to a degree
        BoundingBoxf3         box;
        std::vector<size_t>   against;         // earlier sides it could meet
        std::vector<size_t>   beside;          // painted faces it meets at a blunt edge, and that look partly the other way
        bool                  under_a_top{ false }; // it could meet the pocket in a level top of its own stroke
        bool                  alone{ true };
        std::vector<Polygons> pocket;
    };
    std::vector<Side> sides;
    {
        std::map<int, Side> by_key;
        for (size_t f = 0; f < faces.size(); ++f) {
            Side &side = by_key[direction_key(faces[f].normal)];
            side.faces.push_back(f);
            side.normal += (faces[f].v[1] - faces[f].v[0]).cross(faces[f].v[2] - faces[f].v[0]).norm() * faces[f].normal;
            for (const Vec3d &v : faces[f].v)
                side.box.merge(v);
        }
        for (auto &[key, side] : by_key) {
            side.normal.normalize();
            std::set<std::array<int, 3>> known;
            for (size_t f : side.faces) {
                const Vec3d &n = faces[f].normal;
                if (known.insert({ int(std::lround(60. * n.x())), int(std::lround(60. * n.y())), int(std::lround(60. * n.z())) }).second)
                    side.normals.push_back(n);
            }
            sides.push_back(std::move(side));
        }
        // Told by the faces: a gentle slope and a steep one can be in one side.
        const auto back_to_back = [](const Side &a, const Side &b) {
            const double about = a.normal.dot(b.normal);
            // The faces of a side are within about 11 degrees of its normal, so most pairs are told by these two.
            return about < BACK_TO_BACK || (about < BACK_TO_BACK + 0.45 && std::any_of(a.normals.begin(), a.normals.end(), [&b](const Vec3d &n) {
                return std::any_of(b.normals.begin(), b.normals.end(), [&n](const Vec3d &m) { return n.dot(m) < BACK_TO_BACK; });
            }));
        };
        const auto meets_beside = [&faces](Side &side, const Side &other) {
            for (size_t f : other.faces)
                if (faces[f].normal.dot(side.normal) < -0.03)
                    side.beside.push_back(f);
            side.alone &= side.beside.empty();
        };
        for (size_t s = 0; s < sides.size(); ++s) {
            sides[s].under_a_top = !m_keep_wall && std::any_of(sides[s].normals.begin(), sides[s].normals.end(), [](const Vec3d &n) { return n.z() < BACK_TO_BACK; });
            BoundingBoxf3 reach = sides[s].box;
            reach.offset(depth + deepest);
            for (size_t t = 0; t < s; ++t) {
                if (!reach.intersects(sides[t].box))
                    continue;
                if (back_to_back(sides[s], sides[t])) {
                    sides[s].against.push_back(t);
                    sides[s].alone = sides[t].alone = false;
                } else {
                    meets_beside(sides[s], sides[t]);
                    meets_beside(sides[t], sides[s]);
                }
            }
            if (sides[s].under_a_top)
                sides[s].alone = false;
        }
    }
    std::vector<char> apart(faces.size(), 0);
    for (const Side &side : sides)
        if (!side.alone)
            for (size_t f : side.faces)
                apart[f] = 1;

    // The faces pushed in. Along the normal of each it is exact; the skewed solids only fill the gaps that leaves at inside
    // corners, and never go deeper.
    std::vector<SweepFace> all = faces;
    append(all, tops);
    const std::vector<std::array<Vec3d, 3>> normals = corner_normals(all);
    const auto is_bent = [&](size_t f) {
        return std::any_of(normals[f].begin(), normals[f].end(), [&](const Vec3d &n) { return n.dot(all[f].normal) < 1. - 1e-6; });
    };
    const auto add_swept = [&](size_t f, const AddSolid &add) {
        if (f < faces.size())
            add(prism(all[f], -skin, depth_of(all[f])));
        if (is_bent(f))
            for (const ConvexSolid &solid : skewed_prism(all[f], normals[f], depth_of(all[f])))
                add(solid);
    };
    std::vector<Polygons> swept = sections(all.size(), [&](size_t f, const AddSolid &add) {
        if (f >= faces.size() || !apart[f])
            add_swept(f, add);
    }, heights, m_cancel);
    // The faces pushed out: paint narrower than a line is told by its width along the outline, however shallow the pocket is.
    const std::vector<Polygons> outside = sections(faces.size(), [&](size_t f, const AddSolid &add) {
        add(prism(faces[f], -line_mm, 0.));
        // Around an outside corner they fan out.
        if (is_bent(f))
            for (const ConvexSolid &solid : skewed_prism(faces[f], normals[f], -line_mm))
                add(solid);
    }, heights, m_cancel);
    const std::vector<Polygons> guards  = sections(faces.size(), [&](size_t f, const AddSolid &add) {
        if (const double to = depth_of(faces[f]) + behind(faces[f]); !apart[f] && to > front)
            add(prism(faces[f], front, to));
    }, heights, m_cancel);
    // Next to the edges of the painted area: where the face ends is told a little below the surface, the wall is as deep as the pocket.
    // Under the end of a slope, in layers below the painted face itself, there is no air in front: there the wall counts from the surface on.
    std::vector<Polygons> collars, whole_collars, near_collars;
    collars.resize(size_t(count));
    whole_collars.resize(size_t(count));
    near_collars.resize(size_t(count));
    if (m_keep_wall) {
        const std::vector<SweepEdge> edges = open_edges(faces);
        const auto                   to    = [&](const SweepEdge &edge) { return std::max(depths[size_t(edge.slot)], front + 0.5); };
        collars       = sections(edges.size(), [&](size_t e, const AddSolid &add) { add(collar(edges[e], beyond, front, to(edges[e]))); }, heights, m_cancel);
        near_collars  = sections(edges.size(), [&](size_t e, const AddSolid &add) { add(collar(edges[e], NEAR_END, NEAR_FACE + shifted, to(edges[e]))); }, heights, m_cancel);
        whole_collars = sections(edges.size(), [&](size_t e, const AddSolid &add) { add(collar(edges[e], beyond, -line_mm, to(edges[e]) + 0.05)); }, heights, m_cancel);
    }

    // The part as the strokes before this one left it.
    std::vector<ExPolygons> parts;
    parts.resize(size_t(count));
    // Pockets in level tops keep their walls. Without them the paint on both sides of an edge takes the edge away.
    const auto tops_around = [&](int k) {
        return taken(m_level_cuts, size_t(first + k), [this, stroke](int owner) { return m_keep_wall || owner != stroke; });
    };
    tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
        for (int k = range.begin(); k < range.end(); ++k)
            if (is_layer(k)) {
                m_cancel();
                Polygons gone = tops_around(k);
                polygons_append(gone, taken(m_slope_cuts, size_t(first + k), any_stroke));
                parts[size_t(k)] = gone.empty() ? outlines[size_t(k)] : diff_ex(outlines[size_t(k)], gone);
            }
    });
    const auto air_behind = [&](const Polygons &guard, int k) {
        return opening_ex(diff_ex(union_ex(guard), to_polygons(parts[size_t(k)])), scaled<float>(0.49 * slot));
    };

    std::vector<double> kept(size_t(count), 0.), asked(size_t(count), 0.), shut(size_t(count), 0.);
    // The material between the pockets of two sides: nothing that is left over there may go with one of them.
    std::vector<Polygons> between;
    between.resize(size_t(count));
    for (Side &side : sides) {
        if (side.alone)
            continue;
        side.pocket = sections(side.faces.size(), [&](size_t f, const AddSolid &add) { add_swept(side.faces[f], add); }, heights, m_cancel);
        // The air behind a side is told for it alone: the one behind the other side of a sharp edge lies right in front of it.
        const std::vector<Polygons> guard = sections(side.faces.size(), [&](size_t f, const AddSolid &add) {
            const SweepFace &face = faces[side.faces[f]];
            if (const double to = depth_of(face) + behind(face); to > front)
                add(prism(face, front, to));
        }, heights, m_cancel);
        // Nor does the air right in front of a painted face around a blunt edge count: that face moves in as well.
        const std::vector<Polygons> beside = sections(side.beside.size(), [&](size_t b, const AddSolid &add) {
            const SweepFace &face = faces[side.beside[b]];
            add(prism(face, -std::max(0., -face.normal.dot(side.normal)) * deepest - 0.1, 0.02));
        }, heights, m_cancel);
        std::vector<ExPolygons> beyond_it;
        beyond_it.resize(size_t(count));
        tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
            for (int k = range.begin(); k < range.end(); ++k)
                if (!guard[size_t(k)].empty())
                    beyond_it[size_t(k)] = air_behind(beside[size_t(k)].empty() ? guard[size_t(k)] : diff(guard[size_t(k)], beside[size_t(k)]), k);
        });
        // What the pocket needs for itself, from the surface on, and the air in front: a pocket on the far side of a gap is no matter.
        const std::vector<Polygons> needs = sections(side.faces.size(), [&](size_t f, const AddSolid &add) {
            const SweepFace &face = faces[side.faces[f]];
            add(prism(face, 0., depth_of(face) + behind(face)));
        }, heights, m_cancel);
        const std::vector<Polygons> ahead = sections(side.faces.size(), [&](size_t f, const AddSolid &add) {
            add(prism(faces[side.faces[f]], -wall_mm - 0.05, 0.));
        }, heights, m_cancel);
        // The pockets of the earlier sides in a layer.
        const auto earlier = [&](int k) {
            Polygons out;
            if (k < 0 || k >= count)
                return out;
            for (size_t t : side.against)
                polygons_append(out, sides[t].pocket[size_t(k)]);
            if (side.under_a_top && is_layer(k))
                polygons_append(out, taken(m_level_cuts, size_t(first + k), [stroke](int owner) { return owner == stroke; }));
            return out;
        };
        std::vector<Polygons> left = side.pocket;
        tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
            for (int k = range.begin(); k < range.end(); ++k) {
                if (!is_layer(k) || side.pocket[size_t(k)].empty())
                    continue;
                m_cancel();
                Polygons keep;
                if (const Polygons theirs = earlier(k); !theirs.empty()) {
                    ExPolygons zone = diff_ex(offset_ex(needs[size_t(k)], float(wall)), ahead[size_t(k)]);
                    append(zone, union_ex(needs[size_t(k)]));
                    keep = offset(opening_ex(intersection_ex(union_ex(zone), theirs), NOISE), float(wall));
                }
                for (int n = -MIN_FLOOR_LAYERS; n <= MIN_FLOOR_LAYERS; ++n) {
                    if (n != 0)
                        polygons_append(keep, earlier(k + n));
                    if (k + n >= 0 && k + n < count)
                        polygons_append(keep, n == 0 ? offset(beyond_it[size_t(k)], float(wall)) : to_polygons(beyond_it[size_t(k + n)]));
                }
                if (keep.empty())
                    continue;
                const ExPolygons &outline = outlines[size_t(k)];
                const ExPolygons  rest    = still_open(diff_ex(side.pocket[size_t(k)], keep), union_ex(side.pocket[size_t(k)]), ahead[size_t(k)]);
                const double      lost    = sum_area(intersection_ex(side.pocket[size_t(k)], outline)) - sum_area(intersection_ex(rest, outline));
                kept[size_t(k)] += lost;
                asked[size_t(k)] += lost;
                left[size_t(k)] = to_polygons(rest);
                polygons_append(between[size_t(k)], to_polygons(intersection_ex(offset_ex(rest, float(wall)), keep)));
            }
        });
        side.pocket = std::move(left);
        for (size_t k = 0; k < size_t(count); ++k)
            polygons_append(swept[k], side.pocket[k]);
    }

    // The air behind the faces, and the air beside the painted area where the face ends: the pocket stays away from both.
    struct Air
    {
        ExPolygons behind, beside;
        ExPolygons whole_beside; // from the surface on: what may not be cut in the layers above and below
        Polygons   pockets; // in level tops: they keep their walls
        Polygons   own;     // those of them that belong to this stroke
    };
    std::vector<Air> air;
    air.resize(size_t(count));
    tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
        for (int k = range.begin(); k < range.end(); ++k) {
            m_cancel();
            Air &here = air[size_t(k)];
            if (is_layer(k)) {
                here.pockets = tops_around(k);
                if (m_keep_wall)
                    here.own = taken(m_level_cuts, size_t(first + k), [stroke](int owner) { return owner == stroke; });
            }
            if (guards[size_t(k)].empty() && collars[size_t(k)].empty())
                continue;
            here.behind = air_behind(guards[size_t(k)], k);
            here.beside = opening_ex(diff_ex(union_ex(collars[size_t(k)]), to_polygons(parts[size_t(k)])), scaled<float>(0.1));
            if (!here.beside.empty())
                here.whole_beside = intersection_ex(union_ex(whole_collars[size_t(k)]), offset_ex(here.beside, scaled<float>(front + 0.05)));
        }
    });

    out.first = size_t(std::max(0, first));
    out.cuts.resize(m_num_layers > out.first ? std::min(size_t(count), m_num_layers - out.first) : 0);
    std::vector<double> volume(size_t(count), 0.);
    std::vector<char>   split(size_t(count), 0);
    // The separate pieces of a layer, without crumbs.
    const auto          pieces = [](ExPolygons all, float half) {
        all = opened(all, 0.5f * half);
        all.erase(std::remove_if(all.begin(), all.end(), [half](const ExPolygon &e) { return e.area() < 4. * half * half; }), all.end());
        return all;
    };
    // Nothing narrower than a line, together with the air in front.
    const auto wide = [crumb](const ExPolygons &area, const Polygons &in_front, float half) {
        if (area.empty())
            return area;
        Polygons all_of_it = to_polygons(area);
        polygons_append(all_of_it, in_front);
        return opened(intersection_ex(opened(closed(union_ex(all_of_it), TOL), half), area), crumb);
    };
    // What a layer loses, before it is known which pieces of that are open to the air through the layers next to it.
    struct Stage
    {
        ExPolygons        cut;
        Polygons          in_front, thick, walls;
        Polygons          before_it; // what earlier pockets took
        ExPolygons        shut;      // pieces with no way out within the layer
        std::vector<char> thin;      // of those: closed off to leave the part thick enough
    };
    std::vector<Stage> stages;
    stages.resize(size_t(count));
    tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
        for (int k = range.begin(); k < range.end(); ++k) {
            if (!is_layer(k) || swept[size_t(k)].empty())
                continue;
            m_cancel();
            Stage            &stage   = stages[size_t(k)];
            const size_t      i       = size_t(first + k);
            const ExPolygons &outline = outlines[size_t(k)];
            const float       smooth  = scaled<float>(SMOOTHING_MM);
            // Paint edges are smoothed as on level tops. That must not wear away a pocket that is not deep, so the air in front
            // counts as part of it.
            Polygons with_front = swept[size_t(k)];
            polygons_append(with_front, outside[size_t(k)]);
            const ExPolygons whole      = closed(union_ex(with_front), smooth);
            const ExPolygons wanted     = intersection_ex(intersection_ex(opened(whole, smooth), closed(union_ex(swept[size_t(k)]), smooth)), outline);
            const Polygons   in_front   = to_polygons(diff_ex(whole, outline));
            asked[size_t(k)] += sum_area(wanted);

            Polygons thick, walls, own;
            for (int n = -MIN_FLOOR_LAYERS; n <= MIN_FLOOR_LAYERS; ++n) {
                if (k + n < 0 || k + n >= count)
                    continue;
                const Air &other = air[size_t(k + n)];
                polygons_append(thick, n == 0 ? offset(other.behind, float(wall)) : to_polygons(other.behind));
                polygons_append(thick, n == 0 ? offset(other.pockets, float(wall)) : other.pockets);
                polygons_append(own, n == 0 ? offset(other.own, float(wall)) : other.own);
                polygons_append(walls, n == 0 ? offset(other.beside, float(wall)) : to_polygons(other.whole_beside));
            }
            if (!near_collars[size_t(k)].empty()) {
                const Polygons face    = outside[size_t(k)].empty() ? Polygons() : offset(intersection(in_front, outside[size_t(k)]), 4.f * TOL);
                ExPolygons     covered = wanted;
                if (!face.empty())
                    covered.erase(std::remove_if(covered.begin(), covered.end(), [&face](const ExPolygon &piece) { return !intersection_ex(ExPolygons{ piece }, face).empty(); }), covered.end());
                if (!covered.empty())
                    // Where the face goes on without paint there is only the air above it.
                    if (const ExPolygons below = opening_ex(diff_ex(union_ex(near_collars[size_t(k)]), to_polygons(parts[size_t(k)])), scaled<float>(0.01)); !below.empty()) {
                        ExPolygons beside = opening_ex(diff_ex(union_ex(whole_collars[size_t(k)]), to_polygons(parts[size_t(k)])), scaled<float>(0.1));
                        beside.erase(std::remove_if(beside.begin(), beside.end(), [&below](const ExPolygon &air) { return intersection_ex(ExPolygons{ air }, below).empty(); }), beside.end());
                        polygons_append(walls, to_polygons(intersection_ex(offset_ex(beside, float(wall)), covered)));
                    }
            }
            ExPolygons cut = walls.empty() ? wanted : diff_ex(wanted, walls);
            // The wall and the floor of the pocket in the top of this very stroke are an edge wall too: no reason to go less deep.
            if (!own.empty())
                cut = diff_ex(cut, own);
            if (!thick.empty()) {
                const double before = sum_area(cut);
                cut                 = diff_ex(cut, thick);
                kept[size_t(k)] += before - sum_area(cut);
            }
            const float half = 0.5f * float(line_width(i));
            cut = wide(cut, in_front, half);
            if (cut.size() > 1 && !(between[size_t(k)].empty() && thick.empty())) {
                // What was taken off a pocket can leave pieces of it, nearer to each other than two lines.
                std::sort(cut.begin(), cut.end(), [](const ExPolygon &a, const ExPolygon &b) { return a.area() > b.area(); });
                const double before = sum_area(cut);
                ExPolygons   pieces_apart;
                for (const ExPolygon &piece : cut) {
                    const Polygons away = pieces_apart.empty() ? Polygons() : offset(pieces_apart, float(wall));
                    append(pieces_apart, away.empty() ? ExPolygons{ piece } : diff_ex(ExPolygons{ piece }, away));
                    polygons_append(between[size_t(k)], away);
                }
                cut = wide(pieces_apart, in_front, half);
                kept[size_t(k)] += before - sum_area(cut);
            }
            stage.before_it = taken(m_level_cuts, i, any_stroke);
            polygons_append(stage.before_it, taken(m_slope_cuts, i, any_stroke));
            if (!cut.empty() && !(between[size_t(k)].empty() && thick.empty() && walls.empty())) {
                // The air in front, a little into the pockets that open to it.
                Polygons way_out = in_front;
                polygons_append(way_out, stage.before_it);
                way_out                 = offset(union_(way_out), 4.f * TOL);
                const ExPolygons before = cut;
                cut                     = still_open(std::move(cut), wanted, way_out);
                if (cut.size() < before.size()) {
                    // At the foot of a slope the edge wall alone can close off a piece. That is no sign of a thin part.
                    Polygons others = thick;
                    polygons_append(others, between[size_t(k)]);
                    for (const ExPolygon &piece : before)
                        if (intersection_ex(ExPolygons{ piece }, cut).empty()) {
                            stage.shut.push_back(piece);
                            stage.thin.push_back(!others.empty() && !intersection_ex(offset_ex(piece, half), others).empty());
                        }
                }
            }
            stage.cut      = std::move(cut);
            stage.in_front = in_front;
            stage.thick    = std::move(thick);
            stage.walls    = std::move(walls);
        }
    });

    // A pocket in a slope is open to the air above it as well, and one in an underside to the air below: a piece that is walled in within
    // its layer is a hole in the part only if no such way leads out of it.
    if (std::any_of(stages.begin(), stages.end(), [](const Stage &stage) { return !stage.shut.empty(); })) {
        struct Piece
        {
            const ExPolygon *area;
            BoundingBox      box;
            bool             open;
        };
        std::vector<std::vector<Piece>> pieces_of;
        pieces_of.resize(size_t(count));
        const auto half_at = [this, first](int k) { return 0.5f * float(line_width(size_t(first + k))); };
        tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
            for (int k = range.begin(); k < range.end(); ++k) {
                const Stage &stage = stages[size_t(k)];
                if (stage.cut.empty() && stage.shut.empty())
                    continue;
                m_cancel();
                Polygons way_out = stage.in_front;
                polygons_append(way_out, stage.before_it);
                way_out            = offset(union_(way_out), 4.f * TOL);
                const auto is_bare = [&](const ExPolygons &piece, int next) {
                    return first + next >= int(m_num_layers) ||
                           (next >= 0 && next < count && is_layer(next) && !opening_ex(diff_ex(piece, parts[size_t(next)]), half_at(k)).empty());
                };
                for (const ExPolygons *some : { &stage.cut, &stage.shut })
                    for (const ExPolygon &area : *some) {
                        const ExPolygons piece{ area };
                        pieces_of[size_t(k)].push_back({ &area, get_extents(area),
                                                         (some == &stage.cut && !intersection_ex(piece, way_out).empty()) || is_bare(piece, k + 1) || is_bare(piece, k - 1) });
                    }
            }
        });
        std::vector<std::pair<int, size_t>> todo;
        for (int k = 0; k < count; ++k)
            for (size_t p = 0; p < pieces_of[size_t(k)].size(); ++p)
                if (pieces_of[size_t(k)][p].open)
                    todo.emplace_back(k, p);
        while (!todo.empty()) {
            m_cancel();
            const auto [k, p] = todo.back();
            todo.pop_back();
            const Piece from = pieces_of[size_t(k)][p];
            for (int next : { k - 1, k + 1 })
                if (next >= 0 && next < count)
                    for (size_t q = 0; q < pieces_of[size_t(next)].size(); ++q)
                        if (Piece &to = pieces_of[size_t(next)][q]; !to.open && to.box.overlap(from.box) &&
                                                                    !opening_ex(intersection_ex(ExPolygons{ *from.area }, ExPolygons{ *to.area }), half_at(k)).empty()) {
                            to.open = true;
                            todo.emplace_back(next, q);
                        }
        }
        for (int k = 0; k < count; ++k) {
            Stage       &stage = stages[size_t(k)];
            const size_t had   = stage.cut.size();
            for (size_t p = 0; p < stage.shut.size(); ++p)
                if (pieces_of[size_t(k)][had + p].open)
                    stage.cut.push_back(stage.shut[p]);
                else
                    (stage.thin[p] ? kept : shut)[size_t(k)] += stage.shut[p].area();
        }
    }

    tbb::parallel_for(tbb::blocked_range<int>(0, count, 1), [&](const tbb::blocked_range<int> &range) {
        for (int k = range.begin(); k < range.end(); ++k) {
            Stage &stage = stages[size_t(k)];
            if (stage.cut.empty())
                continue;
            m_cancel();
            const size_t      i         = size_t(first + k);
            const ExPolygons &outline   = outlines[size_t(k)];
            const double      mm        = m_object.get_layer(int(i))->height;
            const float       half      = 0.5f * float(line_width(i));
            const Polygons   &in_front  = stage.in_front, &thick = stage.thick, &before_it = stage.before_it;
            Polygons         &walls     = stage.walls;
            ExPolygons       &cut       = stage.cut;
            Polygons          gone      = before_it;
            // A strip narrower than a line that would be left beside the pocket goes with it.
            polygons_append(gone, to_polygons(cut));
            const ExPolygons rest   = diff_ex(outline, gone);
            ExPolygons       strips = intersection_ex(diff_ex(rest, opened(rest, half)), offset_ex(cut, 2.f * half));
            if (!strips.empty())
                // Not what the model itself has that is so thin. (What opening takes off its corners is no such thing.)
                strips = diff_ex(strips, opened(diff_ex(outline, opened(outline, half)), 4.f * TOL));
            if (!strips.empty() && !(thick.empty() && walls.empty())) {
                polygons_append(walls, thick);
                strips = diff_ex(strips, walls);
            }
            if (!strips.empty() && !between[size_t(k)].empty())
                strips = diff_ex(strips, between[size_t(k)]);
            if (!strips.empty()) {
                append(strips, cut);
                cut = closed(strips, TOL);
            }
            // Pockets around an edge that is not painted, a chamfer say, can meet behind it. What they would cut off stays, and so does
            // what holds it. Where the part ends above the cut, its top only goes down: hills on a painted top become islands.
            if (const size_t above = size_t(layer_at(m_slice_z[i] + 1.5 * depth)) + 2; above < m_num_layers && int(above) <= last) {
                Polygons         gone_there = to_polygons(intersection_ex(cut, outlines[above - size_t(first)]));
                const ExPolygons was        = pieces(diff_ex(outline, before_it), half);
                polygons_append(gone_there, before_it);
                ExPolygons       now        = pieces(diff_ex(outline, gone_there), half);
                if (now.size() > was.size()) {
                    // Not what is cut away itself, nor what ends below that height.
                    Polygons all_gone = before_it;
                    polygons_append(all_gone, to_polygons(cut));
                    const ExPolygons stays = diff_ex(intersection_ex(outline, outlines[above - size_t(first)]), all_gone);
                    now.erase(std::remove_if(now.begin(), now.end(), [&stays, half](const ExPolygon &piece) {
                        return sum_area(intersection_ex(ExPolygons{ piece }, stays)) < 4. * half * half;
                    }), now.end());
                }
                if (now.size() > was.size()) {
                    // The largest piece of each is the part itself.
                    std::sort(now.begin(), now.end(), [](const ExPolygon &a, const ExPolygon &b) { return a.area() > b.area(); });
                    now.erase(now.begin(), now.begin() + std::max<ptrdiff_t>(1, ptrdiff_t(was.size())));
                    const double before = sum_area(cut);
                    cut                 = wide(diff_ex(cut, offset(now, scaled<float>(depth) + float(wall))), in_front, half);
                    kept[size_t(k)] += before - sum_area(cut);
                    split[size_t(k)] = 1;
                    if (cut.empty())
                        continue;
                }
            }
            volume[size_t(k)] = sum_area(cut) * mm;
            // A little into the air in front, so no specks stay where the edge of the cut runs along the outline.
            Polygons beyond_outline = to_polygons(intersection_ex(offset_ex(cut, 2.f * TOL), in_front));
            polygons_append(beyond_outline, to_polygons(cut));
            cut = closed(union_ex(beyond_outline), TOL);
            // Nor pinholes beside it, or hanging on it by a point.
            cut = opening_ex(cut, scaled<float>(0.005));
            cut.erase(std::remove_if(cut.begin(), cut.end(), [crumb](const ExPolygon &e) { return offset_ex(e, -crumb).empty(); }), cut.end());
            // Nor crumbs of the part.
            if (ExPolygons left = diff_ex(outline, cut); left.size() > 1) {
                left.erase(std::remove_if(left.begin(), left.end(), [](const ExPolygon &e) { return !offset_ex(e, -TOL).empty(); }), left.end());
                if (!left.empty()) {
                    append(left, cut);
                    cut = union_ex(left);
                }
            }
            out.cuts[i - out.first] = std::move(cut);
        }
    });
    // Nothing may stay hanging in the air because all it stood on went. The guards see to that; this is for what they miss.
    const auto what_stays = [&](int k) {
        const ExPolygons &cut = out.cuts[size_t(first + k) - out.first];
        return cut.empty() ? parts[size_t(k)] : diff_ex(parts[size_t(k)], cut);
    };
    ExPolygons above;
    int        above_k = -1;
    for (int k = count - 1; k-- > 0;) {
        if (!is_layer(k) || !is_layer(k + 1) || out.cuts[size_t(first + k) - out.first].empty())
            continue;
        m_cancel();
        if (above_k != k + 1)
            above = what_stays(k + 1);
        ExPolygons      &cut   = out.cuts[size_t(first + k) - out.first];
        ExPolygons       stays = what_stays(k);
        const float      half  = 0.5f * float(line_width(size_t(first + k)));
        ExPolygons       hanging;
        for (const ExPolygon &piece : above)
            if (intersection_ex(ExPolygons{ piece }, stays).empty() && !offset_ex(piece, -half).empty() &&
                !intersection_ex(ExPolygons{ piece }, parts[size_t(k)]).empty())
                hanging.push_back(piece);
        if (!hanging.empty()) {
            BOOST_LOG_TRIVIAL(debug) << "Painted insets: the pocket in layer " << first + k << " would have left " << hanging.size()
                                     << " pieces above it without support, held back";
            const double before = sum_area(cut);
            cut                 = opened(diff_ex(cut, offset(hanging, 0.1f * half)), crumb);
            const double less   = before - sum_area(cut);
            kept[size_t(k)] += less;
            volume[size_t(k)] = std::max(0., volume[size_t(k)] - less * m_object.get_layer(first + k)->height);
            split[size_t(k)]  = 1;
            stays             = what_stays(k);
        }
        above   = std::move(stays);
        above_k = k;
    }
    for (int k = 0; k < count; ++k)
        if (is_layer(k)) {
            const double mm = m_object.get_layer(first + k)->height * SCALING_FACTOR * SCALING_FACTOR;
            out.volume += volume[size_t(k)] * SCALING_FACTOR * SCALING_FACTOR;
            out.asked += asked[size_t(k)] * mm;
            out.kept += kept[size_t(k)] * mm;
            out.shut += shut[size_t(k)] * mm;
            out.split |= split[size_t(k)] != 0;
        }
    return out;
}

void Cutter::join_cuts(size_t i, double tolerance)
{
    if (tolerance <= 0.) {
        cuts[i] = union_(cuts[i]);
        return;
    }
    // Where a pocket ends at the outline of the part its edge goes a little into the air, so no hair of the part stays there when
    // the edge moves.
    const ExPolygons cut  = union_ex(cuts[i]);
    const ExPolygons rest = diff_ex(outline_of(i), cut);
    cuts[i]               = to_polygons(expolygons_simplify(diff_ex(offset_ex(cut, 2.f * TOL), rest), scaled<double>(tolerance)));
}

Polygons Cutter::cut_with_foot(size_t i, const ExPolygons &whole, double foot)
{
    Polygons out = to_polygons(intersection_ex(offset_ex(cuts[i], scaled<float>(foot) + 2.f * TOL), diff_ex(whole, outline_of(i))));
    append(out, cuts[i]);
    return out;
}

std::set<int> Cutter::slope_strokes_with_wells() const
{
    std::set<int> out;
    std::vector<size_t> regions;
    for (size_t r = 0; r < m_object.num_printing_regions(); ++r)
        if (m_object.printing_region(r).config().resin_well_mode.value != ResinWellMode::Off)
            regions.push_back(r);
    if (regions.empty())
        return out;
    for (const auto &[layer, pockets] : m_slope_cuts) {
        if (std::all_of(pockets.begin(), pockets.end(), [&out](const Taken &pocket) { return out.count(pocket.stroke) > 0; }))
            continue;
        m_cancel();
        for (size_t r : regions) {
            const ExPolygons         slices = to_expolygons(m_object.get_layer(int(layer))->get_region(int(r))->slices.surfaces);
            const ResinWells::Nearby nearby(slices);
            for (const Taken &pocket : pockets)
                if (out.count(pocket.stroke) == 0)
                    // Not where the region only touches the pocket.
                    if (const Polygons around = nearby.around(pocket.box); !around.empty() && !opening_ex(intersection_ex(pocket.area, around), TOL).empty())
                        out.insert(pocket.stroke);
        }
    }
    return out;
}

void Cutter::cut_slopes()
{
    std::map<int, std::vector<size_t>> strokes;
    for (size_t p = 0; p < m_patches.size(); ++p)
        if (m_patches[p].facing != Facing::Underside)
            strokes[m_patches[p].stroke].push_back(p);
    // In the order they were found.
    std::vector<std::pair<int, std::vector<size_t>>> ordered(strokes.begin(), strokes.end());
    std::sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) { return a.second.front() < b.second.front(); });

    for (const auto &[stroke, members] : ordered) {
        std::vector<SweepFace> faces, tops;
        size_t                 owner = m_patches.size();
        for (size_t p : members)
            if (const Patch &patch = m_patches[p]; patch.facing == Facing::Slope && !patch.speck) {
                append(faces, patch.faces);
                owner = std::min(owner, p);
                outcomes[p].area = patch.area;
            }
        if (faces.empty())
            continue;
        m_cancel();
        // The level cap of a dome is too narrow for a pocket of its own: it goes down with the slope around it.
        std::map<int, double> steepest;
        for (const SweepFace &face : faces)
            for (int id : face.id) {
                const auto [it, added] = steepest.try_emplace(id, face.normal.z());
                it->second             = std::min(it->second, face.normal.z());
            }
        for (size_t p : members) {
            const Patch &patch = m_patches[p];
            if (patch.facing != Facing::Level)
                continue;
            if (outcomes[p].made) {
                if (!m_keep_wall && outcomes[p].full())
                    append(tops, patch.faces);
                continue;
            }
            if (outcomes[p].reason != Outcome::Reason::TooNarrow && !patch.speck)
                continue;
            double steep = 2.;
            for (const SweepFace &face : patch.faces)
                for (int id : face.id)
                    if (const auto it = steepest.find(id); it != steepest.end())
                        steep = std::min(steep, it->second);
            if (steep > std::cos(Geometry::deg2rad(35.)) && steep < 2.) {
                append(faces, patch.faces);
                outcomes[p] = Outcome();
            }
        }

        const Patch &patch   = m_patches[owner];
        Outcome     &outcome = outcomes[owner];
        double       widest  = 0.;
        for (const LayerRegion *layerm : m_object.get_layer(int(m_num_layers) - 1)->regions())
            widest = std::max(widest, double(layerm->flow(frExternalPerimeter).width()));
        if (!holds_spot(faces, widest)) {
            outcome.reason = Outcome::Reason::TooNarrow;
            continue;
        }
        faces = this->visible(faces, patch.volume);
        if (faces.empty() || !holds_spot(faces, widest)) {
            outcome.reason = Outcome::Reason::Covered;
            continue;
        }

        // How deep each slot of the stroke goes, and whether it is on a slope of it.
        Depths                          asked;
        std::array<bool, MAX_SLOTS + 1> painted{};
        for (int slot = 0; slot <= MAX_SLOTS; ++slot)
            asked[size_t(slot)] = depth_of_slot(m_config, slot);
        double deepest = 0.;
        for (const SweepFace &face : faces) {
            painted[size_t(face.slot)] = true;
            deepest                    = std::max(deepest, asked[size_t(face.slot)]);
        }
        const DepthChoice::Slope *known = nullptr;
        if (decided != nullptr)
            if (const auto it = decided->slopes.find(stroke); it != decided->slopes.end())
                known = &it->second;
        if (known != nullptr && !known->outcome.made) {
            outcome.reason = known->outcome.reason;
            continue;
        }
        Depths       used  = known != nullptr ? known->depths : asked;
        Sweep        best  = this->sweep(faces, tops, stroke, used);
        const auto   fits  = [](const Sweep &sweep) { return !sweep.split && sweep.kept <= 0.01 * sweep.asked; };
        if (known != nullptr) {
            if (known->outcome.shallower)
                outcome.add_shallow(known->outcome.shallow_min, known->outcome.shallow_max);
            outcome.trimmed = known->outcome.trimmed || !fits(best);
        } else if (!fits(best)) {
            // As deep as it can be everywhere, in steps of 0.05 mm.
            constexpr double STEP = 0.05;
            Sweep            shallow;
            Depths           depths = asked;
            // The greatest depth, in steps, at which `change` still leaves the part thick enough.
            const auto deepest_fit = [&](int good, int bad, const std::function<void(Depths &, double)> &change) {
                while (bad - good > 1) {
                    const int middle = (good + bad) / 2;
                    Depths    tried  = depths;
                    change(tried, middle * STEP);
                    Sweep trial = this->sweep(faces, tops, stroke, tried);
                    if (trial.volume > 0. && fits(trial)) {
                        good    = middle;
                        shallow = std::move(trial);
                    } else
                        bad = middle;
                }
                return good * STEP;
            };
            const auto steps = [&](double mm) { return int(std::ceil(mm / STEP - 1e-6)); };
            // First no slot deeper than all of them can be.
            const double common = deepest_fit(0, steps(deepest), [&asked](Depths &tried, double mm) {
                for (size_t slot = 0; slot < tried.size(); ++slot)
                    tried[slot] = std::min(asked[slot], mm);
            });
            if (shallow.volume > 0.) {
                std::vector<size_t> held;
                for (size_t slot = 0; slot < depths.size(); ++slot) {
                    depths[slot] = std::min(asked[slot], common);
                    if (painted[slot] && asked[slot] > common + EPSILON)
                        held.push_back(slot);
                }
                // Then each one as deep as it can be beside the others: only one of them may be where the part is thin. There one step
                // more is too much already, which takes one try to tell and not a search.
                const auto fits_at = [&](size_t slot, double mm) {
                    Depths tried = depths;
                    tried[slot]  = std::min(asked[slot], mm);
                    Sweep trial  = this->sweep(faces, tops, stroke, tried);
                    if (trial.volume <= 0. || !fits(trial))
                        return false;
                    depths  = tried;
                    shallow = std::move(trial);
                    return true;
                };
                if (held.size() > 1)
                    for (size_t slot : held)
                        if (const int next = steps(common) + 1, all = steps(asked[slot]); fits_at(slot, next * STEP) && next < all && !fits_at(slot, asked[slot]))
                            depths[slot] = deepest_fit(next, all, [slot](Depths &some, double mm) { some[slot] = mm; });
                best = std::move(shallow);
                used = depths;
                for (size_t slot : held)
                    if (depths[slot] < asked[slot] - EPSILON)
                        outcome.add_shallow(depths[slot], depths[slot]);
            } else
                // Not possible everywhere at any depth: sunk where the part is thick enough.
                outcome.trimmed = best.volume > 0.;
        }
        if (best.volume <= 0.) {
            outcome.reason        = best.kept > 0. ? Outcome::Reason::TooThin : Outcome::Reason::TooNarrow;
            choice.slopes[stroke] = { used, outcome };
            continue;
        }
        outcome.made = true;
        // A little of it at the foot of a slope is how the wall looks there. More than that is missed.
        outcome.trimmed |= best.shut > 0.1 * best.asked;
        choice.slopes[stroke] = { used, outcome };
        if (written != nullptr) {
            SlopePocket pocket{ patch.volume, stroke, faces, tops, used };
            pocket.held_back = best.kept > 0.;
            if (m_keep_wall)
                for (size_t k = 0; k < best.cuts.size(); ++k)
                    if (!best.cuts[k].empty())
                        pocket.edge_wall = std::max(pocket.edge_wall, unscale<double>(edge_wall(best.first + k)));
            if (m_keep_wall) {
                std::map<coord_t, int> walls;
                for (size_t k = 0; k < best.cuts.size(); ++k)
                    if (!best.cuts[k].empty())
                        ++walls[edge_wall(best.first + k)];
                if (!walls.empty())
                    pocket.wall = unscale<double>(std::max_element(walls.begin(), walls.end(), [](const auto &a, const auto &b) { return a.second < b.second; })->first);
            }
            for (size_t k = 0; k < best.cuts.size(); ++k)
                if (!best.cuts[k].empty())
                    pocket.cuts[best.first + k] = best.cuts[k];
            written->slopes.push_back(std::move(pocket));
        }
        for (size_t k = 0; k < best.cuts.size(); ++k)
            if (!best.cuts[k].empty()) {
                const Polygons cut = to_polygons(best.cuts[k]);
                polygons_append(cuts[best.first + k], cut);
                add_taken(m_slope_cuts, best.first + k, stroke, cut);
            }
    }
}

void Cutter::cut_level_tops()
{
    // The lowest painted top.
    size_t                                  lowest = m_num_layers;
    std::vector<std::map<size_t, Polygons>> tops(m_patches.size());
    for (size_t p = 0; p < m_patches.size(); ++p)
        if (m_patches[p].facing == Facing::Level) {
            tops[p] = tops_by_layer(m_patches[p], m_slice_z);
            if (!tops[p].empty())
                lowest = std::min(lowest, tops[p].begin()->first);
        }
    if (lowest == m_num_layers)
        return;

    // The part of each painted layer that is open to the sky, and what stands above that layer.
    std::map<size_t, ExPolygons> exposed, covers;
    for (const std::map<size_t, Polygons> &patch_tops : tops)
        for (const auto &top : patch_tops)
            exposed[top.first];
    {
        ExPolygons cover;
        for (size_t i = m_num_layers; i-- > lowest;) {
            m_cancel();
            if (const auto it = exposed.find(i); it != exposed.end()) {
                covers[i]  = cover;
                it->second = cover.empty() ? outline_of(i) : opening_ex(diff_ex(outline_of(i), cover), TOL);
            }
            if (i > lowest && !(i + 1 < m_num_layers && outline_of(i) == outline_of(i + 1)))
                cover = expolygons_simplify(union_ex(cover, outline_of(i)), scaled<double>(0.002));
        }
    }

    std::vector<std::map<size_t, ExPolygons>> smooth(m_patches.size());
    for (size_t p = 0; p < m_patches.size(); ++p)
        for (const auto &[top, triangles] : tops[p]) {
            m_cancel();
            smooth[p][top] = smoothed(triangles);
        }

    // Where paint of two depths touches, smoothing each of them alone can make them overlap: the deeper one gets that strip.
    // There can be thousands of dabs in one area, so each looks only at what is around it.
    struct Painted
    {
        size_t             patch;
        double             depth;
        BoundingBox        box;
        ResinWells::Nearby area;
    };
    std::map<std::pair<int, size_t>, std::vector<Painted>> side_by_side; // by region and layer
    {
        std::map<int, std::set<int>> slots;
        for (const Patch &patch : m_patches)
            if (patch.facing == Facing::Level)
                slots[patch.region].insert(patch.slot);
        for (size_t p = 0; p < m_patches.size(); ++p)
            if (m_patches[p].facing == Facing::Level && slots[m_patches[p].region].size() > 1)
                for (const auto &[top, area] : smooth[p])
                    if (!area.empty())
                        side_by_side[{ m_patches[p].region, top }].push_back(
                            { p, depth_of_slot(m_config, m_patches[p].slot), get_extents(area), ResinWells::Nearby(area) });
    }
    const auto deeper_beside = [&](size_t p, size_t top) {
        Polygons   out;
        const auto it = side_by_side.find({ m_patches[p].region, top });
        if (it != side_by_side.end()) {
            const double      mine = depth_of_slot(m_config, m_patches[p].slot);
            const BoundingBox box  = get_extents(smooth[p][top]);
            for (const Painted &other : it->second)
                if ((other.depth > mine || (other.depth == mine && other.patch < p)) && other.box.overlap(box))
                    polygons_append(out, other.area.around(box));
        }
        return out;
    };

    // What is painted on a layer and in sight. Nothing at all for hair-thin paint.
    const auto seen_on = [&](size_t p, size_t top) -> std::optional<ExPolygons> {
        ExPolygons painted = smooth[p][top];
        if (const Polygons deeper = painted.empty() ? Polygons() : deeper_beside(p, top); !deeper.empty())
            painted = diff_ex(painted, deeper);
        if (painted.empty())
            return std::nullopt;
        // The brush leaves a corner every few hundredths of a mm.
        return opened(intersection_ex(expolygons_simplify(painted, scaled<double>(0.01)), exposed[top]), TOL);
    };

    std::vector<Pocket> pockets;
    for (size_t p = 0; p < m_patches.size(); ++p) {
        const Patch &patch = m_patches[p];
        if (tops[p].empty())
            continue;
        const Tilted *tilted = patch.tilted != nullptr && in_steps(*patch.tilted, m_slice_z) ? patch.tilted.get() : nullptr;
        // Where the top is a little off level, a layer can have a strip of the paint that is narrower than a line. It goes with the
        // pocket beside it, one layer down or up.
        std::map<size_t, ExPolygons> in_sight;
        std::set<size_t>             up;
        if (tilted != nullptr) {
            // Smoothed as one area. By layers a thin strip would go lost, and be a fin in the end.
            Polygons all;
            for (const auto &top : tops[p])
                polygons_append(all, top.second);
            const ExPolygons whole = smoothed(all);
            for (const auto &[top, triangles] : tops[p]) {
                ExPolygons painted = intersection_ex(expolygons_simplify(whole, scaled<double>(0.01)), offset_ex(union_ex(triangles), 2.f * TOL));
                if (const Polygons deeper = painted.empty() ? Polygons() : deeper_beside(p, top); !deeper.empty())
                    painted = diff_ex(painted, deeper);
                if (painted = opened(intersection_ex(painted, exposed[top]), NOISE); !painted.empty())
                    in_sight[top] = std::move(painted);
            }
            for (auto it = in_sight.rbegin(); it != in_sight.rend(); ++it) {
                const size_t top    = it->first;
                ExPolygons   strips = diff_ex(it->second, opened(it->second, 0.5f * float(line_width(top))));
                for (const size_t beside : { top - 1, top + 1 }) {
                    const auto other = in_sight.find(beside);
                    if (strips.empty() || other == in_sight.end() || other->second.empty())
                        continue;
                    const ExPolygons reach = offset_ex(other->second, 2.f * TOL);
                    ExPolygons       go;
                    for (const ExPolygon &strip : strips)
                        if (!intersection_ex(ExPolygons{ strip }, reach).empty())
                            go.push_back(strip);
                    if (go.empty())
                        continue;
                    it->second = diff_ex(it->second, go);
                    append(go, other->second);
                    other->second = closing_ex(go, TOL);
                    if (beside < top)
                        up.insert(beside);
                    break;
                }
            }
        }
        const double asked   = depth_of_slot(m_config, patch.slot);
        bool         visible = false;
        bool         wide    = false;
        Outcome     &outcome = outcomes[p];
        for (const auto &[top, triangles] : tops[p]) {
            m_cancel();
            std::optional<ExPolygons> seen;
            if (tilted == nullptr)
                seen = seen_on(p, top);
            else if (const auto it = in_sight.find(top); it != in_sight.end())
                seen = it->second;
            if (!seen) {
                // Hair-thin paint: too narrow, if it is in sight at all.
                visible |= !intersection_ex(union_ex(triangles), exposed[top]).empty();
                continue;
            }
            const ExPolygons painted = std::move(*seen);
            if (painted.empty())
                continue;
            visible          = true;
            const float half = 0.5f * float(line_width(top));

            std::vector<double> heights;
            for (size_t i = top + 1; i-- > 0;)
                heights.push_back(m_object.get_layer(int(i))->height);
            const int  wanted = round_depth(asked, heights).layers;
            // The pocket with its edge wall, nothing narrower than a line.
            const auto shape  = [&, top = top](int depth) { return opened(intersection_ex(painted, room_of(top, depth, tilted).walls), half); };
            const ExPolygons full = shape(1);
            if (sum_area(full) <= 0.)
                continue;
            wide = true;

            // Further down the part can be narrower, or hollow. The pocket follows that by as much as it is deep; what would cost more of
            // it is too deep.
            const auto too_narrow_below = [&, top = top](int d, const ExPolygons &candidate) {
                if (room_of(top, d, tilted).walls == room_of(top, 1, tilted).walls)
                    return false;
                double mm = 0.;
                for (int k = 0; k < d; ++k)
                    mm += heights[size_t(k)];
                return !opened(diff_ex(full, candidate), std::max(half, scaled<float>(0.5 * mm)) + TOL).empty();
            };

            // As deep as asked, or as deep as the part allows everywhere.
            int        depth = 0;
            ExPolygons area;
            const auto on_floor = [&, top = top](int d, const ExPolygons &candidate) { return opened(diff_ex(candidate, room_of(top, d, tilted).floor), half).empty(); };
            const DepthChoice::Level *known = nullptr;
            if (decided != nullptr)
                if (const auto it = decided->levels.find({ p, top }); it != decided->levels.end())
                    known = &it->second;
            DepthChoice::Level &chosen = choice.levels[{ p, top }];
            if (known != nullptr) {
                if (known->layers == 0)
                    continue;
                area = shape(known->layers);
                if (known->trimmed || !on_floor(known->layers, area)) {
                    area            = opened(intersection_ex(area, room_of(top, known->layers, tilted).floor), half);
                    outcome.trimmed = true;
                }
                if (area.empty())
                    continue;
                depth = known->layers;
            }
            for (int d = std::min(wanted, int(top) + 1 - MIN_FLOOR_LAYERS); d > 0 && depth == 0; --d) {
                ExPolygons candidate = shape(d);
                if (!candidate.empty() && on_floor(d, candidate) && !too_narrow_below(d, candidate)) {
                    depth = d;
                    area  = std::move(candidate);
                }
            }
            if (depth == 0) {
                // Some of it has nothing below at any depth: only the rest is sunk, where most of it can be.
                double best = 0.;
                for (int d = std::min(wanted, int(top) + 1 - MIN_FLOOR_LAYERS); d > 0; --d) {
                    ExPolygons   candidate = opened(intersection_ex(shape(d), room_of(top, d, tilted).floor), half);
                    const double size      = sum_area(candidate);
                    if (size > 1.01 * best) {
                        best  = size;
                        depth = d;
                        area  = std::move(candidate);
                    }
                }
                if (depth == 0)
                    continue;
                outcome.trimmed = chosen.trimmed = true;
            }
            chosen.layers = depth;
            double mm = 0.;
            for (int k = 0; k < depth; ++k)
                mm += heights[size_t(k)];
            if (depth < wanted)
                outcome.add_shallow(mm, mm);
            outcome.made = true;
            pockets.push_back({ p, top, { depth, mm }, std::move(area), depth < wanted, up.count(top) > 0 ? top + 1 : top, tilted });
        }
        if (!outcome.made && !patch.speck) {
            outcome.reason = !visible ? Outcome::Reason::Covered : !wide ? Outcome::Reason::TooNarrow : Outcome::Reason::TooThin;
            outcome.area   = patch.area;
        }
    }

    // A strip of the top narrower than a line, left between a pocket and the outside, another pocket or something that stands
    // there, goes with the pocket.
    std::map<size_t, Polygons> on_top;
    for (const Pocket &pocket : pockets)
        polygons_append(on_top[pocket.top], to_polygons(pocket.area));
    std::map<size_t, ExPolygons>         strips;
    std::map<size_t, ResinWells::Nearby> nearby;
    for (const auto &[top, areas] : on_top) {
        m_cancel();
        const ExPolygons rest = diff_ex(exposed[top], areas);
        strips[top]           = diff_ex(rest, opened(rest, 0.5f * float(line_width(top))));
        nearby[top]           = ResinWells::Nearby(strips[top]);
    }
    // Among a thousand pockets each has only few strips of its own.
    const auto strips_around = [](const ResinWells::Nearby &all, const ExPolygons &area, float line) {
        const ExPolygons reach = offset_ex(area, line);
        const Polygons   some  = all.around(get_extents(reach));
        return some.empty() ? ExPolygons() : intersection_ex(reach, some);
    };
    const auto take = [this](const Pocket &pocket, size_t layer, const Polygons &cut) {
        polygons_append(cuts[layer], cut);
        add_taken(m_level_cuts, layer, m_patches[pocket.patch].stroke, cut);
    };
    for (Pocket &pocket : pockets) {
        m_cancel();
        const float line        = float(line_width(pocket.top));
        const Room &room        = room_of(pocket.top, pocket.depth.layers, pocket.tilted);
        ExPolygons  near_strips = strips_around(nearby[pocket.top], pocket.area, line);
        if (!near_strips.empty())
            near_strips = intersection_ex(intersection_ex(near_strips, room.walls), room.floor);
        if (!near_strips.empty()) {
            append(near_strips, pocket.area);
            pocket.area = closed(near_strips, TOL);
        }
        // The same outline on every layer, so the walls are straight.
        const Polygons cut = to_polygons(pocket.area);
        for (size_t i = pocket.bottom(); i <= pocket.up_to; ++i)
            take(pocket, i, cut);
    }

    // Where the part gets wider below the painted top, by a chamfer say, the lower layers have strips of their own. They go
    // too, unless something that stays rests on them.
    std::vector<ExPolygons> bottoms(pockets.size());
    for (size_t k = 0; k < pockets.size(); ++k)
        bottoms[k] = pockets[k].area;
    std::vector<std::map<size_t, ExPolygons>> wider(written != nullptr ? pockets.size() : 0);
    for (size_t i = m_num_layers; i-- > lowest_bottom(pockets, m_num_layers);) {
        std::map<size_t, ExPolygons>             thin; // by the top of the pocket: what stands above that is no strip
        std::map<size_t, ResinWells::Nearby>     near_thin;
        ExPolygons                               resting;
        std::vector<std::pair<size_t, Polygons>> more;
        for (size_t k = 0; k < pockets.size(); ++k) {
            const Pocket &pocket = pockets[k];
            if (i >= pocket.top || i < pocket.bottom() || outline_of(i) == outline_of(pocket.top))
                continue;
            m_cancel();
            const float line       = float(line_width(i));
            const auto [it, added] = thin.try_emplace(pocket.top);
            if (added) {
                Polygons gone = cuts[i];
                polygons_append(gone, to_polygons(covers[pocket.top]));
                const ExPolygons rest = diff_ex(outline_of(i), gone);
                ExPolygons       wide = opened(rest, 0.5f * line);
                // The corners of a thin ring are a little wider than the ring: a dot of plastic each, not worth a stop.
                wide.erase(std::remove_if(wide.begin(), wide.end(), [line](const ExPolygon &e) { return e.area() < 4. * line * line; }), wide.end());
                it->second = diff_ex(rest, wide);
                if (resting.empty())
                    resting = diff_ex(outline_of(i + 1), cuts[i + 1]);
                it->second = opened(diff_ex(it->second, resting), TOL);
                near_thin[pocket.top] = ResinWells::Nearby(it->second);
            }
            const Room &room        = room_of(pocket.top, pocket.depth.layers, pocket.tilted);
            ExPolygons  near_strips = strips_around(near_thin[pocket.top], pocket.area, line);
            if (!near_strips.empty() && m_keep_wall)
                near_strips = intersection_ex(near_strips, room.walls);
            if (!near_strips.empty())
                near_strips = intersection_ex(near_strips, room.floor);
            if (near_strips.empty())
                continue;
            append(near_strips, pocket.area);
            near_strips = closed(near_strips, TOL);
            more.emplace_back(k, to_polygons(near_strips));
            if (written != nullptr)
                wider[k][i] = near_strips;
            if (i == pocket.bottom())
                bottoms[k] = std::move(near_strips);
        }
        for (const auto &[k, cut] : more)
            take(pockets[k], i, cut);
    }
    std::map<size_t, size_t> whole; // by patch: where its pocket is written down
    for (size_t k = 0; written != nullptr && k < pockets.size(); ++k) {
        const Pocket &pocket = pockets[k];
        const Patch  &patch  = m_patches[pocket.patch];
        LevelPocket   out;
        out.volume = patch.volume;
        out.slot   = patch.slot;
        out.bottom = pocket.bottom();
        out.top    = pocket.up_to;
        out.area   = pocket.area;
        out.wider  = std::move(wider[k]);
        // The painted face: the plane through its triangles.
        Vec3d  normal = Vec3d::Zero(), middle = Vec3d::Zero();
        double area   = 0.;
        for (const SweepFace &face : patch.faces) {
            const double size = (face.v[1] - face.v[0]).cross(face.v[2] - face.v[0]).norm();
            normal += size * face.normal;
            middle += size / 3. * (face.v[0] + face.v[1] + face.v[2]);
            area += size;
        }
        out.point  = middle / area;
        out.normal = normal.normalized();
        // Not one plane: level then, from the layer it is on.
        const bool bent = std::any_of(patch.faces.begin(), patch.faces.end(), [&out](const SweepFace &face) {
                return std::any_of(face.v.begin(), face.v.end(), [&out](const Vec3d &v) { return std::abs(out.normal.dot(v - out.point)) > 0.02; });
            });
        if (bent) {
            out.normal    = Vec3d::UnitZ();
            out.point.z() = m_object.get_layer(int(pocket.top))->print_z;
        }
        out.depth = pocket.held_back ? out.point.z() - m_object.get_layer(int(pocket.top))->print_z + pocket.depth.mm : depth_of_slot(m_config, patch.slot);
        // The steps of a tilted top are one pocket: its floor is as flat as the top.
        if (pocket.tilted != nullptr && !bent && !pocket.held_back) {
            if (const auto [it, added] = whole.try_emplace(pocket.patch, written->level.size()); !added) {
                LevelPocket &all = written->level[it->second];
                all.bottom       = std::min(all.bottom, out.bottom);
                all.top          = std::max(all.top, out.top);
                append(all.area, std::move(out.area));
                all.area = closing_ex(all.area, 2.f * TOL);
                for (auto &[i, strips] : out.wider) {
                    append(strips, all.wider[i]);
                    all.wider[i] = union_ex(strips);
                }
                continue;
            }
        }
        out.faces = patch.faces;
        written->level.push_back(std::move(out));
    }
    for (size_t k = 0; k < pockets.size(); ++k)
        floors.emplace_back(pockets[k].bottom() - 1, std::move(bottoms[k]));
}

void Cutter::write_layers()
{
    if (written == nullptr)
        return;
    written->layers.resize(m_num_layers);
    for (size_t i = 0; i < m_num_layers; ++i) {
        const Layer &layer = *m_object.get_layer(int(i));
        written->layers[i] = { layer.print_z - layer.height, double(m_slice_z[i]), layer.print_z, outline_of(i), union_(cuts[i]) };
    }
    written->trafo = m_object.trafo_centered();
}

} // namespace

std::vector<PaintedTop> painted_open_tops(const PrintObject &object, const std::function<void()> &cancel)
{
    const std::vector<float> slice_z = zs_from_layers(object.layers());
    std::vector<PaintedTop>  out;
    // Its other states are kept for a number of layers.
    for (const Patch &patch : collect_patches(object, cancel, &ModelVolume::open_top_facets, 1)) {
        out.push_back({ patch.stroke, patch.facing == Facing::Level, patch.area, {} });
        if (patch.facing != Facing::Level)
            continue;
        for (const auto &[i, painted] : tops_by_layer(patch, slice_z)) {
            cancel();
            // The outline has a corner at every splinter of the paint. The smoothing and all the later steps would go through them.
            const ExPolygons rough = expolygons_simplify(union_ex(outlines(painted)), scaled<double>(0.1 * SMOOTHING_MM));
            if (ExPolygons area = expolygons_simplify(smoothed(to_polygons(rough)), scaled<double>(0.5 * SMOOTHING_MM)); !area.empty())
                out.back().tops.emplace(i, std::move(area));
        }
    }
    return out;
}

} // namespace PaintedInset

bool PrintObject::has_painted_insets() const
{
    return m_inset_paint_counts && m_model_object->is_inset_painted() && !m_print->config().spiral_mode.value;
}

// Finds the painted patches and whether there is more than specks. The slicing planes depend on it, so this runs before there are
// layers.
void PrintObject::find_inset_paint()
{
    using namespace PaintedInset;

    m_inset_paint_counts = true;
    m_inset_patches.reset();
    m_inset_depths.reset();
    if (!m_model_object->is_inset_painted())
        return;
    double width = 0.;
    for (size_t r = 0; r < this->num_printing_regions(); ++r)
        width = std::max(width, double(this->printing_region(r).flow(*this, frExternalPerimeter, m_config.layer_height.value).width()));
    std::vector<Patch> patches = collect_patches(*this, [this]() { m_print->throw_if_canceled(); });
    m_inset_paint_counts       = false;
    // A dab of one depth in an area of another is no speck.
    std::map<int, double> areas;
    for (const Patch &patch : patches)
        areas[patch.region] += patch.area;
    for (Patch &patch : patches) {
        patch.speck = areas[patch.region] <= 4. * width * width;
        // A small dot can still be wide enough for a pocket.
        m_inset_paint_counts |= !patch.speck ||
            (patch.facing == Facing::Level && !offset_ex(smoothed(seen_from_above(patch.faces)), -0.5f * scaled<float>(width)).empty());
    }
    m_inset_patches = std::make_shared<std::vector<Patch>>(std::move(patches));
}

void PrintObject::make_painted_insets()
{
    using namespace PaintedInset;

    m_painted_insets = PaintedInsetSummary();
    m_painted_inset_floors.clear();
    const std::shared_ptr<const std::vector<Patch>> found   = std::exchange(m_inset_patches, nullptr);
    const std::shared_ptr<const DepthChoice>        decided = std::exchange(m_inset_depths, nullptr);
    if (found == nullptr || !m_inset_paint_counts || m_layers.empty())
        return;
    const std::vector<Patch> &patches = *found;
    m_painted_insets.enabled          = true;
    if (m_print->config().spiral_mode.value) {
        m_painted_insets.vase = true;
        return;
    }

    BOOST_LOG_TRIVIAL(debug) << "Painted insets - start";
    const size_t num_layers  = m_layers.size();
    const size_t num_regions = this->num_printing_regions();
    const auto   cancel      = std::function<void()>([this]() { m_print->throw_if_canceled(); });

    Cutter cutter(*this, patches, cancel);
    cutter.written = m_inset_pockets;
    cutter.decided = decided.get();
    cutter.cut_level_tops();
    cutter.cut_slopes();
    BOOST_LOG_TRIVIAL(debug) << "Painted insets - pockets found";
    cutter.write_layers();
    m_painted_inset_floors = std::move(cutter.floors);

    // The strokes with a pocket on a slope or side where resin wells are asked for. Those only close the ones in level tops.
    const std::set<int> open_ones = cutter.slope_strokes_with_wells();

    // One stroke of the brush counts once, also where it goes over an edge.
    std::map<int, std::vector<Outcome>> strokes;
    std::set<int>                       undersides;
    for (size_t p = 0; p < patches.size(); ++p)
        if (patches[p].facing != Facing::Underside) {
            strokes[patches[p].stroke].push_back(cutter.outcomes[p]);
        } else if (!patches[p].speck)
            undersides.insert(patches[p].stroke);
    m_painted_insets.underside = int(undersides.size());
    for (const auto &[stroke, parts] : strokes) {
        const Outcome outcome = joined(parts);
        if (outcome.made) {
            ++m_painted_insets.made;
            m_painted_insets.trimmed += outcome.trimmed ? 1 : 0;
            if (outcome.shallower) {
                const bool first             = m_painted_insets.shallower++ == 0;
                m_painted_insets.shallow_min = first ? outcome.shallow_min : std::min(m_painted_insets.shallow_min, outcome.shallow_min);
                m_painted_insets.shallow_max = first ? outcome.shallow_max : std::max(m_painted_insets.shallow_max, outcome.shallow_max);
            }
        } else if (outcome.reason == Outcome::Reason::Covered)
            ++m_painted_insets.covered;
        else if (outcome.reason == Outcome::Reason::TooNarrow)
            ++m_painted_insets.too_narrow;
        else if (outcome.reason == Outcome::Reason::TooThin)
            ++m_painted_insets.too_thin;
    }

    m_painted_insets.unsealed = int(open_ones.size());

    // Change the slices.
    std::vector<Polygons> &cuts        = cutter.cuts;
    const size_t           compensated = m_config.raft_layers.value == 0 && m_config.elefant_foot_compensation.value > 0. ?
        size_t(std::max(0, m_config.elefant_foot_compensation_layers.value)) : 0;
    const double           tolerance   = MeshSlicingParamsEx::resolution_of_parts(m_print->config().resolution);
    for (size_t i = 0; i < num_layers; ++i) {
        if (cuts[i].empty())
            continue;
        cancel();
        // Compensated layers are left alone: their outline is not the one the pockets end at.
        cutter.join_cuts(i, i < compensated ? 0. : tolerance);
        Layer &layer = *m_layers[i];
        if (i < compensated)
            // These lslices are the outlines before the elephant foot compensation.
            layer.lslices = diff_ex(layer.lslices, cutter.cut_with_foot(i, layer.lslices, m_config.elefant_foot_compensation.value * (1. - double(i) / double(compensated))));
        for (size_t r = 0; r < num_regions; ++r)
            ResinWells::change_slices(*layer.get_region(int(r)), cuts[i], {});
        if (i >= compensated)
            layer.make_slices();
    }

    // They follow the surface of the model, which is no longer where the part ends (read through has_painted_insets()).
    for (size_t r = 0; r < num_regions; ++r) {
        const PrintRegionConfig &config = this->printing_region(r).config();
        m_painted_insets.zaa_off |= config.zaa_enabled.value;
        m_painted_insets.offset_layers_off |= config.offset_layers.value;
    }
    m_painted_insets.curved_tops_off = m_config.curved_tops_enabled.value;

    BOOST_LOG_TRIVIAL(info) << "Painted insets: made " << m_painted_insets.made << ", shallower " << m_painted_insets.shallower << ", trimmed "
                            << m_painted_insets.trimmed << ", narrow " << m_painted_insets.too_narrow << ", thin " << m_painted_insets.too_thin
                            << ", covered " << m_painted_insets.covered << ", underside " << m_painted_insets.underside;
}

std::unique_ptr<PaintedInset::SunkColour> PrintObject::find_sunk_colour()
{
    using namespace PaintedInset;

    if (!this->has_painted_insets() || m_inset_patches == nullptr || m_layers.empty() || !may_have_sunk_colour(*this))
        return nullptr;
    BOOST_LOG_TRIVIAL(debug) << "Painted insets: how deep they go, for the colours - start";
    const auto cancel = std::function<void()>([this]() { m_print->throw_if_canceled(); });
    Pockets    pockets;
    Cutter     cutter(*this, *m_inset_patches, cancel);
    cutter.written = &pockets;
    cutter.cut_level_tops();
    cutter.cut_slopes();
    for (Polygons &cut : cutter.cuts)
        cut = union_(cut);
    m_inset_depths = std::make_shared<DepthChoice>(std::move(cutter.choice));
    BOOST_LOG_TRIVIAL(debug) << "Painted insets: how deep they go, for the colours - end";
    return SunkColour::find(*this, pockets, cutter.floors, std::move(cutter.cuts), cancel);
}

PaintedInset::Pockets PrintObject::find_painted_inset_pockets()
{
    PaintedInset::Pockets out;
    m_inset_pockets = &out;
    try {
        this->slice();
    } catch (...) {
        m_inset_pockets = nullptr;
        throw;
    }
    m_inset_pockets = nullptr;
    out.summary     = m_painted_insets;
    return out;
}

// Raised after Print::check_painted_insets(), so a slice that stops with its error has no second line saying the same.
void PrintObject::warn_painted_insets()
{
    if (const std::string notice = m_painted_insets.notice(); !notice.empty())
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, notice, PrintStateBase::SlicingPaintedInsets);
}

// Painted areas that cannot be sunk are left out with a line per object. Only a plate with painted insets that gets none at all stops.
void Print::check_painted_insets() const
{
    const PrintObject *asked = nullptr;
    for (const PrintObject *object : m_objects) {
        const PaintedInsetSummary &insets = object->painted_insets();
        if (!insets.enabled)
            continue;
        if (insets.vase || insets.made > 0)
            return;
        if (insets.left_out() > 0 && asked == nullptr)
            asked = object;
    }
    if (asked == nullptr)
        return;
    // TRN %1% lists the areas left out, e.g. "2 too narrow, 1 on an underside".
    throw SlicingError(Slic3r::format(_u8L("No painted inset could be made on this plate (%1%). Change the depth or the paint, or erase the paint in the Inset tool."),
                                      asked->painted_insets().reasons()),
                       asked->id().id);
}

} // namespace Slic3r
