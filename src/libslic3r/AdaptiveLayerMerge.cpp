#include "AdaptiveLayerMerge.hpp"

#include "ClipperUtils.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "ToolSlots.hpp"
#include "PrintConfig.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace Slic3r {

bool AdaptiveLayerHeightRange::contains(double height) const
{
    return height >= min_height - EPSILON && height <= max_height + EPSILON;
}

// The printable layer height window of a single nozzle diameter, derived from the diameter itself:
// 0.2 -> 0.04..0.14, 0.4 -> 0.08..0.28, 0.6 -> 0.12..0.42, 0.8 -> 0.16..0.56.
// min_layer_height / max_layer_height cannot be used here: those options are indexed by extruder, so on a
// machine carrying more nozzle diameters than extruders ConfigOptionFloats::get_at() falls back to the
// first slot (values.front(), see Config.hpp) and silently returns the window of a different nozzle.
AdaptiveLayerHeightRange adaptive_layer_height_range(double nozzle_diameter)
{
    return { 0.2 * nozzle_diameter, 0.7 * nozzle_diameter };
}

float support_top_z_for_nozzle(double nozzle_diameter)
{
    static constexpr std::pair<double, float> table[] = {{0.2, 0.1f}, {0.4, 0.2f}, {0.6, 0.2f}, {0.8, 0.4f}};
    const std::pair<double, float> *best = &table[0];
    for (const std::pair<double, float> &entry : table)
        if (std::abs(entry.first - nozzle_diameter) < std::abs(best->first - nozzle_diameter))
            best = &entry;
    return best->second;
}

ExPolygons adaptive_printable_pieces(ExPolygons pieces, double nozzle_diameter)
{
    const double min_area = 0.25 * nozzle_diameter * nozzle_diameter;
    const float  erosion  = float(scale_(0.5 * nozzle_diameter));
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [min_area, erosion](const ExPolygon &piece) {
                     return piece.area() * SCALING_FACTOR * SCALING_FACTOR < min_area ||
                            (erosion > 0.f && shrink_ex(ExPolygons { piece }, erosion).empty());
                 }), pieces.end());
    return pieces;
}

ExPolygons adaptive_printable_core(ExPolygons pieces, double nozzle_diameter)
{
    // The area / erosion test runs first, so degenerate slivers never reach the offset below.
    pieces = adaptive_printable_pieces(std::move(pieces), nozzle_diameter);
    const float radius = float(scale_(0.5 * nozzle_diameter));
    if (pieces.empty() || radius <= 0.f)
        return pieces;
    ExPolygons core;
    for (const ExPolygon &piece : pieces) {
        // Clamp to the original piece: the opening only removes what no bead fits into.
        ExPolygons opened = intersection_ex(opening_ex(ExPolygons{ piece }, radius), ExPolygons{ piece });
        append(core, std::move(opened));
    }
    return adaptive_printable_pieces(std::move(core), nozzle_diameter);
}

// BambuStudio v02.09.01.70 src/libslic3r/AdaptiveLayerMerge.cpp. The plan records which steps a region gives up
// as an explicit suppressed footprint, because recovering that from the raw slices afterwards would also report
// the hairline by which every step inside a band differs from the band's anchor contour, and those are not holes.
ExPolygons adaptive_suppressed_orphan_area(const Layer &layer)
{
    Polygons suppressed;
    Polygons extruded;
    for (const LayerRegion *layerm : layer.regions()) {
        if (layerm->adaptive_merge_patches.empty()) {
            polygons_append(extruded, to_polygons(layerm->slices.surfaces));
            continue;
        }
        for (const AdaptiveMergePatch &patch : layerm->adaptive_merge_patches) {
            // Only an orphan carries an explicit footprint. The whole-region marker of a band is left out: the
            // region's material there lies under another extrusion, which is what stands on that step.
            if (patch.group_top && patch.area().empty() && patch.has_suppressed_area())
                polygons_append(suppressed, to_polygons(patch.suppressed_area()));
            else
                polygons_append(extruded, to_polygons(patch.area()));
        }
    }
    if (suppressed.empty())
        return {};
    // A slab spanning this step may still stand where another region lost its orphan.
    return extruded.empty() ? union_ex(suppressed) : diff_ex(union_ex(suppressed), union_ex(extruded));
}

bool has_multiple_used_nozzle_diameters(const PrintConfig &print_config, const std::vector<unsigned int> &filament_ids)
{
    double first = 0.;
    for (unsigned int filament_id : filament_ids) {
        const double diameter = nozzle_diameter_for_filament(print_config, filament_id + 1);
        if (diameter <= EPSILON)
            continue;
        if (first <= EPSILON)
            first = diameter;
        else if (std::abs(diameter - first) > EPSILON)
            return true;
    }
    return false;
}

size_t adaptive_layer_band_size(double nozzle_diameter, double min_nozzle_diameter, double base_layer_height)
{
    return adaptive_layer_band_size(nozzle_diameter, min_nozzle_diameter, base_layer_height,
                                    adaptive_layer_height_range(nozzle_diameter));
}

size_t adaptive_layer_band_size(double nozzle_diameter, double min_nozzle_diameter, double base_layer_height,
                                const AdaptiveLayerHeightRange &range)
{
    if (nozzle_diameter <= EPSILON || min_nozzle_diameter <= EPSILON || base_layer_height <= EPSILON)
        return 1;

    // A nozzle that IS the object's reference already prints the slicing grid: its band is one layer, always.
    // Without this, the min-height growth below would inflate it to 2 whenever the base layer height sits under
    // 0.2 x nozzle (0.4 at 0.07 gets 2), so the same object would merge on a mixed-diameter plate and not on a
    // single-diameter one. The caller's reference is this object's wall nozzles; ratio 1 means no merge.
    if (nozzle_diameter <= min_nozzle_diameter + EPSILON)
        return 1;

    // The diameter ratio is how many of the user's base layers a larger nozzle covers with one extrusion.
    // The stack itself is sliced at object_config.layer_height; min_nozzle_diameter is only this ratio's
    // denominator, not a grid the layers sit on.
    size_t size = size_t(std::max(1., std::floor(nozzle_diameter / min_nozzle_diameter + 0.5)));
    // A base layer height well below this nozzle's printable minimum leaves the ratio too thin to
    // extrude, so the band grows until the nozzle can lay it down in one go.
    while (double(size) * base_layer_height + EPSILON < range.min_height)
        ++size;
    // The window wins over the ratio: a band the nozzle cannot extrude is worse than a thinner one.
    while (size > 1 && double(size) * base_layer_height > range.max_height + EPSILON)
        -- size;
    return double(size) * base_layer_height + EPSILON < range.min_height ? 1 : size;
}

// Cover [bottom_idx, top_idx] with consecutive bands, every one of them inside the printable window and as
// close to band_size layers as the window allows. Returns false when no legal cover exists, which means the
// span is thinner than a single extrusion of this nozzle.
static bool cover_span_with_bands(
    const std::vector<double>      &layer_heights,
    size_t                          bottom_idx,
    size_t                          top_idx,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    std::vector<AdaptiveLayerBand> &bands)
{
    bands.clear();
    if (bottom_idx > top_idx || top_idx >= layer_heights.size())
        return false;

    const size_t layer_count = top_idx - bottom_idx + 1;
    const size_t unreachable = std::numeric_limits<size_t>::max();
    // cost[i] is how far the bands covering the first i layers stray from band_size in total.
    std::vector<size_t> cost(layer_count + 1, unreachable);
    std::vector<size_t> prev(layer_count + 1, 0);
    cost[0] = 0;
    for (size_t end = 1; end <= layer_count; ++ end) {
        double height = 0.;
        for (size_t begin = end; begin-- > 0;) {
            height += layer_heights[bottom_idx + begin];
            if (height > height_range.max_height + EPSILON)
                break;
            if (cost[begin] == unreachable || ! height_range.contains(height))
                continue;
            const size_t size    = end - begin;
            const size_t penalty = size > band_size ? size - band_size : band_size - size;
            // Ties go to the band found last, i.e. to the thickest one, which is also the fastest.
            if (cost[begin] + penalty <= cost[end]) {
                cost[end] = cost[begin] + penalty;
                prev[end] = begin;
            }
        }
    }
    if (cost[layer_count] == unreachable)
        return false;

    for (size_t end = layer_count; end > 0; end = prev[end]) {
        AdaptiveLayerBand band { bottom_idx + prev[end], bottom_idx + end - 1, 0. };
        for (size_t layer_idx = band.bottom_idx; layer_idx <= band.top_idx; ++ layer_idx)
            band.merged_height += layer_heights[layer_idx];
        bands.emplace_back(band);
    }
    std::reverse(bands.begin(), bands.end());
    return true;
}

// Same cost as cover_span_with_bands(), but a span starting at the object base is laid out from the
// bottom up: on a tie a regular band_size band wins, so the remainder of the stack ends up at the top and
// the first layer of a coarse nozzle no longer depends on the object height.
static bool cover_span_from_base(
    const std::vector<double>      &layer_heights,
    size_t                          bottom_idx,
    size_t                          top_idx,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    std::vector<AdaptiveLayerBand> &bands)
{
    if (bottom_idx != 0)
        return cover_span_with_bands(layer_heights, bottom_idx, top_idx, band_size, height_range, bands);

    bands.clear();
    if (bottom_idx > top_idx || top_idx >= layer_heights.size())
        return false;

    const size_t layer_count = top_idx - bottom_idx + 1;
    const size_t unreachable = std::numeric_limits<size_t>::max();
    // cost[i] is how far the bands covering the layers from i up to the span top stray from band_size.
    std::vector<size_t> cost(layer_count + 1, unreachable);
    std::vector<size_t> next(layer_count + 1, 0);
    cost[layer_count] = 0;
    for (size_t begin = layer_count; begin-- > 0;) {
        double height = 0.;
        for (size_t end = begin + 1; end <= layer_count; ++ end) {
            height += layer_heights[bottom_idx + end - 1];
            if (height > height_range.max_height + EPSILON)
                break;
            if (cost[end] == unreachable || ! height_range.contains(height))
                continue;
            const size_t size    = end - begin;
            const size_t penalty = size > band_size ? size - band_size : band_size - size;
            const size_t total   = cost[end] + penalty;
            // Ties keep a regular band, otherwise go to the thickest one, which is also the fastest.
            if (total < cost[begin] || (total == cost[begin] && next[begin] - begin != band_size)) {
                cost[begin] = total;
                next[begin] = end;
            }
        }
    }
    if (cost[0] == unreachable)
        return false;

    for (size_t begin = 0; begin < layer_count; begin = next[begin]) {
        AdaptiveLayerBand band { bottom_idx + begin, bottom_idx + next[begin] - 1, 0. };
        for (size_t layer_idx = band.bottom_idx; layer_idx <= band.top_idx; ++ layer_idx)
            band.merged_height += layer_heights[layer_idx];
        bands.emplace_back(band);
    }
    return true;
}

std::vector<AdaptiveLayerBand> build_adaptive_layer_bands(
    const std::vector<double>      &layer_heights,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    const std::vector<uint8_t>     &band_tops)
{
    std::vector<AdaptiveLayerBand> bands;
    // The first band starts at the object base. It is still extruded on its top layer, with a height equal
    // to the complete span, so its lower face stays on the bed or on the object's raft/support substrate.
    // Callers propagate that object-base contact separately from the physical group-top layer id.
    const size_t first_layer_idx = 0;
    if (band_size < 2 || layer_heights.size() < 2)
        return bands;

    const size_t last_idx = layer_heights.size() - 1;
    // Every marked layer closes a segment, and so does the top of the stack. Bands never straddle a
    // segment boundary, which is what keeps a marked layer from being swallowed and decimated away.
    std::vector<size_t> segment_tops;
    for (size_t layer_idx = first_layer_idx; layer_idx < last_idx; ++ layer_idx)
        if (layer_idx < band_tops.size() && band_tops[layer_idx])
            segment_tops.emplace_back(layer_idx);
    segment_tops.emplace_back(last_idx);

    std::vector<AdaptiveLayerBand> segment_bands;
    size_t bottom_idx      = first_layer_idx;
    size_t last_bottom_idx = first_layer_idx;
    size_t last_band_count = 0;
    for (size_t i = 0; i < segment_tops.size(); ++ i) {
        const size_t top_idx = segment_tops[i];
        if (cover_span_from_base(layer_heights, bottom_idx, top_idx, band_size, height_range, segment_bands)) {
            last_bottom_idx = bottom_idx;
            last_band_count = segment_bands.size();
            bands.insert(bands.end(), segment_bands.begin(), segment_bands.end());
            bottom_idx = top_idx + 1;
            continue;
        }
        // Too thin for this nozzle to extrude on its own. Printability outranks the mark, so the segment
        // gives it up and joins the one above by simply not advancing bottom_idx.
        if (i + 1 < segment_tops.size())
            continue;
        // There is nothing above the last segment to join, so take the segment below back and re-cut both
        // at once. This is what keeps the top of the object merged when its tail is shorter than a band.
        if (last_band_count > 0 &&
            cover_span_from_base(layer_heights, last_bottom_idx, top_idx, band_size, height_range, segment_bands)) {
            bands.resize(bands.size() - last_band_count);
            bands.insert(bands.end(), segment_bands.begin(), segment_bands.end());
        }
        // Otherwise the whole stack is thinner than one extrusion of this nozzle and nothing merges.
    }
    // A cover may need single-layer groups to bridge a stretch the window cannot span, but such a group is
    // what not merging looks like, so it is not reported as a band.
    bands.erase(std::remove_if(bands.begin(), bands.end(),
                               [](const AdaptiveLayerBand &band) { return band.top_idx <= band.bottom_idx; }),
                bands.end());
    return bands;
}

size_t adaptive_first_slab_top(const std::vector<double> &layer_heights, double nozzle_diameter, const AdaptiveLayerHeightRange &range)
{
    if (layer_heights.size() < 2 || layer_heights.front() >= range.min_height - EPSILON)
        return 0;
    const double target = 0.5 * nozzle_diameter;
    size_t       best   = 0;
    double       best_d = std::numeric_limits<double>::max();
    double       height = layer_heights.front();
    for (size_t top = 1; top < layer_heights.size(); ++ top) {
        height += layer_heights[top];
        if (height > range.max_height + EPSILON)
            break;
        if (! range.contains(height))
            continue;
        const double d = std::abs(height - target);
        if (d < best_d - EPSILON) {
            best   = top;
            best_d = d;
        }
    }
    return best;
}

std::vector<AdaptiveLayerBand> build_adaptive_layer_ladder(
    const std::vector<double>      &layer_heights,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    const std::vector<uint8_t>     &band_tops,
    size_t                          first_slab_top,
    size_t                          ladder_slab_top)
{
    if (layer_heights.size() < 2 || first_slab_top >= layer_heights.size())
        return {};
    std::vector<AdaptiveLayerBand> bands;
    if (first_slab_top > 0) {
        AdaptiveLayerBand slab { 0, first_slab_top, 0. };
        for (size_t idx = 0; idx <= first_slab_top; ++ idx)
            slab.merged_height += layer_heights[idx];
        bands.emplace_back(slab);
    }
    // The ladder proper starts above the nozzle's bed slab, or on layer 1 when layer 0 prints as sliced.
    const size_t start = std::max(first_slab_top, ladder_slab_top) + 1;
    if (start + 1 < layer_heights.size()) {
        // band_tops is handed through as the step-3 planner did (it is relative to the cut stack); it is always
        // empty on the live path, see compute_adaptive_merge_groups().
        std::vector<AdaptiveLayerBand> above =
            build_adaptive_layer_bands(std::vector<double>(layer_heights.begin() + start, layer_heights.end()),
                                       band_size, height_range, band_tops);
        for (AdaptiveLayerBand &band : above) {
            band.bottom_idx += start;
            band.top_idx    += start;
            bands.emplace_back(band);
        }
    }
    return bands;
}

bool pull_adaptive_band_top_to_material(
    AdaptiveLayerBand                &band,
    const std::vector<double>        &layer_heights,
    const AdaptiveLayerHeightRange   &height_range,
    const std::vector<unsigned char> &has_material)
{
    if (band.bottom_idx > band.top_idx || band.top_idx >= layer_heights.size() ||
        band.top_idx >= has_material.size())
        return false;

    // The grid already placed a printable band here. Only the empty-top case needs a shorter top.
    if (has_material[band.top_idx])
        return true;

    size_t top = band.top_idx;
    while (top > band.bottom_idx && ! has_material[top])
        -- top;
    if (! has_material[top])
        return false;

    double height = 0.;
    for (size_t layer_idx = band.bottom_idx; layer_idx <= top; ++ layer_idx)
        height += layer_heights[layer_idx];
    // A single leftover step is not a band: it is what not merging looks like, and it is often
    // thinner than this nozzle can extrude. The caller then prints that layer unmerged, if at all.
    if (top <= band.bottom_idx || ! height_range.contains(height))
        return false;

    band.top_idx       = top;
    band.merged_height = height;
    return true;
}

// Cut a span of layers into consecutive printable groups that stay as close as possible to the nozzle's
// fixed band size. Returns false when no split works, which means the span cannot be extruded by this nozzle.
bool split_adaptive_layer_span(
    const std::vector<double>              &layer_heights,
    size_t                                  bottom_idx,
    size_t                                  top_idx,
    size_t                                  preferred_band_size,
    const AdaptiveLayerHeightRange         &height_range,
    std::vector<std::pair<size_t, size_t>> &groups)
{
    groups.clear();
    if (bottom_idx > top_idx || top_idx >= layer_heights.size() || preferred_band_size == 0)
        return false;
    const size_t layer_count = top_idx - bottom_idx + 1;
    // cost[i] is the total distance from the preferred band size over the first i layers.
    const size_t unreachable = std::numeric_limits<size_t>::max();
    std::vector<size_t> cost(layer_count + 1, unreachable);
    std::vector<size_t> prev(layer_count + 1, 0);
    cost[0] = 0;
    for (size_t end = 1; end <= layer_count; ++end) {
        double height = 0.;
        for (size_t begin = end; begin-- > 0;) {
            height += layer_heights[bottom_idx + begin];
            if (height > height_range.max_height + EPSILON)
                break;
            if (cost[begin] == unreachable || ! height_range.contains(height))
                continue;
            const size_t size    = end - begin;
            const size_t penalty = size > preferred_band_size ? size - preferred_band_size :
                                                                  preferred_band_size - size;
            // Prefer the thicker final band when two covers deviate equally from the fixed grid.
            if (cost[begin] + penalty <= cost[end]) {
                cost[end] = cost[begin] + penalty;
                prev[end] = begin;
            }
        }
    }
    if (cost[layer_count] == unreachable)
        return false;

    for (size_t end = layer_count; end > 0; end = prev[end])
        groups.emplace_back(bottom_idx + prev[end], bottom_idx + end - 1);
    std::reverse(groups.begin(), groups.end());
    return true;
}

double adaptive_band_reference_nozzle(const PrintConfig &print_config, const std::vector<unsigned int> &filament_ids)
{
    double smallest = 0.;
    for (unsigned int filament_id : filament_ids) {
        // filament_ids are 0-based (Print::used_printing_filaments / PrintObject::object_extruders);
        // nozzle_diameter_for_filament takes a 1-based config id.
        const double diameter = nozzle_diameter_for_filament(print_config, filament_id + 1);
        if (diameter > EPSILON && (smallest <= EPSILON || diameter < smallest))
            smallest = diameter;
    }
    return smallest;
}

AdaptiveLayerHeightRange adaptive_layer_height_range_for_filament(const PrintConfig &print_config, unsigned int filament_id)
{
    return adaptive_layer_height_range_for_nozzle(print_config, filament_id, {});
}

AdaptiveLayerHeightRange adaptive_layer_height_range_for_nozzle(const PrintConfig               &print_config,
                                                                unsigned int                     filament_id,
                                                                const std::vector<unsigned int> &used_filament_ids)
{
    // filament_id is 1-based. An unmapped mixed virtual id falls back to nozzle 0, so the
    // failure mode is a silently wrong nozzle rather than a crash.
    const double                   diameter = nozzle_diameter_for_filament(print_config, filament_id);
    const AdaptiveLayerHeightRange window   = adaptive_layer_height_range(diameter);
    if (filament_id == 0 || diameter <= EPSILON)
        return window;

    const size_t extruder       = physical_extruder_for_filament(print_config, filament_id);
    const size_t nozzle_count   = print_config.nozzle_diameter.values.size();
    const size_t filament_count = print_config.filament_diameter.values.size();

    // The extruder's limits were authored for the nozzle its preset carries. A rack slot (P4/P9) resolved for this
    // filament is a different nozzle, so the preset's limits say nothing about it and the diameter window alone
    // applies. This is what keeps an H3C 0.8 rack nozzle from inheriting the 0.4 preset's 0.28 ceiling.
    const bool extruder_limits_apply = extruder < nozzle_count &&
        std::abs(print_config.nozzle_diameter.values[extruder] - diameter) < EPSILON;

    // The filaments sharing this physical nozzle: the one asked about and every used filament mapped to the same
    // extruder at the same diameter. Where the limits are filament-sized vectors (Preset::normalize sizes them by
    // filament under single_extruder_multi_material) each of them may carry its own pair, and the band this
    // nozzle prints must satisfy all of them: the tightest wins.
    std::vector<size_t> sharers { size_t(filament_id - 1) };
    for (unsigned int used : used_filament_ids) {
        const unsigned int id = used + 1;
        if (id != filament_id && physical_extruder_for_filament(print_config, id) == extruder &&
            std::abs(nozzle_diameter_for_filament(print_config, id) - diameter) < EPSILON)
            sharers.emplace_back(size_t(used));
    }

    AdaptiveLayerHeightRange out = window;
    auto narrow = [&](const std::vector<double> &values, bool is_min) {
        // Filament-sized only when the vector cannot be the extruder-sized one (or SEMM says so). A slot past the
        // end of either layout is read nowhere, never through get_at()'s values.front() fallback.
        const bool by_filament = values.size() == filament_count &&
            (print_config.single_extruder_multi_material.value || values.size() != nozzle_count);
        auto apply = [&](size_t idx) {
            if (idx >= values.size() || values[idx] <= EPSILON)
                return;
            if (is_min)
                out.min_height = std::max(out.min_height, values[idx]);
            else
                out.max_height = std::min(out.max_height, values[idx]);
        };
        if (by_filament) {
            for (size_t idx : sharers)
                apply(idx);
        } else if (extruder_limits_apply) {
            apply(extruder);
        }
    };
    narrow(print_config.min_layer_height.values, true);
    narrow(print_config.max_layer_height.values, false);
    return out.min_height <= out.max_height + EPSILON ? out : window;
}

bool rack_nozzle_layer_height_limits(const PrintConfig &print_config, const std::vector<unsigned int> &used_filaments,
                                     RackLayerHeightLimit &out)
{
    unsigned int finest          = 0;
    double       finest_diameter = 0.;
    for (unsigned int filament : used_filaments) {
        const double d = filament == 0 ? 0. : nozzle_diameter_for_filament(print_config, filament);
        if (d > EPSILON && (finest == 0 || d < finest_diameter - EPSILON)) {
            finest          = filament;
            finest_diameter = d;
        }
    }
    if (finest == 0)
        return false;
    const size_t extruder = physical_extruder_for_filament(print_config, finest);
    if (extruder < print_config.nozzle_diameter.values.size() &&
        std::abs(print_config.nozzle_diameter.values[extruder] - finest_diameter) < EPSILON)
        return false; // the mounted nozzle: the preset's own limits apply
    std::vector<unsigned int> used_0based;
    for (unsigned int filament : used_filaments)
        if (filament > 0)
            used_0based.push_back(filament - 1);
    const AdaptiveLayerHeightRange range = adaptive_layer_height_range_for_nozzle(print_config, finest, used_0based);
    out.min_height      = range.min_height;
    out.max_height      = range.max_height;
    out.nozzle_diameter = finest_diameter;
    out.filament_id     = finest;
    return true;
}

AdaptiveLayerHeightRange adaptive_ladder_height_range(const AdaptiveLayerHeightRange &clamp, double nozzle_diameter,
                                                      double min_nozzle_diameter, double base_layer_height, double ceiling)
{
    // Two consecutive layer counts inside the window: every run of at least k * (k - 1) layers can be cut.
    auto tiles = [base_layer_height](const AdaptiveLayerHeightRange &range) {
        for (size_t k = 1; double(k + 1) * base_layer_height <= range.max_height + EPSILON; ++ k)
            if (range.contains(double(k) * base_layer_height))
                return true;
        return false;
    };
    if (ceiling > EPSILON && ceiling < std::max(clamp.max_height, nozzle_diameter) - EPSILON) {
        // The sliced layer itself always prints: no window can make it thinner.
        ceiling = std::max(ceiling, base_layer_height);
        for (const double top : { std::min(clamp.max_height, ceiling), ceiling }) {
            const AdaptiveLayerHeightRange held { std::min(clamp.min_height, top), top };
            if (tiles(held))
                return held;
        }
        return { std::min(base_layer_height, clamp.min_height), ceiling };
    }
    if (adaptive_layer_band_size(nozzle_diameter, min_nozzle_diameter, base_layer_height, clamp) < 2 || tiles(clamp))
        return clamp;
    const AdaptiveLayerHeightRange relaxed { clamp.min_height, std::max(clamp.max_height, nozzle_diameter) };
    return tiles(relaxed) ? relaxed : adaptive_layer_height_range(nozzle_diameter);
}

double adaptive_first_reachable_slab(const AdaptiveLayerHeightRange &range, double base_layer_height)
{
    if (!(base_layer_height > EPSILON) || range.max_height < range.min_height - EPSILON)
        return 0.;
    for (size_t k = 1; double(k) * base_layer_height <= range.max_height + EPSILON; ++ k)
        if (range.contains(double(k) * base_layer_height))
            return double(k) * base_layer_height;
    return 0.;
}

std::vector<MixedPlateLayerHeightIssue> mixed_plate_layer_height_issues(const PrintConfig &print_config,
                                                                        const std::vector<unsigned int> &used_filaments,
                                                                        double base_layer_height)
{
    std::vector<MixedPlateLayerHeightIssue> out;
    if (!(base_layer_height > EPSILON) || !has_multiple_used_nozzle_diameters(print_config, used_filaments))
        return out;
    // One entry per nozzle size, read through its first used filament (the tightest clamp of the filaments sharing it).
    std::vector<MixedPlateLayerHeightIssue> sizes;
    for (unsigned int filament : used_filaments) {
        const double diameter = nozzle_diameter_for_filament(print_config, filament + 1);
        if (!(diameter > EPSILON))
            continue;
        if (std::any_of(sizes.begin(), sizes.end(), [diameter](const MixedPlateLayerHeightIssue &s) { return std::abs(s.nozzle_diameter - diameter) < EPSILON; }))
            continue;
        MixedPlateLayerHeightIssue size;
        size.filament_id     = filament + 1;
        size.nozzle_diameter = diameter;
        size.range           = adaptive_layer_height_range_for_nozzle(print_config, filament + 1, used_filaments);
        sizes.push_back(size);
    }
    if (sizes.size() < 2)
        return out;
    std::sort(sizes.begin(), sizes.end(), [](const MixedPlateLayerHeightIssue &a, const MixedPlateLayerHeightIssue &b) {
        return a.nozzle_diameter < b.nozzle_diameter;
    });
    if (!sizes.front().range.contains(base_layer_height)) {
        sizes.front().finest = true;
        out.push_back(sizes.front());
    }
    for (size_t i = 1; i < sizes.size(); ++ i)
        if (adaptive_first_reachable_slab(sizes[i].range, base_layer_height) <= 0.)
            out.push_back(sizes[i]);
    return out;
}

// The 1-based filaments a config scope names for the features of a region: its extruder, then every feature filament
// that is set (0 means "the region's extruder"). Values not set in `scope` come from `fallback`.
static void append_region_filaments(const ConfigBase *scope, const ConfigBase *fallback, int region_extruder,
                                    std::vector<int> &out)
{
    static const char *const feature_keys[] = { "wall_filament", "outer_wall_filament", "sparse_infill_filament",
                                                "solid_infill_filament", "top_surface_filament", "bottom_surface_filament" };
    out.emplace_back(region_extruder);
    for (const char *key : feature_keys) {
        const ConfigOption *opt = scope != nullptr ? scope->option(key) : nullptr;
        if ((opt == nullptr || opt->getInt() == 0) && fallback != nullptr)
            opt = fallback->option(key);
        const int value = opt != nullptr ? opt->getInt() : 0;
        if (value > 0)
            out.emplace_back(value);
    }
}

// The 1-based filaments a part's region prints with, resolved the way PrintObject builds its PrintRegionConfig: the
// plate's process, then the object, then the volume (apply_to_print_region_config()). An "extruder" set on the object
// or the volume replaces the wall and infill filaments (the plate's defaults of filament 1 among them) and resets the
// outer wall and surface filaments to follow it; a feature filament set on the same scope then overrides that.
static std::vector<int> part_region_filaments(const ConfigBase &global, const ConfigBase &object, const ConfigBase &volume,
                                              int fallback_extruder, bool model_part)
{
    // wall, sparse, solid (0 = not set), then outer wall, top, bottom (0 = follow the walls).
    static const char *const keys[] = { "wall_filament", "sparse_infill_filament", "solid_infill_filament",
                                        "outer_wall_filament", "top_surface_filament", "bottom_surface_filament" };
    int value[6] = { 0, 0, 0, 0, 0, 0 };
    auto apply = [&](const ConfigBase &scope, bool use_extruder) {
        if (use_extruder)
            if (const ConfigOption *opt = scope.option("extruder"); opt != nullptr && opt->getInt() > 0) {
                value[0] = value[1] = value[2] = opt->getInt();
                value[3] = value[4] = value[5] = 0;
            }
        for (size_t i = 0; i < 6; ++ i)
            if (const ConfigOption *opt = scope.option(keys[i]); opt != nullptr && (i >= 3 || opt->getInt() > 0))
                value[i] = opt->getInt();
    };
    apply(global, false);
    apply(object, true);
    // keep_object_feature_filaments() (PrintObject.cpp): a part's "extruder" fills only the features its object
    // leaves unset; a feature the part sets itself still wins. A modifier's "extruder" still overrides everything.
    int object_value[6];
    std::copy(std::begin(value), std::end(value), std::begin(object_value));
    apply(volume, true);
    if (const ConfigOption *ext = volume.option("extruder"); model_part && ext != nullptr && ext->getInt() > 0)
        for (size_t i = 0; i < 6; ++ i) {
            const ConfigOption *own = volume.option(keys[i]);
            const ConfigOption *obj = object.option(keys[i]);
            if (obj != nullptr && (i >= 3 || obj->getInt() > 0) && own == nullptr)
                value[i] = object_value[i];
        }
    std::vector<int> out;
    for (size_t i = 0; i < 3; ++ i)
        out.emplace_back(value[i] > 0 ? value[i] : fallback_extruder);
    for (size_t i = 3; i < 6; ++ i)
        if (value[i] > 0)
            out.emplace_back(value[i]);
    return out;
}

MixedPlateBedFirstLayer mixed_plate_bed_first_layer(const Model &model, const DynamicPrintConfig &config)
{
    MixedPlateBedFirstLayer result;
    const auto *nozzles   = config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *diameters = config.option<ConfigOptionFloats>("filament_diameter");
    const auto *first     = config.option<ConfigOptionFloat>("initial_layer_print_height");
    if (nozzles == nullptr || nozzles->values.size() < 2 || diameters == nullptr || first == nullptr || first->value <= 0.)
        return result;
    // An automatic map on a grouping printer is the grouping's result, made after slicing: the nozzle a filament ends up
    // on is not known here.
    // An automatic map on a grouping printer is the grouping's result, made after slicing: a filament the per-nozzle chips
    // (filament_nozzle_assignment) do not place is on an unknown nozzle here.
    const size_t      nozzle_count  = nozzles->values.size();
    const bool        map_unknown   = is_bambu_grouping_machine(config, nozzle_count) && ! filament_map_decides_extruder(config, nozzle_count);
    std::vector<int>  assignment;
    if (const auto *opt = config.option<ConfigOptionInts>("filament_nozzle_assignment"))
        assignment = opt->values;
    const int filament_count = int(diameters->values.size());
    // Cheap exit before any geometry: every filament on one nozzle size (the usual plate).
    {
        double lo = std::numeric_limits<double>::max(), hi = 0.;
        for (int f = 1; f <= filament_count; ++ f) {
            const double d = nozzle_diameter_for_filament(config, unsigned(f));
            lo = std::min(lo, d);
            hi = std::max(hi, d);
        }
        if (hi <= lo + EPSILON)
            return result;
    }

    // One part, modifier, paint state or height range: its filaments and the lowest Z it reaches.
    struct Use { std::vector<int> filaments; double min_z; };
    std::vector<Use> uses;
    bool unknown = false;
    // A raft keeps the bed slab from being planned (PrintObject::bed_slab_allowed()). Review S5: a variable layer height
    // profile does not, so it is checked on the uniform stack below like any object; when the slicer then finds no slab
    // after all, PrintObject::make_perimeters() warns for that object.
    bool no_uniform_slab = false;
    // Review S5: each printable object's own layer height (per-object layer_height overrides the plate's).
    std::vector<double> object_layer_heights;
    const ConfigBase &global = config;
    auto support_on = [&](const ModelObject &object, const char *key) {
        const ConfigOption *opt = object.config.option(key);
        if (opt == nullptr)
            opt = global.option(key);
        if (opt == nullptr)
            return false;
        return opt->type() == coBool ? opt->getBool() : opt->getInt() > 0;
    };
    for (const ModelObject *object : model.objects) {
        std::vector<const ModelInstance *> printable;
        for (const ModelInstance *instance : object->instances)
            if (instance->is_printable())
                printable.emplace_back(instance);
        if (printable.empty())
            continue;
        const int object_extruder = std::max(1, object->config.has("extruder") ? object->config.opt_int("extruder") : 1);

        if (support_on(*object, "raft_layers"))
            no_uniform_slab = true;
        {
            const ConfigOption *opt = object->config.option("layer_height");
            if (opt == nullptr)
                opt = global.option("layer_height");
            if (opt != nullptr && opt->getFloat() > EPSILON)
                object_layer_heights.emplace_back(opt->getFloat());
        }
        // Support and raft rest on the bed. On Default (0) they print with whatever tool is active. A raft's is not known
        // here. Support on Default (no raft) prints its first layer with a tool already on that layer (ToolOrdering's
        // "don't care" joins a neighbour), so it adds no nozzle to the bed: the bed nozzles of the parts decide (owner hand
        // test 2026-12-03, plate 4: Default support kept a 0.8-only bed at the 0.2's 0.1 first layer, left empty).
        const bool raft = support_on(*object, "raft_layers");
        if (support_on(*object, "enable_support") || raft) {
            for (const char *key : { "support_filament", "support_interface_filament" }) {
                const ConfigOption *opt = object->config.option(key);
                if (opt == nullptr)
                    opt = global.option(key);
                const int value = opt != nullptr ? opt->getInt() : 0;
                if (value <= 0) {
                    if (raft)
                        unknown = true;
                } else
                    uses.push_back({ { value }, 0. });
            }
        }

        for (const ModelInstance *instance : printable) {
            const Transform3d object_trafo = instance->get_matrix();
            // Heights are measured from where slicing starts: the object's lowest point, or the bed for a sunk object.
            double object_min_z = std::numeric_limits<double>::max();
            for (const ModelVolume *volume : object->volumes)
                if (volume->is_model_part())
                    object_min_z = std::min(object_min_z, volume->mesh().transformed_bounding_box(object_trafo * volume->get_matrix()).min.z());
            const double base_z = std::max(0., object_min_z == std::numeric_limits<double>::max() ? 0. : object_min_z);
            for (const ModelVolume *volume : object->volumes) {
                if (! volume->is_model_part() && ! volume->is_modifier())
                    continue;
                const Transform3d trafo   = object_trafo * volume->get_matrix();
                const double      min_z   = volume->mesh().transformed_bounding_box(trafo).min.z() - base_z;
                int               extruder = volume->config.has("extruder") ? volume->config.opt_int("extruder") : 0;
                if (volume->is_modifier() && extruder <= 0) {
                    // A modifier without an extruder may still set feature filaments.
                    std::vector<int> features;
                    append_region_filaments(&volume->config.get(), nullptr, 0, features);
                    features.erase(std::remove(features.begin(), features.end(), 0), features.end());
                    if (! features.empty())
                        uses.push_back({ std::move(features), min_z });
                    continue;
                }
                if (extruder <= 0)
                    extruder = object_extruder;
                // The region's filaments as the slicer resolves them: the plate's feature filaments (filament 1 by
                // default) only where neither the object nor the volume sets an extruder.
                uses.push_back({ part_region_filaments(global, object->config.get(), volume->config.get(), extruder,
                                                volume->is_model_part()), min_z });

                if (volume->is_model_part() && volume->is_mm_painted()) {
                    std::vector<indexed_triangle_set> per_state;
                    volume->mmu_segmentation_facets.get_facets(*volume, per_state);
                    for (size_t state = 1; state < per_state.size(); ++ state) {
                        if (per_state[state].indices.empty())
                            continue;
                        double painted_min_z = std::numeric_limits<double>::max();
                        for (const stl_vertex &v : per_state[state].vertices)
                            painted_min_z = std::min(painted_min_z, (trafo * v.cast<double>()).z() - base_z);
                        uses.push_back({ { int(state) }, painted_min_z });
                    }
                }
            }
        }
        for (const auto &[range, range_config] : object->layer_config_ranges) {
            const int extruder = range_config.has("extruder") ? range_config.opt_int("extruder") : 0;
            Use use { {}, range.first };
            append_region_filaments(&range_config.get(), nullptr, extruder, use.filaments);
            use.filaments.erase(std::remove(use.filaments.begin(), use.filaments.end(), 0), use.filaments.end());
            if (! use.filaments.empty())
                uses.emplace_back(std::move(use));
        }
    }
    if (const ConfigOption *tower = config.option("enable_prime_tower"); tower != nullptr && tower->getBool())
        if (const ConfigOption *wt = config.option("wipe_tower_filament"); wt != nullptr && wt->getInt() > 0)
            uses.push_back({ { wt->getInt() }, 0. });
    if (unknown || uses.empty())
        return result;

    auto nozzle_of = [&config](int filament) { return nozzle_diameter_for_filament(config, unsigned(filament)); };
    double finest = std::numeric_limits<double>::max();
    double widest = 0.;
    for (const Use &use : uses)
        for (int filament : use.filaments) {
            // A mixed (virtual) filament prints with its components' nozzles.
            if (filament > filament_count)
                return result;
            if (map_unknown && assigned_nozzle_for_filament(assignment, nozzle_count, unsigned(filament)) < 0)
                return result;
            const double d = nozzle_of(filament);
            if (d <= EPSILON)
                return result;
            finest = std::min(finest, d);
            widest = std::max(widest, d);
        }
    if (widest <= finest + EPSILON)
        return result;

    // The finest nozzle among what reaches below `height`.
    auto bed_nozzle = [&](double height, int &filament) {
        double d_bed = std::numeric_limits<double>::max();
        for (const Use &use : uses)
            if (use.min_z < height - EPSILON)
                for (int f : use.filaments)
                    if (nozzle_of(f) < d_bed) {
                        d_bed    = nozzle_of(f);
                        filament = f;
                    }
        return d_bed;
    };
    int    filament = 0;
    double d_bed    = bed_nozzle(first->value, filament);
    if (d_bed == std::numeric_limits<double>::max())
        return result;
    // Half the bed nozzle's diameter, else the highest first layer down to a quarter of it that the finer filaments clear.
    if (d_bed > finest + EPSILON) {
        for (int step = int(std::lround(d_bed * 50.)); step >= int(std::lround(d_bed * 25.)); -- step) {
            const double height = step * 0.01;
            if (height <= first->value + EPSILON)
                break;
            int          f        = 0;
            const double d_height = bed_nozzle(height, f);
            if (std::abs(d_height - d_bed) > EPSILON)
                continue;
            result.height          = height;
            result.original        = first->value;
            result.nozzle_diameter = d_bed;
            result.filament_id     = unsigned(f);
            result.finest_nozzle   = finest;
            break;
        }
    }
    if (! result.raised()) {
        // The first layer stays (a finer filament is on the bed too, or too close to it). Name the widest bed nozzle it is
        // too thin for (below its range): Print::validate() warns.
        for (const Use &use : uses)
            if (use.min_z < first->value - EPSILON)
                for (int f : use.filaments)
                    if (const double d = nozzle_of(f); d > result.thin_nozzle + EPSILON &&
                        first->value < adaptive_layer_height_range(d).min_height - EPSILON) {
                        result.thin_nozzle          = d;
                        result.thin_nozzle_filament = unsigned(f);
                    }
        // A region on the bed that mixes that nozzle with another size (0.8 walls, 0.2 infill) is never merged: its fills
        // would have to be laid at the slab height by the finer nozzle. It prints the thin first layer, so it keeps the warning.
        bool thin_in_mixed_region = false;
        for (const Use &use : uses)
            if (use.min_z < first->value - EPSILON &&
                std::any_of(use.filaments.begin(), use.filaments.end(),
                            [&](int f) { return std::abs(nozzle_of(f) - result.thin_nozzle) <= EPSILON; }) &&
                std::any_of(use.filaments.begin(), use.filaments.end(),
                            [&](int f) { return std::abs(nozzle_of(f) - result.thin_nozzle) > EPSILON; }))
                thin_in_mixed_region = true;
        // Owner go 2026-12-02: that nozzle prints a bed slab instead (adaptive_first_slab_top()) whenever some whole number
        // of layers from the bed lands in its range. Only a nozzle no slab fits is left to warn about.
        result.thin_shared_region = result.thin_nozzle > 0. && thin_in_mixed_region;
        if (result.thin_nozzle > 0. && ! no_uniform_slab && ! thin_in_mixed_region) {
            // Every object's layer height has to give a slab (review S5).
            if (object_layer_heights.empty())
                object_layer_heights.emplace_back(first->value);
            const bool slab_fits = std::all_of(object_layer_heights.begin(), object_layer_heights.end(), [&](double base) {
                std::vector<double> heights(64, base);
                heights.front() = first->value;
                return adaptive_first_slab_top(heights, result.thin_nozzle, adaptive_layer_height_range(result.thin_nozzle)) > 0;
            });
            if (slab_fits) {
                result.thin_nozzle          = 0.;
                result.thin_nozzle_filament = 0;
                result.bed_slab             = true;
            }
        }
        result.original      = first->value;
        result.finest_nozzle = finest;
    }
    return result;
}

} // namespace Slic3r
