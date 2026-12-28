// override_target_takes (McpReach.hpp): which keys an object, part or height range takes; and the plate types. Part of libslic3r_gui, not
// libslic3r_automation, because it reads libslic3r's print config, which automation_tests do not link whole.

#include "McpReach.hpp"

#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

const std::set<std::string>& object_keys()
{
    static const std::set<std::string> keys = [] {
        std::set<std::string> out;
        for (const std::string& key : PrintObjectConfig().keys())
            out.insert(key);
        for (const std::string& key : PrintRegionConfig().keys())
            out.insert(key);
        return out;
    }();
    return keys;
}

const std::set<std::string>& part_keys()
{
    static const std::set<std::string> keys = [] {
        std::set<std::string> out;
        for (const std::string& key : PrintRegionConfig().keys())
            out.insert(key);
        for (const std::string& key : Slic3r::part_support_keys())
            out.insert(key);
        return out;
    }();
    return keys;
}

const std::set<std::string>& range_keys()
{
    static const std::set<std::string> keys = [] {
        std::set<std::string> out{"layer_height"};
        for (const std::string& key : PrintRegionConfig().keys())
            out.insert(key);
        return out;
    }();
    return keys;
}

// A plate type's name without case, spaces, '_' and '-'.
std::string plain_name(const std::string& name)
{
    std::string out;
    for (const char c : name)
        if (c != ' ' && c != '_' && c != '-')
            out += char(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

std::string bed_type_key_name(int type)
{
    for (const auto& [name, value] : ConfigOptionEnum<BedType>::get_enum_values())
        if (value == type)
            return name;
    return {};
}

BedTypeRequest resolve_bed_type(const std::optional<std::string>& wanted, bool for_plate, const std::vector<int>& offered)
{
    BedTypeRequest out;
    if (offered.empty()) {
        out.code = "one_bed_type";
        out.why  = "The selected printer has one plate type: there is none to choose";
        return out;
    }
    std::string names;
    for (const int type : offered)
        names += (names.empty() ? "" : ", ") + bed_type_key_name(type);
    if (!wanted || plain_name(*wanted) == plain_name(bed_type_key_name(btDefault))) {
        if (for_plate)
            return out; // btDefault
        out.code = "invalid_value";
        out.why  = "curr_bed_type of the project is one of " + names + "; only a plate (plate) can follow the project's";
        return out;
    }
    for (const int type : offered)
        if (type != btDefault && plain_name(*wanted) == plain_name(bed_type_key_name(type))) {
            out.type = type;
            return out;
        }
    out.code = "invalid_value";
    out.why  = "\"" + *wanted + "\" is no plate type this printer offers here: " + names;
    return out;
}

bool is_per_slot_setting(const std::string& key)
{
    const ConfigOptionDef* def = print_config_def.get(key);
    if (def == nullptr || def->is_scalar())
        return false;
    switch (def->type) {
    case coFloats:
    case coInts:
    case coPercents:
    case coBools:
    case coFloatsOrPercents:
    case coEnums: return true;
    default: break;
    }
    // Texts and points are mostly lists of any length; the ones a preset keeps per extruder or flow type are known.
    if (is_filament_flow_variant_option(key) || is_process_flow_variant_option(key) || is_printer_extruder_variant_option(key))
        return true;
    const std::vector<std::string>& per_extruder = print_config_def.extruder_option_keys();
    return key != "default_filament_profile" && // the names of the printer's own filaments, as many as there are
           std::find(per_extruder.begin(), per_extruder.end(), key) != per_extruder.end();
}

bool override_target_takes(OverrideTarget target, const std::string& key)
{
    if (target == OverrideTarget::Global)
        return false;
    if (key == "extruder")
        return true;
    switch (target) {
    case OverrideTarget::Object: return object_keys().count(key) != 0;
    case OverrideTarget::Part: return part_keys().count(key) != 0;
    case OverrideTarget::HeightRange: return range_keys().count(key) != 0;
    default: return false;
    }
}

}}} // namespace Slic3r::GUI::Mcp
