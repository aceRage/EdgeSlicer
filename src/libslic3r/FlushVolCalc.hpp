#ifndef slic3r_FlushVolCalc_hpp_
#define slic3r_FlushVolCalc_hpp_

#include "libslic3r.h"
#include "Config.hpp"
#include "PrintConfig.hpp"

#include <string>
#include <vector>


namespace Slic3r {

extern const int g_min_flush_volume_from_support;
extern const int g_flush_volume_to_support;
// Orca #11778: relaxed from 800 so printers that need more purge (high flow, U1 colour changes) can keep it;
// the clamp only guards against extreme values typed in the UI.
inline constexpr int g_max_flush_volume = 20000;
// The upper end of the "Suggestion: Flushing Volume in range [min, max]" guidance (the old cap).
inline constexpr int g_typical_max_flush_volume = 800;

class FlushVolCalculator
{
public:
    FlushVolCalculator(int min, int max, float multiplier = 1.0f);
    // Edge: with a printer model set, a measured volume from FlushVolumeOverrides replaces the computed one.
    FlushVolCalculator(int min, int max, const std::string &printer_model)
        : FlushVolCalculator(min, max) { m_printer_model = printer_model; }
    ~FlushVolCalculator()
    {
    }

    int calc_flush_vol(unsigned char src_a, unsigned char src_r, unsigned char src_g, unsigned char src_b,
        unsigned char dst_a, unsigned char dst_r, unsigned char dst_g, unsigned char dst_b);

private:
    int m_min_flush_vol;
    int m_max_flush_vol;
    float m_multiplier;
    std::string m_printer_model;
};

// The flush volume of each filament pair of `config` by its colours, as the Flushing volumes dialog's Re-calculate gives
// it (support filaments and the printer's measured volumes included), for complete_flush_volumes(). `min_flush_volumes`:
// get_min_flush_volumes(). A pair with a filament whose colour is missing or unreadable, or past the first `known_colours`
// (the ones after them are only padding), has none.
FlushVolumeByColour flush_volumes_by_colour(const DynamicPrintConfig &config, std::vector<int> min_flush_volumes, size_t known_colours);

}

#endif
