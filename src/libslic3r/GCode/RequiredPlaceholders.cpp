#include "RequiredPlaceholders.hpp"

#include "../Config.hpp"
#include "../PrintBase.hpp"
#include "../PrintConfig.hpp"

#define L(s) (s)

namespace Slic3r {
namespace RequiredPlaceholders {

namespace {

bool bed_leveling_tool_set(const ConfigBase &config)
{
    const ConfigOption *opt = config.option("bed_leveling_tool");
    return opt != nullptr && opt->getInt() != 0;
}

// The printer's own choice, as Printer settings shows it. Print::wipe_tower_type() also makes every Bambu Lab
// printer Type 1; their change filament G-code reads flush_length, and a copy that drops it is not something the
// user picked Type 1 for, so only the explicit setting counts here.
bool tower_type1_chosen(const ConfigBase &config)
{
    const ConfigOption *opt = config.option("wipe_tower_type");
    return opt != nullptr && opt->getInt() == int(WipeTowerType::Type1);
}

} // namespace

const std::vector<Rule> &rules()
{
    static const std::vector<Rule> table = {
        { "bed_leveling_tool", "machine_start_gcode", "bed_leveling_extruder",
          L("it has no effect: the bed is leveled with the first tool the print uses"), int(PrintStateBase::SlicingBedLevelingToolIgnored),
          false, true, &bed_leveling_tool_set },
        { "wipe_tower_type", "change_filament_gcode", "flush_length",
          L("Type 1 purges only the prime volume at a filament change and colours may bleed"),
          int(PrintStateBase::SlicingTowerType1NoFlushLength), true, false, &tower_type1_chosen },
    };
    return table;
}

bool gcode_uses(const std::string &gcode, const std::string &placeholder) { return gcode.find(placeholder) != std::string::npos; }

bool is_missing(const Rule &rule, const ConfigBase &config, bool has_wipe_tower)
{
    if (rule.needs_wipe_tower && !has_wipe_tower)
        return false;
    const ConfigOption *gcode = config.option(rule.gcode_key);
    if (gcode == nullptr || config.option(rule.setting) == nullptr || !rule.active(config))
        return false;
    const auto *str = dynamic_cast<const ConfigOptionString *>(gcode);
    return str != nullptr && !gcode_uses(str->value, rule.placeholder);
}

std::vector<const Rule *> missing(const ConfigBase &config, bool has_wipe_tower)
{
    std::vector<const Rule *> out;
    for (const Rule &rule : rules())
        if (is_missing(rule, config, has_wipe_tower))
            out.push_back(&rule);
    return out;
}

const Rule *rule_for_warning_id(int warning_id)
{
    for (const Rule &rule : rules())
        if (rule.warning_id == warning_id)
            return &rule;
    return nullptr;
}

} // namespace RequiredPlaceholders
} // namespace Slic3r
