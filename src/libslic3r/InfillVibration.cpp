#include "InfillVibration.hpp"

#include "AppConfig.hpp"
#include "I18N.hpp"
#include "PrintBase.hpp"
#include "format.hpp"

#include <algorithm>

//! macro used to mark string used at localization, return same string
#define L(s) (s)
#define _(s) Slic3r::I18N::translate(s)

namespace Slic3r {

namespace {

// The pattern's name as the Sparse infill pattern list shows it.
std::string pattern_name(InfillPattern pattern)
{
    switch (pattern) {
    case ipHoneycomb:   return _(L("Honeycomb"));
    case ip3DHoneycomb: return _(L("3D Honeycomb"));
    case ipGyroid:      return _(L("Gyroid"));
    default:            return {};
    }
}

} // namespace

bool infill_pattern_vibrates(InfillPattern pattern)
{
    return pattern == ipHoneycomb || pattern == ip3DHoneycomb || pattern == ipGyroid;
}

void InfillVibrationCheck::note(InfillPattern pattern, unsigned int acceleration)
{
    if (acceleration < INFILL_VIBRATION_ACCELERATION || !infill_pattern_vibrates(pattern))
        return;
    m_acceleration = std::max(m_acceleration, acceleration);
    if (auto it = std::lower_bound(m_patterns.begin(), m_patterns.end(), pattern); it == m_patterns.end() || *it != pattern)
        m_patterns.insert(it, pattern);
}

std::string InfillVibrationCheck::message() const
{
    if (m_patterns.empty())
        return {};
    std::string names;
    for (InfillPattern pattern : m_patterns)
        names += (names.empty() ? "" : ", ") + pattern_name(pattern);
    return Slic3r::format(_(L("%1% infill at %2% mm/s² can make the printer vibrate and get noisy. Set the sparse infill "
                              "acceleration below %3% mm/s², or use the %4% pattern.")),
                          names, m_acceleration, INFILL_VIBRATION_ACCELERATION, _(L("Cross Hatch")));
}

bool slicing_warning_switched_off(const AppConfig *app_config, int message_id)
{
    if (message_id != int(PrintStateBase::SlicingInfillVibration) || app_config == nullptr)
        return false;
    // A config without the key warns, as the default does.
    const std::string value = app_config->get(INFILL_VIBRATION_WARN_CONFIG_KEY);
    return !value.empty() && !app_config->get_bool(INFILL_VIBRATION_WARN_CONFIG_KEY);
}

} // namespace Slic3r
