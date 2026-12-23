// Windows that only open next to a live printer, opened with sample data so a test copy can look at them.
// Edge's own (not in OrcaSlicer #17819): skip_objects_sample opens the desktop's Skip objects window
// (SkipObjectsDialog) on a sample plate (SkipObjectsSample.hpp). Nothing is sent to a printer or the hub's
// control route: the sample answers from memory.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/SkipObjectsDialog.hpp"
#include "slic3r/GUI/SkipObjectsSample.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace SkipSample = SkipObjects::Desk::Sample;

void register_sample_tools(CommandCatalog& catalog)
{
    NativeCommand skip = change_tool(
        "skip_objects_sample", L("Open the Skip objects window with a sample"), "The GUI",
        "Opens the Device tab's Skip objects window on a sample plate instead of a printer, so it can be read, "
        "clicked and pictured without a printer that is printing. Nothing goes to a printer or the network: the "
        "window's title says \"Skip objects (sample)\", and a skip marks the objects skipped in this window's own "
        "sample (after about a second, with the same confirm, the select-all refusal and the status texts as a "
        "printer's). The plate: eight objects on a 256 x 256 mm bed, one skipped already, one with no outline (a "
        "dot), a small one inside a bigger one's outline, two copies of one object, a long name and a name that is "
        "not ASCII. `printer_type`: moonraker (default: Klipper's ids such as RING_ID_2_COPY_0, and one object "
        "marked Printing now) or bambu (Bambu's numeric ids, no object printing now). `state`: printing (default), "
        "not_printing (the objects listed, nothing can be skipped) or labels_off (the route's refusal: sliced "
        "without object labels). The window is modal and opens right after the reply (`queued: true`): follow with "
        "`app_wait {for:\"dialog\"}`, then `widget_list {target:\"dialog\"}` (the list's check boxes, Refresh, Skip "
        "selected and Close), `widget_click` on a check box and on Skip selected, `dialog_answer {button:\"Skip\"}` "
        "for the confirm, `window_screenshot {target:\"dialog\"}`, and `dialog_answer {button:\"close\"}` to close it. "
        "The reply lists the sample's `objects` (id, name, skipped, current); in widget_list each object's check box "
        "is named by its id. Refused while a modal dialog is open or another call holds the project, like any change. "
        "A new call makes a new sample.",
        object_schema({{"printer_type", enum_prop({"moonraker", "bambu"}, "Which printer's sample; default moonraker")},
                       {"state", enum_prop({"printing", "not_printing", "labels_off"}, "What the sample printer is doing; default printing")}}),
        [](const json& args, ToolContext& ctx) {
            SkipSample::Options options;
            const std::string   type  = arg_string(args, "printer_type", "moonraker");
            const std::string   state = arg_string(args, "state", "printing");
            if (!SkipSample::kind_of(type, options.kind))
                fail("invalid_argument", "printer_type is moonraker or bambu, not " + type);
            if (!SkipSample::mode_of(state, options.mode))
                fail("invalid_argument", "state is printing, not_printing or labels_off, not " + state);
            return ToolResult::ok(ctx.run_ui([options]() -> json {
                GUI_App& app = wxGetApp();
                if (app.mainframe == nullptr || app.is_closing())
                    fail("not_ready", "The main window is not up yet");
                const SkipSample::Plate sample(options);
                json                    objects = json::array();
                for (const SkipObjects::Desk::Item& it : sample.view().items)
                    objects.push_back({{"id", it.id}, {"name", it.name}, {"skipped", it.skipped}, {"current", it.current}});
                const json              reply{{"queued", true},
                                              {"title", into_u8(_L("Skip objects (sample)"))},
                                              {"printer", sample.printer_name()},
                                              {"printer_type", SkipSample::kind_name(options.kind)},
                                              {"state", SkipSample::mode_name(options.mode)},
                                              {"objects", std::move(objects)},
                                              {"note", "The window opens right after this reply: app_wait {for:\"dialog\"}, then "
                                                       "widget_list {target:\"dialog\"}."}};
                // Queued: the window is modal, and its loop would hold this call's reply.
                app.CallAfter([options] {
                    GUI_App& a = wxGetApp();
                    if (a.mainframe == nullptr || a.is_closing())
                        return;
                    const SkipSample::Plate info(options);
                    SkipObjectsDialog       dlg(a.mainframe, info.printer_id(), from_u8(info.printer_name()),
                                                skip_objects_sample_source(options));
                    dlg.ShowModal();
                });
                return reply;
            }));
        });
    // It changes nothing in the project, but it opens a window: refused behind another dialog, as a change is.
    catalog.add(skip);
}

}}} // namespace Slic3r::GUI::Mcp
