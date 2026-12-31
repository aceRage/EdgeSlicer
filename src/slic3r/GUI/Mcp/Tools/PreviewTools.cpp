// What the Preview shows: the commands at a plate's layers, and the text of its G-code.
// Edge (mcp gaps PR-16). Not in OrcaSlicer (#17819).
//
// layer_command does what the right-click menu of the layer slider's handle does (Add Pause, Add Custom G-code, Add
// Custom Template, Change Filament, the edit menu and the x beside an item), through the slider's own functions
// (IMSlider::apply_layer_command) and the event its next draw posts: Plater puts the slider's marks on the plate and
// marks it not sliced. In agent test mode only.
//
// get_gcode_text reads the app's own G-code file of a plate (or of the .gcode opened in the viewer), never a path the
// caller names, and leaves lines out that can hold a secret (GcodeText.hpp). It is gated like get_gcode_layers: a
// read, with no test-mode check of its own.
//
// get_layer_shape (mcp gaps 23) reads the layers the plate's Print still holds after its slice: outline, surfaces and lines
// (LayerShape.hpp). In agent test mode only. The background thread writes those layers while it slices, so they are read
// on the UI thread, which starts every slice, and only while none runs or is about to.

#include "slic3r/GUI/Mcp/GcodeText.hpp"
#include "slic3r/GUI/Mcp/LayerCommandRules.hpp"
#include "slic3r/GUI/Mcp/LayerShape.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpSettingRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/IMSlider.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr std::size_t kListedGcode = 1000; // bytes of a custom G-code in a list

// The layer slider when the Preview has G-code of the current plate, also once a layer command has marked that plate
// not sliced: the toolpaths and the slider stay until the next slice. nullptr otherwise. UI thread.
IMSlider* layer_slider(Plater& plater)
{
    GLCanvas3D* canvas = plater.get_preview_canvas3D();
    PartPlate*  plate  = plater.get_partplate_list().get_curr_plate();
    if (canvas == nullptr || plate == nullptr || plate->get_slice_result() == nullptr)
        return nullptr;
    GCodeViewer& viewer = canvas->get_gcode_viewer();
    if (!viewer.has_data() || viewer.loaded_result_id() != plate->get_slice_result()->id)
        return nullptr;
    IMSlider* slider = viewer.get_layers_slider();
    return slider != nullptr && !slider->GetSliderValues().empty() ? slider : nullptr;
}

json item_json(const CustomGCode::Item& item, const IMSlider* slider)
{
    json out{{"z", item.print_z}, {"type", layer_command_name(item.type)}};
    if (slider != nullptr) {
        const std::vector<double>& zs = slider->GetSliderValues();
        const auto at = std::lower_bound(zs.begin(), zs.end(), item.print_z - epsilon());
        if (at != zs.end() && std::abs(*at - item.print_z) <= epsilon())
            out["layer"] = int(at - zs.begin()) + 1;
    }
    if (item.type == CustomGCode::ToolChange || item.type == CustomGCode::ColorChange) {
        out["filament"] = item.extruder;
        out["color"]    = item.color;
    }
    if (!item.extra.empty()) { // empty for a .gcode file: its reader keeps the kind and the layer only
        // Written by whoever made the project: any bytes.
        const std::string text = json::parse(json(item.extra).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
        std::size_t       keep = std::min(text.size(), kListedGcode);
        while (keep > 0 && keep < text.size() && (static_cast<unsigned char>(text[keep]) & 0xC0) == 0x80)
            --keep;
        out["gcode"] = text.substr(0, keep);
        if (keep < text.size())
            out["cut"] = true;
    }
    return out;
}

std::size_t undo_step_count(Plater& plater)
{
    std::size_t steps = 0;
    for (const UndoRedo::Snapshot& snapshot : plater.undo_redo_stack_main().snapshots())
        steps += snapshot.timestamp < plater.undo_redo_stack_main().active_snapshot_time() ? 1 : 0;
    return steps;
}

// The values no line may show: what settings_get does not read, of every printer preset and the current settings.
std::vector<std::string> preset_secrets()
{
    std::vector<std::string> out;
    PresetBundle*            bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return out;
    const auto collect = [&out](const DynamicPrintConfig& config) {
        // Not the user name and the certificate's path: too ordinary as words. Their own settings lines stay hidden.
        for (const char* key : {"printhost_apikey", "printhost_password", "hub_token", "flashforge_serial_number"})
            if (const ConfigOption* option = config.option(key); option != nullptr) {
                const std::string value = option->type() == coString ? static_cast<const ConfigOptionString*>(option)->value : option->serialize();
                if (is_searchable_secret(value) && std::find(out.begin(), out.end(), value) == out.end())
                    out.push_back(value);
            }
    };
    for (const Preset& preset : bundle->printers())
        collect(preset.config);
    collect(bundle->printers.get_edited_preset().config);
    return out;
}

// One copy of a model object in the Print of a plate.
struct SlicedCopy
{
    const PrintObject*   object = nullptr;
    const PrintInstance* copy   = nullptr;
};

// The Print keeps its own model, whose objects and instances have the ids of the project's. Copies that differ in
// rotation or scale are PrintObjects of their own.
SlicedCopy sliced_copy(const Print& print, const ModelObject& object, const ModelInstance& instance)
{
    for (const PrintObject* sliced : print.objects())
        if (sliced->model_object()->id() == object.id())
            for (const PrintInstance& copy : sliced->instances())
                if (copy.model_instance != nullptr && copy.model_instance->id() == instance.id())
                    return {sliced, &copy};
    return {};
}

// The Print of a plate whose layers can be read, or a refusal. UI thread.
const Print& sliced_print(Plater& plater, int index)
{
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: app_wait, then call again");
    if (plater.is_slicing_any())
        fail("slicing", "The app is about to check the plate after a change: call again in a second");
    PartPlate* plate = plater.get_partplate_list().get_plate(index);
    if (!plate->is_slice_result_valid()) {
        const GCodeProcessorResult* old = plate->get_slice_result();
        if (old != nullptr && (!old->moves.empty() || old->moves_released))
            fail("outdated", "Plate " + std::to_string(index) + " changed since it was sliced: call plate_slice again");
        fail("not_sliced", "Plate " + std::to_string(index) + " is not sliced, or changed since: call plate_slice first");
    }
    // The app checks only the current plate after a change: another one still counts as sliced, with its old shape.
    const Ops::PlateProblems& noted = plate->problems();
    if (index != plater.get_partplate_list().get_curr_plate_index() && noted.checked() && noted.revision() != plater.content_revision())
        fail("outdated", "The project changed since plate " + std::to_string(index) + " was last checked, so its slice may be old: plate_select it, then call again");
    const Print* print  = plate->fff_print();
    bool         layers = false;
    if (print != nullptr && !print->slice_data_released() && print->is_step_done(psGCodeExport))
        for (const PrintObject* object : print->objects())
            layers = layers || object->layer_count() != 0;
    if (!layers)
        fail("layers_unavailable", "The app has the G-code of plate " + std::to_string(index) +
                                       " but not its layers: Low RAM mode freed them, the project was opened with it, or something changed "
                                       "after the slice (plate_slice makes new ones then). get_gcode_text reads the G-code");
    return *print;
}

} // namespace

json layer_commands_json(Plater& plater, int index)
{
    PartPlateList&  plates = plater.get_partplate_list();
    const bool      shown  = index == plates.get_curr_plate_index();
    const IMSlider* slider = shown ? layer_slider(plater) : nullptr;
    json            list   = json::array();
    if (plater.only_gcode_mode()) {
        // What the file itself has: there is no project to hold any.
        if (const GCodeProcessorResult* gcode = plate_gcode(plater, index); gcode != nullptr)
            for (const CustomGCode::Item& item : gcode->custom_gcode_per_print_z)
                list.push_back(item_json(item, slider));
        return list;
    }
    const auto& all = plater.model().plates_custom_gcodes;
    if (const auto found = all.find(index); found != all.end())
        for (const CustomGCode::Item& item : found->second.gcodes)
            list.push_back(item_json(item, slider));
    return list;
}

void register_preview_tools(CommandCatalog& catalog)
{
    NativeCommand command = change_tool(
        "layer_command", L("Layer command"), "Plates",
        "Add, change or remove what happens at the start of a layer of the current plate, as the right-click menu of the "
        "Preview's layer slider does. In agent test mode only (not_test_mode). `action`:\n"
        "- add, with `type`: pause; custom_gcode with `gcode` (1 to " + std::to_string(kLayerGcodeMax) + " bytes; the app's own box has no limit); template (the "
        "printer's template_custom_gcode); filament_change with `filament` (1-based). A layer holds one (already_there).\n"
        "- change: another `gcode` for a custom_gcode, another `filament` for a filament_change.\n"
        "- remove: any of them. `type`, if given with change or remove, must be what is there (wrong_type).\n"
        "`layer` is 1-based as in view_set (get_gcode_layers counts from 0). The slider's limits hold: nothing is added while the plate prints several copies object by "
        "object (by_object); filament_change needs two filaments or more in the list (one_filament) and a plate that prints "
        "with one of them (several_filaments); template needs a template (no_template); the slider cannot add a colour "
        "change (unsupported), but one a project has can be removed. The Preview must be shown with the plate's G-code "
        "(not_shown, not_sliced): plate_slice, then view_set {tab: \"preview\"}. More can be changed on the same Preview "
        "before the next slice.\n"
        "The reply: `layer_commands`, what the plate then holds (as in plate_list), `needs_slice` (the G-code does not have "
        "it yet: plate_slice) and `undo_steps_added`. The app takes no undo step for these, so undo does not take them "
        "back: change or remove them. Read them in the G-code with get_gcode_text {layer}.",
        object_schema({{"action", enum_prop({"add", "change", "remove"}, "What to do.")},
                       {"layer", {{"type", "integer"}, {"minimum", 1}, {"description", "Layer, 1-based as the slider shows it."}}},
                       {"type", enum_prop({"pause", "custom_gcode", "template", "filament_change", "color_change"}, "What it is.")},
                       {"filament", {{"type", "integer"}, {"minimum", 1}, {"description", "For filament_change: the filament to change to, 1-based."}}},
                       {"gcode", prop("string", "For custom_gcode: the text.")}},
                      {"action", "layer"}),
        [](const json& args, ToolContext& ctx) {
            if (!AgentTestMode::enabled())
                fail("not_test_mode", "layer_command works in agent test mode only");
            const std::string action = arg_string(args, "action");
            const int         layer  = arg_int(args, "layer", 0);
            LayerCommand      wanted;
            wanted.action   = action == "add" ? LayerCommand::Action::Add : action == "change" ? LayerCommand::Action::Change : LayerCommand::Action::Remove;
            wanted.type     = layer_command_type(arg_string(args, "type"));
            wanted.filament = arg_int(args, "filament", 0);
            wanted.gcode    = arg_string(args, "gcode");

            const json before = ctx.run_ui([wanted, layer]() -> json {
                Plater&    plater = ui_plater();
                MainFrame* frame  = wxGetApp().mainframe;
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                if (frame == nullptr || frame->m_tabpanel == nullptr || frame->m_tabpanel->GetSelection() != MainFrame::tpPreview)
                    fail("not_shown", "The Preview is not shown: view_set {tab: \"preview\"} first");
                IMSlider* slider = layer_slider(plater);
                if (slider == nullptr)
                    fail("not_sliced", "The Preview has no G-code of the current plate: call plate_slice first");
                const int count = int(slider->GetSliderValues().size());
                if (layer < 1 || layer > count)
                    fail("out_of_range", "The plate has layers 1 to " + std::to_string(count));
                const json now{{"revision", plater.project_revision()},
                               {"undo_steps", undo_step_count(plater)},
                               {"z", slider->GetSliderValues()[std::size_t(layer - 1)]}};
                if (const LayerCommandRefusal refusal = slider->apply_layer_command(layer - 1, wanted))
                    fail(refusal.code, refusal.message);
                return now;
            });

            // The next draw posts the slider's event, and Plater's handler of it puts the marks on the plate.
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            const std::uint64_t revision = before["revision"].get<std::uint64_t>();
            bool                landed   = false;
            while (!landed) {
                const json seen = ctx.observe_ui([revision]() -> json {
                    Plater&     plater = ui_plater();
                    GLCanvas3D* canvas = plater.get_preview_canvas3D();
                    if (canvas != nullptr && canvas->get_gcode_viewer().get_layers_slider()->is_need_post_tick_event() && !GLCanvas3D::is_frame_in_progress()) {
                        canvas->set_as_dirty();
                        canvas->render();
                        return false;
                    }
                    return plater.project_revision() != revision;
                });
                landed = seen.get<bool>();
                if (!landed) {
                    if (ctx.cancelled())
                        fail("cancelled", "The call was stopped (job_cancel, or the app is closing)");
                    if (std::chrono::steady_clock::now() >= until)
                        fail("not_applied", "The slider took the change, but the plate did not within 10 s: see plate_list");
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
            }
            return ToolResult::ok(ctx.run_ui([before, action, layer]() -> json {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                const int      index  = plates.get_curr_plate_index();
                return {{"plate", index},
                        {"action", action},
                        {"layer", layer},
                        {"z", before["z"]},
                        {"layer_commands", layer_commands_json(plater, index)},
                        {"needs_slice", !plates.get_curr_plate()->is_slice_result_valid()},
                        {"undo_steps_added", int(undo_step_count(plater)) - before["undo_steps"].get<int>()}};
            }));
        });
    catalog.add(command);

    NativeCommand text = inspect_tool(
        "get_gcode_text", L("Get G-code text"),
        "Reads the text of a sliced plate's G-code, or of the .gcode file open in the G-code viewer: the app's own file, "
        "never a path you give. Pick lines with `layer` (1-based as the layer slider and view_set number them, one more than get_gcode_layers' index; 0 is what comes before "
        "the first layer), with `first_line` / `last_line` (1-based, of the whole file) and with `search` (plain text, case ignored); "
        "they can be combined, and without any the file is read from its start. The reply: `lines`, each with its number `n`, `layer` (null in "
        "the settings block and behind it) and `text`; `matching`, how many lines the call asks for; line_count and layer_count of the file; "
        "with `layer` also `layer_lines` [first, last] and `layer_z` in mm. At most `max_lines` lines (default 200, up to 1000) "
        "and 64 KB come back: `truncated` is then true and `next_line` is the `first_line` that goes on, with the same other arguments. A "
        "line longer than 500 bytes has `cut` and its `length`; `column` 501 gives what follows. `hidden_lines` counts lines left out "
        "because they can hold a printer's password, key, user name or access code; a search never finds those. "
        "Refused with not_sliced, slicing, and layers_unclear when the file's layer marks are not the layers the Preview shows.",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list; default the current plate."}}},
                       {"layer", {{"type", "integer"}, {"minimum", 0}, {"description", "Only this layer, 1-based; 0: what comes before the first."}}},
                       {"first_line", {{"type", "integer"}, {"minimum", 1}, {"description", "From this line of the file on."}}},
                       {"last_line", {{"type", "integer"}, {"minimum", 1}, {"description", "Up to and with this line of the file."}}},
                       {"search", {{"type", "string"}, {"description", "Only lines holding this text (at most 200 bytes), case ignored."}}},
                       {"max_lines", {{"type", "integer"}, {"minimum", 1}, {"maximum", int(kGcodeTextMaxLines)}, {"description", "The most lines returned (default 200)."}}},
                       {"column", {{"type", "integer"}, {"minimum", 1}, {"description", "Give each line from this byte on (default 1)."}}}}),
        [](const json& args, ToolContext& ctx) {
            GcodeTextQuery query;
            const bool     by_layer = args.is_object() && args.contains("layer");
            if (by_layer)
                query.layer = arg_int(args, "layer", 0);
            query.first_line = std::size_t(std::max(0, arg_int(args, "first_line", 0)));
            query.last_line  = std::size_t(std::max(0, arg_int(args, "last_line", 0)));
            query.search     = arg_string(args, "search");
            query.max_lines  = std::size_t(std::max(1, arg_int(args, "max_lines", int(kGcodeTextDefaultLines))));
            query.column     = std::size_t(std::max(1, arg_int(args, "column", 1)));
            if (query.last_line != 0 && query.last_line < query.first_line)
                fail("invalid_argument", "last_line comes before first_line");
            if (query.search.size() > 200 || query.search.find_first_of("\r\n") != std::string::npos)
                fail("invalid_argument", "search is one line of at most 200 bytes");
            const int plate_arg = args.is_object() && args.contains("plate") ? arg_int(args, "plate", -1) : -1;
            const bool has_plate = args.is_object() && args.contains("plate");
            // Read on the UI thread: a slice cannot start meanwhile and replace the file.
            return ToolResult::ok(ctx.run_ui([query, plate_arg, has_plate]() -> json {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                const int      index  = has_plate ? plate_arg : plates.get_curr_plate_index();
                if (index < 0 || index >= plates.get_plate_count())
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " + std::to_string(plates.get_plate_count()));
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                const GCodeProcessorResult* gcode = plate_gcode(plater, index);
                if (gcode == nullptr)
                    fail("not_sliced", "Plate " + std::to_string(index) + " is not sliced: call plate_slice first");
                const std::string path = plater.only_gcode_mode() ? gcode->filename : plates.get_plate(index)->get_tmp_gcode_path();
                boost::filesystem::ifstream in(path_from_utf8(path), std::ios::binary);
                if (path.empty() || !in)
                    fail("no_gcode_file", "The app's G-code file of plate " + std::to_string(index) + " cannot be read: slice it again");
                const GcodeTextPage page = read_gcode_text(in, query, preset_secrets());

                std::size_t preview_layers = 0; // 0: not known, the moves were released
                for (const GCodeProcessorResult::MoveVertex& move : gcode->moves)
                    preview_layers = std::max(preview_layers, std::size_t(move.layer_id) + 1);
                const bool unclear = preview_layers != 0 && preview_layers != page.layer_count;
                if (query.layer) {
                    if (page.layer_count == 0 || unclear)
                        throw ToolFailure("The file's layer marks are not the layers the Preview shows: use first_line or search",
                                          {{"code", "layers_unclear"}, {"layer_count", page.layer_count}, {"preview_layers", preview_layers}});
                    if (std::size_t(*query.layer) > page.layer_count)
                        fail("out_of_range", "The G-code has layers 1 to " + std::to_string(page.layer_count));
                }
                json lines = json::array();
                for (const GcodeTextLine& line : page.lines) {
                    json one{{"n", line.number}, {"layer", line.layer < 0 ? json(nullptr) : json(line.layer)}, {"text", line.text}};
                    if (line.cut) {
                        one["cut"]    = true;
                        one["length"] = line.length;
                    }
                    lines.push_back(std::move(one));
                }
                json out{{"plate", index},
                         {"line_count", page.line_count},
                         {"layer_count", page.layer_count},
                         {"matching", page.matching},
                         {"hidden_lines", page.hidden},
                         {"truncated", page.next_line != 0},
                         {"lines", std::move(lines)}};
                if (page.next_line != 0)
                    out["next_line"] = page.next_line;
                if (query.layer && page.layer_first_line != 0) {
                    out["layer_lines"] = {page.layer_first_line, page.layer_last_line};
                    if (page.layer_z)
                        out["layer_z"] = *page.layer_z;
                }
                if (unclear)
                    out["note"] = "The file's layer marks are not the layers the Preview shows (" + std::to_string(preview_layers) + ")";
                return out;
            }));
        });
    text.group = "Plates";
    catalog.add(text);

    NativeCommand shape = inspect_tool(
        "get_layer_shape", L("Get layer shape"),
        "Reads the geometry of one layer of a sliced object as numbers: how big, where, and what is at a place. In agent test mode "
        "only (not_test_mode). Name the layer by `layer`, 1-based among the object's own layers, or by `z`, a height above the bed in mm (a "
        "layer reaches up to and with its top). An object's layers are the slider's only on a plate without a raft, supports or other objects "
        "of another layer height: use `z` there. All lengths are mm, areas mm2, and positions are on the plate, as in its G-code (which "
        "has a nozzle's extruder_offset taken off).\n"
        "The reply always has `outline`: area, box, island_count, hole_count and `islands`, each with area, box and its holes. `what` adds:\n"
        "- surfaces: the fill areas inside the walls by type (top, bottom, bottom_bridge, internal_solid, internal_bridge, sparse, ...): count, area, box.\n"
        "- lines: what is extruded by role, named as in the G-code (Outer wall, Top surface, Sparse infill, Support, ...): count, length, width [least, "
        "most], box. Supports printed at the same height count too; skirt, brim and prime tower do not.\n"
        "`only` keeps some surface types and roles. `points: true` adds the coordinates of what `what` names (without `what`: of the outline), `max_points` in all "
        "(default 500, up to 5000); `truncated` says that some are missing, the last list may then end early, and `point_count` is how many there are.\n"
        "`at` asks about places [[x, y], ...]: `place` (island, hole of an island, outside), `edge_distance` to the outline, `surface` (null "
        "where the walls run and outside), `object_above` / `object_below` (whether the next layer and the one before cover it; null on the first layer), and "
        "`nearest_line`: role, distance to its middle, width, height, and `covers` when the place lies within it.\n"
        "The outline is the sliced shape after XY compensation, but on the first layers before elephant foot compensation. Lines are as planned: the "
        "G-code still cuts the seam gap and joins points, so lengths differ a little. Refused: slicing, not_sliced (or changed since), outdated (the "
        "project changed since that plate was last checked), layers_unavailable (only the G-code is there), gcode_viewer, no_such_plate, no_such_object, no_such_instance, not_on_plate, no_such_layer.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"instance", {{"type", "integer"}, {"minimum", 0}, {"description", "Which copy of it, from 0 (default 0)."}}},
                       {"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list; default the current plate."}}},
                       {"layer", {{"type", "integer"}, {"minimum", 1}, {"description", "Layer of the object, 1-based. Give this or `z`."}}},
                       {"z", {{"type", "number"}, {"minimum", 0}, {"description", "Height above the bed in mm."}}},
                       {"what", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", {"outline", "surfaces", "lines"}}}}, {"description", "What to give besides the outline's numbers."}}},
                       {"only", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", layer_shape_names()}}}, {"description", "Only these surface types and line roles."}}},
                       {"points", prop("boolean", "Add coordinates (default false).")},
                       {"max_points", {{"type", "integer"}, {"minimum", 1}, {"maximum", int(kLayerShapeMaxPoints)}, {"description", "The most coordinates returned (default 500)."}}},
                       {"at",
                        {{"type", "array"},
                         {"items", {{"type", "array"}, {"minItems", 2}, {"items", {{"type", "number"}}}}},
                         {"description", "Places [x, y] in mm on the plate, at most " + std::to_string(kLayerShapeMaxAt) + "."}}}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            if (!AgentTestMode::enabled())
                fail("not_test_mode", "get_layer_shape works in agent test mode only");
            if (args.contains("layer") == args.contains("z"))
                fail("invalid_argument", "Give either layer or z");
            LayerShapeQuery query;
            std::set<std::string> what;
            if (args.contains("what"))
                what = args["what"].get<std::set<std::string>>();
            query.surfaces   = what.count("surfaces") != 0;
            query.lines      = what.count("lines") != 0;
            query.outline    = what.empty() || what.count("outline") != 0;
            query.points     = arg_bool(args, "points", false);
            query.max_points = std::size_t(std::clamp(arg_int(args, "max_points", int(kLayerShapeDefaultPoints)), 1, int(kLayerShapeMaxPoints)));
            if (args.contains("only"))
                query.only = args["only"].get<std::set<std::string>>();
            if (args.contains("at")) {
                if (args["at"].size() > kLayerShapeMaxAt)
                    fail("invalid_argument", "at takes at most " + std::to_string(kLayerShapeMaxAt) + " places");
                for (const json& place : args["at"]) {
                    if (place.size() != 2)
                        fail("invalid_argument", "A place in at is [x, y]");
                    const Vec2d mm(place[0].get<double>(), place[1].get<double>());
                    if (!(mm.cwiseAbs().maxCoeff() <= kLayerShapeMaxCoordinate))
                        fail("invalid_argument", "A place in at is out of range");
                    query.at.push_back(mm);
                }
            }
            const int                   object_index   = arg_int(args, "object", 0);
            const int                   instance_index = arg_int(args, "instance", 0);
            const int                   layer_number   = arg_int(args, "layer", 0); // 0: by z
            const double                z              = arg_double(args, "z", 0.);
            const std::optional<int>    plate_arg      = args.contains("plate") ? std::optional<int>(arg_int(args, "plate", 0)) : std::nullopt;
            return ToolResult::ok(ctx.run_ui([query, object_index, instance_index, layer_number, z, plate_arg]() -> json {
                Plater& plater = ui_plater();
                refuse_in_gcode_viewer();
                PartPlateList& plates = plater.get_partplate_list();
                const int      index  = plate_arg ? *plate_arg : plates.get_curr_plate_index();
                if (index < 0 || index >= plates.get_plate_count())
                    fail("no_such_plate", "No plate " + std::to_string(index) + ": the project has " + std::to_string(plates.get_plate_count()));
                const ModelObjectPtrs& objects = plater.model().objects;
                if (object_index >= int(objects.size()))
                    fail("no_such_object", "No object " + std::to_string(object_index) + ": the project has " + std::to_string(objects.size()));
                const ModelObject& object = *objects[std::size_t(object_index)];
                if (instance_index >= int(object.instances.size()))
                    fail("no_such_instance", "Object " + std::to_string(object_index) + " has " + std::to_string(object.instances.size()) + " instances");
                const Print&     print  = sliced_print(plater, index);
                const SlicedCopy sliced = sliced_copy(print, object, *object.instances[std::size_t(instance_index)]);
                if (sliced.object == nullptr) {
                    const int stands_on = plates.find_instance(object_index, instance_index);
                    fail("not_on_plate", "The slice of plate " + std::to_string(index) + " does not have it: it " +
                                             (stands_on < 0 ? "is on no plate" : stands_on != index ? "is on plate " + std::to_string(stands_on) : "is not printed"));
                }
                std::vector<std::pair<double, double>> bounds;
                for (const Layer* layer : sliced.object->layers())
                    bounds.emplace_back(layer->bottom_z(), layer->print_z);
                const std::optional<std::size_t> at = layer_number == 0                ? layer_at_height(bounds, z) :
                                                      layer_number <= int(bounds.size()) ? std::optional<std::size_t>(layer_number - 1) :
                                                                                           std::nullopt;
                if (!at)
                    throw ToolFailure("The object has no such layer",
                                      {{"code", "no_such_layer"},
                                       {"layer_count", bounds.size()},
                                       {"z_range", bounds.empty() ? json(nullptr) : json::array({bounds.front().first, bounds.back().second})}});
                const Layer&                     layer = *sliced.object->get_layer(int(*at));
                std::vector<const SupportLayer*> supports;
                for (const SupportLayer* support : sliced.object->support_layers())
                    if (std::abs(support->print_z - layer.print_z) <= EPSILON)
                        supports.push_back(support);
                json out = layer_shape_json(layer_geometry(layer, supports, sliced.copy->shift_without_plate_offset()), query);
                out["plate"]       = index;
                out["object"]      = object_index;
                out["name"]        = object.name;
                out["instance"]    = instance_index;
                out["layer"]       = *at + 1;
                out["layer_count"] = bounds.size();
                out["z"]           = layer.print_z;
                out["height"]      = layer.height;
                return out;
            }));
        });
    shape.group = "Plates";
    catalog.add(shape);
}

}}} // namespace Slic3r::GUI::Mcp
