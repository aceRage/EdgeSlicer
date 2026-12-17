#include "MultiAcePurge.hpp"

#include "../PrintConfig.hpp"

#include <algorithm>
#include <cmath>

namespace Slic3r {
namespace MultiAcePurge {

int length_mm(double volume_mm3, double diameter)
{
    if (!(volume_mm3 > 0.) || !(diameter > 0.))
        return 0;
    const double area = 0.25 * PI * diameter * diameter;
    const double mm   = std::round(volume_mm3 / area);
    return int(std::clamp(mm, 1., double(MAX_LENGTH_MM)));
}

std::string set_length_line(int length_mm)
{
    return "ACE_SET_PURGE LENGTH=" + std::to_string(length_mm) + "\n";
}

std::string reset_line() { return "ACE_SET_PURGE RESET=1\n"; }

bool enabled(const PrintConfig &config) { return config.multiace_purge_from_flush_volumes.value && has_virtual_tools(config); }

namespace {

// The flushing volume (mm3) of a swap from `from` to `to`, by the flush matrix and its multiplier. A pair past the matrix
// (a 4 x 4 matrix with more filaments, as the CLI keeps without colours) takes the largest volume the matrix has, as the
// prime tower does for it (Print::_make_wipe_tower).
double flush_volume(const PrintConfig &config, size_t from, size_t to)
{
    const std::vector<double> &values = config.flush_volumes_matrix.values;
    const size_t               rows   = flush_matrix_layout(values.size(), config.nozzle_diameter.size()).filaments;
    double                     volume = 0.;
    if (from < rows && to < rows)
        volume = flush_volume_for_change(values, config.nozzle_diameter.size(), config.filament_map.values, from, to);
    else if (!values.empty())
        volume = *std::max_element(values.begin(), values.end());
    return volume * config.flush_multiplier.value;
}

} // namespace

int Tracker::held(int head) const
{
    auto it = m_held.find(head);
    return it == m_held.end() ? -1 : it->second;
}

std::string Tracker::before_toolchange(const PrintConfig &config, int tool)
{
    const std::vector<int> &map = config.physical_extruder_map.values;
    if (tool < 0 || size_t(tool) >= map.size())
        return {};
    const int head = map[size_t(tool)];
    const int from = held(head);
    m_held[head]   = tool;
    if (from < 0 || from == tool)
        return {};
    const double diameter = config.filament_diameter.get_at(size_t(tool));
    const int    length   = length_mm(flush_volume(config, size_t(from), size_t(tool)), diameter);
    return length > 0 ? set_length_line(length) : std::string();
}

} // namespace MultiAcePurge
} // namespace Slic3r
