// override_target_takes (McpReach.hpp): which keys an object, part or height range takes. Part of libslic3r_gui, not
// libslic3r_automation, because it reads libslic3r's print config, which automation_tests do not link whole.

#include "McpReach.hpp"

#include "libslic3r/PrintConfig.hpp"

#include <set>
#include <string>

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

} // namespace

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
