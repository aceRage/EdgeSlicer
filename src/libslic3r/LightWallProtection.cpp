#include "LightWallProtection.hpp"

#include "ClipperUtils.hpp"
#include "Color.hpp"
#include "GCode/WipeTowerEstimate.hpp"
#include "Layer.hpp"
#include "MixedFilament.hpp"
#include "PrimeIntoModel.hpp"
#include "Print.hpp"

#include <algorithm>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

namespace Slic3r {

double filament_color_brightness(const std::string &color)
{
    ColorRGB rgb;
    if (! can_decode_color(color) || ! decode_color(color, rgb))
        return -1.;
    return 0.2126 * rgb.r() + 0.7152 * rgb.g() + 0.0722 * rgb.b();
}

// Whether tool changes of this plate purge into the infill at all (WipingExtrusions::mark_wiping_extrusions()).
static bool plate_flushes_into_infill(const Print &print)
{
    const PrintConfig &config = print.config();
    // Without a tower, a tool changer may prime in the infill.
    if (prime_into_model_state(print).active())
        return true;
    if (config.spiral_mode.value || ! print.has_wipe_tower() || print.extruders(true).size() < 2)
        return false;
    // A Type 2 tower only plans a flush on a printer whose filaments share a nozzle. The CLI sets is_BBL_printer() after
    // Print::apply(), which this is asked in, so the printer model decides too, as for the tower's rotation there.
    return print.wipe_tower_type() == WipeTowerType::Type1 ||
           resolve_wipe_tower_type(print.full_print_config()) == WipeTowerType::Type1 ||
           (config.purge_in_prime_tower.value && config.single_extruder_multi_material.value);
}

// filament_1based: as configured, so also a mixed filament, which counts by the colour it mixes to.
static bool is_light_filament(const Print &print, int filament_1based, double min_brightness)
{
    if (filament_1based <= 0)
        return false;
    const std::vector<std::string> &colors       = print.config().filament_colour.values;
    const size_t                    num_physical = colors.size();
    const MixedFilamentManager     &mixed        = print.mixed_filament_manager();
    const auto                      filament     = (unsigned int) filament_1based;
    std::string                     color;
    if (mixed.is_mixed(filament, num_physical)) {
        const MixedFilament *row = mixed.mixed_filament_from_id(filament, num_physical);
        // A picture on the walls has no one colour.
        if (row == nullptr || row->distribution_mode == int(MixedFilament::ImageWeighted))
            return false;
        color = row->display_color;
    } else if (size_t(filament) <= num_physical)
        color = colors[filament - 1];
    const double brightness = filament_color_brightness(color);
    return brightness >= 0. && brightness > min_brightness - EPSILON;
}

std::vector<double> light_wall_band_depths(const Print &print, const PrintObject &object)
{
    const PrintObjectConfig &config = object.config();
    const double             depth  = config.flush_light_wall_depth.value;
    if (! config.flush_light_wall_protection.value || ! config.flush_into_infill.value || depth <= 0. || ! plate_flushes_into_infill(print))
        return {};

    const double        min_brightness = 0.01 * config.flush_light_wall_brightness.value;
    std::vector<double> out(object.num_printing_regions(), 0.);
    bool                any = false;
    for (size_t region_id = 0; region_id < out.size(); ++ region_id) {
        const PrintRegionConfig &region = object.printing_region(region_id).config();
        // Without sparse infill nothing behind the walls takes a flush.
        if (region.wall_loops.value <= 0 || region.sparse_infill_density.value <= 0.)
            continue;
        // The band continues the inner walls. Behind a dark wall, outer or inner, there is nothing to protect.
        if (is_light_filament(print, outer_wall_filament_1based(region), min_brightness) &&
            is_light_filament(print, region.wall_filament.value, min_brightness)) {
            out[region_id] = depth;
            any            = true;
        }
    }
    if (! any)
        out.clear();
    return out;
}

void PrintObject::prepare_light_wall_bands()
{
    for (Layer *layer : m_layers)
        for (LayerRegion *layerm : layer->regions())
            layerm->light_wall_band.clear(); // Also those of an earlier slice with the setting on.
    if (m_light_wall_band_depths.empty())
        return;

    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t> &range) {
        for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
            m_print->throw_if_canceled();
            const LayerRegionPtrs &regions = m_layers[layer_idx]->regions();
            // What the walls of the layer enclose, up to their inner edge (fill_expolygons reaches into the walls by the
            // infill / wall overlap). Regions that share their walls are one area here, so the depth counts from walls
            // only, never from the line between two such regions.
            ExPolygons enclosed;
            for (size_t region_id = 0; region_id < regions.size() && region_id < m_light_wall_band_depths.size(); ++ region_id) {
                LayerRegion &layerm = *regions[region_id];
                const double depth  = m_light_wall_band_depths[region_id];
                if (depth <= 0. || layerm.fill_expolygons.empty())
                    continue;
                if (enclosed.empty()) {
                    for (const LayerRegion *other : regions)
                        append(enclosed, other->fill_no_overlap_expolygons.empty() ? other->fill_expolygons : other->fill_no_overlap_expolygons);
                    enclosed = closing_ex(enclosed, float(scale_(0.05)));
                }
                // What is left inside but too narrow for a line of infill belongs to the band.
                const float half_line = 0.5f * float(layerm.flow(frInfill).scaled_width());
                layerm.light_wall_band = diff_ex(layerm.fill_expolygons, offset2_ex(enclosed, - float(scale_(depth)) - half_line, half_line));
            }
        }
    });
    m_print->throw_if_canceled();
}

} // namespace Slic3r
