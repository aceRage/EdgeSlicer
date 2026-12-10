// The place The view: the app's windows, and pictures of them.
// Edge, phase 3 of the MCP port (OrcaSlicer #17819), first slice: window_list only, from upstream's
// Tools/ViewTools.cpp. view_set and the window size and position commands are not ported.
// Phase 4: window_screenshot, from upstream's Tools/RecordingTools.cpp. Cut from it: save_path, overwrite and the
// file it always wrote (the app writes no picture anywhere; the caller's side saves what the reply carries),
// include_image, widget and locator targets, and the recording tools. The capture is WindowCapture.hpp's, not
// upstream's ScreenCapture.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpImage.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/WindowCapture.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/toplevel.h>

#include <memory>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

void register_view_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "window_list", L("List the windows"),
        "The shown top-level windows: the main window first, then other windows, then the open modal dialogs in the "
        "order they opened. Each: `title`, `kind` (main, dialog, window, panel), `modal`, and for a window wx draws "
        "its `ref`, position (`x`, `y`: screen pixels of the desktop the copy runs on), `width`, `height`, `state` "
        "(normal, maximized, minimized, fullscreen) and `resizable`. A dialog the system draws has `native: true` and "
        "nothing else. It only reads.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime] { return json{{"windows", runtime.inspector().windows()}}; }));
        });
    list.group = "The view";
    catalog.add(list);

    NativeCommand shot = inspect_tool(
        "window_screenshot", L("Take a screenshot"),
        "A picture of what the app shows, returned as a PNG image in the reply, scaled down to `max_dim` on its long "
        "edge (default 1280, 256 to 2000). `target`: main (default: the main window with its title bar), canvas (the "
        "3D view the main window shows, at its own size: scene, bed, gizmos, toolbars and its panels, with the "
        "current camera), dialog (the innermost open modal dialog) or a window's `ref` from window_list. It only "
        "reads, and it works while a dialog is open. The picture is made inside the app from the app's own windows: "
        "the 3D view is drawn into an off-screen buffer and a window prints itself into memory. The screen, the "
        "desktop and other programs' windows are never read, so the picture shows the window whole even when "
        "something covers it. Not in a window's picture: open menus, drop-down lists and tooltips, and other windows "
        "of the app lying over it. Refused: a minimized or hidden window, a window hidden from automation, a dialog "
        "the system draws (a message or colour box), and the Showcase view. Window pictures are made on Windows "
        "only; elsewhere only canvas works and the others answer `unsupported`. The app writes no file: save the "
        "image on your side. The reply's text gives `width` and `height` of the capture, `image_width` and "
        "`image_height` of the picture sent, `source` (framebuffer or print_window) and, when a part may differ "
        "from the window, `approximate` with a `note`. A picture shows field values as the window does, including "
        "ones widget_list leaves out.",
        object_schema({{"target", prop("string", "main (default), canvas, dialog, or a window's ref from window_list")},
                       {"max_dim", {{"type", "integer"},
                                    {"minimum", ImageLimits::kMinMaxDim},
                                    {"maximum", ImageLimits::kMaxMaxDim},
                                    {"description", "Long edge of the returned picture in pixels; default 1280"}}}}),
        [](const json& args, ToolContext& ctx) {
            const std::string  target  = arg_string(args, "target", "main");
            const int          max_dim = clamp_max_dim(arg_int(args, "max_dim", 0));
            AutomationRuntime& runtime = ctx.runtime();
            // Shared, not referenced: a UI call that outlives its wait must not write into this frame.
            auto capture = std::make_shared<WindowCapture>();
            json info    = ctx.run_ui([&runtime, target, capture]() -> json {
                std::string err, code;
                bool        ok = false;
                if (target == "canvas") {
                    GLCanvas3D* canvas = shown_canvas();
                    if (canvas == nullptr)
                        throw ToolFailure("No 3D view is shown; switch to the Prepare or Preview tab first", {{"code", "not_shown"}});
                    ok = capture_canvas(*canvas, *capture, err, code);
                } else {
                    wxTopLevelWindow* window = nullptr;
                    if (target == "main") {
                        window = wxGetApp().mainframe;
                        if (window == nullptr)
                            throw ToolFailure("The main window is not up yet", {{"code", "not_shown"}});
                    } else if (target == "dialog") {
                        wxDialog* top = runtime.modals().top();
                        if (top == nullptr)
                            throw ToolFailure("No modal dialog is open", {{"code", "no_dialog"}});
                        if (is_native_dialog(top))
                            throw ToolFailure("The system draws this dialog: the app cannot picture it",
                                              {{"code", "native_dialog"}, {"title", std::string(top->GetTitle().ToUTF8().data())}});
                        window = top;
                    } else {
                        window = runtime.inspector().top_level(target);
                    }
                    if (hidden_from_automation(window))
                        throw ToolFailure("That window is hidden from automation", {{"code", "hidden"}});
                    if (auto* dialog = dynamic_cast<wxDialog*>(window); dialog != nullptr && is_native_dialog(dialog))
                        throw ToolFailure("The system draws this dialog: the app cannot picture it", {{"code", "native_dialog"}});
                    ok = capture_window(*window, *capture, err, code);
                }
                if (!ok)
                    throw ToolFailure(err, {{"code", code.empty() ? std::string("capture_failed") : code}});
                json out{{"target", target}, {"source", capture->source}, {"width", capture->image.width}, {"height", capture->image.height}};
                if (capture->approximate)
                    out["approximate"] = true;
                if (!capture->note.empty())
                    out["note"] = capture->note;
                return out;
            });
            // Scaling and encoding run here, off the UI thread.
            EncodedImage encoded;
            std::string  err;
            if (!encode_for_reply(capture->image, max_dim, encoded, err))
                throw ToolFailure(err, {{"code", "capture_failed"}});
            info["image_width"]  = encoded.width;
            info["image_height"] = encoded.height;
            info["image_bytes"]  = encoded.png.size();
            info["mime"]         = "image/png";
            if (encoded.shrunk_for_bytes)
                info["shrunk_for_bytes"] = true;
            ToolResult out = ToolResult::ok(std::move(info));
            out.content.push_back(image_block(encoded.png));
            return out;
        });
    shot.group = "The view";
    catalog.add(shot);
}

}}} // namespace Slic3r::GUI::Mcp
