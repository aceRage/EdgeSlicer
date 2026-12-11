// The commands of the view: the app's windows, pictures of them, and the tab shown.
// Edge, the MCP port (OrcaSlicer #17819): window_list, from upstream's Tools/ViewTools.cpp. The window size and
// position commands are not ported.
// window_screenshot, from upstream's Tools/RecordingTools.cpp. Cut from it: save_path, overwrite and the
// file it always wrote (the app writes no picture anywhere; the caller's side saves what the reply carries),
// include_image, widget and locator targets, and the recording tools. The capture is WindowCapture.hpp's, not
// upstream's ScreenCapture.
// view_set, for the Prepare and Preview tabs only. Upstream's takes every tab, the camera, the view mode and
// the layer range. Showing the Preview of a plate that is not sliced would start a slice (the tab does that), so it
// is refused: plate_slice is the one command that slices.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpImage.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/WindowCapture.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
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
        "nothing else. A popup open from a window (a drop-down list, a popup panel: what widget_list lists for the "
        "target popup) follows that window: `kind` popup, `owner` (the window's title), `class`, `ref`, position and "
        "size; it has no state, and window_screenshot does not take its ref. A menu the system draws is not listed. "
        "It only reads.",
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
        "and macOS; elsewhere only canvas works and the others answer `unsupported`. The app writes no file: save the "
        "image on your side. The reply's text gives `width` and `height` of the capture, `image_width` and "
        "`image_height` of the picture sent, `source` (framebuffer, print_window on Windows or cache_display on macOS) and, when a part may differ "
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

    NativeCommand view = change_tool(
        "view_set", L("Show a tab"), "The view",
        "Show the Prepare tab (the 3D editor) or the Preview tab (the sliced plate's toolpaths), as a click on the tab "
        "does. `tab: \"preview\"` is refused with code not_sliced while the current plate has no slice result, because "
        "the tab would start a slice by itself: call plate_slice first. The tab's 3D view draws a moment later: "
        "`app_wait {for:\"idle\"}`, then `window_screenshot {target:\"canvas\"}` pictures it. On Prepare, `gizmo` "
        "opens the Move, Rotate or Scale tool on the selection (`none` closes the open tool), and `zoom` frames the "
        "selection and then zooms by that factor (2 = twice as close), as the wheel does; select with object_select first.",
        object_schema({{"tab", enum_prop({"prepare", "preview"}, "The tab to show.")},
                       {"gizmo", enum_prop({"none", "move", "rotate", "scale"}, "Prepare only: the tool to open on the selection.")},
                       {"zoom", prop("number", "Prepare only: frame the selection, then zoom by this factor (0.05 to 50).")}},
                      {"tab"}),
        [](const json& args, ToolContext& ctx) {
            const std::string tab   = arg_string(args, "tab");
            const std::string gizmo = arg_string(args, "gizmo");
            const double      zoom  = arg_double(args, "zoom", 0.0);
            if (args.contains("zoom") && !(zoom >= 0.05 && zoom <= 50.0))
                fail("invalid_argument", "zoom must be between 0.05 and 50");
            if (tab != "prepare" && (!gizmo.empty() || args.contains("zoom")))
                fail("invalid_argument", "gizmo and zoom apply to the Prepare tab only");
            return ToolResult::ok(ctx.run_ui([tab, gizmo, zoom] {
                Plater&    plater = ui_plater();
                MainFrame* frame  = wxGetApp().mainframe;
                if (frame == nullptr)
                    fail("not_ready", "The main window is not up yet");
                if (tab == "preview") {
                    PartPlate* plate = plater.get_partplate_list().get_curr_plate();
                    if (plate == nullptr || !plate->is_slice_result_valid())
                        fail("not_sliced", "The current plate is not sliced, and the Preview tab would slice it: call plate_slice first");
                    frame->select_tab(MainFrame::tpPreview);
                } else {
                    frame->select_tab(MainFrame::tp3DEditor);
                }
                json reply{{"tab", tab}};
                // Edge: a picture of the Move / Rotate / Scale tool up close (gui-self-check); no mouse needed.
                if (GLCanvas3D* canvas = plater.get_view3D_canvas3D(); canvas != nullptr && (!gizmo.empty() || zoom > 0.0)) {
                    if (zoom > 0.0) {
                        if (canvas->get_selection().is_empty())
                            fail("invalid_argument", "zoom frames the selection, and nothing is selected");
                        canvas->zoom_to_selection();
                        Camera& camera = plater.get_camera();
                        camera.set_zoom(camera.get_zoom() * zoom);
                        reply["zoom"] = camera.get_zoom();
                    }
                    if (!gizmo.empty()) {
                        GLGizmosManager& gizmos = canvas->get_gizmos_manager();
                        const GLGizmosManager::EType type = gizmo == "move"   ? GLGizmosManager::Move :
                                                            gizmo == "rotate" ? GLGizmosManager::Rotate :
                                                            gizmo == "scale"  ? GLGizmosManager::Scale :
                                                                                GLGizmosManager::Undefined;
                        // open_gizmo() closes a tool that is already open; leave it open instead.
                        if (gizmos.get_current_type() != type) {
                            if (type == GLGizmosManager::Undefined)
                                gizmos.reset_all_states();
                            else if (!gizmos.open_gizmo(type))
                                fail("invalid_argument", "The " + gizmo + " tool cannot open on this selection");
                        }
                        reply["gizmo"] = gizmo;
                    }
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
                return reply;
            }));
        });
    catalog.add(view);
}

}}} // namespace Slic3r::GUI::Mcp
