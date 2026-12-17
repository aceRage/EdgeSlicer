#pragma once

// Settings that only work through a placeholder in the printer's machine G-code
// (tests/design_printer_gcode_sync.md, 5.4 / PR 2). A custom or old copied G-code without the placeholder silently
// ignores the setting, so the slicer warns (one non-critical warning per missing placeholder) and Printer settings
// says so when the setting changes. New features that read a placeholder add one row to rules().

#include <string>
#include <vector>

namespace Slic3r {

class ConfigBase;

namespace RequiredPlaceholders {

struct Rule
{
    const char *setting;          // the setting that asks for the feature
    const char *gcode_key;        // the machine G-code field that has to read it
    const char *placeholder;      // the placeholder that field has to use
    const char *effect;           // what happens without it; untranslated (L()), translate where shown
    int         warning_id;       // PrintStateBase::SlicingNotificationType of the slicing warning
    bool        needs_wipe_tower; // only matters when the print has a wipe tower
    bool        own_prompt;       // Printer settings has its own prompt for this row (bed leveling tool)
    bool (*active)(const ConfigBase &config); // the setting is not at its default (asks for the feature)
};

// Every row.
const std::vector<Rule> &rules();

// The G-code field uses the placeholder (any mention of its name).
bool gcode_uses(const std::string &gcode, const std::string &placeholder);

// The rule applies to this printer config and its G-code field lacks the placeholder. A config without the setting
// or the field never misses anything.
bool is_missing(const Rule &rule, const ConfigBase &config, bool has_wipe_tower);

// The rows the config misses. has_wipe_tower: the print has a wipe tower (rows needing one are skipped otherwise).
std::vector<const Rule *> missing(const ConfigBase &config, bool has_wipe_tower);

// A slicing warning id of one of the rows (the GUI adds the "Machine G-code" link to it).
const Rule *rule_for_warning_id(int warning_id);

} // namespace RequiredPlaceholders
} // namespace Slic3r
