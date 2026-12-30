#include "NoTopLayers.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <set>
#include <utility>

#include "ClipperUtils.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "PaintedInset.hpp"
#include "PaintedInsetSweep.hpp"
#include "Print.hpp"
#include "Surface.hpp"
#include "TriangleSelector.hpp"
#include "format.hpp"

namespace Slic3r {

std::string NoTopLayersSummary::notice() const
{
    if (!enabled)
        return {};
    if (vase)
        return _u8L("Spiral vase: No top layers paint is not used.");
    const auto list = [](const std::vector<std::pair<int, std::string>> &counted) {
        std::string out;
        for (const auto &[count, text] : counted)
            if (count > 0)
                out += (out.empty() ? "" : ", ") + text;
        return out;
    };
    std::string out;
    if (not_made() > 0 || solid() > 0) {
        const std::string areas = list({
            { not_made(),
              // TRN %1% is a count of painted areas, %2% the reasons with their counts.
              Slic3r::format(_u8L("%1% not made (%2%)"), not_made(), list({
                  // TRN %1% is a count of painted areas.
                  { not_level, Slic3r::format(_u8L("%1% not a level top"), not_level) },
                  // TRN %1% is a count of painted areas.
                  { in_pocket, Slic3r::format(_u8L("%1% in a pocket"), in_pocket) },
              })) },
            { solid(),
              // TRN %1% is a count of painted areas that print with solid infill all the same, %2% the reasons with their counts.
              Slic3r::format(_u8L("%1% printed solid (%2%)"), solid(), list({
                  // TRN %1% is a count of painted areas.
                  { too_small, Slic3r::format(_u8L("%1% too small"), too_small) },
                  // TRN %1% is a count of painted areas. They lie in the bottom shell, for instance.
                  { other_solid, Slic3r::format(_u8L("%1% in other solid layers"), other_solid) },
              })) },
        });
        // TRN "No top layers" is a paint tool. %1% is e.g. "2 not made (1 not a level top, 1 in a pocket), 1 printed solid (1 too small)".
        out = Slic3r::format(_u8L("No top layers: %1%."), areas);
    }
    if (support > 0)
        // TRN "No top layers" is a paint tool. %1% is a count of areas painted with it.
        out += (out.empty() ? "" : " ") +
               Slic3r::format(_u8L("Supports stand on areas without top layers (%1%). Block supports there or expect a rough base."), support);
    return out;
}

bool NoTopLayers::painted_off_level(const TriangleSelector &selector, const indexed_triangle_set &its, const Transform3d &trafo)
{
    std::vector<int>             source;
    const indexed_triangle_set   painted = selector.get_facets_strict(EnforcerBlockerType::OPEN_TOP, &source);
    PaintedInset::PaintedSurface surface(its, trafo);
    double                       mm2 = 0.;
    for (size_t t = 0; t < painted.indices.size(); ++t) {
        if (surface.face(source[t]).facing == PaintedInset::Facing::Level)
            continue;
        Vec3d v[3];
        for (int k = 0; k < 3; ++k)
            v[k] = trafo * painted.vertices[size_t(painted.indices[t][k])].cast<double>();
        mm2 += 0.5 * (v[1] - v[0]).cross(v[2] - v[0]).norm();
        if (mm2 > 1.)
            return true;
    }
    return false;
}

namespace {

double open_area_mm2(const ExPolygons &expolygons)
{
    double sum = 0.;
    for (const ExPolygon &expolygon : expolygons)
        sum += expolygon.area();
    return sum * SCALING_FACTOR * SCALING_FACTOR;
}

// The part of `area` inside `mask`.
ExPolygons open_part(const ExPolygons &area, const ExPolygons &mask)
{
    if (area.empty() || mask.empty())
        return {};
    return intersection_ex(area, ClipperUtils::clip_clipper_polygons_with_subject_bbox(mask, get_extents(area).inflated(SCALED_EPSILON)));
}

} // namespace

// The end of the slicing step, after the insets and the wells: both have changed the outlines by now.
void PrintObject::make_open_tops()
{
    m_no_top_layers = NoTopLayersSummary();
    m_open_top_areas.clear();
    if (!m_model_object->is_open_top_painted() || m_layers.empty())
        return;
    double width = 0.;
    for (size_t r = 0; r < this->num_printing_regions(); ++r)
        width = std::max(width, double(this->printing_region(r).flow(*this, frExternalPerimeter, m_config.layer_height.value).width()));
    std::vector<PaintedInset::PaintedTop> painted = PaintedInset::painted_open_tops(*this, [this]() { m_print->throw_if_canceled(); });
    // What a brush stroke spills over an edge, or an eraser leaves behind, is no request.
    painted.erase(std::remove_if(painted.begin(), painted.end(), [width](const PaintedInset::PaintedTop &top) { return top.area <= 4. * width * width; }),
                  painted.end());
    if (painted.empty())
        return;
    m_no_top_layers.enabled = true;
    if (m_print->config().spiral_mode.value) {
        m_no_top_layers.vase = true;
        return;
    }

    std::set<int>                strokes;
    std::map<size_t, ExPolygons> masks;
    for (PaintedInset::PaintedTop &top : painted) {
        if (!top.level) {
            strokes.insert(top.stroke);
            continue;
        }
        // Pockets win: those of the insets take the painted face away, and a well needs its floor.
        double all = 0., left = 0.;
        for (auto &[i, area] : top.tops) {
            m_print->throw_if_canceled();
            const Layer &layer = *m_layers[i];
            all += open_area_mm2(area);
            if (ExPolygons missing = diff_ex(area, layer.lslices); !missing.empty()) {
                ExPolygons pockets = layer.resin_wells;
                for (const auto &[floor_layer, floor] : m_painted_inset_floors)
                    if (floor_layer < i)
                        append(pockets, floor);
                if (const ExPolygons sunk = open_part(missing, pockets); !sunk.empty()) {
                    // The pocket is a little smaller than the paint. The rim left around it is no area of its own.
                    area = diff_ex(area, sunk);
                    const ExPolygons strips = diff_ex(area, opening_ex(area, scaled<float>(0.5 * width)));
                    area = diff_ex(area, open_part(strips, offset_ex(sunk, scaled<float>(width))));
                }
            }
            if (!layer.resin_well_floors.empty())
                area = diff_ex(area, layer.resin_well_floors);
            left += open_area_mm2(area);
        }
        if (left < 0.1 * all) {
            ++m_no_top_layers.in_pocket;
            continue;
        }
        for (const auto &[i, area] : top.tops)
            append(masks[i], area);
        m_open_top_areas.push_back({ std::move(top.tops) });
    }
    m_no_top_layers.not_level = int(strokes.size());
    for (auto &[i, mask] : masks)
        // Areas painted on two parts that touch are one.
        m_layers[i]->open_tops = closing_ex(mask, scaled<float>(0.01));
    BOOST_LOG_TRIVIAL(info) << "No top layers: " << m_open_top_areas.size() << " level areas, not level " << m_no_top_layers.not_level << ", in a pocket "
                            << m_no_top_layers.in_pocket;
}

// `top`: the top surfaces of a region on this layer. Returns what stays of them and notes what does not.
ExPolygons Layer::without_open_tops(const ExPolygons &top, float line_width, float noise)
{
    if (open_part(top, this->open_tops).empty())
        return top;
    ExPolygons kept = diff_ex(top, this->open_tops);
    // Where the outline lies a little outside of the painted face, a strip narrower than a line stays along the paint. No skin fits in it.
    const ExPolygons strips = diff_ex(kept, opening_ex(kept, 0.5f * line_width));
    kept = opening_ex(diff_ex(kept, open_part(strips, offset_ex(this->open_tops, line_width))), noise);
    append(this->open_tops_made, diff_ex(top, kept));
    return kept;
}

// The object's one line. Everything that depends on the infill and on the supports is counted here, once both are there, from nothing:
// a step that ran again does not count twice.
void PrintObject::warn_no_top_layers()
{
    NoTopLayersSummary &summary = m_no_top_layers;
    // An object that shares the layers of another one has no areas of its own, only the counts.
    if (!m_open_top_areas.empty())
        summary.too_small = summary.other_solid = summary.support = 0;
    // Supports leave this gap, rounded up to whole layers at most.
    const double gap = m_slicing_params.gap_object_support;
    for (const NoTopLayers::Area &area : m_open_top_areas) {
        double sparse = 0., solid = 0., skin = 0., largest = 0., threshold = 0.;
        double stands = 0.;
        for (const auto &[i, top] : area.tops) {
            m_print->throw_if_canceled();
            const Layer     &layer = *m_layers[i];
            const ExPolygons made  = open_part(top, layer.open_tops_made);
            if (made.empty())
                continue;
            for (const LayerRegion *layerm : layer.regions()) {
                const PrintRegionConfig &config = layerm->region().config();
                // Solid is what was asked for.
                if (config.sparse_infill_density.value > 100. - EPSILON)
                    continue;
                ExPolygons solids;
                for (const Surface &surface : layerm->fill_surfaces.surfaces) {
                    ExPolygons part = open_part(ExPolygons{ surface.expolygon }, made);
                    if (surface.is_top())
                        skin += open_area_mm2(part);
                    else if (surface.is_solid())
                        append(solids, std::move(part));
                    else
                        sparse += open_area_mm2(part);
                }
                for (const ExPolygon &part : union_safety_offset_ex(solids)) {
                    const double mm2 = open_area_mm2({ part });
                    solid += mm2;
                    if (mm2 > largest) {
                        largest   = mm2;
                        threshold = config.minimum_sparse_infill_area.value;
                    }
                }
            }
            for (const SupportLayer *support : m_support_layers) {
                const double bottom = support->print_z - support->height;
                if (bottom < layer.print_z - EPSILON || bottom > layer.print_z + gap + 2. * layer.height + EPSILON)
                    continue;
                const Polygons material = support->support_fills.polygons_covered_by_width(float(SCALED_EPSILON));
                if (!material.empty())
                    stands = std::max(stands, open_area_mm2(intersection_ex(made, material)));
            }
        }
        if (skin + solid > sparse)
            ++(largest > threshold ? summary.other_solid : summary.too_small);
        // Not a support that only brushes against the edge.
        if (stands > 1.)
            ++summary.support;
    }
    if (const std::string notice = summary.notice(); !notice.empty())
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, notice, PrintStateBase::SlicingNoTopLayers);
}

} // namespace Slic3r
