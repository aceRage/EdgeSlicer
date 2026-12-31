#include "PrintMode.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include <boost/algorithm/string/trim.hpp>

#include "Config.hpp"

namespace Slic3r {

namespace {

int print_mode_option_int(const ConfigBase &config, const char *key, int fallback)
{
    const ConfigOption *opt = config.option(key);
    return opt != nullptr ? opt->getInt() : fallback;
}

size_t print_mode_option_size(const ConfigBase &config, const char *key)
{
    const ConfigOption *opt = config.option(key);
    return opt != nullptr && opt->is_vector() ? static_cast<const ConfigOptionVectorBase *>(opt)->size() : 0;
}

thread_local int s_print_mode_forced_filament = 0;

} // namespace

PrintModeState resolve_print_mode(const ConfigBase &config)
{
    PrintModeState state;
    const ConfigOption *support = config.option("print_mode_support");
    if (support == nullptr || !support->getBool())
        return state;
    const int mode = print_mode_option_int(config, "print_mode", int(pmMulti));
    if (mode <= int(pmMulti) || mode > int(pmMirror))
        return state;
    const int nozzles = int(std::max<size_t>(1, print_mode_option_size(config, "nozzle_diameter")));
    const int tool    = print_mode_option_int(config, "print_mode_tool", 0);
    if (mode == int(pmSingle)) {
        state.mode     = pmSingle;
        state.tool     = std::clamp(tool, 0, nozzles - 1);
        state.filament = state.tool;
    } else {
        // Copy / Mirror need a second nozzle.
        if (nozzles < 2)
            return state;
        state.mode     = PrintModeType(mode);
        state.tool     = std::clamp(std::max(1, tool), 1, nozzles - 1);
        state.filament = 0;
    }
    return state;
}

const char *print_mode_gcode_name(PrintModeType mode)
{
    switch (mode) {
    case pmSingle: return "SINGLE";
    case pmCopy:   return "COPY";
    case pmMirror: return "MIRROR";
    default:       return "MULTI";
    }
}

void apply_print_mode_to_config(const PrintModeState &state, DynamicPrintConfig &config)
{
    if (!state.forced())
        return;
    // One filament: no tool change, so no prime tower.
    if (auto *tower = config.option<ConfigOptionBool>("enable_prime_tower"); tower != nullptr)
        tower->value = false;
    // A mode area of fewer than 4 points (the default 0x0) keeps the printer's own bed_exclude_area.
    if (const ConfigOptionPoints *area = print_mode_exclude_area(state, config); area != nullptr) {
        const Pointfs values = area->values;
        config.option<ConfigOptionPoints>("bed_exclude_area", true)->values = values;
    }
}

const ConfigOptionPoints *print_mode_exclude_area(const PrintModeState &state, const ConfigBase &config)
{
    if (!state.copy_or_mirror())
        return nullptr;
    const auto *area = config.option<ConfigOptionPoints>(state.mode == pmCopy ? "print_mode_copy_exclude_area" :
                                                                                 "print_mode_mirror_exclude_area");
    return area != nullptr && area->values.size() >= 4 ? area : nullptr;
}

bool bed_exclude_area_moves_project(const ConfigBase &config, const Pointfs &project_exclude_area)
{
    const auto *own = config.option<ConfigOptionPoints>("bed_exclude_area");
    if (own == nullptr || own->values.empty() || own->values == project_exclude_area)
        return false;
    // A sliced project carries the mode's area as its bed_exclude_area (apply_print_mode_to_config()).
    if (const ConfigOptionPoints *mode_area = print_mode_exclude_area(resolve_print_mode(config), config))
        return own->values.size() >= 3 && project_exclude_area != mode_area->values;
    return true;
}

std::string print_mode_fan_repeat_line(const std::string &line, const std::string &fan_name)
{
    if (fan_name.empty())
        return {};
    size_t i = line.find_first_not_of(" \t");
    if (i == std::string::npos)
        return {};
    // M107 (part fan off; the slicer writes "M106 S0" on Klipper, a custom G-code may write M107). M106 P<n> drives
    // another fan (P2 auxiliary, P3 chamber) and is not repeated.
    if (line.compare(i, 4, "M107") == 0 && (i + 4 == line.size() || Slic3r::is_ascii_space((unsigned char) line[i + 4]) || line[i + 4] == ';'))
        return "SET_FAN_SPEED FAN=" + fan_name + " SPEED=0\n";
    if (line.compare(i, 6, "M106 S") != 0)
        return {};
    i += 6;
    const char *begin = line.c_str() + i;
    char       *end   = nullptr;
    const double pwm  = std::strtod(begin, &end);
    if (end == begin)
        return {};
    // 0..255 to a 0..1 fraction with two decimals, trailing zeros dropped.
    const int hundredths = std::clamp(int(std::lround(std::clamp(pwm, 0., 255.) * 100. / 255.)), 0, 100);
    std::string speed = std::to_string(hundredths / 100);
    if (const int rest = hundredths % 100; rest != 0) {
        speed += '.';
        speed += char('0' + rest / 10);
        if (rest % 10 != 0)
            speed += char('0' + rest % 10);
    }
    return "SET_FAN_SPEED FAN=" + fan_name + " SPEED=" + speed + "\n";
}

std::string print_mode_repeat_fan_name(const PrintModeState &state, const ConfigBase &config)
{
    if (!state.copy_or_mirror())
        return {};
    const ConfigOption *flavor = config.option("gcode_flavor");
    if (flavor == nullptr || flavor->getInt() != int(gcfKlipper))
        return {};
    const auto *names = config.option<ConfigOptionStrings>("tool_part_fan_name");
    if (names == nullptr || size_t(state.tool) >= names->values.size())
        return {};
    std::string name = names->values[size_t(state.tool)];
    boost::trim(name);
    return name;
}

int print_mode_forced_filament() { return s_print_mode_forced_filament; }

PrintModeForcedFilamentScope::PrintModeForcedFilamentScope(int filament_1based) : m_previous(s_print_mode_forced_filament)
{
    s_print_mode_forced_filament = std::max(0, filament_1based);
}

PrintModeForcedFilamentScope::~PrintModeForcedFilamentScope() { s_print_mode_forced_filament = m_previous; }

void force_print_mode_filaments(PrintRegionConfig &config)
{
    const int filament = s_print_mode_forced_filament;
    if (filament <= 0)
        return;
    config.wall_filament.value          = filament;
    config.sparse_infill_filament.value = filament;
    config.solid_infill_filament.value  = filament;
    // 0 = follow the walls.
    config.outer_wall_filament.value     = 0;
    config.top_surface_filament.value    = 0;
    config.bottom_surface_filament.value = 0;
    config.ironing_filament.value        = 0;
}

void force_print_mode_filaments(PrintObjectConfig &config)
{
    if (s_print_mode_forced_filament <= 0)
        return;
    // 0 = the filament of the object, which is the forced one: supports never change the tool.
    config.support_filament.value           = 0;
    config.support_interface_filament.value = 0;
    config.brim_filament_id.value           = 0;
    // Support filament matching repaints support with the colours of the model it touches: nothing to match with one
    // filament, and its per-layer interface map must not bring another filament in.
    config.support_filament_matching.value = false;
}

} // namespace Slic3r
