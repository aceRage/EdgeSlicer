// Height-range CRUD: add, move, delete.
// Edge (mcp gaps PR-05 / Prusa Y4): add_height_range, move_height_range, delete_height_ranges.
// Options on an existing range stay on settings_set {target: "height_range", min_z, max_z}.
// Edge object indexes and min_z/max_z (same words as settings_get target object / height_range).
// Each mutation is one undo step. Not ported: Prusa set_height_range (covered by settings_set).
//
// Edge (mcp gaps PR-14): get_layer_height_profile / set_layer_height_profile — variable layer height
// profile pairs, plus Adaptive / Smooth / Reset (same math as the Prepare layers-editing overlay).

#include "slic3r/GUI/Mcp/McpReach.hpp"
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

ModelObject& require_fff_object(Plater& plater, int object_index, const char* what = "Height ranges are")
{
    if (plater.printer_technology() != ptFFF)
        fail("unsupported", std::string(what) + " for FFF printers only");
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

// Shape only (array of [number, number], at most kMaxLayerProfilePairs); the values are checked against the object by
// check_layer_height_profile. Runs on the server thread, before anything is touched.
std::vector<coordf_t> parse_profile_pairs(const json& pairs)
{
    if (!pairs.is_array())
        fail("invalid_argument", "profile must be an array of [z, height] pairs");
    if (pairs.size() > kMaxLayerProfilePairs)
        throw ToolFailure("A profile has at most " + std::to_string(kMaxLayerProfilePairs) + " [z, height] pairs; this one has " +
                              std::to_string(pairs.size()),
                          {{"code", "invalid_argument"}, {"rule", "pair_count"}, {"max_pairs", kMaxLayerProfilePairs}});
    std::vector<coordf_t> out;
    out.reserve(pairs.size() * 2);
    for (const json& pair : pairs) {
        if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() || !pair[1].is_number())
            fail("invalid_argument", "Each profile entry must be [z, height] numbers");
        out.push_back(pair[0].get<double>());
        out.push_back(pair[1].get<double>());
    }
    return out;
}

// The object's top as slicing takes it (PrintObject::update_slicing_parameters: ModelObject::max_z(), the first
// instance; the part of a sunk object above the bed).
double vlh_object_height(const ModelObject& object) { return object.max_z(); }

// The GUI offers the layer height editor only for an object that reaches above the bed (layers_height_allowed); for a
// fully sunk one PrintObject::slicing_parameters falls back to the raw mesh height, a height that never prints.
void require_above_bed(const ModelObject& object, int object_index)
{
    if (vlh_object_height(object) < EPSILON)
        fail("no_height", "Object " + std::to_string(object_index) + " is entirely below the bed: it has no layers to set");
}

// As the Prepare editor computes them (GLCanvas3D::LayersEditing::update_slicing_parameters): the full config, the
// object's top, and the shrinkage compensation of the plate's print (GLCanvas3D::set_config).
SlicingParameters slicing_params_for(Plater& plater, const ModelObject& object)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        fail("not_ready", "No preset bundle yet");
    const DynamicPrintConfig full = bundle->full_config();
    return PrintObject::slicing_parameters(full, object, float(vlh_object_height(object)), plater.fff_print().shrinkage_compensation());
}

// The layer_height of the object's height ranges: Adaptive and a profile made from ranges copy them in as they are.
std::vector<double> range_layer_heights(const ModelObject& object)
{
    std::vector<double> out;
    for (const auto& [range, config] : object.layer_config_ranges)
        if (const ConfigOption* opt = config.option("layer_height"); opt != nullptr)
            out.push_back(opt->getFloat());
    return out;
}

json profile_limits_json(const LayerProfileLimits& limits)
{
    return {{"object_height", limits.object_height},
            {"min_layer_height", limits.min_height},
            {"max_layer_height", limits.max_height},
            {"max_pairs", kMaxLayerProfilePairs}};
}

// Adaptive / Smooth results go through the same check as a raw profile: on an object shorter than its first layer
// Adaptive gives [[0, h1], [h1, h1]], which ends above the top, and the slicer would drop it while the reply said it
// was set. Refused with no_height in that case (the last_z rule), invalid_argument for any other rule.
void require_usable_result(const char* action, const SlicingParameters& params, const ModelObject& object,
                           const std::vector<double>& profile)
{
    const LayerProfileLimits limits = layer_profile_limits(params, range_layer_heights(object));
    const LayerProfileCheck  check  = check_layer_height_profile(profile, limits);
    if (check.ok())
        return;
    json details    = profile_limits_json(limits);
    details["code"] = check.rule == "last_z" ? "no_height" : "invalid_argument";
    details["rule"] = check.rule;
    throw ToolFailure(std::string(action) + " gives no profile the slicer can use for this object (is it shorter than its "
                          "first layer?): " + check.message,
                      details);
}

json layer_height_profile_reply(int object_index, const ModelObject& object, Plater& plater)
{
    const std::vector<coordf_t> profile = object.layer_height_profile.get();
    json reply = {{"object", object_index},
                  {"name", object.name},
                  {"object_height", vlh_object_height(object)},
                  {"has_custom_layering", object.has_custom_layering()},
                  {"profile", profile_pairs_json(profile)},
                  {"pair_count", int(profile.size() / 2)},
                  {"undo_label", topmost_undo_label(plater)}};
    if (profile.size() >= 2) {
        // PrintObject::update_layer_height_profile drops a profile that does not end at the top (e.g. the object was
        // scaled after the profile was made) and slices the process layer height / height ranges instead.
        reply["ends_at_top"] = std::abs(profile[profile.size() - 2] - vlh_object_height(object)) <= kLayerProfileZTolerance;
        // A stored profile is used before the height ranges: their layer_height no longer applies (their other
        // options still do).
        if (!object.layer_config_ranges.empty())
            reply["height_ranges_layer_height_ignored"] = true;
    }
    return reply;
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
        "Reads an object's STORED variable layer height profile (FFF). `profile` is [[z, height], ...] in mm above the "
        "object's bottom; it is empty when none is stored, and the layers then come from the process layer height or "
        "from the object's height ranges (`has_custom_layering` is true for a profile or height ranges). Also "
        "`pair_count`, `object_height` (the object's top as slicing takes it) and `undo_label` (the newest undo "
        "step). With a stored profile: `ends_at_top` (false = the slicer ignores the profile, e.g. the object was "
        "scaled since) and `height_ranges_layer_height_ignored` when the object has height ranges (the profile sets "
        "every layer height, unless mixed-filament dithering or height-weighted ranges rebuild the layers at slice "
        "time; the ranges' other options still apply). A profile read here with `ends_at_top` true can be given back "
        "to set_layer_height_profile unchanged while the printer and process presets stay the same (their min/max "
        "layer height bound it). Read-only.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const int object_index = arg_int(args, "object", -1);
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                ModelObject& object = require_fff_object(plater, object_index, "Layer heights are");
                return layer_height_profile_reply(object_index, object, plater);
            }));
        });
    get_vlh.group = "Objects";
    catalog.add(get_vlh);

    NativeCommand set_vlh = change_tool(
        "set_layer_height_profile", L("Set variable layer height profile"), "Objects",
        "Sets an object's variable layer height profile (FFF), or runs the Prepare editor's Adaptive / Smooth / "
        "Reset. Give either `profile` or `action`, not both. `profile`: [[z, height], ...] in mm above the object's "
        "bottom, an empty array clears it. A non-empty one needs 2 to 20000 pairs of finite numbers, the first z 0, "
        "z never going down, the last z at the object's top (`object_height` of get_layer_height_profile, within "
        "0.001), every height within the printer's min/max layer height (widened to the first layer height and the "
        "height ranges' layer heights); e.g. [[0, 0.2], [20, 0.2]] for a 20 mm object. Anything else is refused "
        "with invalid_argument and `rule` (pair_count, finite, first_z, ascending, last_z, height) plus `max_pairs`, "
        "and except for too many pairs also `object_height`, `min_layer_height`, `max_layer_height`. "
        "`action`: `reset` (clear), `adaptive` (`quality` 0..1, default 0.5: Quality/Speed) or `smooth` (`radius` "
        "1..10 default 5, `keep_min`); `quality` goes only with adaptive, `radius` / `keep_min` only with smooth. "
        "Adaptive and Smooth use the editor's math (same slicing parameters, shrinkage compensation included). A "
        "stored profile is used before the height ranges: their layer_height no longer applies (reply "
        "`height_ranges_layer_height_ignored`). A slice can still refuse or replace it: Organic tree supports take no "
        "variable layer height, mixed-filament dithering / height-weighted ranges rebuild the layers. Refused with "
        "no_height for a fully sunk object, and when Adaptive / Smooth give a profile the slicer would drop (an object "
        "shorter than its first layer: the result ends above the top); their results pass the same check as `profile`. One undo step, none when nothing changed "
        "(`changed`) or on a refusal. Reply as get_layer_height_profile plus `changed`.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"profile",
                        {{"type", "array"},
                         {"items", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}}},
                         {"description", "[[z, height], ...] pairs from z 0 to the object's top; empty clears. Omit when using action."}}},
                       {"action", enum_prop({"reset", "adaptive", "smooth"}, "Editor action; omit when giving profile.")},
                       {"quality", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}, {"description", "Adaptive only: Quality/Speed; default 0.5."}}},
                       {"radius", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"description", "Smooth only: radius; default 5."}}},
                       {"keep_min", prop("boolean", "Smooth only: keep the minimum heights; default false.")}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const int         object_index = arg_int(args, "object", -1);
            const bool        has_profile  = args.is_object() && args.contains("profile");
            const std::string action       = arg_string(args, "action");
            const bool        has_quality  = args.is_object() && args.contains("quality");
            const bool        has_radius   = args.is_object() && args.contains("radius");
            const bool        has_keep_min = args.is_object() && args.contains("keep_min");
            const double      quality      = arg_double(args, "quality", 0.5);
            const int         radius       = arg_int(args, "radius", 5);
            const bool        keep_min     = arg_bool(args, "keep_min", false);
            if (has_profile == !action.empty()) // both given, or neither
                fail("invalid_argument", "Give either profile or action, not both and not neither");
            if (!action.empty() && action != "reset" && action != "adaptive" && action != "smooth")
                fail("invalid_argument", "action is reset, adaptive or smooth");
            if (has_quality && action != "adaptive")
                fail("invalid_argument", "quality goes only with action adaptive");
            if ((has_radius || has_keep_min) && action != "smooth")
                fail("invalid_argument", "radius and keep_min go only with action smooth");
            if (!std::isfinite(quality) || quality < 0.0 || quality > 1.0)
                fail("invalid_argument", "quality must be between 0 and 1");
            if (radius < 1 || radius > 10)
                fail("invalid_argument", "radius must be between 1 and 10");
            // Parsed here, before anything is touched; checked against the object on the UI thread.
            const std::vector<coordf_t> profile_arg = has_profile ? parse_profile_pairs(args.at("profile")) : std::vector<coordf_t>();
            return ToolResult::ok(ctx.run_ui([=] {
                Plater&      plater = ui_plater();
                refuse_while_busy(plater);
                ModelObject& object = require_fff_object(plater, object_index, "Variable layer height is");
                require_above_bed(object, object_index);

                // Compute the new profile first: a refusal or a failure here leaves the object and the undo stack alone.
                std::vector<coordf_t> next;
                const char*           label = nullptr;
                if (has_profile) {
                    label = "Variable layer height - Set";
                    if (!profile_arg.empty()) {
                        const LayerProfileLimits limits =
                            layer_profile_limits(slicing_params_for(plater, object), range_layer_heights(object));
                        const LayerProfileCheck check =
                            check_layer_height_profile(std::vector<double>(profile_arg.begin(), profile_arg.end()), limits);
                        if (!check.ok()) {
                            json details = profile_limits_json(limits);
                            details["code"] = "invalid_argument";
                            details["rule"] = check.rule;
                            throw ToolFailure(check.message, details);
                        }
                        next = profile_arg;
                    }
                } else if (action == "reset") {
                    label = "Variable layer height - Reset";
                } else if (action == "adaptive") {
                    label = "Variable layer height - Adaptive";
                    const SlicingParameters   params   = slicing_params_for(plater, object);
                    const std::vector<double> adaptive = layer_height_profile_adaptive(params, object, float(quality));
                    require_usable_result("Adaptive", params, object, adaptive);
                    next.assign(adaptive.begin(), adaptive.end());
                } else { // smooth
                    label = "Variable layer height - Smooth all";
                    const SlicingParameters params  = slicing_params_for(plater, object);
                    std::vector<coordf_t>   profile = object.layer_height_profile.get();
                    PrintObject::update_layer_height_profile(object, params, profile);
                    const HeightProfileSmoothingParams smooth{unsigned(radius), keep_min};
                    const std::vector<double> smoothed = smooth_height_profile(
                        std::vector<double>(profile.begin(), profile.end()), params, smooth);
                    require_usable_result("Smooth", params, object, smoothed);
                    next.assign(smoothed.begin(), smoothed.end());
                }

                const bool changed = next != object.layer_height_profile.get();
                if (changed) {
                    Plater::TakeSnapshot snapshot(&plater, label);
                    if (next.empty())
                        object.layer_height_profile.clear();
                    else
                        object.layer_height_profile.set(next);
                    refresh_vlh_ui(plater, object_index);
                }
                json reply       = layer_height_profile_reply(object_index, object, plater);
                reply["changed"] = changed;
                return reply;
            }));
        });
    catalog.add(set_vlh);
}

}}} // namespace Slic3r::GUI::Mcp
