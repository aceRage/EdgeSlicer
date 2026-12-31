// override_target_takes (McpReach.hpp): which keys an object, part or height range takes; the plate types; and a filament slot's colours. Part of libslic3r_gui, not
// libslic3r_automation, because it reads libslic3r's print config, which automation_tests do not link whole.

#include "McpReach.hpp"

#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/FilamentColorLibrary.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Showcase/MultiColourFilament.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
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

FilamentColourRequest parse_filament_colour(const nlohmann::json& value)
{
    FilamentColourRequest out;
    const auto            refuse = [&out](std::string why) {
        out.why = "filament_colour: " + std::move(why);
        return out;
    };
    static const char* const k_form = "give {slot, colours}, such as {\"slot\": 0, \"colours\": [\"#FF0000\", \"#0000FF\"]}";
    if (!value.is_object() || !value.contains("slot") || !value.contains("colours"))
        return refuse(k_form);
    for (auto it = value.begin(); it != value.end(); ++it)
        if (it.key() != "slot" && it.key() != "colours" && it.key() != "gradient")
            return refuse("no field \"" + it.key() + "\"; " + k_form);
    const nlohmann::json& slot = value["slot"];
    if (!slot.is_number_integer() || slot.get<std::int64_t>() < 0 || slot.get<std::int64_t>() > kMaxFilamentMapEntry)
        return refuse("slot is the filament's number in the sidebar's list, from 0");
    out.slot = slot.get<int>();
    if (value.contains("gradient")) {
        if (!value["gradient"].is_boolean())
            return refuse("gradient is true or false");
        out.gradient = value["gradient"].get<bool>();
    }
    const nlohmann::json colours = value["colours"].is_array() ? value["colours"] : nlohmann::json::array({value["colours"]});
    for (const nlohmann::json& colour : colours) {
        const std::string text = colour.is_string() ? colour.get<std::string>() : std::string();
        // Stricter than the app's own reading, which drops an alpha and takes a missing '#'.
        const std::string hex = text.size() == 7 && text.front() == '#' ? NormalizeFilamentHexColor(text) : std::string();
        if (hex.empty())
            return refuse("a colour is \"#RRGGBB\", not " + colour.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        out.colours.push_back(hex);
    }
    const std::size_t most = std::size_t(out.gradient ? MultiColour::GRADIENT_MAX_STOPS : MultiColour::MAX_COLOURS);
    const std::size_t least = out.gradient ? 2 : 1;
    if (out.colours.size() < least || out.colours.size() > most)
        return refuse(std::to_string(least) + " to " + std::to_string(most) + (out.gradient ? " colours for a gradient" : " colours"));
    return out;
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
