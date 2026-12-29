#include "PaintedInset.hpp"

#include "ClipperUtils.hpp"
#include "Exception.hpp"
#include "Flow.hpp"
#include "Geometry.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "LayerCuts.hpp"
#include "LocalesUtils.hpp"
#include "Model.hpp"
#include "Print.hpp"
#include "ResinWells.hpp"
#include "TriangleMeshSlicer.hpp"
#include "TriangleSelector.hpp"
#include "format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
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
    add(not_level, _u8L("%1% not on a flat top"));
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
    if (left_out() > 0 || shallower > 0 || trimmed > 0) {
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

double depth_of_slot(const PrintObjectConfig &config, int slot)
{
    // One depth per object for now: every slot has it.
    (void) slot;
    return config.inset_depth.value;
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

} // namespace

enum class Facing { Level, Slope, Underside };

// One connected painted area of one part, all of it facing the same way.
struct Patch
{
    int                 slot{ 1 };
    Facing              facing{ Facing::Level };
    double              area{ 0. };  // mm2, on the surface
    // What a brush stroke spills over an edge, or an eraser leaves behind, is no request. It is sunk if it can be, else ignored.
    bool                speck{ false };
    // Level: the painted triangles seen from above, and how high each lies for the slicer.
    Polygons            triangles;
    std::vector<double> heights;
};

namespace {

// The painted areas of the object, in its print coordinates.
std::vector<Patch> collect_patches(const PrintObject &object, const std::function<void()> &cancel)
{
    // As for the resin wells: a top that rises by less than half a degree is level.
    static const double level_z = std::cos(Geometry::deg2rad(0.5));

    std::vector<Patch> out;
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part() || !volume->is_inset_painted() || volume->mesh().empty())
            continue;
        const Transform3d           trafo = object.trafo_centered() * volume->get_matrix();
        const double                sign  = trafo.linear().determinant() < 0. ? -1. : 1.;
        const indexed_triangle_set &its   = volume->mesh().its;
        TriangleSelector            selector(volume->mesh());
        selector.deserialize(volume->inset_facets.get_data(), false);
        for (int slot = 1; slot <= MAX_SLOTS; ++slot) {
            cancel();
            if (!volume->inset_facets.has_facets(*volume, EnforcerBlockerType(slot)))
                continue;
            std::vector<int>           source;
            const indexed_triangle_set painted = selector.get_facets_strict(EnforcerBlockerType(slot), &source);
            if (painted.indices.empty())
                continue;
            const std::vector<stl_vertex> sliced = transform_mesh_vertices_for_slicing(painted, trafo);
            // Which way a painted triangle faces is read from the model's triangle it lies on: the small ones are too small for it.
            std::vector<char> facing(its.indices.size(), char(-1));
            const auto        facing_of = [&](int face) {
                char &known = facing[size_t(face)];
                if (known < 0) {
                    Vec3d v[3];
                    for (int k = 0; k < 3; ++k)
                        v[k] = trafo * its.vertices[its.indices[size_t(face)][k]].cast<double>();
                    const Vec3d  normal = sign * (v[1] - v[0]).cross(v[2] - v[0]);
                    const double length = normal.norm();
                    known = char(length > 0. && normal.z() >= level_z * length            ? Facing::Level :
                                 length > 0. && normal.z() < UNDERSIDE_NORMAL_Z * length ? Facing::Underside :
                                                                                           Facing::Slope);
                }
                return Facing(known);
            };

            // Patches: painted triangles that share a corner and face the same way.
            std::vector<int> parent(painted.vertices.size() * 3);
            std::iota(parent.begin(), parent.end(), 0);
            const auto find = [&parent](int i) {
                while (parent[size_t(i)] != i)
                    i = parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
                return i;
            };
            const auto node = [&painted](int vertex, Facing f) { return vertex + int(painted.vertices.size()) * int(f); };
            for (size_t t = 0; t < painted.indices.size(); ++t) {
                const Facing f = facing_of(source[t]);
                const int    a = find(node(painted.indices[t][0], f));
                for (int k = 1; k < 3; ++k)
                    parent[size_t(find(node(painted.indices[t][k], f)))] = a;
            }
            std::map<int, size_t> patch_of;
            for (size_t t = 0; t < painted.indices.size(); ++t) {
                const stl_triangle_vertex_indices &face = painted.indices[t];
                const Facing                       f    = facing_of(source[t]);
                const auto [it, added]                  = patch_of.emplace(find(node(face[0], f)), out.size());
                if (added) {
                    out.emplace_back();
                    out.back().slot   = slot;
                    out.back().facing = f;
                }
                Patch &patch = out[it->second];
                Vec3d  v[3];
                for (int k = 0; k < 3; ++k)
                    v[k] = trafo * painted.vertices[size_t(face[k])].cast<double>();
                patch.area += 0.5 * (v[1] - v[0]).cross(v[2] - v[0]).norm();
                if (f != Facing::Level)
                    continue;
                patch.heights.push_back((double(sliced[size_t(face[0])].z()) + double(sliced[size_t(face[1])].z()) + double(sliced[size_t(face[2])].z())) / 3.);
                Polygon triangle({ Point::new_scale(v[0].x(), v[0].y()), Point::new_scale(v[1].x(), v[1].y()), Point::new_scale(v[2].x(), v[2].y()) });
                triangle.make_counter_clockwise();
                patch.triangles.push_back(std::move(triangle));
            }
        }
    }
    return out;
}

// The painted triangles of a level patch by the layer they are the top of.
std::map<size_t, Polygons> tops_by_layer(const Patch &patch, const std::vector<float> &slice_z)
{
    const auto below = [&slice_z](double z) { return size_t(std::upper_bound(slice_z.begin(), slice_z.end(), float(z)) - slice_z.begin()); };
    std::map<size_t, Polygons> out;
    for (size_t t = 0; t < patch.triangles.size(); ++t) {
        // The slicer's own rule and rounding, as for the resin wells: a face right on a slicing plane counts for both layers. Only
        // one of them has it exposed.
        const double z    = patch.heights[t];
        const size_t last = below(z + EPSILON);
        if (last == 0)
            continue;
        for (size_t i = std::max<size_t>(below(z - EPSILON), 1); i <= last; ++i)
            out[i - 1].push_back(patch.triangles[t]);
    }
    return out;
}

// What one patch takes out of the layers from `top` down.
struct Pocket
{
    size_t     top{ 0 };
    Depth      depth;
    ExPolygons area;

    size_t bottom() const { return top + 1 - size_t(depth.layers); }
};

size_t lowest_bottom(const std::vector<Pocket> &pockets, size_t none)
{
    for (const Pocket &pocket : pockets)
        none = std::min(none, pocket.bottom());
    return none;
}

} // namespace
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
    if (!m_model_object->is_inset_painted())
        return;
    double width = 0.;
    for (size_t r = 0; r < this->num_printing_regions(); ++r)
        width = std::max(width, double(this->printing_region(r).flow(*this, frExternalPerimeter, m_config.layer_height.value).width()));
    std::vector<Patch> patches = collect_patches(*this, [this]() { m_print->throw_if_canceled(); });
    m_inset_paint_counts       = false;
    for (Patch &patch : patches) {
        patch.speck = patch.area <= 4. * width * width;
        // A small dot can still be wide enough for a pocket.
        m_inset_paint_counts |= !patch.speck || (patch.facing == Facing::Level && !offset_ex(smoothed(patch.triangles), -0.5f * scaled<float>(width)).empty());
    }
    m_inset_patches = std::make_shared<std::vector<Patch>>(std::move(patches));
}

void PrintObject::make_painted_insets()
{
    using namespace PaintedInset;

    m_painted_insets = PaintedInsetSummary();
    m_painted_inset_floors.clear();
    const std::shared_ptr<const std::vector<Patch>> found = std::exchange(m_inset_patches, nullptr);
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

    // The lowest painted top.
    size_t                                  lowest  = num_layers;
    const std::vector<float>                slice_z = zs_from_layers(m_layers);
    std::vector<std::map<size_t, Polygons>> tops(patches.size());
    for (size_t p = 0; p < patches.size(); ++p) {
        const Patch &patch = patches[p];
        if (patch.facing == Facing::Level) {
            tops[p] = tops_by_layer(patch, slice_z);
            if (!tops[p].empty())
                lowest = std::min(lowest, tops[p].begin()->first);
        } else if (!patch.speck)
            ++(patch.facing == Facing::Underside ? m_painted_insets.underside : m_painted_insets.not_level);
    }

    // What to take out of each layer. Whatever makes pockets adds to it.
    std::vector<Polygons> cuts(num_layers);

    if (lowest < num_layers) {
        // The outlines, all parts together: parts that touch are one shape.
        std::vector<ExPolygons> outline(num_layers);
        std::vector<char>       known(num_layers, 0);
        const auto              outline_of = [&](size_t i) -> const ExPolygons & {
            if (!known[i]) {
                Polygons all;
                for (const LayerRegion *layerm : m_layers[i]->regions())
                    polygons_append(all, to_polygons(layerm->slices.surfaces));
                if (!all.empty())
                    outline[i] = closing_ex(all, TOL);
                known[i] = 1;
            }
            return outline[i];
        };
        const auto line_width = [this](size_t i) {
            coord_t width = 0;
            for (const LayerRegion *layerm : m_layers[i]->regions())
                if (!layerm->slices.empty())
                    width = std::max(width, layerm->flow(frExternalPerimeter).scaled_width());
            return width;
        };
        // The wall kept along the outside and around holes: two lines.
        const auto edge_wall = [this](size_t i) {
            coord_t width = 0;
            for (const LayerRegion *layerm : m_layers[i]->regions())
                if (!layerm->slices.empty())
                    width = std::max(width, ResinWells::wall_width(layerm->flow(frExternalPerimeter), layerm->flow(frPerimeter), 2));
            return width;
        };

        // The part of each painted layer that is open to the sky, and what stands above that layer.
        std::map<size_t, ExPolygons> exposed, covers;
        for (const std::map<size_t, Polygons> &patch_tops : tops)
            for (const auto &top : patch_tops)
                exposed[top.first];
        {
            ExPolygons cover;
            for (size_t i = num_layers; i-- > lowest;) {
                cancel();
                if (const auto it = exposed.find(i); it != exposed.end()) {
                    covers[i]  = cover;
                    it->second = cover.empty() ? outline_of(i) : opening_ex(diff_ex(outline_of(i), cover), TOL);
                }
                if (i > lowest && !(i + 1 < num_layers && outline_of(i) == outline_of(i + 1)))
                    cover = expolygons_simplify(union_ex(cover, outline_of(i)), scaled<double>(0.002));
            }
        }

        // Where a pocket of `depth` layers below `top` may go: inside the edge wall if there is one, and on a floor.
        struct Room
        {
            ExPolygons walls, floor;
        };
        const bool                               keep_wall = m_config.inset_edge_wall.value;
        std::map<std::pair<size_t, int>, Room>   rooms;
        const auto room_of = [&](size_t top, int depth) -> const Room & {
            const auto [it, added] = rooms.try_emplace({ top, depth });
            Room &room             = it->second;
            if (!added)
                return room;
            cancel();
            const size_t bottom = top + 1 - size_t(depth);
            // The narrowest outline over the height of the pocket.
            ExPolygons narrowest = outline_of(top);
            coord_t    wall      = 0;
            for (size_t i = bottom; i <= top; ++i) {
                if (i < top && !(outline_of(i) == outline_of(i + 1)))
                    narrowest = intersection_ex(narrowest, outline_of(i));
                if (keep_wall)
                    wall = std::max(wall, edge_wall(i));
            }
            room.walls = keep_wall ? offset_ex(narrowest, -float(wall)) : outline_of(top);
            if (int(bottom) >= MIN_FLOOR_LAYERS) {
                room.floor = outline_of(bottom - 1);
                for (int k = 2; k <= MIN_FLOOR_LAYERS; ++k)
                    if (!(outline_of(bottom - size_t(k)) == outline_of(bottom - size_t(k) + 1)))
                        room.floor = intersection_ex(room.floor, outline_of(bottom - size_t(k)));
            }
            return room;
        };

        std::vector<Pocket> pockets;
        for (size_t p = 0; p < patches.size(); ++p) {
            const Patch &patch = patches[p];
            if (tops[p].empty())
                continue;
            const double asked       = depth_of_slot(m_config, patch.slot);
            bool         visible     = false;
            bool         wide        = false;
            bool         made        = false;
            bool         trimmed     = false;
            bool         shallower   = false;
            double       shallow_min = 0., shallow_max = 0.;
            for (const auto &[top, triangles] : tops[p]) {
                cancel();
                ExPolygons painted = smoothed(triangles);
                if (painted.empty()) {
                    // Hair-thin paint: too narrow, if it is in sight at all.
                    visible |= !intersection_ex(union_ex(triangles), exposed[top]).empty();
                    continue;
                }
                // The brush leaves a corner every few hundredths of a mm.
                painted = opened(intersection_ex(expolygons_simplify(painted, scaled<double>(0.01)), exposed[top]), TOL);
                if (painted.empty())
                    continue;
                visible          = true;
                const float half = 0.5f * float(line_width(top));

                std::vector<double> heights;
                for (size_t i = top + 1; i-- > 0;)
                    heights.push_back(m_layers[i]->height);
                const int  wanted = round_depth(asked, heights).layers;
                // The pocket with its edge wall, nothing narrower than a line.
                const auto shape  = [&](int depth) { return opened(intersection_ex(painted, room_of(top, depth).walls), half); };
                if (sum_area(shape(1)) <= 0.)
                    continue;
                wide = true;

                // As deep as asked, or as deep as the floor allows everywhere.
                int        depth = 0;
                ExPolygons area;
                for (int d = std::min(wanted, int(top) + 1 - MIN_FLOOR_LAYERS); d > 0 && depth == 0; --d) {
                    ExPolygons candidate = shape(d);
                    if (!candidate.empty() && opened(diff_ex(candidate, room_of(top, d).floor), half).empty()) {
                        depth = d;
                        area  = std::move(candidate);
                    }
                }
                if (depth == 0) {
                    // Some of it has nothing below at any depth: only the rest is sunk, where most of it can be.
                    double best = 0.;
                    for (int d = std::min(wanted, int(top) + 1 - MIN_FLOOR_LAYERS); d > 0; --d) {
                        ExPolygons   candidate = opened(intersection_ex(shape(d), room_of(top, d).floor), half);
                        const double size      = sum_area(candidate);
                        if (size > 1.01 * best) {
                            best  = size;
                            depth = d;
                            area  = std::move(candidate);
                        }
                    }
                    if (depth == 0)
                        continue;
                    trimmed = true;
                }
                double mm = 0.;
                for (int k = 0; k < depth; ++k)
                    mm += heights[size_t(k)];
                if (depth < wanted) {
                    shallow_min = shallower ? std::min(shallow_min, mm) : mm;
                    shallow_max = shallower ? std::max(shallow_max, mm) : mm;
                    shallower   = true;
                }
                made = true;
                pockets.push_back({ top, { depth, mm }, std::move(area) });
            }
            if (made) {
                ++m_painted_insets.made;
                m_painted_insets.trimmed += trimmed ? 1 : 0;
                if (shallower) {
                    m_painted_insets.shallow_min = m_painted_insets.shallower > 0 ? std::min(m_painted_insets.shallow_min, shallow_min) : shallow_min;
                    m_painted_insets.shallow_max = m_painted_insets.shallower > 0 ? std::max(m_painted_insets.shallow_max, shallow_max) : shallow_max;
                    ++m_painted_insets.shallower;
                }
            } else if (patch.speck)
                continue;
            else if (!visible)
                ++m_painted_insets.covered;
            else if (!wide)
                ++m_painted_insets.too_narrow;
            else
                ++m_painted_insets.too_thin;
        }

        // A strip of the top narrower than a line, left between a pocket and the outside, another pocket or something that stands
        // there, goes with the pocket.
        std::map<size_t, Polygons> on_top;
        for (const Pocket &pocket : pockets)
            polygons_append(on_top[pocket.top], to_polygons(pocket.area));
        std::map<size_t, ExPolygons> strips;
        for (const auto &[top, areas] : on_top) {
            cancel();
            const ExPolygons rest = diff_ex(exposed[top], areas);
            strips[top]           = diff_ex(rest, opened(rest, 0.5f * float(line_width(top))));
        }
        for (Pocket &pocket : pockets) {
            cancel();
            const float      line = float(line_width(pocket.top));
            const Room      &room = room_of(pocket.top, pocket.depth.layers);
            ExPolygons       near_strips = intersection_ex(strips[pocket.top], offset_ex(pocket.area, line));
            if (!near_strips.empty())
                near_strips = intersection_ex(intersection_ex(near_strips, room.walls), room.floor);
            if (!near_strips.empty()) {
                append(near_strips, pocket.area);
                pocket.area = closed(near_strips, TOL);
            }
            // The same outline on every layer, so the walls are straight.
            const Polygons cut = to_polygons(pocket.area);
            for (size_t i = pocket.bottom(); i <= pocket.top; ++i)
                polygons_append(cuts[i], cut);
        }

        // Where the part gets wider below the painted top, by a chamfer say, the lower layers have strips of their own. They go
        // too, unless something that stays rests on them.
        std::vector<ExPolygons> floors(pockets.size());
        for (size_t k = 0; k < pockets.size(); ++k)
            floors[k] = pockets[k].area;
        for (size_t i = num_layers; i-- > lowest_bottom(pockets, num_layers);) {
            std::map<size_t, ExPolygons> thin; // by the top of the pocket: what stands above that is no strip
            ExPolygons                   resting;
            Polygons                     more;
            for (size_t k = 0; k < pockets.size(); ++k) {
                const Pocket &pocket = pockets[k];
                if (i >= pocket.top || i < pocket.bottom() || outline_of(i) == outline_of(pocket.top))
                    continue;
                cancel();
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
                }
                const Room &room        = room_of(pocket.top, pocket.depth.layers);
                ExPolygons  near_strips = intersection_ex(it->second, offset_ex(pocket.area, line));
                if (!near_strips.empty() && keep_wall)
                    near_strips = intersection_ex(near_strips, room.walls);
                if (!near_strips.empty())
                    near_strips = intersection_ex(near_strips, room.floor);
                if (near_strips.empty())
                    continue;
                append(near_strips, pocket.area);
                near_strips = closed(near_strips, TOL);
                polygons_append(more, to_polygons(near_strips));
                if (i == pocket.bottom())
                    floors[k] = std::move(near_strips);
            }
            polygons_append(cuts[i], more);
        }
        for (size_t k = 0; k < pockets.size(); ++k)
            m_painted_inset_floors.emplace_back(pockets[k].bottom() - 1, std::move(floors[k]));
    }

    // Change the slices.
    const size_t compensated = m_config.raft_layers.value == 0 && m_config.elefant_foot_compensation.value > 0. ?
        size_t(std::max(0, m_config.elefant_foot_compensation_layers.value)) : 0;
    for (size_t i = 0; i < num_layers; ++i) {
        if (cuts[i].empty())
            continue;
        cancel();
        cuts[i]      = union_(cuts[i]);
        Layer &layer = *m_layers[i];
        for (size_t r = 0; r < num_regions; ++r)
            ResinWells::change_slices(*layer.get_region(int(r)), cuts[i], {});
        if (i < compensated)
            // These lslices are the outlines before the elephant foot compensation.
            layer.lslices = diff_ex(layer.lslices, cuts[i]);
        else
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
                            << ", covered " << m_painted_insets.covered << ", not level " << m_painted_insets.not_level << ", underside "
                            << m_painted_insets.underside;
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
