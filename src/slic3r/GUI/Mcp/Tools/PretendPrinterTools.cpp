// Edge: the pretend Bambu printer of a test copy (PretendPrinter.hpp): pretend_printer_load, pretend_printer_report,
// pretend_printer_state, pretend_printer_remove. Agent test mode only, checked here and again where the printer is
// made (DeviceManager::add_pretend_printer) and where its commands end (MachineObject::publish_json).

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Monitor.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PretendPrinter.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// The report the pretend printer has sent so far, all of it: a further one is laid over it. UI thread.
json& full_report()
{
    static json report;
    return report;
}

void need_test_mode()
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "A pretend printer works only in agent test mode");
}

DeviceManager& devices()
{
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (dev == nullptr || wxGetApp().mainframe == nullptr || wxGetApp().is_closing())
        fail("not_ready", "The main window is not up yet");
    return *dev;
}

MachineObject& need_printer()
{
    MachineObject* obj = devices().pretend_printer();
    if (obj == nullptr)
        fail("no_pretend_printer", "No pretend printer is loaded: pretend_printer_load first");
    return *obj;
}

const PretendPrinter::Sample* sample_of(const MachineObject& obj)
{
    for (const PretendPrinter::Sample& s : PretendPrinter::samples())
        if (obj.dev_id == s.dev_id)
            return &s;
    return nullptr;
}

// What GUI_App does with a report that arrived over a LAN session.
void deliver(MachineObject& obj, const json& message)
{
    obj.set_lan_session_up(true);
    obj.parse_json(message.dump());
    if (devices().get_selected_machine() == &obj && obj.is_ams_need_update)
        wxGetApp().sidebar().load_ams_list(obj.dev_id, &obj);
}

// An external spool has no sensor: it counts as loaded once a filament was named for it.
json tray_json(const AmsTray& tray, bool external)
{
    json out{{"slot_id", tray.id}, {"loaded", external ? !tray.type.empty() : tray.is_exists}};
    if (!tray.type.empty())
        out["type"] = tray.type;
    if (!tray.color.empty())
        out["color"] = tray.color;
    if (!tray.setting_id.empty())
        out["tray_info_idx"] = tray.setting_id;
    return out;
}

bool bambu_device_page_shown()
{
    MainFrame* frame = wxGetApp().mainframe;
    return frame->m_monitor_holder != nullptr && frame->m_tabpanel != nullptr &&
           frame->m_tabpanel->FindPage(frame->m_monitor_holder) != wxNOT_FOUND;
}

json commands_json()
{
    json out = json::array();
    for (const PretendPrinter::Command& c : PretendPrinter::command_log().list()) {
        json one{{"would_have_sent", c.kind}, {"count", c.count}, {"last", c.last}};
        if (!c.detail.empty())
            one["detail"] = c.detail;
        if (c.secured)
            one["secured"] = true;
        out.push_back(std::move(one));
    }
    return out;
}

json recent_json()
{
    json out = json::array();
    for (const PretendPrinter::Noted& c : PretendPrinter::command_log().recent())
        out.push_back({{"n", c.number}, {"would_have_sent", c.kind}, {"detail", c.detail}});
    return out;
}

json state_json(DeviceManager& dev)
{
    json           out;
    MachineObject* obj = dev.pretend_printer();
    out["loaded"]      = obj != nullptr;
    if (obj != nullptr) {
        const PretendPrinter::Sample* sample = sample_of(*obj);
        json                          units  = json::array();
        for (auto& [id, ams] : obj->amsList) {
            if (ams == nullptr)
                continue;
            json slots = json::array();
            for (auto& [slot, tray] : ams->trayList)
                if (tray != nullptr)
                    slots.push_back(tray_json(*tray, false));
            units.push_back({{"ams_id", id}, {"type", ams->type}, {"extruder", ams->nozzle}, {"slots", std::move(slots)}});
        }
        json temps = json::array();
        for (const Extder& e : obj->m_extder_data.extders)
            temps.push_back({{"extruder", e.id}, {"now", e.temp}, {"target", e.target_temp}});
        json spools = json::array();
        if (obj->ams_support_virtual_tray)
            spools.push_back(tray_json(obj->vt_tray, true));
        for (const AmsTray& tray : obj->vir_slots)
            spools.push_back(tray_json(tray, true));
        out["printer"] = {{"sample", sample != nullptr ? sample->key : ""},
                          {"origin", sample != nullptr ? sample->origin : ""},
                          {"name", obj->dev_name},
                          {"dev_id", obj->dev_id},
                          {"printer_type", obj->printer_type},
                          {"selected", dev.get_selected_machine() == obj},
                          {"device_page", bambu_device_page_shown()},
                          {"developer_mode", !obj->is_secured_mode()},
                          {"extruders", obj->m_extder_data.total_extder_count},
                          {"nozzle_temps", std::move(temps)},
                          {"print_status", obj->print_status},
                          {"ams", std::move(units)},
                          {"external_spools", std::move(spools)}};
    }
    out["commands"]       = commands_json();
    out["recent"]         = recent_json();
    out["commands_total"] = PretendPrinter::command_log().total();
    out["refused_total"]  = AgentTestMode::refused_count();
    return out;
}

const char* const NO_PAGE_NOTE = "The Device tab shows Bambu's page only with a Bambu printer preset selected: vendor_list, "
                                 "preset_add_system, preset_select, then load again.";

ToolResult load(const json& args, ToolContext& ctx)
{
    need_test_mode();
    const std::string             key    = arg_string(args, "sample");
    const PretendPrinter::Sample* sample = PretendPrinter::find_sample(key);
    if (sample == nullptr)
        fail("invalid_argument", "sample is x1c, a1, h2d or h3c, not " + key);
    return ToolResult::ok(ctx.run_ui([sample]() -> json {
        DeviceManager& dev = devices();
        MachineObject* obj = dev.add_pretend_printer(sample->dev_id, sample->dev_name, sample->dev_ip, sample->printer_type);
        if (obj == nullptr)
            fail("not_test_mode", "The app did not take the pretend printer");
        PretendPrinter::command_log().clear();
        full_report() = PretendPrinter::sample_report(*sample);
        dev.set_selected_machine(obj->dev_id, true);
        if (dev.get_selected_machine() != obj)
            fail("not_selected", "The pretend printer could not be selected");
        deliver(*obj, full_report());
        deliver(*obj, PretendPrinter::sample_version(*sample));
        wxGetApp().sidebar().load_ams_list(obj->dev_id, obj);
        const bool page = bambu_device_page_shown();
        if (page)
            wxGetApp().mainframe->jump_to_monitor(obj->dev_id);
        json reply = state_json(dev);
        if (!page)
            reply["note"] = NO_PAGE_NOTE;
        return reply;
    }));
}

ToolResult report(const json& args, ToolContext& ctx)
{
    need_test_mode();
    const PretendPrinter::ReportCheck check = PretendPrinter::check_report(args.contains("report") ? args["report"] : json());
    if (!check.ok)
        fail("invalid_argument", check.why);
    return ToolResult::ok(ctx.run_ui([check, &ctx]() -> json {
        // A real printer reports whatever is open. A held menu or picker is no such place: the app waits inside it. With
        // no dialog open a report is a change like any other.
        AutomationRuntime& runtime = ctx.runtime();
        runtime.modals().require_not_held();
        runtime.core().guard_input_target(runtime.modals().in_dialog());
        MachineObject& obj = need_printer();
        json           next = full_report();
        PretendPrinter::merge_report(next, check.report);
        // A full report each time, as after a pushall.
        json& print          = next["print"];
        print["command"]     = "push_status";
        print["msg"]         = 0;
        print["sequence_id"] = "1";
        full_report()        = std::move(next);
        deliver(obj, full_report());
        if (devices().get_selected_machine() == &obj)
            wxGetApp().sidebar().load_ams_list(obj.dev_id, &obj);
        json reply = state_json(devices());
        if (!check.dropped.empty())
            reply["dropped"] = check.dropped;
        return reply;
    }));
}

ToolResult remove(const json&, ToolContext& ctx)
{
    need_test_mode();
    return ToolResult::ok(ctx.run_ui([]() -> json {
        need_printer();
        DeviceManager& dev     = devices();
        const bool     current = dev.get_selected_machine() == dev.pretend_printer();
        dev.remove_pretend_printer();
        full_report() = json();
        if (current) {
            // The page if it was built, and the sidebar's list of what the AMS holds.
            if (MonitorPanel* page = wxGetApp().mainframe->m_monitor)
                page->update_all();
            wxGetApp().sidebar().load_ams_list({}, nullptr);
        }
        return state_json(dev);
    }));
}

ToolResult state(const json&, ToolContext& ctx)
{
    need_test_mode();
    return ToolResult::ok(ctx.observe_ui([]() -> json { return state_json(devices()); }));
}

} // namespace

void register_pretend_printer_tools(CommandCatalog& catalog)
{
    catalog.add(change_tool(
        "pretend_printer_load", L("Load a pretend Bambu printer"), "The GUI",
        "Puts a pretend Bambu printer in the Device tab and selects it, so its AMS panel, slot dialog and controls can be "
        "opened, read and pictured without a printer. `sample`: x1c (made up: one AMS, an external spool), a1 (made up: an "
        "AMS lite, a bed that moves front to back, one fan), h2d (made up: an "
        "AMS 2 Pro, an AMS and an AMS HT over two extruders) or h3c (an AMS 3H with nine slots and the nozzle rack, from a "
        "real report with every serial and name replaced). It takes the place of an earlier one and empties the list of "
        "commands. It has no connection of any kind: what the app would send it is refused and listed in `commands` "
        "(would_have_sent, count, detail), camera and storage are refused, and nothing about it is saved. The Device tab "
        "comes to the front if a Bambu printer preset is selected (vendor_list, preset_add_system, preset_select); without "
        "one `device_page` is false and only the sidebar has it. Then `widget_list {query:\"ams_slot\"}` lists the slots, "
        "`{query:\"ams_slot_edit\"}` their pencils (a click opens the slot's dialog: `app_wait {for:\"dialog\"}`, "
        "`widget_list {target:\"dialog\"}`) and `{query:\"ams_unit\"}` the pages of a two-extruder or AMS 3H panel. "
        "widget_click works the page's controls while it is selected, and only then (`not_pretend_printer`): `device_speed` and "
        "`device_fan` open a popup (`widget_list {target:\"popup\"}`: `step`, one step towards the one clicked and only while "
        "the printer prints; `fan_switch`, `fan_minus`, `fan_plus`, which work from the page's next update on), `device_lamp` "
        "switches, `device_axis` moves, as do the buttons named z_up_10 ... extruder_down; an axis that is not at home then "
        "asks to go home first. The camera's own buttons are not listed. The "
        "Prepare tab's plate arrangement leaves a pretend printer out, unless the copy was started with SNORCA_PRETEND_ARRANGE=1 (two extruders).",
        object_schema({{"sample", enum_prop({"x1c", "a1", "h2d", "h3c"}, "Which printer")}}, {"sample"}), load));
    NativeCommand push = change_tool(
        "pretend_printer_report", L("Send a report from the pretend printer"), "The GUI",
        "Has the pretend printer report again, as if a push_status had arrived. `report` is {\"print\": {...}} with the "
        "fields that changed; the rest stays as last reported. Lists whose entries have an \"id\" (print.ams.ams, a unit's "
        "tray, print.vir_slot) are changed entry by entry, so one slot is {\"print\":{\"ams\":{\"ams\":[{\"id\":\"0\","
        "\"tray\":[{\"id\":\"2\",\"tray_type\":\"PLA\",\"tray_info_idx\":\"GFA00\",\"tray_color\":\"00AE42FF\"}]}]}}}. "
        "Which slots hold a spool is print.ams.tray_exist_bits (hex, four bits per AMS). print.fun \"20000000\" turns "
        "Developer Mode off, \"0\" on. Only status reports are taken, up to 256 KB; addresses and links are taken out and "
        "named in `dropped`. The Device tab follows within a second. Works while a dialog is open too, as a printer's "
        "report does (not while a menu or a file picker waits). Replies as pretend_printer_state.",
        object_schema({{"report", prop("object", "{\"print\": {the fields that changed}}")}}, {"report"}), report);
    push.guard = GuardClass::Recover; // it must arrive under an open dialog; without one report() asks as a change does
    catalog.add(push);
    catalog.add(inspect_tool(
        "pretend_printer_state", L("Read the pretend printer"),
        "The pretend printer as the app understood its reports (selected, extruders, AMS units with their slots, external "
        "spools) and `commands`: what the app would have sent to it since it was loaded, the latest first, one entry per "
        "kind with its count and the harmless fields of the latest (slot, colour, temperatures, a G-code line), and `recent`: "
        "the last 20 one by one, since moves, fans and heating all go out as print/gcode_line. Some come "
        "from the app itself, such as pushing/pushall; `secured` marks one a printer without Developer Mode drops. "
        "Works while a dialog is open.",
        object_schema({}), state));
    catalog.add(change_tool("pretend_printer_remove", L("Remove the pretend printer"), "The GUI",
                            "Takes the pretend printer out of the Device tab and the sidebar. The list of commands stays readable until "
                            "the next load. Refused while a dialog is open: close it first.",
                            object_schema({}), remove));
}

}}} // namespace Slic3r::GUI::Mcp
