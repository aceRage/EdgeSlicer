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

#include "slic3r/GUI/Mcp/GcodeText.hpp"
#include "slic3r/GUI/Mcp/LayerCommandRules.hpp"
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
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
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
        "`layer` is 1-based as in view_set (get_gcode_layers counts from 0). The slider's limits hold: nothing is added while the plate prints object by "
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
}

}}} // namespace Slic3r::GUI::Mcp
