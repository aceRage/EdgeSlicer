// The plates: what is on them, which one is current, and slicing.
// Edge, the MCP port (OrcaSlicer #17819): plate_list, plate_select and plate_slice, under upstream's
// names. plate_slice follows upstream's: it asks for the slice as the Slice button does (Plater::request_slice) and
// decides how it ended with upstream's run-status rules (Operations/RunStatus.hpp), from the counters Plater keeps
// of slice requests and background runs. Upstream's PlateOps layer is not ported: the few lines of it this needs are
// here. plate_slice slices and stops; export_gcode (ExportTools.cpp) writes mcp/out only — still no send/print.
//
// Edge (mcp gaps PR-02): get_gcode_layers reads per-layer stats from the plate's GCodeProcessorResult (Prusa Y5);
// plate_list / plate_slice also return slice warnings as text.
// Edge (mcp gaps PR-09): sliced plate replies also carry flush_g / filament_changes / filament_map / nozzle summary.
// Edge (mcp gaps PR-17): plate_list / plate_slice give each plate's `problems` with what they point at.
// Edge (mcp gaps PR-13): plate_list also returns print_history[] / was_sent (plate icon pop-up data).
//
// Edge (mcp gaps PR-04): plate_arrange runs Plater::arrange on one Edge plate (PREPARE_STATE_MENU), waits until
// idle. Not ported: plate rename / orient and the rest, the layer view commands. job_cancel is in AppTools.cpp.
// Edge (mcp gaps 19): plate_add is the 3D view's Add plate button, plate_delete the cross beside a plate.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ProblemText.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Operations/RunStatus.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/InfillVibration.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PlatePrintHistory.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <wx/glcanvas.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// The Plater, for a command that adds or takes away a plate.
Plater& plater_for_plates()
{
    Plater& plater = ui_plater();
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: wait for it (app_wait) first");
    if (!plater.get_ui_job_worker().is_idle())
        fail("busy", "The app is busy with another task; try again");
    return plater;
}

// The plates after such a command: how many, the current one and the objects on no plate.
json plates_after(Plater& plater)
{
    PartPlateList&     plates = plater.get_partplate_list();
    const ModelObjectPtrs& objects = plater.model().objects;
    json               loose  = json::array();
    for (size_t i = 0; i < objects.size(); ++i)
        if (!objects[i]->instances.empty() && plates.find_instance(int(i), 0) < 0)
            loose.push_back({{"index", i}, {"name", objects[i]->name}});
    return {{"count", plates.get_plate_count()}, {"current", plates.get_curr_plate_index()}, {"objects_on_no_plate", std::move(loose)}};
}

constexpr int k_default_layer_page = 100;
constexpr int k_maximum_layer_page = 500;

// Stable role keys for role_times_s (same names as GCode::extrusion_role_to_string_for_parser / Prusa enum names).
const char* extrusion_role_key(ExtrusionRole role)
{
    switch (role) {
    case erPerimeter:                return "Perimeter";
    case erExternalPerimeter:        return "ExternalPerimeter";
    case erOverhangPerimeter:        return "OverhangPerimeter";
    case erOverSupportPerimeter:     return "OverSupportPerimeter";
    case erInternalInfill:           return "InternalInfill";
    case erSolidInfill:              return "SolidInfill";
    case erTopSolidInfill:           return "TopSolidInfill";
    case erBottomSurface:            return "BottomSurface";
    case erBottomSurfaceOverSupport: return "BottomSurfaceOverSupport";
    case erBridgeInfill:
    case erInternalBridgeInfill:     return "BridgeInfill";
    case erGapFill:                  return "GapFill";
    case erIroning:                  return "Ironing";
    case erSkirt:                    return "Skirt";
    case erBrim:                     return "Brim";
    case erSupportMaterial:          return "SupportMaterial";
    case erSupportMaterialInterface: return "SupportMaterialInterface";
    case erSupportTransition:        return "SupportTransition";
    case erWipeTower:                return "WipeTower";
    case erCustom:                   return "Custom";
    case erMixed:                    return "Mixed";
    case erNone:
    default:                         return "Undefined";
    }
}

// What the G-code of a sliced plate does in one layer (Prusa collect_gcode_layers shape).
struct GCodeLayer
{
    float                          z{0.f};
    double                         time{0.};
    std::size_t                    tool_change_count{0};
    std::set<std::uint8_t>         extruders;
    std::map<ExtrusionRole, float> role_times;
};

std::vector<GCodeLayer> collect_gcode_layers(const std::vector<GCodeProcessorResult::MoveVertex>& moves)
{
    constexpr std::size_t normal_time = static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal);

    std::vector<GCodeLayer> layers;
    for (const GCodeProcessorResult::MoveVertex& move : moves) {
        // Preview-only actual-speed points carry no G-code time of their own.
        if (move.actual_speed_point)
            continue;
        if (move.layer_id >= layers.size())
            layers.resize(static_cast<std::size_t>(move.layer_id) + 1);

        GCodeLayer& layer     = layers[move.layer_id];
        const float move_time = move.time[normal_time];
        layer.time += move_time;

        if (move.type == EMoveType::Tool_change)
            ++layer.tool_change_count;

        if (move.type != EMoveType::Extrude)
            continue;

        layer.role_times[move.extrusion_role] += move_time;
        if (move.extrusion_role != erCustom) {
            layer.z = move.position.z();
            layer.extruders.insert(move.extruder_id);
        }
    }
    return layers;
}

json layer_to_json(std::size_t layer_index, const GCodeLayer& layer, bool include_roles)
{
    json slots = json::array();
    for (std::uint8_t slot : layer.extruders)
        slots.push_back(static_cast<int>(slot));
    json listed{{"index", layer_index},
                {"z", layer.z},
                {"time_s", layer.time},
                {"tool_changes", layer.tool_change_count},
                {"material_slots", std::move(slots)}};
    if (include_roles) {
        json role_times = json::object();
        for (const auto& [role, time] : layer.role_times)
            role_times[extrusion_role_key(role)] = time;
        listed["role_times_s"] = std::move(role_times);
    }
    return listed;
}

const char* step_name(PrintStep step)
{
    switch (step) {
    case psWipeTower:     return "wipe_tower";
    case psSkirtBrim:     return "skirt_brim";
    case psGCodeExport:   return "gcode_export";
    case psConflictCheck: return "conflict_check";
    default:              return "";
    }
}

const char* step_name(PrintObjectStep step)
{
    switch (step) {
    case posSlice:                    return "slice";
    case posPerimeters:               return "perimeters";
    case posEstimateCurledExtrusions: return "estimate_curled_extrusions";
    case posPrepareInfill:            return "prepare_infill";
    case posInfill:                   return "infill";
    case posIroning:                  return "ironing";
    case posContouring:               return "contouring";
    case posSupportMaterial:          return "support_material";
    case posSimplifyPath:
    case posSimplifySupportPath:
    case posSimplifyWall:
    case posSimplifyInfill:           return "simplify_path";
    case posDetectOverhangsForLift:   return "detect_overhangs_for_lift";
    default:                          return "";
    }
}

// What the app has said about a plate: `problems` and `warnings` (problems_json), and `checked`: "current", "outdated"
// (the project changed since the plate was last checked) or "no". The check before a slice is not run for this: what
// Plater noted of the last one is read (PartPlate::problems()), then the Print / PrintObject step messages, and of a
// sliced plate the G-code processor's SliceWarnings and the path conflict.
json plate_problems_json(PartPlate& plate, Plater& plater, bool sliced)
{
    std::vector<ListedProblem> problems;
    const Ops::PlateProblems&  noted = plate.problems();
    if (noted.slice_error())
        problems.push_back({"slice", *noted.slice_error(), {}});
    if (noted.validation_error())
        problems.push_back({"check", *noted.validation_error(), {}});
    for (const Ops::PlateProblem& check : noted.checks())
        problems.push_back({"check", check, {}});
    for (const Ops::PlateProblem& warning : noted.validation_warnings())
        problems.push_back({"check", warning, {}});

    PrintBase* print_base = nullptr;
    plate.get_print(&print_base, nullptr, nullptr);
    if (auto* print = dynamic_cast<Print*>(print_base)) {
        for (int step = 0; step < static_cast<int>(psCount); ++step) {
            const PrintStateBase::StateWithWarnings state =
                print->step_state_with_warnings(static_cast<PrintStep>(step));
            for (const PrintStateBase::Warning& warning : state.warnings)
                if (warning.current && !slicing_warning_switched_off(wxGetApp().app_config, warning.message_id))
                    problems.push_back({"slice", {false, warning.message, {}}, step_name(static_cast<PrintStep>(step))});
        }
        for (const PrintObject* object : print->objects()) {
            for (int step = 0; step < static_cast<int>(posCount); ++step) {
                const PrintStateBase::StateWithWarnings state =
                    object->step_state_with_warnings(static_cast<PrintObjectStep>(step));
                for (const PrintStateBase::Warning& warning : state.warnings)
                    if (warning.current)
                        problems.push_back({"slice", {false, warning.message, {{object->model_object()->id().id}}},
                                            step_name(static_cast<PrintObjectStep>(step))});
            }
        }
    }

    if (GCodeProcessorResult* result = sliced ? plate.get_slice_result() : nullptr; result != nullptr) {
        for (GCodeProcessorResult::SliceWarning warning : result->warnings) {
            if (warning.msg == NOT_GENERATE_TIMELAPSE)
                continue;
            std::string text = into_u8(Plater::get_slice_warning_string(warning));
            if (text.empty())
                text = warning.msg;
            if (!warning.params.empty()) {
                text += " [";
                for (size_t i = 0; i < warning.params.size(); ++i) {
                    if (i)
                        text += ", ";
                    text += warning.params[i];
                }
                text += "]";
            }
            problems.push_back({"gcode", {false, std::move(text), {}}, {}});
        }
        if (result->conflict_result) {
            const auto& conflict = *result->conflict_result;
            std::string text     = "Path conflict";
            if (!conflict._objName1.empty() || !conflict._objName2.empty()) {
                text += " between \"";
                text += conflict._objName1.empty() ? "wipe tower" : conflict._objName1;
                text += "\" and \"";
                text += conflict._objName2.empty() ? "wipe tower" : conflict._objName2;
                text += "\"";
            }
            if (conflict._height > 0)
                text += " at height " + std::to_string(conflict._height) + " mm";
            if (conflict.layer >= 0)
                text += " (layer " + std::to_string(conflict.layer) + ")";
            // Its notification jumps to the second one. The pointer is only compared: the print may have changed since.
            Ops::ProblemTarget target;
            if (const auto* print = dynamic_cast<const Print*>(print_base); print != nullptr && conflict._obj2 != nullptr)
                for (const PrintObject* object : print->objects())
                    for (const PrintInstance& instance : object->instances())
                        if (&instance == conflict._obj2) {
                            target.objects  = {object->model_object()->id().id};
                            target.instance = instance.model_instance != nullptr ? instance.model_instance->id().id : 0;
                        }
            problems.push_back({"gcode", {false, std::move(text), std::move(target)}, {}});
        }
    }

    // Held back for a reason none of the above gave.
    if (const std::optional<Ops::PlateProblem> blocker = plater.plate_validation_error(plate.get_index());
        blocker && std::none_of(problems.begin(), problems.end(), [](const ListedProblem& p) { return p.problem.error; }))
        problems.insert(problems.begin(), {"check", *blocker, {}});

    json       out     = problems_json(problems, object_lookup(plater));
    const bool current = plate.get_index() == plater.get_partplate_list().get_curr_plate_index();
    out["checked"]     = !noted.checked()                                                                        ? "no" :
                         (current ? !plater.is_background_process_update_scheduled() :
                                    noted.revision() == plater.content_revision()) ? "current" : "outdated";
    return out;
}

json print_history_json(const PartPlate& plate)
{
    json list = json::array();
    for (const PlateHistory::Entry& e : plate.print_history().newest_first()) {
        list.push_back({{"uid", e.uid},
                        {"time_utc", e.time_utc},
                        {"utc_offset_min", e.utc_offset_min},
                        {"connection", e.connection},
                        {"action", PlateHistory::action_key(e.action)},
                        {"file_name", e.file_name},
                        {"printer_name", e.printer_name},
                        {"printer_model", e.printer_model},
                        {"plate_number", e.plate_number},
                        {"plate_name", e.plate_name},
                        {"title", e.title},
                        {"time_estimate_s", e.time_estimate_s},
                        {"filament_g", e.filament_g}});
    }
    return list;
}

// One plate as plate_list gives it. `density` is filament_density of the full config, by filament slot.
json plate_json(PartPlateList& plates, int index, const std::vector<double>& density, Plater& plater)
{
    PartPlate* plate = plates.get_plate(index);
    json       out{{"index", index},
                   {"name", plate->get_plate_name()},
                   {"current", index == plates.get_curr_plate_index()},
                   {"locked", plate->is_locked()},
                   {"printable", plate->has_printable_instances()},
                   {"sliced", plate->is_slice_result_valid()},
                   {"was_sent", plate->print_history().was_sent()},
                   {"print_history", print_history_json(*plate)},
                   {"layer_commands", layer_commands_json(plater, index)}};
    json objects = json::array();
    for (const ModelObject* object : plate->get_objects_on_this_plate())
        objects.push_back(object->name);
    out["objects"] = std::move(objects);
    const GCodeProcessorResult* gcode = plate_gcode(plater, index);
    if (gcode != nullptr) {
        const PrintEstimatedStatistics& stats = gcode->print_statistics;
        if (!stats.modes.empty())
            out["time_s"] = stats.modes.front().time;
        double mm3 = 0, grams = 0;
        for (const auto& [slot, volume] : stats.total_volumes_per_extruder) {
            mm3 += volume;
            grams += volume / 1000.0 * (slot < density.size() ? density[slot] : 1.24);
        }
        out["filament_mm3"] = mm3;
        out["filament_g"]   = grams;
        out["filament_changes"] = stats.total_filamentchanges;
        json flush_g = json::object();
        double flush_total_g = 0;
        for (const auto& [slot, volume] : stats.flush_per_filament) {
            const double g = volume / 1000.0 * (slot < density.size() ? density[slot] : 1.24);
            flush_g[std::to_string(slot)] = g;
            flush_total_g += g;
        }
        if (!flush_g.empty()) {
            out["flush_g"]       = std::move(flush_g);
            out["flush_total_g"] = flush_total_g;
        }
        // Project / print filament-to-nozzle routing (mcp gaps PR-09). Review fix 2026-12-18: a plate with its own
        // (manual) filament map reports that map; otherwise the project's, from the current presets
        // (filament_map_source says which). filament_nozzle_map and nozzle_diameter are the current presets'.
        if (PresetBundle* bundle = wxGetApp().preset_bundle; bundle != nullptr) {
            const DynamicPrintConfig full = bundle->full_config();
            if (const std::vector<int> own = plate->get_manual_filament_map(); !own.empty()) {
                out["filament_map"]        = own;
                out["filament_map_source"] = "plate";
            } else if (const auto* fmap = full.option<ConfigOptionInts>("filament_map")) {
                out["filament_map"]        = fmap->values;
                out["filament_map_source"] = "project";
            }
            if (const auto* nmap = full.option<ConfigOptionInts>("filament_nozzle_map"))
                out["filament_nozzle_map"] = nmap->values;
            if (const auto* nozzles = full.option<ConfigOptionFloats>("nozzle_diameter"))
                out["nozzle_diameter"] = nozzles->values;
        }
        // The app's own working file of the slice, in its temporary folder: nothing is exported for this.
        out["gcode_file"]   = plater.only_gcode_mode() ? gcode->filename : plate->get_tmp_gcode_path();
    }
    out.update(plate_problems_json(*plate, plater, gcode != nullptr));
    return out;
}

std::vector<double> filament_density()
{
    std::vector<double> density;
    if (PresetBundle* bundle = wxGetApp().preset_bundle; bundle != nullptr) {
        // Kept alive: full_config() is a temporary, and the option pointer points into it.
        const DynamicPrintConfig full = bundle->full_config();
        if (const auto* option = full.option<ConfigOptionFloats>("filament_density"))
            density = option->values;
    }
    return density;
}

// What plate_slice remembers of the request it made.
struct SliceCall
{
    std::vector<int>      plates;
    Ops::SliceTicketState state;
};

// Sleeps between looks at the UI thread; fails when the call is stopped.
void pause(ToolContext& ctx, std::chrono::milliseconds time)
{
    if (ctx.cancelled())
        fail("cancelled", "The call was stopped (job_cancel, or the app is closing)");
    std::this_thread::sleep_for(time);
}

} // namespace

void register_plate_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "plate_list", L("List plates"),
        "The project's plates: index, name, current, locked, printable (it has something to print), sliced (it has a "
        "current slice result), was_sent (a printer action was recorded), print_history (newest first: uid, time_utc, "
        "connection, action, file_name, printer fields — same data as the plate icon pop-up; in this test copy a "
        "Send to Bambu Connect is only a stub and is recorded with connection bambu_connect_stub: a file in "
        "<datadir>/mcp/out/bambu-connect/, nothing launched), the names of its objects, and for a sliced plate "
        "time_s, filament_mm3, filament_g, filament_changes, flush_g / flush_total_g (flushed grams per filament slot "
        "and total), filament_map (the plate's own manual map when it has one, else the project's; "
        "filament_map_source says plate or project), filament_nozzle_map and nozzle_diameter (the current presets'), "
        "gcode_file (the app's own working copy of the G-code in its temporary folder, to read, gone when the plate is "
        "sliced again or the app ends). "
        "problems: what the app has told about the plate, sliced or not, errors first: level (error keeps it from slicing, or "
        "warning), source (check: before a slice; slice: while slicing; gcode: about the G-code), text, and what the "
        "notification's Jump to leads to when there is something: objects (index and name as in object_list, instance when one is "
        "meant), setting (its key, with nozzle for one nozzle's own process) and the slicing step. At most 50, texts up to 1000 bytes "
        "(cut: true; problems_left_out counts the rest). checked: current; outdated, when the project changed since the app "
        "last checked the plate; or no: the app checks a plate when it is the current one, and reading this checks nothing. "
        "warnings: the same texts alone. "
        "layer_commands: the pauses, custom G-code and filament changes set at its layers (see layer_command; of a .gcode file only "
        "what its pause and custom G-code marks say, without text or filament changes: get_gcode_text has them): z in mm, "
        "type, `filament` (1-based) and color of a filament_change, `gcode` of custom_gcode (the first 1000 bytes, `cut` "
        "when there is more), and `layer` (1-based) on the plate the Preview shows. `gcode_viewer` is true when a sliced "
        "file opened with project_open is on screen instead of a project. With a .gcode file the current plate has the file's numbers, "
        "`sliced` stays false and gcode_file is the app's copy of it; a .gcode.3mf file has its own plates, `sliced`. `slicing` says whether a slice is running.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater&                   plater  = ui_plater();
                PartPlateList&            plates  = plater.get_partplate_list();
                const std::vector<double> density = filament_density();
                json                      list    = json::array();
                for (int i = 0; i < plates.get_plate_count(); ++i)
                    list.push_back(plate_json(plates, i, density, plater));
                return json{{"plates", std::move(list)}, {"current", plates.get_curr_plate_index()}, {"slicing", plater.is_background_process_slicing()}, {"gcode_viewer", viewing_sliced_file(plater)}};
            }));
        });
    list.group = "Plates";
    catalog.add(list);

    NativeCommand select = change_tool(
        "plate_select", L("Select plate"), "Plates",
        "Make a plate the current one, as a click on it does. Refused while a slice runs.",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list."}}}}, {"plate"}),
        [](const json& args, ToolContext& ctx) {
            const int index = arg_int(args, "plate", -1);
            return ToolResult::ok(ctx.run_ui([index] {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                if (index < 0 || index >= plates.get_plate_count())
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " + std::to_string(plates.get_plate_count()));
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                if (index != plates.get_curr_plate_index())
                    plater.select_plate(index);
                return json{{"current", plates.get_curr_plate_index()}};
            }));
        });
    catalog.add(select);

    catalog.add(change_tool(
        "plate_add", L("Add plate"), "Plates",
        "Add an empty plate and make it the current one, as the Add plate button over the 3D view does (Prepare is shown). One undo "
        "step. Agent test mode only. Refused: slicing, busy, too_many_plates. Reply: plate (its index), count, current, "
        "objects_on_no_plate.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            if (!AgentTestMode::enabled())
                fail("not_test_mode", "plate_add works in agent test mode only");
            return ToolResult::ok(ctx.run_ui([] {
                Plater&   plater = plater_for_plates();
                const int before = plater.get_partplate_list().get_plate_count();
                if (!plater.can_add_plate())
                    fail("too_many_plates", "The project has " + std::to_string(before) + " plates, the most it takes");
                plater.select_view_3D("3D");
                GLCanvas3D* canvas = plater.get_view3D_canvas3D();
                if (canvas == nullptr || canvas->get_wxglcanvas() == nullptr)
                    fail("not_ready", "The 3D view is not up yet");
                SimpleEvent event(EVT_GLTOOLBAR_ADD_PLATE); // the button's own event
                canvas->get_wxglcanvas()->GetEventHandler()->ProcessEvent(event);
                if (plater.get_partplate_list().get_plate_count() != before + 1)
                    fail("not_ready", "The app added no plate");
                json out     = plates_after(plater);
                out["plate"] = before;
                return out;
            }));
        }));

    catalog.add(change_tool(
        "plate_delete", L("Delete plate"), "Plates",
        "Delete a plate, as the cross beside it in the 3D view does (Prepare is shown). Its objects stay in the project, on no plate; the plates "
        "after it move up by one. One undo step brings it back. Agent test mode only. Refused: no_such_plate, slicing, busy, last_plate (a "
        "project keeps one plate). Reply: deleted, count, current, objects_on_no_plate.",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list."}}}}, {"plate"}),
        [](const json& args, ToolContext& ctx) {
            if (!AgentTestMode::enabled())
                fail("not_test_mode", "plate_delete works in agent test mode only");
            const int index = arg_int(args, "plate", -1);
            return ToolResult::ok(ctx.run_ui([index] {
                Plater&   plater = plater_for_plates();
                const int before = plater.get_partplate_list().get_plate_count();
                if (index < 0 || index >= before)
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " + std::to_string(before));
                if (!plater.can_delete_plate())
                    fail("last_plate", "The project's only plate is not deleted");
                plater.select_view_3D("3D");
                plater.delete_plate(index);
                if (plater.get_partplate_list().get_plate_count() != before - 1)
                    fail("not_ready", "The app deleted no plate");
                json out       = plates_after(plater);
                out["deleted"] = index;
                return out;
            }));
        }));

    NativeCommand slice = change_tool(
        "plate_slice", L("Slice"), "Plates",
        "Slice the current plate, one plate by index, or all plates, the way the Slice button does, and wait for the "
        "result; a slice that outlasts the reply comes back as a job id for `app_wait {job}`. Each plate asked for "
        "reports ok, error (with the message as error, and what the app's Jump to leads to: error_objects, each with index and name "
        "as in object_list, and error_setting; absent when the app names none), cancelled, empty or skipped; `status` is done, or superseded when "
        "someone sliced again or changed the project while it ran. An ok plate carries time_s, filament_mm3, "
        "filament_g, filament_changes, flush_g / flush_total_g, filament_map / filament_map_source / filament_nozzle_map / nozzle_diameter "
        "and warnings (slice messages as text); an ok, error or skipped plate has problems and checked as in plate_list. A skipped plate has reason and reason_code in agent test mode: check_failed (the error that "
        "keeps it from slicing), not_reached (the slice ended before it) or gone. Other changes are refused until it ends; `job_cancel` stops it. It slices and stops: nothing is exported, sent or "
        "printed. If the app asks something before it slices (a filament arrangement to confirm, mixed "
        "temperatures), the reply is blocked_by_dialog: answer with dialog_answer, then app_wait the job. With "
        "`no_dialog` the filament arrangement is not asked for, as when the phone starts the slice: a plate slices with "
        "its own filament map, or grouped automatically (other questions still come up). Refused "
        "with code `slicing` while another slice runs, and `plate_empty` for one plate with nothing to print.",
        object_schema({{"plates", {{"type", {"string", "integer"}}, {"description", "\"current\" (default), \"all\", or a plate index."}}},
                       {"no_dialog", prop("boolean", "Slice without asking for the filament arrangement, as a slice from the phone (default false).")},
                       {"timeout_s", {{"type", "integer"}, {"minimum", 10}, {"maximum", 7200}, {"description", "Stop waiting after this long (default 1800): the call fails, the slice goes on."}}}}),
        [](const json& args, ToolContext& ctx) {
            const json which = args.is_object() && args.contains("plates") ? args["plates"] : json("current");
            if (which.is_string() && which != "all" && which != "current")
                fail("invalid_argument", "plates is \"all\", \"current\" or a plate index");
            // Anything else (a fraction, true, a list) is refused, not taken for the current plate.
            if (!which.is_string() && !which.is_number_integer())
                fail("invalid_argument", "plates is \"all\", \"current\" or a plate index");
            // A negative index is refused here, and one too large to be a plate's (it would not fit the int below); one
            // past the last plate is no_such_plate further down, where the count is known.
            if (which.is_number_integer() && (which.get<int64_t>() < 0 || which.get<int64_t>() > 100000))
                fail("no_such_plate", "plates is \"all\", \"current\" or the index of a plate, from 0");
            const bool all     = which.is_string() && which.get<std::string>() == "all";
            const int  index   = which.is_number_integer() ? which.get<int>() : -1;
            const auto timeout = std::chrono::seconds(std::clamp(arg_int(args, "timeout_s", 1800), 10, 7200));
            const bool no_dialog = arg_bool(args, "no_dialog", false);
            if (no_dialog && !AgentTestMode::enabled())
                fail("not_test_mode", "no_dialog works in agent test mode only");
            auto       call    = std::make_shared<SliceCall>();

            // Held from before the wait below, so no call admitted meanwhile changes the project under the slice.
            const uint64_t cancels_before = ctx.run_ui([&ctx] {
                ctx.begin_operation();
                return json(ui_plater().slice_cancel_seq());
            }).get<uint64_t>();
            // A change made just before (an import, a setting) is validated by an update scheduled a moment later;
            // a slice asked for first would be judged on the old state.
            for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);;) {
                const bool pending = ctx.observe_ui([] { return json(ui_plater().is_background_process_update_scheduled()); }).get<bool>();
                if (!pending || std::chrono::steady_clock::now() >= until)
                    break;
                pause(ctx, std::chrono::milliseconds(100));
            }

            const bool cancelled_first = ctx.run_ui([call, all, index, cancels_before, no_dialog] {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running already: wait for it (app_wait) first");
                if (all) {
                    for (int i = 0; i < plates.get_plate_count(); ++i)
                        call->plates.push_back(i);
                    if (!plater.has_sliceable_plate_for_slice_all())
                        fail("plate_empty", "No plate has anything to slice");
                } else {
                    const int plate = index >= 0 ? index : plates.get_curr_plate_index();
                    if (plate >= plates.get_plate_count())
                        fail("no_such_plate", "No plate " + std::to_string(plate) + ": the project has " + std::to_string(plates.get_plate_count()));
                    if (!plates.get_plate(plate)->has_printable_instances())
                        fail("plate_empty", "Plate " + std::to_string(plate) + " has nothing to print");
                    call->plates.push_back(plate);
                    if (plate != plates.get_curr_plate_index())
                        plater.select_plate(plate);
                }
                // A cancel that came while the update was pending stops the slice before it starts.
                if (plater.slice_cancel_seq() != cancels_before)
                    return json(true);
                plater.exit_gizmo();
                call->state.started           = std::chrono::steady_clock::now();
                call->state.run_seq_before    = plater.slice_run_seq();
                call->state.revision_at_start = plater.project_revision();
                {
                    // The slice asks its questions inside this call (Plater::guard_before_slice_*), so the scope covers them.
                    std::optional<RemoteAccess::NoArrangementDialogScope> quiet;
                    if (no_dialog)
                        quiet.emplace();
                    plater.request_slice(all);
                }
                Plater& now                  = ui_plater();
                call->state.request_seq_mine = now.slice_request_seq();
                call->state.seen_running     = now.is_slicing_any();
                if (now.slice_run_seq() == call->state.run_seq_before)
                    if (const std::optional<Plater::SliceRun> running = now.slice_run(call->state.run_seq_before); running && !running->finished)
                        call->state.adopted_run = running->seq;
                return json(false);
            }).get<bool>();
            if (cancelled_first)
                fail("cancelled", "The slice was cancelled before it started");

            const auto deadline = std::chrono::steady_clock::now() + timeout;
            // job_cancel cancels the slice and asks this job to stop. The cancelled run is reported a moment later, so
            // the wait goes on that long for the per-plate result before the call ends as stopped.
            std::optional<std::chrono::steady_clock::time_point> stop_seen;
            for (;;) {
                const json seen = ctx.observe_ui([call]() -> json {
                    Plater&               plater = ui_plater();
                    PartPlateList&        plates = plater.get_partplate_list();
                    Ops::SliceObservation obs;
                    obs.slicing_any      = plater.is_slicing_any();
                    obs.request_seq      = plater.slice_request_seq();
                    obs.interrupted      = plater.slice_request_interrupted(call->state.request_seq_mine);
                    obs.current_revision = plater.project_revision();
                    const uint64_t first = call->state.adopted_run != 0 ? call->state.adopted_run : call->state.run_seq_before + 1;
                    for (uint64_t seq = first; seq <= plater.slice_run_seq(); ++seq)
                        if (const std::optional<Plater::SliceRun> run = plater.slice_run(seq))
                            obs.runs_since_start.push_back({run->seq, run->finished, run->cancelled, run->ok, run->error, run->revision_at_finish,
                                                            run->request_seq_at_finish, run->request_seq_at_start, run->for_request, run->plate, run->target});
                    call->state.seen_running = call->state.seen_running || obs.slicing_any || !obs.runs_since_start.empty();
                    const Ops::TicketStatus status = Ops::slice_status(call->state, obs, std::chrono::steady_clock::now());
                    if (status == Ops::TicketStatus::Pending)
                        return json();
                    std::vector<Ops::PlateObservation> observed;
                    for (int plate : call->plates) {
                        Ops::PlateObservation one;
                        one.index = plate;
                        if (plate < plates.get_plate_count()) {
                            PartPlate* p = plates.get_plate(plate);
                            one.valid    = p->is_slice_result_valid();
                            one.empty    = !p->has_printable_instances();
                            if (const std::optional<Ops::PlateProblem> error = plater.plate_validation_error(plate)) {
                                one.error  = error->text;
                                one.target = error->target;
                            }
                        }
                        observed.push_back(one);
                    }
                    const std::vector<Ops::PlateResult> results = Ops::classify_plates(call->plates, observed, Ops::own_runs(call->state, obs));
                    const std::vector<double>           density = filament_density();
                    json                                list    = json::array();
                    bool                                all_ok  = true;
                    for (size_t i = 0; i < call->plates.size(); ++i) {
                        const int plate = call->plates[i];
                        json      one{{"index", plate}, {"outcome", Ops::to_string(results[i].outcome)}};
                        if (!results[i].error.empty())
                            one["error"] = reply_text(results[i].error);
                        if (results[i].outcome == Ops::PlateOutcome::Error) {
                            const json target = target_json(results[i].target, object_lookup(plater));
                            for (const char* key : {"objects", "objects_left_out", "setting", "nozzle"})
                                if (target.contains(key))
                                    one[std::string("error_") + key] = target[key];
                        }
                        if ((results[i].outcome == Ops::PlateOutcome::Error || results[i].outcome == Ops::PlateOutcome::Skipped) &&
                            plate < plates.get_plate_count())
                            one.update(plate_problems_json(*plates.get_plate(plate), plater, false));
                        // Edge (mcp gaps 21), in agent test mode as every addition to the replies.
                        if (results[i].outcome == Ops::PlateOutcome::Skipped && AgentTestMode::enabled())
                            one.update(skip_reason_json(plate < plates.get_plate_count() ? one : json()));
                        if (results[i].outcome == Ops::PlateOutcome::Ok && plate < plates.get_plate_count() &&
                            Ops::plate_result_is_own(plate, call->state, obs)) {
                            const json full = plate_json(plates, plate, density, plater);
                            for (const char* key : {"time_s", "filament_mm3", "filament_g", "filament_changes", "flush_g",
                                                    "flush_total_g", "filament_map", "filament_map_source", "filament_nozzle_map", "nozzle_diameter",
                                                    "warnings", "problems", "problems_left_out", "checked"})
                                if (full.contains(key))
                                    one[key] = full[key];
                        }
                        all_ok = all_ok && (results[i].outcome == Ops::PlateOutcome::Ok || results[i].outcome == Ops::PlateOutcome::Empty);
                        list.push_back(std::move(one));
                    }
                    return json{{"status", status == Ops::TicketStatus::Superseded ? "superseded" : "done"},
                                {"ok", all_ok && status == Ops::TicketStatus::Done},
                                {"cancelled", Ops::slice_cancelled(call->state, obs)},
                                {"plates", std::move(list)}};
                });
                if (!seen.is_null())
                    return ToolResult::ok(seen);
                if (std::chrono::steady_clock::now() >= deadline)
                    fail("timeout", "The slice did not end within timeout_s; it goes on. app_wait {for: \"idle\"} waits for it.");
                if (ctx.cancelled()) {
                    if (!stop_seen)
                        stop_seen = std::chrono::steady_clock::now();
                    else if (std::chrono::steady_clock::now() - *stop_seen >= std::chrono::seconds(3))
                        fail("cancelled", "The slice was stopped (job_cancel, or the app is closing)");
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    continue;
                }
                pause(ctx, std::chrono::milliseconds(250));
            }
        });
    slice.budget_ms = 45000;
    catalog.add(slice);

    NativeCommand layers = inspect_tool(
        "get_gcode_layers", L("Get G-code layers"),
        "Lists the layers of the G-code of a sliced plate. Each layer has its height above the bed (z), its print "
        "time (time_s), the number of tool changes and the material slots that print in it (0-based). With "
        "include_roles it also has the print time of each kind of extrusion (role_times_s), for example Perimeter "
        "or InternalInfill. The layers are returned in pages; layer_count tells how many layers the G-code has and "
        "total_time_s is the sum of every layer's time. The plate must be sliced first (plate_slice) or show a .gcode file "
        "opened with project_open; refused when "
        "the slice result has no move data (for example after a low-memory release).",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list; default the current plate."}}},
                       {"first_layer",
                        {{"type", "integer"},
                         {"minimum", 0},
                         {"description", "The index of the first returned layer. The lowest layer is 0."}}},
                       {"max_layers",
                        {{"type", "integer"},
                         {"minimum", 1},
                         {"maximum", k_maximum_layer_page},
                         {"description", "The largest number of returned layers (default 100, at most 500)."}}},
                       {"include_roles",
                        {{"type", "boolean"},
                         {"description", "Add the print time of each kind of extrusion to every layer."}}}}),
        [](const json& args, ToolContext& ctx) {
            const int  first_layer   = std::max(0, arg_int(args, "first_layer", 0));
            const int  max_layers    = std::clamp(arg_int(args, "max_layers", k_default_layer_page), 1, k_maximum_layer_page);
            const bool include_roles = arg_bool(args, "include_roles", false);
            const bool has_plate     = args.is_object() && args.contains("plate");
            const int  plate_arg     = has_plate ? arg_int(args, "plate", -1) : -1;
            return ToolResult::ok(ctx.run_ui([first_layer, max_layers, include_roles, has_plate, plate_arg] {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                const int      index  = has_plate ? plate_arg : plates.get_curr_plate_index();
                if (index < 0 || index >= plates.get_plate_count())
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " +
                                              std::to_string(plates.get_plate_count()));
                const GCodeProcessorResult* gcode = plate_gcode(plater, index);
                if (gcode == nullptr)
                    fail("not_sliced", "Plate " + std::to_string(index) + " is not sliced: call plate_slice first");
                const GCodeProcessorResult& result = *gcode;
                if (result.moves.empty()) {
                    if (result.moves_released)
                        fail("moves_unavailable",
                             "Plate " + std::to_string(index) +
                                 " was sliced but its move data was released to save memory; select the plate and "
                                 "re-slice, or call get_gcode_layers while it is the current plate after slicing");
                    fail("moves_unavailable", "Plate " + std::to_string(index) + " has no G-code move data");
                }

                const std::vector<GCodeLayer> layers = collect_gcode_layers(result.moves);
                double                        total_time = 0.;
                for (const GCodeLayer& layer : layers)
                    total_time += layer.time;

                const std::size_t first = static_cast<std::size_t>(first_layer);
                const std::size_t end =
                    std::min(layers.size(), first + static_cast<std::size_t>(max_layers));
                json listed = json::array();
                for (std::size_t i = first; i < end; ++i)
                    listed.push_back(layer_to_json(i, layers[i], include_roles));

                return json{{"plate", index},
                            {"layer_count", layers.size()},
                            {"total_time_s", total_time},
                            {"layers", std::move(listed)}};
            }));
        });
    layers.group = "Plates";
    catalog.add(layers);

    NativeCommand arrange = change_tool(
        "plate_arrange", L("Arrange plate"), "Plates",
        "Arrange the objects on one Edge plate the way the plate's Arrange action does (current plate, or "
        "`plate` by index). Starts the arrange job and waits until the UI worker is idle (or `timeout_s`). One "
        "undo step when the arrange finishes. Refused while slicing, while another UI job runs, for an empty "
        "or locked plate, or when arrange cannot start. Reply: plate, objects arranged names, undo_label, "
        "waited_ms.",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index; default the current plate."}}},
                       {"timeout_s", {{"type", "number"}, {"minimum", 1}, {"maximum", 300}, {"description", "Stop waiting after this long (default 60); the arrange may still finish."}}}}),
        [](const json& args, ToolContext& ctx) {
            const bool has_plate = args.is_object() && args.contains("plate");
            const int  plate_arg = has_plate ? arg_int(args, "plate", -1) : -1;
            const auto timeout   = std::chrono::milliseconds(int(arg_double(args, "timeout_s", 60) * 1000));
            // Start on the UI thread; wait for idle off it (same pattern as plate_slice).
            const json started = ctx.run_ui([has_plate, plate_arg] {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                const int      index  = has_plate ? plate_arg : plates.get_curr_plate_index();
                if (index < 0 || index >= plates.get_plate_count())
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " +
                                              std::to_string(plates.get_plate_count()));
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                if (!plater.can_arrange())
                    fail("busy", "The app is busy with another task; try again");
                PartPlate* plate = plates.get_plate(index);
                if (plate->empty())
                    fail("plate_empty", "Plate " + std::to_string(index) + " has nothing to arrange");
                if (plate->is_locked())
                    fail("plate_locked", "Plate " + std::to_string(index) + " is locked");
                plater.select_view_3D("3D");
                if (plates.get_curr_plate_index() != index && plater.select_plate(index) != 0)
                    fail("select_failed", "Could not select plate " + std::to_string(index));
                plater.set_prepare_state(Job::PREPARE_STATE_MENU);
                plater.arrange();
                if (plater.get_ui_job_worker().is_idle())
                    fail("arrange_failed", "Arrange did not start; try again");
                json names = json::array();
                for (const ModelObject* object : plate->get_objects_on_this_plate())
                    names.push_back(object->name);
                return json{{"plate", index}, {"objects", std::move(names)}};
            });
            const auto start = std::chrono::steady_clock::now();
            for (;;) {
                const bool idle = ctx.run_ui([] {
                    Plater& plater = ui_plater();
                    return json(plater.get_ui_job_worker().is_idle() && !plater.is_background_process_slicing());
                }).get<bool>();
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
                if (idle) {
                    return ToolResult::ok(ctx.run_ui([started, waited] {
                        Plater& plater = ui_plater();
                        std::string undo_label;
                        plater.undo_redo_topmost_string_getter(true, undo_label);
                        json out     = started;
                        out["undo_label"] = undo_label;
                        out["waited_ms"]  = waited.count();
                        out["satisfied"]  = true;
                        return out;
                    }));
                }
                if (waited >= timeout || ctx.cancelled()) {
                    json out        = started;
                    out["waited_ms"] = waited.count();
                    out["satisfied"] = false;
                    out["note"]      = "Arrange still running; call app_wait {for:\"idle\"} then check object_list.";
                    return ToolResult::ok(out);
                }
                pause(ctx, std::chrono::milliseconds(150));
            }
        });
    catalog.add(arrange);
}

}}} // namespace Slic3r::GUI::Mcp
