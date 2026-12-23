#pragma once

#include "PrintConfig.hpp"

#include <string>
#include <vector>

namespace Slic3r {

class AppConfig;

// Infill vibration notice. Honeycomb, 3D Honeycomb and Gyroid infill is made of many short direction changes, so at a
// high acceleration the machine vibrates and gets noisy. Bambu Studio warns from 10000 mm/s2 up, on the H3C and P3C only;
// EdgeSlicer warns on every printer. Advice only: nothing here changes the G-code.

// The sparse infill acceleration (mm/s2) from which the notice is given.
constexpr unsigned int INFILL_VIBRATION_ACCELERATION = 10000;

// The app config key of "Warn when infill can make the printer vibrate" (on by default, Preferences > Slicing).
constexpr const char *INFILL_VIBRATION_WARN_CONFIG_KEY = "warn_infill_vibration";

// The sparse infill patterns the notice is about.
bool infill_pattern_vibrates(InfillPattern pattern);

// Collects, during one G-code export, the sparse infill that is really printed. The caller passes the acceleration in
// force for the path: every override, percentage, nozzle or flow variant and machine limit already applied.
class InfillVibrationCheck
{
public:
    void reset() { m_patterns.clear(); m_acceleration = 0; }
    void note(InfillPattern pattern, unsigned int acceleration);
    bool found() const { return !m_patterns.empty(); }
    // The notice (translated), naming each pattern once in the order of the pattern enum; empty when nothing was found.
    std::string message() const;

private:
    std::vector<InfillPattern> m_patterns;          // sorted, unique
    unsigned int               m_acceleration { 0 }; // the highest one noted
};

// True for a slicing warning (PrintStateBase::Warning::message_id) the user switched off in Preferences. The Print keeps
// the warning; the places that show slicing warnings to the user (notifications, MCP, hub and app) leave it out.
bool slicing_warning_switched_off(const AppConfig *app_config, int message_id);

} // namespace Slic3r
