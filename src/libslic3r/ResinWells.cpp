#include "ResinWells.hpp"

#include "ClipperUtils.hpp"
#include "Exception.hpp"
#include "Flow.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "LayerCuts.hpp"
#include "Model.hpp"
#include "Print.hpp"
#include "TriangleMeshSlicer.hpp"
#include "format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <tuple>
#include <utility>

namespace Slic3r {

std::string ResinWellsSummary::reasons() const
{
    std::string out;
    auto        add = [&out](int count, const std::string &text) {
        if (count > 0)
            out += (out.empty() ? "" : ", ") + Slic3r::format(text, count);
    };
    // TRN Resin wells: why areas were left out. %1% is a count.
    add(too_narrow, _u8L("%1% too narrow"));
    // TRN Resin wells: why areas were left out. %1% is a count.
    add(sloped, _u8L("%1% sloped top"));
    // TRN Resin wells: why areas were left out. %1% is a count.
    add(too_thin, _u8L("%1% too thin for a floor"));
    // TRN Resin wells: why areas were left out. %1% is a count.
    add(drained, _u8L("%1% with a hole in the floor"));
    // TRN Resin wells: why areas were left out. %1% is a count.
    add(not_closed, _u8L("%1% not closed all around"));
    return out;
}

std::string ResinWellsSummary::notice() const
{
    if (!enabled)
        return {};
    if (vase)
        return _u8L("Resin wells are off for this object: spiral vase prints a single wall.");
    const bool switched_off = zaa_off || curved_tops_off || offset_layers_off;
    // A counterbored hole is no failed well. It is only named where it explains why there is none.
    if (made > 0 && drained > 0) {
        ResinWellsSummary rest = *this;
        rest.drained           = 0;
        return rest.notice();
    }
    if (made > 0 && left_out() == 0 && shallower == 0 && thin_walls == 0 && !switched_off)
        return {};

    std::string out;
    if (left_out() > 0)
        // TRN %1% wells made, %2% areas left out, %3% the reasons with their counts.
        out = Slic3r::format(_u8L("Resin wells: %1% made, %2% left out (%3%)."), made, left_out(), reasons());
    else if (made == 0)
        out = _u8L("Resin wells: none made, no flat top or recess found.");
    else
        out = Slic3r::format(_u8L("Resin wells: %1% made."), made);
    if (shallower > 0)
        // TRN %1% is a count of wells.
        out += " " + Slic3r::format(_u8L("%1% less deep than set, to keep a solid floor."), shallower);
    if (thin_walls > 0)
        // TRN %1% is a count of wells.
        out += " " + Slic3r::format(_u8L("%1% with a model wall thinner than two lines."), thin_walls);
    if (switched_off) {
        std::string names;
        auto        add = [&names](bool on, const std::string &name) {
            if (on)
                names += (names.empty() ? "" : ", ") + name;
        };
        add(zaa_off, _u8L("Z contouring"));
        add(curved_tops_off, _u8L("Curved tops"));
        add(offset_layers_off, _u8L("Offset layers"));
        // TRN %1% is a list of setting names, e.g. "Z contouring, Offset layers".
        out += " " + Slic3r::format(_u8L("Off for this object: %1%."), names);
    }
    return out;
}

namespace ResinWells {

static const float TOL = scaled<float>(0.5 * TOLERANCE_MM);

SealBox seal_box(ResinWellMode process, const std::optional<ResinWellMode> &object, const std::vector<std::optional<ResinWellMode>> &painted_parts)
{
    SealBox             box;
    const ResinWellMode mode = object.value_or(process);
    box.by_part = std::any_of(painted_parts.begin(), painted_parts.end(), [](const auto &part) { return part.has_value(); });
    if (box.by_part)
        box.ticked = std::all_of(painted_parts.begin(), painted_parts.end(), [mode](const auto &part) { return part.value_or(mode) != ResinWellMode::Off; });
    else {
        // Every mode seals.
        box.ticked   = mode != ResinWellMode::Off;
        box.by_other = box.ticked && object != ResinWellMode::Seal;
    }
    return box;
}

std::optional<ResinWellMode> seal_box_clicked(bool on, ResinWellMode process, const std::optional<ResinWellMode> &replaced)
{
    if (on)
        return ResinWellMode::Seal;
    // An Off of its own stays, also where the process has it off for now.
    if (process != ResinWellMode::Off || replaced == ResinWellMode::Off)
        return ResinWellMode::Off;
    return std::nullopt;
}

int wall_loops(const PrintRegionConfig &config)
{
    const int own = config.resin_well_mode.value != ResinWellMode::Off ? config.resin_rim_wall_loops.value : 0;
    return std::max(2, own > 0 ? own : config.wall_loops.value);
}

coord_t wall_width(const Flow &external, const Flow &internal, int loops)
{
    return external.scaled_width() + external.scaled_spacing() + coord_t(std::max(0, loops - 2)) * internal.scaled_spacing();
}

static double area_of(const ExPolygons &expolygons)
{
    return std::accumulate(expolygons.begin(), expolygons.end(), 0., [](double a, const ExPolygon &e) { return a + e.area(); });
}

// Whether `expolygons` hold a spot at least `width` wide.
static bool holds_width(const ExPolygons &expolygons, coord_t width)
{
    return !expolygons.empty() && !offset_ex(expolygons, -0.5f * float(width)).empty();
}

static bool any_overlap(const ExPolygon &a, const ExPolygons &b) { return !b.empty() && !intersection_ex(ExPolygons{ a }, b).empty(); }

namespace {

struct UnionFind
{
    std::vector<int> parent;
    int add()
    {
        parent.push_back(int(parent.size()));
        return parent.back();
    }
    int find(int i)
    {
        while (parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    }
    void unite(int a, int b) { parent[find(b)] = find(a); }
};

} // namespace

std::vector<std::vector<AirPocket>> air_pockets(const std::vector<ExPolygons> &outlines, const std::function<void()> &throw_on_cancel)
{
    const size_t                        n = outlines.size();
    std::vector<std::vector<AirPocket>> out(n);
    std::vector<Nearby>                 nearby(n);
    std::vector<char>                   same(n + 1, 0); // the outlines are those of the layer below, so are the pockets
    const auto                          cancel = [&throw_on_cancel]() {
        if (throw_on_cancel)
            throw_on_cancel();
    };
    for (size_t i = 0; i < n; ++i) {
        cancel();
        nearby[i] = Nearby(outlines[i]);
        if (i > 0 && outlines[i] == outlines[i - 1]) {
            same[i] = 1;
            out[i]  = out[i - 1];
            continue;
        }
        if (std::all_of(outlines[i].begin(), outlines[i].end(), [](const ExPolygon &e) { return e.holes.empty(); }))
            continue;
        Polygons contours;
        contours.reserve(outlines[i].size());
        for (const ExPolygon &e : outlines[i])
            contours.push_back(e.contour);
        for (ExPolygon &e : diff_ex(union_ex(contours), outlines[i]))
            if (!offset_ex(e, -TOL).empty()) {
                AirPocket pocket;
                pocket.bbox = get_extents(e);
                pocket.area = std::move(e);
                out[i].push_back(std::move(pocket));
            }
    }

    // The air of the neighbour layer `i` over or under pocket `k` of layer `from`: calls `visit` for each pocket of that layer
    // it reaches and returns whether it also reaches the outside.
    auto reach = [&nearby, &out, &same](size_t from, size_t k, size_t i, auto &&visit) -> bool {
        if (same[std::max(from, i)]) {
            visit(out[i][k]);
            return false;
        }
        const AirPocket &pocket = out[from][k];
        ExPolygons       air    = opening_ex(diff_ex(ExPolygons{ pocket.area }, nearby[i].around(pocket.bbox)), TOL);
        if (air.empty())
            return false;
        Polygons closed;
        for (AirPocket &other : out[i])
            if (other.bbox.overlap(pocket.bbox) && any_overlap(other.area, air)) {
                visit(other);
                polygons_append(closed, to_polygons(other.area));
            }
        return !opening_ex(diff_ex(air, closed), TOL).empty();
    };

    for (size_t i = 1; i < n; ++i) {
        cancel();
        for (size_t k = 0; k < out[i].size(); ++k) {
            bool       tight   = true;
            const bool outside = reach(i, k, i - 1, [&tight](const AirPocket &below) { tight &= below.tight; });
            out[i][k].tight    = tight && !outside;
        }
    }
    for (size_t i = n; i-- > 0;) {
        cancel();
        for (size_t k = 0; k < out[i].size(); ++k) {
            bool open = i + 1 == n;
            if (!open)
                open = reach(i, k, i + 1, [&open](const AirPocket &above) { open |= above.open; }) || open;
            out[i][k].open = open;
        }
    }

    UnionFind bodies;
    for (std::vector<AirPocket> &layer : out)
        for (AirPocket &pocket : layer)
            pocket.body = bodies.add();
    for (size_t i = 1; i < n; ++i) {
        cancel();
        for (size_t k = 0; k < out[i].size(); ++k)
            reach(i, k, i - 1, [&bodies, &pocket = out[i][k]](const AirPocket &below) {
                if (below.holds_resin() == pocket.holds_resin())
                    bodies.unite(below.body, pocket.body);
            });
    }
    for (std::vector<AirPocket> &layer : out)
        for (AirPocket &pocket : layer)
            pocket.body = bodies.find(pocket.body);
    return out;
}

// The level top facets of the object, seen from above, per layer they are the top of. A top that rises by less than half a
// degree counts: over a whole badge that is less than one layer.
static std::vector<ExPolygons> level_tops(const PrintObject &object)
{
    static const double min_z = std::cos(Geometry::deg2rad(0.5));

    const std::vector<float> slice_z = zs_from_layers(object.layers());
    std::vector<Polygons>    found(slice_z.size());
    for (const ModelVolume *volume : object.model_object()->volumes) {
        // The floor of a recess cut by a negative volume is that volume's underside.
        if (!volume->is_model_part() && !volume->is_negative_volume())
            continue;
        const Transform3d           trafo = object.trafo_centered() * volume->get_matrix();
        const double                sign  = (trafo.linear().determinant() < 0. ? -1. : 1.) * (volume->is_negative_volume() ? -1. : 1.);
        const indexed_triangle_set &its   = volume->mesh().its;
        const std::vector<stl_vertex> sliced = transform_mesh_vertices_for_slicing(its, trafo);
        for (const stl_triangle_vertex_indices &face : its.indices) {
            Vec3d v[3];
            for (int k = 0; k < 3; ++k)
                v[k] = trafo * its.vertices[face[k]].cast<double>();
            const Vec3d  normal = sign * (v[1] - v[0]).cross(v[2] - v[0]);
            const double length = normal.norm();
            if (length <= 0. || normal.z() < min_z * length)
                continue;
            // The slicer's own rule and rounding: a top face right on a slicing plane is the top of that slice. The corners of a
            // turned face may lie on both sides of the plane, so a face that close counts for both layers.
            const double z     = (double(sliced[face[0]].z()) + double(sliced[face[1]].z()) + double(sliced[face[2]].z())) / 3.;
            const auto   below = [&slice_z](double z) { return size_t(std::upper_bound(slice_z.begin(), slice_z.end(), float(z)) - slice_z.begin()); };
            const size_t last  = below(z + EPSILON);
            if (last == 0)
                continue;
            Polygon triangle({ Point::new_scale(v[0].x(), v[0].y()), Point::new_scale(v[1].x(), v[1].y()), Point::new_scale(v[2].x(), v[2].y()) });
            triangle.make_counter_clockwise();
            for (size_t i = std::max<size_t>(below(z - EPSILON), 1); i <= last; ++i)
                found[i - 1].push_back(triangle);
        }
    }
    std::vector<ExPolygons> out(found.size());
    for (size_t i = 0; i < found.size(); ++i)
        if (!found[i].empty())
            out[i] = closing_ex(found[i], scaled<float>(0.01));
    return out;
}

// Whether `b` is `a`, give or take what Clipper does to an outline it does not cut (another first point, points on a line gone).
static bool same_outline(const Polygon &a, const Polygon &b)
{
    const BoundingBox box_a = get_extents(a), box_b = get_extents(b);
    const coord_t     eps   = scaled<coord_t>(0.002);
    return (box_a.min - box_b.min).cwiseAbs().maxCoeff() <= eps && (box_a.max - box_b.max).cwiseAbs().maxCoeff() <= eps &&
           std::abs(std::abs(a.area()) - std::abs(b.area())) <= double(eps) * a.length();
}

void change_slices(LayerRegion &layerm, const Polygons &cut, const ExPolygons &add)
{
    // The circle compensation flags of the outlines and holes that stay what they are (LayerRegion::auto_circle_compensation()).
    Polygons circles, circle_holes;
    for (const Surface &surface : layerm.slices.surfaces) {
        if (surface.counter_circle_compensation)
            circles.push_back(surface.expolygon.contour);
        for (int hole : surface.holes_circle_compensation)
            circle_holes.push_back(surface.expolygon.holes[size_t(hole)]);
    }
    const auto is_one_of = [](const Polygons &shapes, const Polygon &polygon) {
        return std::any_of(shapes.begin(), shapes.end(), [&polygon](const Polygon &shape) { return same_outline(shape, polygon); });
    };

    const ExPolygons near_add = add.empty() ? ExPolygons() : offset_ex(add, scaled<float>(0.01));
    const Nearby     all_cuts(cut);
    Surfaces         kept;
    ExPolygons       changed;
    for (Surface &surface : layerm.slices.surfaces)
        if (const Polygons cuts = all_cuts.around(surface.expolygon); !cuts.empty() && !intersection_ex(ExPolygons{ surface.expolygon }, cuts).empty()) {
            for (ExPolygon &rest : diff_ex(ExPolygons{ surface.expolygon }, cuts))
                // No hair lines where the pocket's edge runs along the outline.
                if (!offset_ex(rest, -TOL).empty())
                    changed.push_back(std::move(rest));
        } else if (any_overlap(surface.expolygon, near_add))
            changed.push_back(std::move(surface.expolygon));
        else
            kept.push_back(std::move(surface));
    if (!add.empty()) {
        append(changed, add);
        changed = closing_ex(changed, scaled<float>(10. * EPSILON));
    }
    layerm.slices.clear();
    layerm.slices.append(std::move(changed), stInternal);
    if (!circles.empty() || !circle_holes.empty())
        for (Surface &surface : layerm.slices.surfaces) {
            surface.counter_circle_compensation = is_one_of(circles, surface.expolygon.contour);
            for (size_t hole = 0; hole < surface.expolygon.holes.size(); ++hole)
                if (is_one_of(circle_holes, surface.expolygon.holes[hole]))
                    surface.holes_circle_compensation.push_back(int(hole));
        }
    for (Surface &surface : kept)
        layerm.slices.surfaces.push_back(std::move(surface));
}

} // namespace ResinWells

void PrintObject::make_resin_wells()
{
    using namespace ResinWells;

    m_resin_wells = ResinWellsSummary();

    const size_t                     num_regions = this->num_printing_regions();
    const auto                       config_of   = [this](size_t r) -> const PrintRegionConfig & { return this->printing_region(r).config(); };
    const auto                       mode_of     = [&config_of](size_t r) { return config_of(r).resin_well_mode.value; };
    std::vector<size_t>              active; // regions that ask for wells
    for (size_t r = 0; r < num_regions; ++r)
        if (mode_of(r) != ResinWellMode::Off)
            active.push_back(r);
    if (active.empty() || m_layers.empty())
        return;
    m_resin_wells.enabled = true;
    if (m_print->config().spiral_mode.value) {
        m_resin_wells.vase = true;
        return;
    }

    BOOST_LOG_TRIVIAL(debug) << "Resin wells - start";
    const size_t num_layers = m_layers.size();
    const bool   classic    = m_config.wall_generator.value == PerimeterGeneratorType::Classic;
    const auto   cancel     = std::function<void()>([this]() { m_print->throw_if_canceled(); });

    // The mode of the object itself. A part or modifier with another one says what it wants for itself: its own highest top,
    // or that it is to be kept out.
    ResinWellMode object_mode = m_print->default_region_config().resin_well_mode.value;
    if (const ConfigOption *opt = this->model_object()->config.option("resin_well_mode"))
        object_mode = ResinWellMode(opt->getInt());

    // Painted regions print over a region of a part: a wall added there takes the part's own filament.
    std::vector<size_t> base_region(num_regions);
    std::iota(base_region.begin(), base_region.end(), size_t(0));
    for (const PrintObjectRegions::LayerRangeRegions &range : m_shared_regions->layer_ranges) {
        std::vector<char> of_volume(num_regions, 0);
        for (const PrintObjectRegions::VolumeRegion &vr : range.volume_regions)
            if (vr.region != nullptr)
                of_volume[vr.region->print_object_region_id()] = 1;
        for (const PrintObjectRegions::PaintedRegion &pr : range.painted_regions)
            if (const int id = pr.region->print_object_region_id(); !of_volume[id] && pr.parent >= 0 && range.volume_regions[pr.parent].region != nullptr)
                base_region[id] = size_t(range.volume_regions[pr.parent].region->print_object_region_id());
        for (const PrintObjectRegions::FuzzySkinPaintedRegion &pr : range.fuzzy_skin_painted_regions)
            if (const int id = pr.region->print_object_region_id(); !of_volume[id])
                base_region[id] = base_region[size_t(pr.parent_print_object_region_id(range))];
    }

    // The outlines, all parts together: parts that touch are one shape.
    const auto outline_of = [](const Layer &layer) {
        Polygons all;
        for (const LayerRegion *layerm : layer.regions())
            polygons_append(all, to_polygons(layerm->slices.surfaces));
        return all.empty() ? ExPolygons() : closing_ex(all, TOL);
    };
    std::vector<ExPolygons> outline(num_layers);
    for (size_t i = 0; i < num_layers; ++i) {
        cancel();
        outline[i] = outline_of(*m_layers[i]);
    }
    const auto slices_of = [this](const std::vector<size_t> &regions, size_t i) {
        Polygons all;
        for (size_t r : regions)
            polygons_append(all, to_polygons(m_layers[i]->get_region(int(r))->slices.surfaces));
        return all.empty() ? ExPolygons() : closing_ex(all, TOL);
    };
    const auto line_width = [this](size_t i) {
        coord_t width = 0;
        for (const LayerRegion *layerm : m_layers[i]->regions())
            if (!layerm->slices.empty())
                width = std::max(width, layerm->flow(frExternalPerimeter).scaled_width());
        return width;
    };
    // The width of a wall left or added on layer `i` by `regions`. The Classic generator closes walls in pairs only.
    const auto ring_width = [this, &config_of, classic](const std::vector<size_t> &regions, size_t i) {
        coord_t width = 0;
        for (size_t r : regions) {
            const LayerRegion &layerm = *m_layers[i]->get_region(int(r));
            int                loops  = ResinWells::wall_loops(config_of(r));
            if (classic)
                loops += loops & 1;
            width = std::max(width, ResinWells::wall_width(layerm.flow(frExternalPerimeter), layerm.flow(frPerimeter), loops));
        }
        return width;
    };
    const float min_pool = scaled<float>(0.5 * MIN_POOL_MM);

    // The recesses the model has itself.
    std::vector<std::vector<AirPocket>> air = air_pockets(outline, cancel);
    const auto                          resin_areas = [&air](size_t i) {
        ExPolygons out;
        if (i < air.size())
            for (const AirPocket &pocket : air[i])
                if (pocket.holds_resin())
                    out.push_back(pocket.area);
        return out;
    };

    std::vector<ExPolygons> level = level_tops(*this);
    // The floors of painted insets are as level as the tops they were cut into.
    for (const auto &[layer, floor] : m_painted_inset_floors)
        append(level[layer], floor);
    std::vector<Nearby>           near_level;
    for (const ExPolygons &tops : level)
        near_level.emplace_back(tops);
    // Whether most of `area` is a level top on layer `i`. Anything else is one step of a slope.
    const auto is_level = [&near_level](const ExPolygon &area, size_t i) {
        return !near_level[i].empty() && area_of(intersection_ex(ExPolygons{ area }, near_level[i].around(area))) > 0.5 * std::abs(area.area());
    };

    // Regions with the same settings make wells together, so the borders between parts and colours don't matter.
    struct Group
    {
        ResinWellMode       mode;
        int                 depth;
        int                 loops;
        int                 scope; // -1: the object; else the region of a part that asks for itself
        std::vector<size_t> regions;
    };
    std::vector<Group> groups;
    bool               any_seal = false;
    for (size_t r : active) {
        const ResinWellMode mode = mode_of(r);
        if (mode == ResinWellMode::Seal) {
            any_seal = true;
            continue;
        }
        const int depth = config_of(r).resin_rim_layers.value > 0 ? config_of(r).resin_rim_layers.value : DEFAULT_DEPTH;
        // One border goes around all parts that ask for one.
        const Group group = mode == ResinWellMode::Border ? Group{ mode, 0, 0, -1, {} } :
                                                            Group{ mode, depth, ResinWells::wall_loops(config_of(r)), mode == object_mode ? -1 : int(base_region[r]), {} };
        auto it = std::find_if(groups.begin(), groups.end(), [&group](const Group &g) {
            return g.mode == group.mode && g.depth == group.depth && g.loops == group.loops && g.scope == group.scope;
        });
        if (it == groups.end())
            it = groups.insert(groups.end(), group);
        it->regions.push_back(r);
    }

    std::vector<Polygons>                cuts(num_layers);
    std::vector<std::vector<ExPolygons>> adds(num_layers); // per region, empty when nothing is added on the layer
    std::vector<std::pair<size_t, ExPolygons>> asked;      // pools that must hold resin in the end, and the layer to look at

    if (!groups.empty()) {
        // What stands above each layer. A top below it is out of reach for a syringe and is left alone.
        std::vector<ExPolygons> cover(num_layers);
        for (size_t i = num_layers - 1; i-- > 0;) {
            cancel();
            if (i + 2 < num_layers && outline[i + 1] == outline[i + 2])
                cover[i] = cover[i + 1];
            else
                cover[i] = expolygons_simplify(union_ex(cover[i + 1], outline[i + 1]), scaled<double>(0.002));
        }

        struct Top
        {
            size_t     layer;
            size_t     group;
            ExPolygons area;
            bool       recess; // the floor of a recess the model has
        };
        std::vector<Top>                              tops;
        std::vector<std::vector<std::pair<size_t, ExPolygon>>> sloped(groups.size());
        std::vector<ExPolygons>                       exposed(num_layers);
        for (size_t i = 0; i < num_layers; ++i) {
            cancel();
            exposed[i] = opening_ex(diff_ex(outline[i], cover[i]), TOL);
            if (exposed[i].empty())
                continue;
            const ExPolygons pools = resin_areas(i + 1);
            const Nearby     near_pools(pools);
            for (size_t g = 0; g < groups.size(); ++g) {
                const ExPolygons own = slices_of(groups[g].regions, i);
                if (own.empty())
                    continue;
                for (ExPolygon &area : opening_ex(intersection_ex(exposed[i], own), TOL)) {
                    if (offset_ex(area, -scaled<float>(0.1)).empty())
                        continue;
                    const bool recess = !pools.empty() && area_of(intersection_ex(ExPolygons{ area }, near_pools.around(area))) > 0.5 * std::abs(area.area());
                    if (is_level(area, i))
                        tops.push_back({ i, g, { std::move(area) }, recess });
                    else if (!recess)
                        sloped[g].emplace_back(i, std::move(area));
                }
            }
        }

        // The highest level top of the object, or of the part that asks for itself.
        std::map<int, size_t> highest;
        for (const Top &top : tops) {
            auto it = highest.emplace(groups[top.group].scope, top.layer).first;
            it->second = std::max(it->second, top.layer);
        }
        const auto wanted = [&groups, &highest, num_layers](const Top &top) {
            switch (groups[top.group].mode) {
            case ResinWellMode::LowerHighest: return top.layer == highest[groups[top.group].scope];
            case ResinWellMode::LowerAll: return true;
            // Below the object's own top, whatever part is asked about.
            case ResinWellMode::LowerBackdrop:
            case ResinWellMode::Border: return top.layer + 1 < num_layers;
            default: return false;
            }
        };

        // Lower: a pocket in the top, with a wall along the outside and holes. Whatever stands on the top stays.
        // The outline less its walls, and less the edge of the floor, for a pocket of some depth: the same for all tops of a
        // layer that belong together.
        struct Room
        {
            ExPolygons walls, floor;
            Nearby     near_walls, near_floor;
            bool       has_floor{ false };
        };
        std::map<std::pair<size_t, int>, Room> rooms; // per group and depth, of the layer rooms_layer
        size_t                                 rooms_layer = num_layers;
        for (const Top &top : tops) {
            const Group &group = groups[top.group];
            if (group.mode == ResinWellMode::Border || !wanted(top))
                continue;
            // A recess of the model is not cut deeper. The inside of a letter O standing on a backdrop is lowered with it.
            if (top.recess && std::none_of(tops.begin(), tops.end(), [&top](const Top &other) {
                    return !other.recess && other.layer == top.layer && other.group == top.group;
                }))
                continue;
            cancel();
            if (rooms_layer != top.layer) {
                rooms.clear();
                rooms_layer = top.layer;
            }
            const auto pocket_of = [&](int depth, bool with_floor) -> ExPolygons {
                const size_t bottom    = top.layer + 1 - size_t(depth);
                const auto [it, added] = rooms.try_emplace({ top.group, depth });
                Room &room             = it->second;
                if (added) {
                    cancel();
                    ExPolygons walls = outline[top.layer];
                    coord_t    wall  = ring_width(group.regions, top.layer);
                    for (size_t i = bottom; i < top.layer; ++i) {
                        if (!(outline[i] == outline[i + 1]))
                            walls = intersection_ex(walls, outline[i]);
                        wall = std::max(wall, ring_width(group.regions, i));
                    }
                    room.walls      = offset_ex(walls, -float(wall));
                    room.near_walls = Nearby(room.walls);
                }
                if (with_floor && !room.has_floor) {
                    cancel();
                    ExPolygons floor = outline[bottom - 1];
                    for (int k = 2; k <= MIN_FLOOR_LAYERS; ++k)
                        if (!(outline[bottom - k] == outline[bottom - k + 1]))
                            floor = intersection_ex(floor, outline[bottom - k]);
                    room.floor      = offset_ex(floor, -float(line_width(top.layer)));
                    room.near_floor = Nearby(room.floor);
                    room.has_floor  = true;
                }
                const BoundingBox bbox   = get_extents(top.area);
                ExPolygons        pocket = intersection_ex(top.area, room.near_walls.around(bbox));
                if (with_floor && !pocket.empty())
                    pocket = intersection_ex(pocket, room.near_floor.around(bbox));
                return pocket.empty() ? pocket : opening_ex(pocket, min_pool);
            };
            const double full = area_of(pocket_of(1, false));
            if (full <= 0.) {
                if (!top.recess)
                    ++m_resin_wells.too_narrow;
                continue;
            }
            int        depth      = 0;
            ExPolygons pocket;
            double     best       = 0.;
            const int  max_depth  = std::min(group.depth, int(top.layer) + 1 - MIN_FLOOR_LAYERS);
            for (int d = max_depth; d > 0 && best < 0.9 * full; --d) {
                ExPolygons candidate = pocket_of(d, true);
                if (const double a = area_of(candidate); a > best) {
                    best   = a;
                    depth  = d;
                    pocket = std::move(candidate);
                }
            }
            if (depth == 0) {
                if (!top.recess)
                    ++m_resin_wells.too_thin;
                continue;
            }
            if (depth < group.depth)
                ++m_resin_wells.shallower;
            for (size_t i = top.layer + 1 - size_t(depth); i <= top.layer; ++i)
                polygons_append(cuts[i], to_polygons(pocket));
            asked.emplace_back(top.layer, std::move(pocket));
        }

        // Border: a wall on the outer outline and around through-holes, from the backdrop up to the object's top.
        std::vector<const Top *> stands;
        std::vector<size_t>      border_regions;
        for (const Top &top : tops)
            if (const Group &group = groups[top.group]; group.mode == ResinWellMode::Border) {
                border_regions = group.regions;
                if (wanted(top) && !top.recess && holds_width(top.area, ring_width(group.regions, top.layer)))
                    stands.push_back(&top);
            }
        if (!border_regions.empty()) {
            coord_t wall = 0;
            for (size_t i = 0; i < num_layers; ++i)
                wall = std::max(wall, ring_width(border_regions, std::min(i + 1, num_layers - 1)));
            std::vector<size_t> kept_out;
            for (size_t r = 0; r < num_regions; ++r)
                if (const ResinWellMode mode = mode_of(r); mode != ResinWellMode::Border && mode != ResinWellMode::Seal && (mode != ResinWellMode::Off || object_mode != ResinWellMode::Off))
                    kept_out.push_back(r);

            // The footprint the wall goes around: the shapes the backdrops are the tops of, with everything on them.
            Polygons   footprint_parts;
            Polygons   dry;
            ExPolygons backdrops;
            size_t     bottom = num_layers;
            for (size_t i = 0; i + 1 < num_layers; ++i) {
                ExPolygons here;
                for (const Top *top : stands)
                    if (top->layer == i)
                        append(here, top->area);
                if (here.empty())
                    continue;
                cancel();
                bottom = std::min(bottom, i);
                // Recesses the model has are part of the pool, not holes.
                ExPolygons islands = outline[i];
                append(islands, resin_areas(i));
                for (const ExPolygon &island : closing_ex(islands, TOL)) {
                    if (!any_overlap(island, here))
                        continue;
                    polygons_append(footprint_parts, to_polygons(island));
                    // Tops on the same level that did not ask: a part or modifier set to something else stays dry, and so does
                    // a part along the edge. A flush inlay in the middle is flooded with the rest.
                    const ExPolygons keep = slices_of(kept_out, i);
                    for (ExPolygon &other : opening_ex(diff_ex(intersection_ex(ExPolygons{ island }, exposed[i]), slices_of(border_regions, i)), scaled<float>(0.1)))
                        if ((!keep.empty() && area_of(intersection_ex(ExPolygons{ other }, keep)) > 0.5 * std::abs(other.area())) ||
                            !diff_ex(offset_ex(other, float(wall)), ExPolygons{ island }).empty())
                            polygons_append(dry, to_polygons(other));
                }
                append(backdrops, std::move(here));
            }
            ExPolygons footprint;
            if (!footprint_parts.empty())
                for (ExPolygon &part : closing_ex(to_polygons(diff_ex(union_ex(footprint_parts), dry)), TOL)) {
                    const ExPolygons pool = opening_ex(intersection_ex(offset_ex(part, -float(wall)), backdrops), min_pool);
                    if (pool.empty()) {
                        if (any_overlap(part, backdrops))
                            ++m_resin_wells.too_narrow;
                        continue;
                    }
                    // Judged where the pool is filled to: on the object's last layer.
                    if (ExPolygons surface = opening_ex(diff_ex(pool, outline[num_layers - 1]), min_pool); !surface.empty())
                        asked.emplace_back(num_layers - 1, std::move(surface));
                    footprint.push_back(std::move(part));
                }
            else if (std::any_of(tops.begin(), tops.end(), [&](const Top &top) { return groups[top.group].mode == ResinWellMode::Border && !top.recess && wanted(top); }))
                ++m_resin_wells.too_narrow;

            if (!footprint.empty()) {
                const ExPolygons band  = diff_ex(footprint, offset_ex(footprint, -float(wall)));
                ExPolygons       below = outline[bottom];
                for (size_t i = bottom + 1; i < num_layers; ++i) {
                    cancel();
                    // It stands on what is below: the backdrop, then itself, or a part that ends lower than the object.
                    ExPolygons border = opening_ex(diff_ex(intersection_ex(band, below), outline[i]), TOL);
                    below = outline[i];
                    if (border.empty())
                        continue;
                    append(below, border);
                    below = closing_ex(below, TOL);

                    adds[i].assign(num_regions, ExPolygons());
                    ExPolygons rest = std::move(border);
                    size_t     last = base_region[border_regions.front()];
                    for (size_t r = 0; r < num_regions && !rest.empty(); ++r) {
                        Polygons source = to_polygons(m_layers[i - 1]->get_region(int(r))->slices.surfaces);
                        if (!adds[i - 1].empty())
                            polygons_append(source, to_polygons(adds[i - 1][r]));
                        if (source.empty())
                            continue;
                        const Polygons reached = offset(union_(source), scaled<float>(0.6 * TOLERANCE_MM));
                        ExPolygons     take    = intersection_ex(rest, reached);
                        if (take.empty())
                            continue;
                        rest = diff_ex(rest, reached);
                        last = base_region[r];
                        append(adds[i][last], std::move(take));
                    }
                    if (!rest.empty())
                        append(adds[i][last], std::move(rest));
                }
            }
        }

        // Slopes wide enough to have been a well, had they been level.
        for (size_t g = 0; g < groups.size(); ++g) {
            const Group &group = groups[g];
            if (group.mode == ResinWellMode::Border || sloped[g].empty())
                continue;
            const auto it   = highest.find(group.scope);
            Polygons   all;
            for (const auto &[layer, area] : sloped[g])
                if (group.mode != ResinWellMode::LowerHighest || it == highest.end() || layer > it->second)
                    polygons_append(all, to_polygons(area));
            if (!all.empty())
                m_resin_wells.sloped += int(opening_ex(closing_ex(all, TOL), float(ring_width(group.regions, num_layers - 1)) + min_pool).size());
        }
    }

    // Change the slices.
    const size_t compensated = m_config.raft_layers.value == 0 && m_config.elefant_foot_compensation.value > 0. ?
        size_t(std::max(0, m_config.elefant_foot_compensation_layers.value)) : 0;
    bool changed = false;
    for (size_t i = 0; i < num_layers; ++i) {
        if (cuts[i].empty() && adds[i].empty())
            continue;
        cancel();
        changed      = true;
        Layer &layer = *m_layers[i];
        for (size_t r = 0; r < num_regions; ++r) {
            const ExPolygons add = adds[i].empty() ? ExPolygons() : union_ex(adds[i][r]);
            if (!cuts[i].empty() || !add.empty())
                change_slices(*layer.get_region(int(r)), cuts[i], add);
        }
        if (i < compensated) {
            // These lslices are the outlines before the elephant foot compensation.
            if (!cuts[i].empty())
                layer.lslices = diff_ex(layer.lslices, cuts[i]);
            if (!adds[i].empty()) {
                for (const ExPolygons &add : adds[i])
                    append(layer.lslices, add);
                layer.lslices = closing_ex(layer.lslices, scaled<float>(10. * EPSILON));
            }
        } else
            layer.make_slices();
        outline[i] = outline_of(layer);
    }
    if (changed)
        air = air_pockets(outline, cancel);

    // What holds resin now, whether the model had it or it was made here.
    struct Body
    {
        bool resin{ false };
        bool asked{ false };
        bool wide{ false };
        bool thin_wall{ false };
        bool floor{ false };
    };
    std::map<int, Body> bodies;
    const bool          all_active = active.size() == num_regions;
    for (size_t i = 1; i < num_layers; ++i) {
        if (air[i].empty())
            continue;
        cancel();
        const coord_t    line    = line_width(i);
        const ExPolygons here    = all_active ? ExPolygons() : slices_of(active, i);
        const ExPolygons beneath = all_active ? ExPolygons() : slices_of(active, i - 1);
        const ExPolygons pools   = resin_areas(i);
        const double     speck   = 0.01 * double(line) * double(line);
        const Nearby     near_here(here), near_beneath(beneath), near_pools(pools), near_outline(outline[i]), near_below(outline[i - 1]);
        for (const AirPocket &pocket : air[i]) {
            if (!pocket.open)
                continue;
            Body            &body = bodies[pocket.body];
            const ExPolygons area{ pocket.area };
            // Room for the offsets below.
            const BoundingBox around = pocket.bbox.inflated(4 * line);
            body.resin = pocket.holds_resin();
            body.asked = body.asked || all_active || area_of(intersection_ex(offset_ex(area, float(line)), near_here.around(around))) > speck ||
                         area_of(intersection_ex(area, near_beneath.around(around))) > speck;
            const bool wide = holds_width(area, coord_t(0.98 * line));
            body.wide |= wide;
            if (!wide)
                continue;
            if (body.resin) {
                if (!body.thin_wall) {
                    ExPolygons past = diff_ex(offset_ex(area, 0.9f * float(ResinWells::wall_width(
                                                                          m_layers[i]->get_region(int(active.front()))->flow(frExternalPerimeter),
                                                                          m_layers[i]->get_region(int(active.front()))->flow(frPerimeter), 2))),
                                              near_outline.around(around));
                    body.thin_wall = !past.empty() && !opening_ex(diff_ex(past, near_pools.around(around)), TOL).empty();
                }
            } else if (!body.floor)
                // A recess with a hole in its floor, not just a hole.
                for (const ExPolygon &floor : opening_ex(intersection_ex(area, near_below.around(around)), 0.5f * float(line)))
                    body.floor |= is_level(floor, i - 1);
        }
    }
    for (const auto &[id, body] : bodies)
        if (body.asked) {
            if (!body.resin)
                m_resin_wells.drained += body.floor ? 1 : 0;
            else if (body.wide) {
                ++m_resin_wells.made;
                m_resin_wells.thin_walls += body.thin_wall ? 1 : 0;
            } else if (any_seal)
                ++m_resin_wells.too_narrow;
        }

    for (size_t i = 1; i < num_layers; ++i) {
        Layer &layer = *m_layers[i];
        for (const AirPocket &pocket : air[i])
            if (pocket.holds_resin() && bodies[pocket.body].asked && holds_width({ pocket.area }, coord_t(0.98 * line_width(i))))
                layer.resin_wells.push_back(pocket.area);
        if (layer.resin_wells.empty())
            continue;
        std::vector<size_t> regions;
        for (size_t r = 0; r < num_regions; ++r)
            if (!layer.get_region(int(r))->slices.empty())
                regions.push_back(r);
        layer.resin_well_band = offset(layer.resin_wells, float(ring_width(regions, i)) + scaled<float>(TOLERANCE_MM));
        append(m_layers[i - 1]->resin_well_floors, opening_ex(intersection_ex(layer.resin_wells, outline[i - 1]), TOL));
    }
    std::map<size_t, Nearby> near_wells;
    for (const auto &[layer, pool] : asked) {
        const auto it = near_wells.try_emplace(layer, m_layers[layer]->resin_wells).first;
        if (area_of(intersection_ex(pool, it->second.around(get_extents(pool)))) < 0.5 * area_of(pool))
            ++m_resin_wells.not_closed;
    }

    if (m_resin_wells.made > 0) {
        // They would lift the walls or the floor out of the layer: off for this object (read through resin_wells()).
        const int made                  = std::exchange(m_resin_wells.made, 0);
        m_resin_wells.zaa_off           = this->need_z_contouring();
        m_resin_wells.made              = made;
        // Painted insets have turned them off already, and say so.
        const bool off_already          = this->has_painted_insets();
        m_resin_wells.curved_tops_off   = !off_already && m_config.curved_tops_enabled.value;
        for (size_t r = 0; r < num_regions; ++r)
            m_resin_wells.offset_layers_off |= !off_already && config_of(r).offset_layers.value;
    }
    BOOST_LOG_TRIVIAL(info) << "Resin wells: made " << m_resin_wells.made << ", narrow " << m_resin_wells.too_narrow << ", sloped " << m_resin_wells.sloped
                            << ", thin " << m_resin_wells.too_thin << ", drained " << m_resin_wells.drained << ", not closed " << m_resin_wells.not_closed
                            << ", shallower " << m_resin_wells.shallower << ", thin walls " << m_resin_wells.thin_walls;
}

// Raised after Print::check_resin_wells(), so a slice that stops with its error has no second line saying the same.
void PrintObject::warn_resin_wells()
{
    if (const std::string notice = m_resin_wells.notice(); !notice.empty())
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, notice, PrintStateBase::SlicingResinWells);
}

// Everything between a well's floor and the top shell thickness below it prints solid, whatever the shell settings say.
void PrintObject::solidify_resin_well_floors()
{
    using ResinWells::TOL;
    const auto retype = [](LayerRegion &layerm, const ExPolygons &area, std::initializer_list<SurfaceType> from, SurfaceType to) {
        Surfaces out;
        bool     changed = false;
        for (Surface &surface : layerm.fill_surfaces.surfaces) {
            ExPolygons in;
            if (std::find(from.begin(), from.end(), surface.surface_type) != from.end())
                in = opening_ex(intersection_ex(ExPolygons{ surface.expolygon },
                                                ClipperUtils::clip_clipper_polygons_with_subject_bbox(area, get_extents(surface.expolygon).inflated(SCALED_EPSILON))),
                                2.f * TOL);
            if (in.empty()) {
                out.push_back(surface);
                continue;
            }
            changed = true;
            Surface solid(surface);
            solid.surface_type = to;
            surfaces_append(out, diff_ex(ExPolygons{ surface.expolygon }, in), surface);
            surfaces_append(out, std::move(in), solid);
        }
        if (changed)
            layerm.fill_surfaces.surfaces = std::move(out);
    };

    for (Layer *layer : m_layers)
        layer->resin_well_solid.clear();
    for (size_t i = 0; i < m_layers.size(); ++i) {
        const Layer &floor = *m_layers[i];
        if (floor.resin_well_floors.empty() || i + 1 == m_layers.size())
            continue;
        m_print->throw_if_canceled();
        // The walls around the well stand on solid layers too.
        const ExPolygons footing = union_ex(m_layers[i + 1]->resin_well_band);
        for (size_t k = i + 1; k-- > 0;) {
            Layer &layer = *m_layers[k];
            bool   any   = false;
            for (LayerRegion *layerm : layer.regions()) {
                const PrintRegionConfig &config = layerm->region().config();
                if (int(i - k) >= std::max(ResinWells::MIN_FLOOR_LAYERS, config.top_shell_layers.value) &&
                    floor.print_z - layer.print_z >= config.top_shell_thickness.value - EPSILON)
                    continue;
                any = true;
                if (k == i)
                    retype(*layerm, floor.resin_well_floors, { stInternal, stInternalSolid }, stTop);
                retype(*layerm, footing, { stInternal }, stInternalSolid);
            }
            if (!any)
                break;
            append(layer.resin_well_solid, footing);
        }
    }
}

bool Layer::borders_resin_well(const ExtrusionEntity &entity) const
{
    if (this->resin_well_band.empty())
        return false;
    const Polylines lines = entity.as_polylines();
    const Polygons  band  = ClipperUtils::clip_clipper_polygons_with_subject_bbox(this->resin_well_band, get_extents(lines).inflated(SCALED_EPSILON));
    return !band.empty() && !intersection_pl(lines, band).empty();
}

} // namespace Slic3r
