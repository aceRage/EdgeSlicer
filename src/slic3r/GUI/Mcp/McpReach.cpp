// The wx-free rules of the "settings reach" commands (McpReach.hpp). A unit of libslic3r_automation: no wx header.

#include "McpReach.hpp"

#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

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

bool override_key_required(OverrideTarget target, const std::string& key) { return target == OverrideTarget::HeightRange && key == "layer_height"; }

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

}}} // namespace Slic3r::GUI::Mcp
