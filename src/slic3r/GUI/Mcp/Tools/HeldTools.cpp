// The popup menus and file pickers a test copy holds instead of drawing (Mcp/ModalTracker.hpp): reading an open menu
// and picking from it (menu_list, menu_choose), and answering a picker with a path (dialog_answer, GuiTools.cpp, hands
// it here). Edge only: OrcaSlicer (#17819) captures menus another way and answers pickers with any path.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpInbox.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpPickerRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/MenuWalk.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/PollUntil.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <nlohmann/json.hpp>

#include <wx/filename.h>
#include <wx/menu.h>
#include <wx/stdpaths.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

// The data folders of the slicers in daily use on this computer: no picker reads from them. UI thread.
std::vector<fs::path> daily_data_folders()
{
    const wxStandardPaths& paths = wxStandardPaths::Get();
    std::vector<fs::path>  out;
    for (const wxString& parent : {wxFileName(paths.GetUserDataDir()).GetPath(), paths.GetUserConfigDir()})
        for (const char* name : {"EdgeSlicer", "BambuStudio", "BambuStudioBeta", "BambuStudioInternal", "OrcaSlicer", "Snapmaker_Orca", "UltraNet"})
            out.push_back(path_from_utf8(std::string(parent.ToUTF8().data())) / name);
    // The scratch data folder of a test copy is none of them, wherever it was put.
    const std::string own = path_compare_key(path_from_utf8(Slic3r::data_dir()));
    out.erase(std::remove_if(out.begin(), out.end(), [&own](const fs::path& p) { return path_compare_key(p) == own; }), out.end());
    return out;
}

void refuse(const FileRefusal& refusal)
{
    if (refusal)
        fail(refusal.code, refusal.message);
}

// What the caller gave: `paths`, or `path` alone.
std::vector<std::string> given_paths(const json& args)
{
    std::vector<std::string> out;
    if (args.is_object() && args.contains("paths") && args["paths"].is_array())
        for (const json& path : args["paths"])
            if (path.is_string())
                out.push_back(path.get<std::string>());
    if (const std::string one = arg_string(args, "path"); !one.empty())
        out.insert(out.begin(), one);
    return out;
}

std::string read_small_file(const fs::path& file)
{
    boost::system::error_code ec;
    if (fs::file_size(file, ec) > 16 * 1024 * 1024 || ec)
        fail("invalid_preset", "That file is too large for a preset");
    fs::ifstream       in(file, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// The folder a picker may write in, made when it is not there.
fs::path own_output_folder()
{
    const fs::path            datadir = path_from_utf8(Slic3r::data_dir());
    const fs::path            out     = datadir / "mcp" / "out";
    boost::system::error_code ec;
    fs::create_directories(out, ec);
    if (!is_own_mcp_folder(out, datadir, "out"))
        fail("save_failed", "The data folder's mcp/out is not a plain folder of the data folder");
    return out;
}

} // namespace

ToolResult answer_held_picker(ToolContext& ctx, const json& args, const PickerInfo& info)
{
    if (!Slic3r::AgentTestMode::enabled())
        fail("not_in_test_mode", "A picker is answered in agent test mode only");
    AutomationRuntime& runtime   = ctx.runtime();
    const int          wanted    = arg_int(args, "dialog", 0);
    const bool         overwrite = arg_bool(args, "overwrite", false);
    const int          filter    = arg_int(args, "filter", -1);
    if (wanted != 0 && std::uint64_t(wanted) != info.serial)
        fail("not_innermost", "That dialog is not the innermost open one");
    const std::vector<std::string> given = given_paths(args);
    const std::string              button = arg_string(args, "button");
    const int                      id     = standard_dialog_button(button);
    const bool                     cancel = id == wxID_CANCEL || id == wxID_CLOSE || id == wxID_NO;

    const auto answer = [&](const std::vector<std::string>& paths, int fits) {
        return ctx.run_ui([&runtime, &info, paths, fits]() -> json {
            if (!runtime.modals().answer_picker(info.serial, paths, fits))
                fail("not_innermost", "That picker is not waiting any more; read app_state again");
            return json();
        });
    };
    json out{{"queued", true}, {"dialog", info.serial}, {"title", info.title}};
    if (cancel) {
        if (!given.empty())
            fail("invalid_argument", "Give a path, or button cancel, not both");
        answer({}, -1);
        out["cancelled"] = true;
        return ToolResult::ok(std::move(out));
    }
    if (!button.empty() && id != wxID_OK && id != wxID_SAVE && id != wxID_YES)
        fail("no_such_button", "A picker takes a path, or button cancel");
    refuse(purpose_refusal(info.purpose));
    if (given.empty())
        fail("path_required", info.mode == PickerInfo::Mode::Open ? "Give `path`: a full path of a local file" :
                              info.mode == PickerInfo::Mode::Save ? "Give `path`: a name for the file, which is saved in <datadir>/mcp/out" :
                                                                    "Give `path`: \".\" for <datadir>/mcp/out, or the name of a folder in it");
    if (given.size() > 1 && !info.multiple)
        fail("invalid_argument", "This picker takes one file");
    if (given.size() > 100)
        fail("invalid_argument", "At most 100 files");
    if (filter < -1 || filter >= int(info.filters.size()))
        fail("invalid_argument", "filter is the place, from 0, of a row of the picker's `filters`");

    std::vector<std::string> paths;
    int                      fits = filter;
    if (info.mode == PickerInfo::Mode::Open) {
        std::vector<fs::path> daily;
        ctx.run_ui([&daily]() -> json {
            daily = daily_data_folders();
            return json();
        });
        const RemoteProbe     probe = system_remote_probe();
        std::vector<fs::path> files;
        // Every file is judged before any is copied.
        for (const std::string& one : given) {
            PickedFile file = picked_open_file(one, info.filters, filter, daily, probe);
            refuse(file.refusal);
            if (info.purpose.kind == AgentPicker::Purpose::Kind::Presets) {
                if (filter_of(path_to_utf8(file.path.filename()), {{"", {"*.json"}}}) < 0)
                    fail("unsupported_type", "Only a preset's own .json file is imported by a command, not a bundle");
                refuse(check_preset_text(read_small_file(file.path)));
            }
            fits = fits < 0 ? file.filter : fits;
            files.push_back(std::move(file.path));
        }
        json copies = json::array();
        for (const fs::path& file : files) {
            fs::path          use  = file;
            const std::string name = path_to_utf8(file.filename());
            // The app saves an opened project back to its file: it gets a copy, as project_open makes one.
            if (matches_pattern(name, "*.3mf") || matches_pattern(name, "*.amf")) {
                std::string error;
                use = copy_into_inbox(path_from_utf8(Slic3r::data_dir()), file, error);
                if (use.empty())
                    fail("copy_failed", "Could not copy the file into the data folder: " + error);
                copies.push_back(path_to_utf8(use));
            }
            paths.push_back(path_to_utf8(use.make_preferred()));
        }
        if (!copies.empty())
            out["copied_to"] = std::move(copies);
        answer(paths, fits);
    } else {
        const fs::path folder = own_output_folder();
        const PickedFile file = info.mode == PickerInfo::Mode::Save ? picked_save_file(given.front(), info.filters, filter, folder) :
                                                                      picked_folder(given.front(), folder);
        refuse(file.refusal);
        paths.push_back(path_to_utf8(fs::path(file.path).make_preferred()));
        fits = file.filter;
        ctx.run_ui([&]() -> json {
            const std::optional<PickerInfo> now = runtime.modals().picker();
            if (!now || now->serial != info.serial)
                fail("not_innermost", "That picker is not waiting any more; read app_state again");
            if (info.mode == PickerInfo::Mode::Save) {
                const std::string prepared = prepare_output_file(file.path, overwrite);
                if (prepared == "exists")
                    fail("exists", "A file of that name is there already: pass overwrite: true, or another name");
                if (!prepared.empty())
                    fail("save_failed", prepared == "not_a_file" ? "Something other than a plain file has that name in mcp/out"
                                                                 : "The old file of that name could not be removed");
            }
            runtime.modals().answer_picker(info.serial, paths, fits);
            return json();
        });
    }
    out["paths"] = paths;
    if (fits >= 0 && fits < int(info.filters.size()))
        out["filter"] = fits;
    return ToolResult::ok(std::move(out));
}

void register_held_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "menu_list", L("Read the open popup menu"),
        "The popup menu that is open: one a click opened (a filament row's \"...\" menu with \"Print on\", a nozzle tile's), a "
        "right-click (widget_click {button:\"right\"} on a project tile or a preset list, canvas_click {button:\"right\"} in the 3D view) or a button "
        "of the app. In a test copy a menu is never drawn: it waits, and the app with it, until menu_choose picks an entry "
        "or dismisses it. `entries`, in order: path (\"Print on>T2\", what menu_choose takes), label, kind (item, or menu for "
        "a submenu, which comes before its entries), enabled, depth, checked for a check or radio entry, help. `menu` is its "
        "id, `opened_by` the window it belongs to. A menu asked for a moment ago is waited for, up to 1 s. Fails with "
        "no_menu when none is open. The main menus are in widget_list.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            const auto         read    = [&ctx, &runtime]() -> std::optional<json> {
                json reply = ctx.run_ui([&runtime]() -> json {
                    wxMenu* menu = runtime.modals().menu();
                    if (menu == nullptr)
                        return json();
                    json       out{{"menu", runtime.modals().top_serial()}, {"entries", menu_entries_json(walk_context_menu(*menu))}};
                    const json open = runtime.modals().snapshot();
                    if (open.back().contains("opened_by"))
                        out["opened_by"] = open.back()["opened_by"];
                    return out;
                });
                return reply.is_null() ? std::nullopt : std::optional<json>(std::move(reply));
            };
            std::optional<json> found = poll_until(read, std::chrono::milliseconds(1000), std::chrono::milliseconds(50), [&ctx](std::chrono::milliseconds step) {
                if (ctx.cancelled())
                    fail("cancelled", "The call was stopped");
                std::this_thread::sleep_for(step);
            });
            if (!found)
                throw ToolFailure("No popup menu is open", {{"code", "no_menu"}, {"dialogs", ctx.run_ui([&runtime] { return runtime.modals().snapshot(); })}});
            return ToolResult::ok(std::move(*found));
        });
    list.group = "The GUI";
    catalog.add(list);

    NativeCommand choose = inspect_tool(
        "menu_choose", L("Pick from the open popup menu"),
        "Picks one entry of the open popup menu by its `path` from menu_list, or dismisses the menu with `dismiss: true`. The "
        "entry's own event goes to the app's handler, as after a person's click; a check entry turns. Labels match without "
        "regard to case and a trailing \"...\". The pick runs right after the reply and may open a dialog, a file picker or "
        "another menu: follow with app_state. `menu` (the id menu_list gave) makes the call fail unless that menu is still "
        "the open one. Refused: no_menu, no_such_entry, disabled, invalid_argument for a submenu (pick one of its entries), and "
        "a menu under a dialog that opened since (dialog_open). What an entry leads to stays under the test copy's cuts: no "
        "send, print, sign-in, browser or other program.",
        object_schema({{"path", prop("string", "The entry's path from menu_list, for example \"Print on>T2\"")},
                       {"dismiss", prop("boolean", "Close the menu without picking; default false")},
                       {"menu", prop("integer", "The menu's id from menu_list")}}),
        [](const json& args, ToolContext& ctx) {
            const std::string  path    = arg_string(args, "path");
            const bool         dismiss = arg_bool(args, "dismiss", false);
            const int          wanted  = arg_int(args, "menu", 0);
            AutomationRuntime& runtime = ctx.runtime();
            if (path.empty() != dismiss)
                fail("invalid_argument", "Give `path`, the entry to pick, or `dismiss: true`");
            return ToolResult::ok(ctx.run_ui([&runtime, path, wanted]() -> json {
                ModalTracker& modals = runtime.modals();
                wxMenu*       menu   = modals.menu();
                if (menu == nullptr)
                    throw ToolFailure(modals.in_dialog() ? "A dialog is open, not a menu; answer it first" : "No popup menu is open",
                                      {{"code", modals.in_dialog() ? "dialog_open" : "no_menu"}, {"dialogs", modals.snapshot()}});
                const std::uint64_t serial = modals.top_serial();
                if (wanted != 0 && std::uint64_t(wanted) != serial)
                    fail("not_innermost", "That menu is not the open one any more; call menu_list again");
                json out{{"queued", true}, {"menu", serial}};
                std::string chosen;
                if (path.empty())
                    out["dismissed"] = true;
                else {
                    const ContextMenuWalk walk  = walk_context_menu(*menu);
                    const MenuEntry&      entry = pick_menu_entry(walk, path);
                    chosen                      = entry.path;
                    out["chosen"]               = chosen;
                    if (entry.checkable)
                        out["checked_before"] = entry.checked;
                }
                modals.answer_menu(serial, chosen);
                return out;
            }));
        });
    choose.group      = "The GUI";
    choose.read_only  = false;
    choose.idempotent = false;
    choose.guard      = GuardClass::Recover; // it must run while its menu holds the app
    choose.journal    = true;
    catalog.add(choose);
}

}}} // namespace Slic3r::GUI::Mcp
