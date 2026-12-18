// Height-range CRUD: add, move, delete.
// Edge (mcp gaps PR-05 / Prusa Y4): add_height_range, move_height_range, delete_height_ranges.
// Options on an existing range stay on settings_set {target: "height_range", min_z, max_z}.
// Edge object indexes and min_z/max_z (same words as settings_get target object / height_range).
// Each mutation is one undo step. Not ported: Prusa set_height_range (covered by settings_set).
//
// Edge (mcp gaps PR-14): get_layer_height_profile / set_layer_height_profile — variable layer height
// profile pairs, plus Adaptive / Smooth / Reset (same math as the Prepare layers-editing overlay).

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/HeightPatternInput.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr double k_range_eps = 1e-4;

void refuse_while_busy(Plater& plater)
{
    if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
        fail("slicing", "A slice or job is running: wait for it (app_wait) first");
}

ObjectList& object_list()
{
    ObjectList* list = wxGetApp().obj_list();
    if (list == nullptr)
        fail("not_ready", "The object list is not up yet");
    return *list;
}

std::string topmost_undo_label(Plater& plater)
{
    std::string label;
    plater.undo_redo_topmost_string_getter(true, label);
    return label;
}

json ranges_json(const ModelObject& object)
{
    json out = json::array();
    for (const auto& [range, config] : object.layer_config_ranges)
        out.push_back({{"min_z", range.first}, {"max_z", range.second}, {"overrides", config.keys()}});
    return out;
}

double object_height_mm(const ModelObject& object)
{
    if (object.instances.empty())
        return 0.;
    return object.instance_bounding_box(0).size().z();
}

json object_ranges_reply(int object_index, const ModelObject& object, Plater& plater)
{
    return {{"object", object_index},
            {"name", object.name},
            {"object_height", object_height_mm(object)},
            {"height_ranges", ranges_json(object)},
            {"undo_label", topmost_undo_label(plater)}};
}

ModelObject& require_fff_object(Plater& plater, int object_index)
{
    if (plater.printer_technology() != ptFFF)
        fail("unsupported", "Height ranges are for FFF printers only");
    Model& model = plater.model();
    if (object_index < 0 || object_index >= int(model.objects.size()))
        fail("no_such_object", "No object " + std::to_string(object_index) + ": the project has " +
                                   std::to_string(model.objects.size()));
    ModelObject* object = model.objects[size_t(object_index)];
    if (object->instances.empty())
        fail("no_instance", "Object " + std::to_string(object_index) + " has no instance");
    return *object;
}

t_layer_config_ranges::iterator find_range(ModelObject& object, double min_z, double max_z)
{
    for (auto it = object.layer_config_ranges.begin(); it != object.layer_config_ranges.end(); ++it)
        if (std::abs(it->first.first - min_z) < k_range_eps && std::abs(it->first.second - max_z) < k_range_eps)
            return it;
    return object.layer_config_ranges.end();
}

double min_layer_height()
{
    const DynamicPrintConfig& config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    return std::max(0.01, config.opt_float("min_layer_height", 0));
}

// True when `candidate` overlaps another range (optionally ignoring `skip`).
bool range_overlaps(const t_layer_config_ranges& ranges, const t_layer_height_range& candidate,
                    const std::optional<t_layer_height_range>& skip = std::nullopt)
{
    for (const auto& [range, config] : ranges) {
        if (skip && std::abs(range.first - skip->first) < k_range_eps && std::abs(range.second - skip->second) < k_range_eps)
            continue;
        if (candidate.first < range.second - k_range_eps && range.first < candidate.second - k_range_eps)
            return true;
    }
    return false;
}

void validate_range_span(const t_layer_height_range& range, double object_height, const ModelObject& object)
{
    if (!std::isfinite(range.first) || !std::isfinite(range.second))
        fail("invalid_argument", "min_z and max_z must be numbers");
    if (range.first < -k_range_eps)
        fail("below_object", "The range starts below the object (min_z < 0)");
    if (range.second > object_height + k_range_eps)
        throw ToolFailure("The range ends above the object (max_z " + std::to_string(range.second) + " > height " +
                              std::to_string(object_height) + " mm)",
                          {{"code", "above_object"}, {"object_height", object_height}, {"height_ranges", ranges_json(object)}});
    if (range.second - range.first < min_layer_height() - k_range_eps)
        fail("too_thin", "The range must be at least " + std::to_string(min_layer_height()) + " mm thick");
}

void refresh_ranges_ui(ObjectList& list, int object_index)
{
    list.refresh_height_pattern_rows(object_index);
}

json profile_pairs_json(const std::vector<coordf_t>& profile)
{
    json list = json::array();
    for (size_t i = 0; i + 1 < profile.size(); i += 2)
        list.push_back(json::array({profile[i], profile[i + 1]}));
    return list;
}

std::vector<coordf_t> parse_profile_pairs(const json& pairs)
{
    if (!pairs.is_array())
        fail("invalid_argument", "profile must be an array of [z, height] pairs");
    std::vector<coordf_t> out;
    out.reserve(pairs.size() * 2);
    for (const json& pair : pairs) {
        if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() || !pair[1].is_number())
            fail("invalid_argument", "Each profile entry must be [z, height] numbers");
        out.push_back(pair[0].get<double>());
        out.push_back(pair[1].get<double>());
    }
    if (!out.empty() && out.size() < 4)
        fail("invalid_argument", "A non-empty profile needs at least two [z, height] pairs");
    return out;
}

SlicingParameters slicing_params_for(const ModelObject& object)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        fail("not_ready", "No preset bundle yet");
    const DynamicPrintConfig full = bundle->full_config();
    return PrintObject::slicing_parameters(full, object, float(object.max_z()), Vec3d::Ones());
}

json layer_height_profile_reply(int object_index, const ModelObject& object, Plater& plater)
{
    const std::vector<coordf_t> profile = object.layer_height_profile.get();
    return {{"object", object_index},
            {"name", object.name},
            {"object_height", object_height_mm(object)},
            {"has_custom_layering", object.has_custom_layering()},
            {"profile", profile_pairs_json(profile)},
            {"pair_count", int(profile.size() / 2)},
            {"undo_label", topmost_undo_label(plater)}};
}

void refresh_vlh_ui(Plater& plater, int object_index)
{
    if (ObjectList* list = wxGetApp().obj_list(); list != nullptr)
        list->update_info_items(object_index);
    plater.changed_object(object_index);
}

} // namespace

void register_height_range_tools(CommandCatalog& catalog)
{
    NativeCommand add = change_tool(
        "add_height_range", L("Add height range"), "Objects",
        "Adds a height range to an object (FFF). The band between `min_z` and `max_z` (mm above the object's "
        "bottom; `max_z` defaults to the object height) prints with its own process overrides. The range must "
        "lie in the object and must not overlap another of its ranges. Default options are layer_height and "
        "extruder (0 = inherit); set further options afterwards with settings_set {target:\"height_range\", "
        "object, min_z, max_z, values}. One undo step. Reply: object, object_height, height_ranges, undo_label.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"min_z", {{"type", "number"}, {"minimum", 0}, {"description", "Lower height of the range, mm."}}},
                       {"max_z", {{"type", "number"}, {"minimum", 0}, {"description", "Upper height; default the object height."}}}},
                      {"object", "min_z"}),
        [](const json& args, ToolContext& ctx) {
            const int    object_index = arg_int(args, "object", -1);
            const double min_z        = arg_double(args, "min_z", 0);
            const bool   has_max      = args.is_object() && args.contains("max_z");
            const double max_z_arg    = arg_double(args, "max_z", 0);
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                refuse_while_busy(plater);
                ModelObject& object = require_fff_object(plater, object_index);
                ObjectList&  list   = object_list();
                const double height = object_height_mm(object);
                const t_layer_height_range range{min_z, has_max ? max_z_arg : height};
                if (range.first >= range.second)
                    fail("invalid_argument", "min_z must be below max_z");
                validate_range_span(range, height, object);
                if (range_overlaps(object.layer_config_ranges, range))
                    throw ToolFailure("The range overlaps another height range",
                                      {{"code", "overlaps"}, {"height_ranges", ranges_json(object)}});

                Plater::TakeSnapshot snapshot(&plater, "Add Height Range");
                object.layer_config_ranges[range].assign_config(list.get_default_layer_config(object_index));
                refresh_ranges_ui(list, object_index);
                plater.changed_object(object_index);
                return object_ranges_reply(object_index, object, plater);
            }));
        });
    catalog.add(add);

    NativeCommand move = change_tool(
        "move_height_range", L("Move height range"), "Objects",
        "Moves a height range of an object to new heights and keeps its options. Name the range with `min_z` "
        "and `max_z` from settings_get target object (or add_height_range). Give `new_min_z`, `new_max_z`, or "
        "both. The moved range must stay in the object and must not overlap another. One undo step.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"min_z", {{"type", "number"}, {"minimum", 0}, {"description", "Current lower height."}}},
                       {"max_z", {{"type", "number"}, {"minimum", 0}, {"description", "Current upper height."}}},
                       {"new_min_z", {{"type", "number"}, {"minimum", 0}, {"description", "New lower height; omit to keep."}}},
                       {"new_max_z", {{"type", "number"}, {"minimum", 0}, {"description", "New upper height; omit to keep."}}}},
                      {"object", "min_z", "max_z"}),
        [](const json& args, ToolContext& ctx) {
            const int    object_index = arg_int(args, "object", -1);
            const double min_z        = arg_double(args, "min_z", 0);
            const double max_z        = arg_double(args, "max_z", 0);
            const bool   has_new_min  = args.is_object() && args.contains("new_min_z");
            const bool   has_new_max  = args.is_object() && args.contains("new_max_z");
            const double new_min_z    = arg_double(args, "new_min_z", 0);
            const double new_max_z    = arg_double(args, "new_max_z", 0);
            if (!has_new_min && !has_new_max)
                fail("invalid_argument", "Give new_min_z, new_max_z or both");
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                refuse_while_busy(plater);
                ModelObject& object = require_fff_object(plater, object_index);
                ObjectList&  list   = object_list();
                auto         it     = find_range(object, min_z, max_z);
                if (it == object.layer_config_ranges.end())
                    throw ToolFailure("Object " + std::to_string(object_index) + " has no height range from " +
                                          std::to_string(min_z) + " to " + std::to_string(max_z) + " mm",
                                      {{"code", "no_such_range"}, {"height_ranges", ranges_json(object)}});
                if (height_pattern_owns_range(object, it->first))
                    fail("pattern_range", "That range belongs to a height colour pattern; edit the pattern instead");

                const t_layer_height_range current = it->first;
                const t_layer_height_range moved{has_new_min ? new_min_z : current.first,
                                                 has_new_max ? new_max_z : current.second};
                if (moved.first >= moved.second)
                    fail("invalid_argument", "new_min_z must be below new_max_z");
                const double height = object_height_mm(object);
                validate_range_span(moved, height, object);
                if (range_overlaps(object.layer_config_ranges, moved, current))
                    throw ToolFailure("The moved range overlaps another height range",
                                      {{"code", "overlaps"}, {"height_ranges", ranges_json(object)}});

                const bool changed = std::abs(moved.first - current.first) >= k_range_eps ||
                                     std::abs(moved.second - current.second) >= k_range_eps;
                if (changed) {
                    Plater::TakeSnapshot snapshot(&plater, "Edit Height Range");
                    ModelConfig config = std::move(it->second);
                    object.layer_config_ranges.erase(it);
                    object.layer_config_ranges[moved] = std::move(config);
                    refresh_ranges_ui(list, object_index);
                    plater.changed_object(object_index);
                }
                return object_ranges_reply(object_index, object, plater);
            }));
        });
    catalog.add(move);

    NativeCommand del = change_tool(
        "delete_height_ranges", L("Delete height ranges"), "Objects",
        "Deletes one height range of an object (`min_z` and `max_z`) or every editable height range (`all: "
        "true`; then leave min_z/max_z out). Ranges owned by a height colour pattern are left alone when "
        "deleting all. The band prints with the object's settings again. One undo step.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"min_z", {{"type", "number"}, {"minimum", 0}, {"description", "Lower height of the one range to delete."}}},
                       {"max_z", {{"type", "number"}, {"minimum", 0}, {"description", "Upper height of the one range to delete."}}},
                       {"all", prop("boolean", "True deletes every editable height range; then omit min_z and max_z. Default false.")}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const int  object_index = arg_int(args, "object", -1);
            const bool all          = arg_bool(args, "all", false);
            const bool has_min      = args.is_object() && args.contains("min_z");
            const bool has_max      = args.is_object() && args.contains("max_z");
            const double min_z      = arg_double(args, "min_z", 0);
            const double max_z      = arg_double(args, "max_z", 0);
            if (all && (has_min || has_max))
                fail("invalid_argument", "Give either min_z and max_z, or all: true, not both");
            if (!all && !(has_min && has_max))
                fail("invalid_argument", "Give min_z and max_z of the range to delete, or all: true");
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                refuse_while_busy(plater);
                ModelObject& object = require_fff_object(plater, object_index);
                ObjectList&  list   = object_list();

                if (all) {
                    bool any = false;
                    for (const auto& [range, config] : object.layer_config_ranges)
                        if (!height_pattern_owns_range(object, range)) {
                            any = true;
                            break;
                        }
                    if (any) {
                        Plater::TakeSnapshot snapshot(&plater, "Remove height ranges");
                        for (auto it = object.layer_config_ranges.begin(); it != object.layer_config_ranges.end();) {
                            if (height_pattern_owns_range(object, it->first))
                                ++it;
                            else
                                it = object.layer_config_ranges.erase(it);
                        }
                        refresh_ranges_ui(list, object_index);
                        plater.changed_object(object_index);
                    }
                    return object_ranges_reply(object_index, object, plater);
                }

                auto it = find_range(object, min_z, max_z);
                if (it == object.layer_config_ranges.end())
                    throw ToolFailure("Object " + std::to_string(object_index) + " has no height range from " +
                                          std::to_string(min_z) + " to " + std::to_string(max_z) + " mm",
                                      {{"code", "no_such_range"}, {"height_ranges", ranges_json(object)}});
                if (height_pattern_owns_range(object, it->first))
                    fail("pattern_range", "That range belongs to a height colour pattern; edit the pattern instead");

                Plater::TakeSnapshot snapshot(&plater, "Remove height range");
                object.layer_config_ranges.erase(it);
                refresh_ranges_ui(list, object_index);
                plater.changed_object(object_index);
                return object_ranges_reply(object_index, object, plater);
            }));
        });
    catalog.add(del);

    NativeCommand get_vlh = inspect_tool(
        "get_layer_height_profile", L("Get variable layer height profile"),
        "Reads an object's variable layer height profile: `profile` is [[z, height], ...] (mm above the object's "
        "bottom; empty when the object uses the process layer height), `pair_count`, `has_custom_layering` (profile "
        "or height ranges), and `object_height`. Same data the Prepare variable-layer-height editor shows. Read-only.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const int object_index = arg_int(args, "object", -1);
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                ModelObject& object = require_fff_object(plater, object_index);
                return layer_height_profile_reply(object_index, object, plater);
            }));
        });
    get_vlh.group = "Objects";
    catalog.add(get_vlh);

    NativeCommand set_vlh = change_tool(
        "set_layer_height_profile", L("Set variable layer height profile"), "Objects",
        "Sets an object's variable layer height profile, or runs the Prepare editor's Adaptive / Smooth / Reset. "
        "Give either `profile` ([[z, height], ...] mm; empty array clears to the process layer height) or `action`: "
        "`reset` (clear), `adaptive` (`quality` 0..1, default 0.5 — Quality/Speed), or `smooth` (`radius` 1..10 "
        "default 5, `keep_min` bool). Adaptive and Smooth use the same libslic3r math as the overlay. One undo "
        "step. Reply matches get_layer_height_profile plus undo_label.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"profile",
                        {{"type", "array"},
                         {"items", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
                         {"description", "[[z, height], ...] pairs; empty clears. Omit when using action."}}},
                       {"action", enum_prop({"reset", "adaptive", "smooth"}, "Editor action; omit when giving profile.")},
                       {"quality", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}, {"description", "Adaptive Quality/Speed; default 0.5."}}},
                       {"radius", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"description", "Smooth radius; default 5."}}},
                       {"keep_min", prop("boolean", "Smooth keep-min; default false.")}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const int         object_index = arg_int(args, "object", -1);
            const bool        has_profile  = args.is_object() && args.contains("profile");
            const std::string action       = arg_string(args, "action");
            const double      quality      = arg_double(args, "quality", 0.5);
            const int         radius       = arg_int(args, "radius", 5);
            const bool        keep_min     = arg_bool(args, "keep_min", false);
            if (has_profile == !action.empty()) // both given, or neither
                fail("invalid_argument", "Give either profile or action, not both and not neither");
            if (!action.empty() && action != "reset" && action != "adaptive" && action != "smooth")
                fail("invalid_argument", "action is reset, adaptive or smooth");
            if (action == "adaptive" && (quality < 0.0 || quality > 1.0))
                fail("invalid_argument", "quality must be between 0 and 1");
            if (action == "smooth" && (radius < 1 || radius > 10))
                fail("invalid_argument", "radius must be between 1 and 10");
            json profile_arg = has_profile ? args.at("profile") : json();
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                refuse_while_busy(plater);
                ModelObject& object = require_fff_object(plater, object_index);

                if (has_profile) {
                    const std::vector<coordf_t> profile = parse_profile_pairs(profile_arg);
                    Plater::TakeSnapshot snapshot(&plater, "Variable layer height - Set");
                    if (profile.empty())
                        object.layer_height_profile.clear();
                    else
                        object.layer_height_profile.set(profile);
                } else if (action == "reset") {
                    Plater::TakeSnapshot snapshot(&plater, "Variable layer height - Reset");
                    object.layer_height_profile.clear();
                } else if (action == "adaptive") {
                    Plater::TakeSnapshot snapshot(&plater, "Variable layer height - Adaptive");
                    const SlicingParameters params = slicing_params_for(object);
                    const std::vector<double> adaptive =
                        layer_height_profile_adaptive(params, object, float(quality));
                    object.layer_height_profile.set(std::vector<coordf_t>(adaptive.begin(), adaptive.end()));
                } else { // smooth
                    Plater::TakeSnapshot snapshot(&plater, "Variable layer height - Smooth all");
                    const SlicingParameters params = slicing_params_for(object);
                    std::vector<coordf_t>   profile = object.layer_height_profile.get();
                    PrintObject::update_layer_height_profile(object, params, profile);
                    const HeightProfileSmoothingParams smooth{unsigned(radius), keep_min};
                    const std::vector<double> smoothed = smooth_height_profile(
                        std::vector<double>(profile.begin(), profile.end()), params, smooth);
                    object.layer_height_profile.set(std::vector<coordf_t>(smoothed.begin(), smoothed.end()));
                }
                refresh_vlh_ui(plater, object_index);
                return layer_height_profile_reply(object_index, object, plater);
            }));
        });
    catalog.add(set_vlh);
}

}}} // namespace Slic3r::GUI::Mcp
