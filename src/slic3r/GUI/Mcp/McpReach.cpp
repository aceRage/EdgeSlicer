// The wx-free rules of the "settings reach" commands (McpReach.hpp). A unit of libslic3r_automation: no wx header,
// and nothing of libslic3r's print config (override_target_takes is in McpReachKeys.cpp, part of libslic3r_gui). The
// layer height profile check reads SlicingParameters, a plain struct of libslic3r.

#include "McpReach.hpp"

#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/Slicing.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::string page_key(const std::string& text)
{
    std::string out;
    for (char c : text)
        if (c != ' ' && c != '_' && c != '-')
            out += char(Slic3r::ascii_tolower(c));
    return out;
}

LayerPick refuse(const std::string& code, const std::string& message)
{
    LayerPick pick;
    pick.code    = code;
    pick.message = message;
    return pick;
}

// The index of the first layer whose top reaches z, or -1 when none does.
int layer_reaching(const std::vector<double>& zs, double z)
{
    constexpr double eps = 1e-6;
    for (size_t i = 0; i < zs.size(); ++i)
        if (zs[i] + eps >= z)
            return int(i);
    return -1;
}

std::string mm(double z)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.3f", z);
    return text;
}

} // namespace

bool parse_override_target(const std::string& word, OverrideTarget& out)
{
    if (word == "global")
        out = OverrideTarget::Global;
    else if (word == "object")
        out = OverrideTarget::Object;
    else if (word == "part")
        out = OverrideTarget::Part;
    else if (word == "height_range")
        out = OverrideTarget::HeightRange;
    else
        return false;
    return true;
}

const char* override_target_name(OverrideTarget target)
{
    switch (target) {
    case OverrideTarget::Object: return "object";
    case OverrideTarget::Part: return "part";
    case OverrideTarget::HeightRange: return "height_range";
    default: return "global";
    }
}

bool override_key_required(OverrideTarget target, const std::string& key) { return target == OverrideTarget::HeightRange && key == "layer_height"; }

std::string short_list_refusal(const std::string& key, std::size_t held, std::size_t given, const std::string& held_text)
{
    if (given >= held)
        return {};
    return key + " holds " + std::to_string(held) + " values, one per extruder or flow type (now " + held_text + "), and " +
           std::to_string(given) + (given == 1 ? " was" : " were") + " given: give all " + std::to_string(held) + " as a list";
}

const std::vector<std::string>& plate_position_keys()
{
    static const std::vector<std::string> keys{"wipe_tower_x", "wipe_tower_y"};
    return keys;
}

bool is_plate_position_key(const std::string& key)
{
    const auto& keys = plate_position_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

const std::vector<std::string>& project_config_keys()
{
    // Keep aligned with PresetBundle::s_project_options for the flush / filament-map family.
    static const std::vector<std::string> keys{"flush_volumes_matrix", "flush_multiplier", "filament_map",
                                               "filament_map_2",       "filament_volume_map", "filament_nozzle_map",
                                               "filament_map_mode"};
    return keys;
}

bool is_project_config_key(const std::string& key)
{
    const auto& keys = project_config_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

bool is_bed_type_key(const std::string& key) { return key == "curr_bed_type"; }

bool is_project_setting_key(const std::string& key) { return is_plate_position_key(key) || is_project_config_key(key) || is_bed_type_key(key); }

std::string check_project_config_value(const std::string& key, const std::vector<double>& values, std::size_t filaments,
                                       std::size_t extruders)
{
    const std::string count = std::to_string(filaments);
    for (const double v : values)
        if (!std::isfinite(v))
            return key + ": every value must be a finite number";
    if (key == "flush_volumes_matrix") {
        const std::size_t block = filaments * filaments;
        if (filaments == 0 || values.empty())
            return key + ": the project has no filament to flush between";
        const bool one_block = values.size() == block, per_extruder = extruders > 1 && values.size() == block * extruders;
        if (!one_block && !per_extruder)
            return key + ": " + std::to_string(values.size()) + " values; the project's " + count + " filaments take " +
                   std::to_string(block) + (extruders > 1 ? " (or " + std::to_string(block * extruders) + ", one block per extruder)" : "");
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (values[i] < 0. || values[i] > kMaxFlushVolume)
                return key + ": each volume is 0.." + std::to_string(int(kMaxFlushVolume)) + " mm3";
            const std::size_t in_block = i % block;
            if (in_block / filaments == in_block % filaments && values[i] > kFlushDiagonalEpsilon)
                return key + ": a filament flushes nothing into itself (the diagonal is 0, at most 0.5)";
        }
        return {};
    }
    if (key == "flush_multiplier") {
        if (values.size() != 1 || values.front() < 0. || values.front() > kMaxFlushMultiplier)
            return key + ": one number 0..3, as the Flushing volumes dialog takes";
        return {};
    }
    const bool map     = key == "filament_map";
    const bool map_any = map || key == "filament_map_2" || key == "filament_volume_map" || key == "filament_nozzle_map";
    if (!map_any)
        return {};
    // Not one entry per filament exactly: the app itself keeps a shorter map (a new project holds filament_map "1"
    // with two filaments; the slicer fills the rest), so writing the project's own value back must pass.
    if (values.empty() || values.size() > std::size_t(kMaxFilamentMapEntry))
        return key + ": 1.." + std::to_string(kMaxFilamentMapEntry) + " entries (one per filament; the project has " + count + ")";
    for (const double v : values) {
        if (v != std::floor(v))
            return key + ": every entry is a whole number";
        if (map && (v < 1. || v > double(extruders)))
            return key + ": every entry is an extruder 1.." + std::to_string(extruders);
        if (!map && (v < 0. || v > double(kMaxFilamentMapEntry)))
            return key + ": every entry is 0.." + std::to_string(kMaxFilamentMapEntry);
    }
    return {};
}

const std::vector<std::string>& plate_map_keys()
{
    static const std::vector<std::string> keys{"filament_map", "filament_map_mode"};
    return keys;
}

bool is_plate_map_key(const std::string& key)
{
    const auto& keys = plate_map_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

PlateMapRequest resolve_plate_map(const std::string& mode, const std::vector<double>* map, const std::vector<int>& own,
                                  std::size_t filaments, std::size_t extruders)
{
    const char* const k_map = "filament_map";
    const char* const k_mode = "filament_map_mode";
    auto refused = [](const char* key, const std::string& why) {
        PlateMapRequest out;
        out.key = key;
        out.why = std::string(key) + ": " + why;
        return out;
    };
    PlateMapRequest out;
    if (mode.empty() && map == nullptr)
        return refused(k_map, "nothing to change");
    if (!mode.empty() && mode != "Manual" && mode != "Auto For Flush")
        return refused(k_mode, "a plate takes Manual (with a filament_map of its own) or Auto For Flush");
    if (mode == "Auto For Flush") {
        if (map != nullptr)
            return refused(k_map, "a plate grouped automatically holds no map; use filament_map_mode Manual, or leave the mode out");
        out.ok = true;
        return out;
    }
    if (extruders < 2)
        return refused(map != nullptr ? k_map : k_mode, "the printer has one extruder, so a plate has no filament map of its own");
    if (map == nullptr) {
        if (own.empty())
            return refused(k_mode, "Manual needs a filament_map: the plate has none of its own");
        out.ok  = true;
        out.map = own;
        return out;
    }
    if (map->size() != filaments)
        return refused(k_map, std::to_string(map->size()) + " entries; a plate's own map has one per filament of the project (" +
                                  std::to_string(filaments) + ")");
    if (const std::string why = check_project_config_value(k_map, *map, filaments, extruders); !why.empty()) {
        out.key = k_map;
        out.why = why;
        return out;
    }
    out.ok = true;
    out.map.assign(map->begin(), map->end());
    return out;
}

int match_settings_page(const std::vector<PageName>& pages, const std::string& wanted)
{
    const std::string want = page_key(wanted);
    if (want.empty())
        return -1;
    for (size_t i = 0; i < pages.size(); ++i)
        if (page_key(pages[i].title) == want || page_key(pages[i].label) == want)
            return int(i);
    return -1;
}

const char* settings_view_name(ViewChoice choice)
{
    switch (choice) {
    case ViewChoice::Basic: return "basic";
    case ViewChoice::Bambu: return "bambu";
    case ViewChoice::Custom: return "custom";
    default: return "advanced";
    }
}

std::optional<ViewChoice> settings_view_by_name(const std::string& name)
{
    for (int i = 0; i < view_choice_count; ++i)
        if (name == settings_view_name(ViewChoice(i)))
            return ViewChoice(i);
    return std::nullopt;
}

namespace {

std::string text_of(const json& entry, const char* name)
{
    const auto it = entry.find(name);
    return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
}

template<class Parts> int index_by_key(const Parts& parts, const std::string& wanted)
{
    std::vector<PageName> names;
    for (const auto& part : parts)
        names.push_back({part.key, part.key});
    return match_settings_page(names, wanted);
}

CustomViewRefusal edit_custom_view_entry(CustomViewEditor& editor, const json& entry, bool show)
{
    if (!entry.is_object())
        return {"invalid_argument", "An entry of hide or show is {type, page, section} or {type, setting}", {}};
    const std::string    type = text_of(entry, "type");
    const CustomViewKind kind = type.empty() || type == "process" ? CustomViewKind::Process :
                                type == "filament"                ? CustomViewKind::Filament :
                                type == "printer"                 ? CustomViewKind::Printer :
                                                                    CustomViewKind::None;
    if (kind == CustomViewKind::None)
        return {"invalid_argument", "type is process, filament or printer", {}};
    const std::string setting = text_of(entry, "setting"), page = text_of(entry, "page"), section = text_of(entry, "section");
    if (setting.empty() == page.empty())
        return {"invalid_argument", "Give page (with section, or alone) or setting", {}};
    const auto& pages    = editor.catalogue().pages(kind);
    const auto  last_one = [](const std::string& name) {
        return CustomViewRefusal{"last_page", "No page of these settings would be left without " + name, name};
    };
    if (setting.empty()) {
        const int p = index_by_key(pages, page);
        if (p < 0)
            return {"no_such_page", "No page \"" + page + "\" in these settings", page};
        const int s = section.empty() ? -1 : index_by_key(pages[size_t(p)].sections, section);
        if (!section.empty() && s < 0)
            return {"no_such_section", "The page has no section \"" + section + "\"", section};
        return editor.set_shown(kind, p, s, -1, show) ? CustomViewRefusal() : last_one(section.empty() ? page : section);
    }
    bool found = false;
    for (size_t p = 0; p < pages.size(); ++p)
        for (size_t s = 0; s < pages[p].sections.size(); ++s) {
            const auto& rows = pages[p].sections[s].rows;
            for (size_t r = 0; r < rows.size(); ++r)
                // A row by any setting of it; it hides as a whole.
                if (std::any_of(rows[r].ids.begin(), rows[r].ids.end(), [&](const std::string& id) { return SettingsViewKeys::base_key(id) == setting; })) {
                    found = true;
                    if (!editor.set_shown(kind, int(p), int(s), int(r), show))
                        return last_one(setting);
                }
        }
    return found ? CustomViewRefusal() : CustomViewRefusal{"no_such_setting", "No row of these settings has \"" + setting + "\"", setting};
}

} // namespace

CustomViewRefusal edit_custom_view(CustomViewEditor& editor, const json& wanted)
{
    if (!wanted.is_object() || wanted.empty())
        return {"invalid_argument", "custom_view takes base, reset, hide and show", {}};
    if (const auto reset = wanted.find("reset"); reset != wanted.end() && reset->is_boolean() && reset->get<bool>())
        editor.reset_all();
    if (const std::string base = text_of(wanted, "base"); !base.empty()) {
        const std::optional<ViewChoice> choice = settings_view_by_name(base);
        if (!choice || *choice == ViewChoice::Custom)
            return {"invalid_argument", "base is basic, advanced or bambu", {}};
        editor.set_base(*choice);
    }
    for (const bool show : {true, false}) // what comes into view first: the last page may be exchanged in one call
        if (const auto list = wanted.find(show ? "show" : "hide"); list != wanted.end() && list->is_array())
            for (const json& entry : *list)
                if (CustomViewRefusal refusal = edit_custom_view_entry(editor, entry, show); !refusal.code.empty())
                    return refusal;
    return {};
}

bool has_layer_request(const json& args)
{
    return args.is_object() && (args.contains("layer") || args.contains("layer_range") || args.contains("layer_z") || args.contains("layer_z_range"));
}

LayerPick resolve_layer_request(const json& args, const std::vector<double>& zs, LayerSpan current)
{
    int given = 0;
    for (const char* key : {"layer", "layer_range", "layer_z", "layer_z_range"})
        given += args.is_object() && args.contains(key) ? 1 : 0;
    if (given == 0)
        return refuse("invalid_argument", "Give one of layer, layer_range, layer_z or layer_z_range");
    if (given > 1)
        return refuse("invalid_argument", "Give only one of layer, layer_range, layer_z and layer_z_range");
    if (zs.empty())
        return refuse("not_sliced", "The Preview shows no layers: slice the plate and show the Preview first");

    const int count = int(zs.size());
    auto      whole = [](const json& v) { return v.is_number_integer() || v.is_number_unsigned() || (v.is_number_float() && std::floor(v.get<double>()) == v.get<double>()); };
    auto      pair  = [](const json& v) { return v.is_array() && v.size() == 2 && v[0].is_number() && v[1].is_number(); };
    // Keeping the bottom: lowered to the new top when it was above it.
    auto      up_to = [&current](int top) {
        LayerPick pick;
        pick.ok         = true;
        pick.span.last  = top;
        pick.span.first = std::min(std::max(current.first, 0), top);
        return pick;
    };
    const std::string range_text = "layers are 1 to " + std::to_string(count);

    if (args.contains("layer")) {
        const json& v = args["layer"];
        if (!whole(v))
            return refuse("invalid_argument", "layer is a whole number");
        const double n = v.get<double>();
        if (n < 1 || n > count)
            return refuse("out_of_range", "No layer " + v.dump() + ": " + range_text);
        return up_to(int(n) - 1);
    }
    if (args.contains("layer_range")) {
        const json& v = args["layer_range"];
        if (!pair(v) || !whole(v[0]) || !whole(v[1]))
            return refuse("invalid_argument", "layer_range is [first, last], two whole numbers");
        const double a = v[0].get<double>(), b = v[1].get<double>();
        if (a > b)
            return refuse("invalid_argument", "layer_range: the first layer is above the last");
        if (a < 1 || b > count)
            return refuse("out_of_range", "layer_range " + v.dump() + " is outside the print: " + range_text);
        LayerPick pick;
        pick.ok   = true;
        pick.span = {int(a) - 1, int(b) - 1};
        return pick;
    }
    const std::string top_text = "the top layer is at " + mm(zs.back()) + " mm";
    if (args.contains("layer_z")) {
        const json& v = args["layer_z"];
        if (!v.is_number() || v.get<double>() < 0)
            return refuse("invalid_argument", "layer_z is a height in mm, 0 or more");
        const int top = layer_reaching(zs, v.get<double>());
        if (top < 0)
            return refuse("out_of_range", "No layer reaches " + mm(v.get<double>()) + " mm: " + top_text);
        return up_to(top);
    }
    const json& v = args["layer_z_range"];
    if (!pair(v) || v[0].get<double>() < 0)
        return refuse("invalid_argument", "layer_z_range is [low, high], two heights in mm, 0 or more");
    const double low = v[0].get<double>(), high = v[1].get<double>();
    if (low > high)
        return refuse("invalid_argument", "layer_z_range: the low height is above the high one");
    const int first = layer_reaching(zs, low), last = layer_reaching(zs, high);
    if (first < 0 || last < 0)
        return refuse("out_of_range", "No layer reaches " + mm(first < 0 ? low : high) + " mm: " + top_text);
    LayerPick pick;
    pick.ok   = true;
    pick.span = {first, last};
    return pick;
}

// ---- variable layer height profile --------------------------------------------------------------

LayerProfileLimits layer_profile_limits(const Slic3r::SlicingParameters& params, const std::vector<double>& extra_heights)
{
    LayerProfileLimits limits;
    limits.object_height = params.object_print_z_uncompensated_height();
    limits.min_height    = params.min_layer_height;
    limits.max_height    = params.max_layer_height;
    std::vector<double> heights = extra_heights;
    heights.push_back(params.first_object_layer_height);
    for (double h : heights)
        if (std::isfinite(h) && h > 0.) {
            limits.min_height = std::min(limits.min_height, h);
            limits.max_height = std::max(limits.max_height, h);
        }
    return limits;
}

LayerProfileCheck check_layer_height_profile(const std::vector<double>& profile, const LayerProfileLimits& limits)
{
    const std::size_t pairs = profile.size() / 2;
    if (profile.size() % 2 != 0 || pairs < 2 || pairs > kMaxLayerProfilePairs)
        return {"pair_count", "A profile needs 2 to " + std::to_string(kMaxLayerProfilePairs) + " [z, height] pairs; it has " +
                                  std::to_string(pairs)};
    for (std::size_t i = 0; i < profile.size(); ++i)
        if (!std::isfinite(profile[i]))
            return {"finite", "Pair " + std::to_string(i / 2) + " holds a number that is not finite"};
    if (std::abs(profile[0]) > kLayerProfileZTolerance)
        return {"first_z", "The first pair must start at z 0 (the object's bottom); it starts at " + mm(profile[0]) + " mm"};
    for (std::size_t i = 2; i < profile.size(); i += 2)
        if (profile[i] < profile[i - 2])
            return {"ascending", "z must not go down: pair " + std::to_string(i / 2) + " (z " + mm(profile[i]) +
                                     ") is below pair " + std::to_string(i / 2 - 1) + " (z " + mm(profile[i - 2]) + ")"};
    const double last_z = profile[profile.size() - 2];
    if (std::abs(last_z - limits.object_height) > kLayerProfileZTolerance)
        return {"last_z", "The last pair must end at the object's top, z " + mm(limits.object_height) + " mm (within " +
                              mm(kLayerProfileZTolerance) + "); it ends at " + mm(last_z) +
                              " mm. The slicer ignores a profile that does not"};
    for (std::size_t i = 1; i < profile.size(); i += 2)
        if (profile[i] < limits.min_height - kLayerProfileHeightTolerance ||
            profile[i] > limits.max_height + kLayerProfileHeightTolerance)
            return {"height", "Every height must be " + mm(limits.min_height) + " to " + mm(limits.max_height) +
                                  " mm (the printer's min/max layer height); pair " + std::to_string(i / 2) + " has " +
                                  mm(profile[i]) + " mm"};
    return {};
}

}}} // namespace Slic3r::GUI::Mcp
