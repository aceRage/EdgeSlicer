// The plates: what is on them, which one is current, and slicing.
// Edge, the MCP port (OrcaSlicer #17819): plate_list, plate_select and plate_slice, under upstream's
// names. plate_slice follows upstream's: it asks for the slice as the Slice button does (Plater::request_slice) and
// decides how it ended with upstream's run-status rules (Operations/RunStatus.hpp), from the counters Plater keeps
// of slice requests and background runs. Upstream's PlateOps layer is not ported: the few lines of it this needs are
// here. plate_slice slices and stops: no command exports G-code, sends or prints.
//
// Not ported: plate_add / delete / rename / arrange / orient and the rest, the layer view commands. job_cancel is
// in AppTools.cpp.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Operations/RunStatus.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// One plate as plate_list gives it. `density` is filament_density of the full config, by filament slot.
json plate_json(PartPlateList& plates, int index, const std::vector<double>& density)
{
    PartPlate* plate = plates.get_plate(index);
    json       out{{"index", index},
                   {"name", plate->get_plate_name()},
                   {"current", index == plates.get_curr_plate_index()},
                   {"locked", plate->is_locked()},
                   {"printable", plate->has_printable_instances()},
                   {"sliced", plate->is_slice_result_valid()}};
    json objects = json::array();
    for (const ModelObject* object : plate->get_objects_on_this_plate())
        objects.push_back(object->name);
    out["objects"] = std::move(objects);
    if (plate->is_slice_result_valid() && plate->get_slice_result() != nullptr) {
        const PrintEstimatedStatistics& stats = plate->get_slice_result()->print_statistics;
        if (!stats.modes.empty())
            out["time_s"] = stats.modes.front().time;
        double mm3 = 0, grams = 0;
        for (const auto& [slot, volume] : stats.total_volumes_per_extruder) {
            mm3 += volume;
            grams += volume / 1000.0 * (slot < density.size() ? density[slot] : 1.24);
        }
        out["filament_mm3"] = mm3;
        out["filament_g"]   = grams;
        // The app's own working file of the slice, in its temporary folder: nothing is exported for this.
        out["gcode_file"]   = plate->get_tmp_gcode_path();
    }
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
        "current slice result), the names of its objects, and for a sliced plate time_s, filament_mm3, filament_g and "
        "gcode_file (the app's own working copy of the G-code in its temporary folder, to read, gone when the plate "
        "is sliced again or the app ends). "
        "`slicing` says whether a slice is running.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater&                   plater  = ui_plater();
                PartPlateList&            plates  = plater.get_partplate_list();
                const std::vector<double> density = filament_density();
                json                      list    = json::array();
                for (int i = 0; i < plates.get_plate_count(); ++i)
                    list.push_back(plate_json(plates, i, density));
                return json{{"plates", std::move(list)}, {"current", plates.get_curr_plate_index()}, {"slicing", plater.is_background_process_slicing()}};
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

    NativeCommand slice = change_tool(
        "plate_slice", L("Slice"), "Plates",
        "Slice the current plate, one plate by index, or all plates, the way the Slice button does, and wait for the "
        "result; a slice that outlasts the reply comes back as a job id for `app_wait {job}`. Each plate asked for "
        "reports ok, error (with the message), cancelled, empty or skipped; `status` is done, or superseded when "
        "someone sliced again or changed the project while it ran. An ok plate carries time_s, filament_mm3 and "
        "filament_g. Other changes are refused until it ends; `job_cancel` stops it. It slices and stops: nothing is exported, sent or "
        "printed. If the app asks something before it slices (a filament arrangement to confirm, mixed "
        "temperatures), the reply is blocked_by_dialog: answer with dialog_answer, then app_wait the job. Refused "
        "with code `slicing` while another slice runs, and `plate_empty` for one plate with nothing to print.",
        object_schema({{"plates", {{"type", {"string", "integer"}}, {"description", "\"current\" (default), \"all\", or a plate index."}}},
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

            const bool cancelled_first = ctx.run_ui([call, all, index, cancels_before] {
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
                plater.request_slice(all);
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
                                                            run->request_seq_at_finish, run->request_seq_at_start, run->for_request, run->plate});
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
                            one.error    = plater.plate_validation_error(plate);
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
                            one["error"] = results[i].error;
                        if (results[i].outcome == Ops::PlateOutcome::Ok && plate < plates.get_plate_count() &&
                            Ops::plate_result_is_own(plate, call->state, obs)) {
                            const json full = plate_json(plates, plate, density);
                            for (const char* key : {"time_s", "filament_mm3", "filament_g"})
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
}

}}} // namespace Slic3r::GUI::Mcp
