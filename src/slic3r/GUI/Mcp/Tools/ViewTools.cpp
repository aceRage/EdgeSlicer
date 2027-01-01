// The commands of the view: the app's windows, pictures of them, and the tab shown.
// Edge, the MCP port (OrcaSlicer #17819): window_list, from upstream's Tools/ViewTools.cpp.
// Edge (mcp gaps PR-12): window_set — move/size and maximize/restore/minimize (no aspect-lock edge-drag).
// window_screenshot, from upstream's Tools/RecordingTools.cpp. Cut from it: save_path, overwrite and the
// file it always wrote (the app writes no picture anywhere; the caller's side saves what the reply carries),
// include_image, widget and locator targets, and the recording tools. The capture is WindowCapture.hpp's, not
// upstream's ScreenCapture.
// view_set, for the Prepare and Preview tabs only. Upstream's takes every tab, the camera, the view mode and
// the layer range; this one (Edge, settings reach 2026-12-12) the tab, the camera's view presets, framing and zoom,
// and the Preview's shown layers. Showing the Preview of a plate that is not sliced would start a slice (the tab does
// that), so it is refused: plate_slice is the one command that slices.
// Edge (mcp gaps PR-08): also the Preview colour-by view type (Layer Time, Speed, …) and the app's Simple /
// Advanced user_mode (so the Process tab shows its Advanced pages without editing EdgeSlicer.conf before start).

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpCustomView.hpp"
#include "slic3r/GUI/Mcp/McpImage.hpp"
#include "slic3r/GUI/Mcp/McpReach.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/WindowCapture.hpp"
#include "slic3r/GUI/CustomViewDialog.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/IMSlider.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/glcanvas.h>
#include <wx/popupwin.h>
#include <wx/toplevel.h>
#include <wx/weakref.h>
#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#endif

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// window_set (review fix 2026-12-18): restore and minimize without raising, activating or focusing the window. On
// Windows wx's Iconize / Maximize(false) show the window with SW_MINIMIZE / SW_RESTORE, which activate it; these
// use the system's non-activating show commands instead. Elsewhere wx's own calls (macOS refuses minimize).
void restore_quietly(wxTopLevelWindow* tlw)
{
#ifdef _WIN32
    if (tlw->IsIconized() || tlw->IsMaximized())
        ::ShowWindow(static_cast<HWND>(tlw->GetHWND()), SW_SHOWNOACTIVATE);
    // A window minimized from maximized comes back maximized: restore it once more.
    if (tlw->IsMaximized())
        ::ShowWindow(static_cast<HWND>(tlw->GetHWND()), SW_SHOWNOACTIVATE);
#else
    if (tlw->IsIconized())
        tlw->Iconize(false);
    if (tlw->IsMaximized())
        tlw->Maximize(false);
#endif
}

void minimize_quietly(wxTopLevelWindow* tlw)
{
#ifdef _WIN32
    ::ShowWindow(static_cast<HWND>(tlw->GetHWND()), SW_SHOWMINNOACTIVE);
#else
    tlw->Iconize(true);
#endif
}

// Stable config names of the Preview colour-by combo (keep in sync with GCodeViewer::view_type_config_map).
const std::vector<std::string>& preview_view_type_names()
{
    static const std::vector<std::string> names{
        "feature_type",
        "color_print",
        "speed",
        "actual_speed",
        "acceleration",
        "jerk",
        "height",
        "width",
        "volumetric_flow_rate",
        "actual_volumetric_flow_rate",
        "layer_time_linear",
        "layer_time_logarithmic",
        "fan_speed",
        "temperature",
        "pressure_advance",
    };
    return names;
}

json preview_view_type_enum_prop()
{
    json values = json::array();
    for (const std::string& name : preview_view_type_names())
        values.push_back(name);
    return {{"type", "string"},
            {"enum", std::move(values)},
            {"description", "Preview colour-by view type (feature_type, speed, layer_time_linear, …), as the "
                            "Preview combo and preview_default_view_type store it."}};
}

} // namespace

// Edge (mcp gaps 21): whether the main window shows the Assembly View, which lies on the Prepare tab in place of the 3D
// editor. Told apart in agent test mode only: elsewhere view_set and app_state call it prepare, as before.
static bool assemble_shown(Plater& plater)
{
    GLCanvas3D* const shown = Slic3r::AgentTestMode::enabled() ? plater.get_current_canvas3D() : nullptr;
    return shown != nullptr && shown == plater.get_assmeble_canvas3D();
}

// view_set {tab: assemble}, before the rest of it: goes to the Prepare tab from another one and waits until the 3D view
// that switch asks for by a posted event (MainFrame) is up. Coming later, it would take the Assembly View away again.
static void go_to_prepare_for_assembly(ToolContext& ctx)
{
    const auto settled = std::make_shared<bool>(false); // the main thread's
    ctx.run_ui([settled]() -> json {
        Plater&    plater = ui_plater();
        MainFrame* frame  = wxGetApp().mainframe;
        if (frame == nullptr || frame->m_tabpanel == nullptr)
            fail("not_ready", "The main window is not up yet");
        refuse_in_gcode_viewer();
        const bool on_prepare = frame->m_tabpanel->GetSelection() == MainFrame::tp3DEditor;
        if (!(on_prepare && assemble_shown(plater)) && !plater.has_assmeble_view())
            fail("not_offered", "The Assembly View button is grey: no object has several parts or an assembly place");
        if (!on_prepare)
            frame->select_tab(MainFrame::tp3DEditor);
        plater.CallAfter([settled] { *settled = true; }); // behind the event, in the same queue
        return {};
    });
    for (int i = 0; i < 100 && !ctx.observe_ui([settled]() -> json { return *settled; }).get<bool>(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

static json custom_view_entries(const char* what)
{
    return {{"type", "array"},
            {"maxItems", 200},
            {"description", what},
            {"items",
             {{"type", "object"},
              {"additionalProperties", false},
              {"properties",
               {{"type", enum_prop({"process", "filament", "printer"}, "Which settings; default process.")},
                {"page", prop("string", "The page's English title.")},
                {"section", prop("string", "With page: a section's English title.")},
                {"setting", prop("string", "Instead of page: a setting's key.")}}}}}};
}

// The Custom settings view's layout as its file holds it.
static json custom_view_json()
{
    return json::parse(CustomViewFile::serialize(wxGetApp().custom_view().layout(), std::string()))["layouts"]["default"];
}

json view_state()
{
    json       out;
    Plater*    plater = wxGetApp().plater();
    MainFrame* frame  = wxGetApp().mainframe;
    if (plater == nullptr || frame == nullptr || frame->m_tabpanel == nullptr)
        return out;
    const int  on_screen = frame->m_tabpanel->GetSelection();
    const bool preview   = on_screen == MainFrame::tpPreview;
    out["tab"]           = preview ? "preview" : on_screen != MainFrame::tp3DEditor ? "other" : assemble_shown(*plater) ? "assemble" : "prepare";
    out["user_mode"]     = wxGetApp().get_mode_str();
    out["settings_view"] = settings_view_name(wxGetApp().get_view_choice());
    if (viewing_sliced_file(*plater))
        out["gcode_viewer"] = true;
    const Camera& camera  = plater->get_camera();
    const Vec3d   forward = camera.get_dir_forward();
    out["camera"]         = {{"type", camera.get_type_as_string()}, {"zoom", camera.get_zoom()}, {"forward", {forward.x(), forward.y(), forward.z()}}};
    if (GLCanvas3D* canvas = preview ? plater->get_preview_canvas3D() : nullptr) {
        GCodeViewer& viewer = canvas->get_gcode_viewer();
        const std::string view_type = GCodeViewer::view_type_to_config_name(viewer.get_view_type());
        if (!view_type.empty())
            out["view_type"] = view_type;
        IMSlider* slider = viewer.get_layers_slider();
        if (slider != nullptr && !slider->GetSliderValues().empty()) {
            const std::vector<double>& zs   = slider->GetSliderValues();
            const int                  last = int(zs.size()) - 1;
            const int                  lo   = std::clamp(slider->GetLowerValue(), 0, last);
            const int                  hi   = std::clamp(slider->GetHigherValue(), 0, last);
            out["layers"] = {lo + 1, hi + 1, int(zs.size())};
            out["z"]      = {zs[size_t(lo)], zs[size_t(hi)]};
        }
    }
    return out;
}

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
        "size; it has no state, and window_screenshot takes its ref. An open drop-down list also has `scrolled` in agent test mode: `offset` in pixels, `first_row` and `last_row` shown and how many `rows` it has, counted from 0. A menu the system draws is not listed. "
        "It only reads.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime] { return json{{"windows", runtime.inspector().windows()}}; }));
        });
    list.group = "The view";
    catalog.add(list);

    NativeCommand win_set = change_tool(
        "window_set", L("Move or resize a window"), "The view",
        "Moves or resizes a top-level window the app draws, or sets its `state`. `target`: main (default) or a "
        "window's `ref` from window_list (not a popup, not a system-drawn dialog). `state`: normal (restore from "
        "maximized/minimized), maximized, minimized, or closed: a window other than main that is no modal dialog (the Material "
        "or Printer settings window, say) is asked to close as its close box asks it, and a popup as a click outside it does, right after the reply; its own handler may "
        "ask something first, so follow with app_state. closed takes no geometry; main is app_quit's and a modal dialog dialog_answer's. `x` and `y` are the screen position in pixels; `width` and "
        "`height` the size — give both of a pair. Geometry applies after a restore when the window was maximized or "
        "minimized; with `state` maximized or minimized it is not applied (`after` shows what the window has). `width` / `height` are 320..16384 and `x` / `y` -32768..32767 (invalid_argument outside); a size "
        "larger than the display is fitted to it by the system (`after` says what it got). The window is not "
        "raised, activated or focused by a move, a size, a restore or a minimize (Windows cannot maximize a window "
        "without activating it on its own desktop; the test copy's desktop is its own). Does not synthesize an "
        "edge/corner drag or aspect-lock sizing (that stays a later gap). Refused: a stale ref, a popup, a native "
        "system dialog, a window hidden from automation, no geometry and no state, and on macOS `minimized` "
        "(`unsupported`: a minimized window of the hidden test copy could show in the Dock). While a modal dialog is open only "
        "that dialog is moved or resized (`x`, `y`, `width`, `height`, no `state`; agent test mode only), any other window is refused with the open dialog.",
        object_schema({{"target", prop("string", "main (default) or a window's ref from window_list")},
                       {"state", enum_prop({"normal", "maximized", "minimized", "closed"}, "Window state; omit to leave it")},
                       {"x", {{"type", "integer"}, {"minimum", kWindowMinPos}, {"maximum", kWindowMaxPos}, {"description", "Screen x of the top-left corner"}}},
                       {"y", {{"type", "integer"}, {"minimum", kWindowMinPos}, {"maximum", kWindowMaxPos}, {"description", "Screen y of the top-left corner"}}},
                       {"width", {{"type", "integer"}, {"minimum", kWindowMinSize}, {"maximum", kWindowMaxSize}, {"description", "Outer width in pixels"}}},
                       {"height", {{"type", "integer"}, {"minimum", kWindowMinSize}, {"maximum", kWindowMaxSize}, {"description", "Outer height in pixels"}}}}),
        [](const json& args, ToolContext& ctx) {
            const std::string target = arg_string(args, "target", "main");
            const std::string state  = arg_string(args, "state");
            const bool has_x = args.is_object() && args.contains("x");
            const bool has_y = args.is_object() && args.contains("y");
            const bool has_w = args.is_object() && args.contains("width");
            const bool has_h = args.is_object() && args.contains("height");
            if ((has_x != has_y) || (has_w != has_h))
                fail("invalid_argument", "Give x and y together, and width and height together");
            if (state.empty() && !has_x && !has_w)
                fail("invalid_argument", "Give state and/or a position (x,y) and/or a size (width,height)");
            if (!state.empty() && state != "normal" && state != "maximized" && state != "minimized" && state != "closed")
                fail("invalid_argument", "state is normal, maximized, minimized or closed");
            if (state == "closed" && (target == "main" || has_x || has_w))
                fail("invalid_argument", target == "main" ? "app_quit closes the main window" : "closed takes no position and no size");
            if (state == "closed" && !Slic3r::AgentTestMode::enabled())
                fail("not_test_mode", "A window is closed in agent test mode only");
#ifdef __WXOSX__
            // Owner D2 (2026-12-18): not on macOS, where minimizing the hidden test copy's window is unverified.
            if (state == "minimized")
                fail("unsupported", "window_set does not minimize a window on macOS");
#endif
            const auto in_range = [&args](const char* key, int lo, int hi) {
                const json& v = args.at(key);
                if (!v.is_number_integer() || v.get<long long>() < lo || v.get<long long>() > hi)
                    fail("invalid_argument", std::string(key) + " is a whole number " + std::to_string(lo) + ".." + std::to_string(hi));
            };
            if (has_x) {
                in_range("x", kWindowMinPos, kWindowMaxPos);
                in_range("y", kWindowMinPos, kWindowMaxPos);
            }
            if (has_w) {
                in_range("width", kWindowMinSize, kWindowMaxSize);
                in_range("height", kWindowMinSize, kWindowMaxSize);
            }
            AutomationRuntime& runtime = ctx.runtime();
            // A popup (the settings search's list) has no close box and closes as when a click lands outside it.
            if (state == "closed" && ctx.run_ui([&runtime, target]() -> json {
                    auto* popup = dynamic_cast<wxPopupTransientWindow*>(runtime.inspector().window_or_popup(target));
                    if (popup == nullptr)
                        return false;
                    if (!Slic3r::AgentTestMode::enabled())
                        fail("not_test_mode", "A window is closed in agent test mode only");
                    const wxWeakRef<wxWindow> weak(popup);
                    wxGetApp().CallAfter([weak] {
                        if (auto* still = dynamic_cast<wxPopupTransientWindow*>(weak.get()); still != nullptr && still->IsShown() && !still->Close())
                            still->Dismiss();
                    });
                    return true;
                }).get<bool>())
                return ToolResult::ok(json{{"target", target}, {"queued", true}, {"closing", "popup"}});
            const auto apply = [&runtime, target, state, has_x, has_y, has_w, has_h, args]() -> json {
                wxTopLevelWindow* tlw = nullptr;
                if (target == "main") {
                    tlw = wxGetApp().mainframe;
                    if (tlw == nullptr || !tlw->IsShown())
                        fail("not_shown", "The main window is not shown");
                } else {
                    tlw = runtime.inspector().top_level(target);
                    if (dynamic_cast<wxPopupWindow*>(tlw) != nullptr)
                        fail("unsupported", "window_set does not move a popup; give main or a top-level window's ref");
                    if (auto* dlg = dynamic_cast<wxDialog*>(tlw); dlg != nullptr && is_native_dialog(dlg))
                        fail("unsupported", "window_set does not move a system-drawn dialog");
                }
                if (hidden_from_automation(tlw))
                    fail("hidden", "That window is hidden from automation");
                if (state == "closed") {
                    // A press of a button in the app: the same limits as a click.
                    if (!Slic3r::AgentTestMode::enabled())
                        fail("not_test_mode", "A window is closed in agent test mode only");
                    if (runtime.modals().any_open())
                        throw ToolFailure("Something is waiting for an answer; answer it first", {{"code", "dialog_open"}, {"dialogs", runtime.modals().snapshot()}});
                    if (!tlw->HasFlag(wxCLOSE_BOX) || tlw == static_cast<wxTopLevelWindow*>(wxGetApp().mainframe))
                        fail("unsupported", "That window has no close box");
                    const wxWeakRef<wxWindow> weak(tlw);
                    wxGetApp().CallAfter([weak, &runtime] {
                        if (wxWindow* still = weak.get(); still != nullptr && still->IsShown() && !runtime.modals().any_open())
                            still->Close();
                    });
                    return json{{"target", target}, {"queued", true}, {"closing", std::string(tlw->GetTitle().ToUTF8().data())}};
                }

                json before{{"x", tlw->GetScreenPosition().x},
                            {"y", tlw->GetScreenPosition().y},
                            {"width", tlw->GetSize().x},
                            {"height", tlw->GetSize().y},
                            {"state", tlw->IsIconized()     ? "minimized" :
                                      tlw->IsFullScreen()   ? "fullscreen" :
                                      tlw->IsMaximized()    ? "maximized" :
                                                              "normal"}};

                // Restore first when applying geometry or asking for normal, so SetSize sees a normal frame.
                if (state == "normal" || ((has_x || has_w) && (tlw->IsMaximized() || tlw->IsIconized())))
                    restore_quietly(tlw);
                if (state == "maximized")
                    tlw->Maximize(true);
                else if (state == "minimized")
                    minimize_quietly(tlw);

                // Move and SetSize do not activate (wx moves a top-level window without SWP activation).
                if (!tlw->IsMaximized() && !tlw->IsIconized()) {
                    if (has_x && has_y)
                        tlw->Move(arg_int(args, "x", 0), arg_int(args, "y", 0));
                    if (has_w && has_h)
                        tlw->SetSize(arg_int(args, "width", 1), arg_int(args, "height", 1));
                }

                json after{{"x", tlw->GetScreenPosition().x},
                           {"y", tlw->GetScreenPosition().y},
                           {"width", tlw->GetSize().x},
                           {"height", tlw->GetSize().y},
                           {"state", tlw->IsIconized()     ? "minimized" :
                                     tlw->IsFullScreen()   ? "fullscreen" :
                                     tlw->IsMaximized()    ? "maximized" :
                                                             "normal"}};
                return json{{"target", target == "main" ? json("main") : json(target)},
                            {"before", std::move(before)},
                            {"after", std::move(after)}};
            };
            // Edge (mcp gaps 21): the innermost modal dialog itself. A change is refused while one is open (UiInvoker), so this
            // runs as a look does: it changes nothing but the dialog's place. Any other window falls through to that refusal.
            if (Slic3r::AgentTestMode::enabled() && state.empty() && target != "main") {
                json moved = ctx.observe_ui([&runtime, &apply, target]() -> json {
                    wxDialog* const top = runtime.modals().held() ? nullptr : runtime.modals().top();
                    return top != nullptr && runtime.inspector().top_level(target) == top ? apply() : json();
                });
                if (!moved.is_null())
                    return ToolResult::ok(std::move(moved));
            }
            return ToolResult::ok(ctx.run_ui(apply));
        });
    catalog.add(win_set);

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
        "of the app lying over it (an open drop-down list has a ref of its own in window_list). Refused: a minimized or hidden window, a window hidden from automation, a dialog "
        "the system draws (a message or colour box), and the Showcase view. Window pictures are made on Windows "
        "and macOS; elsewhere only canvas works and the others answer `unsupported`. The app writes no file: save the "
        "image on your side. The reply's text gives `width` and `height` of the capture, `image_width` and "
        "`image_height` of the picture sent, `source` (framebuffer, print_window on Windows or cache_display on macOS) and, when a part may differ "
        "from the window, `approximate` with a `note`. A picture shows field values as the window does, including "
        "ones widget_list leaves out.",
        object_schema({{"target", prop("string", "main (default), canvas, dialog, or a window's or popup's ref from window_list")},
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
                    wxNonOwnedWindow* window = nullptr;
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
                        window = runtime.inspector().window_or_popup(target);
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
        "view_set", L("Set up the view"), "The view",
        "Set up what the main window shows; only the fields given change. `tab` shows the Prepare tab (the 3D editor) or "
        "the Preview tab (the sliced plate's toolpaths), as a click on the tab does. Showing the Preview is refused with "
        "code not_sliced while the current plate has no slice result, because the tab would start a slice by itself: "
        "call plate_slice first. While a .gcode file is open in the G-code viewer (`gcode_viewer` in the reply) the Prepare "
        "tab is refused with that code. `tab` assemble (agent test mode only) shows the Assembly View, as its button at the top right of Prepare does, and is refused with "
        "not_offered where that button is grey (no object has several parts or an assembly place); `tab` prepare leaves it. It takes camera, fit objects and zoom. "
        "Without `tab`, the tab on screen is the one set up, and a layer or view_type field shows the Preview.\n"
        "- Camera, on the tab shown: `camera` turns it to a view preset as the View menu does (iso, top, bottom, front, "
        "rear, left, right); `fit` then frames the selection (Prepare only), the current plate, the bed or all objects; "
        "`zoom` then zooms by that factor (2 = twice as close), as the wheel does, toward `zoom_at` if given. On Prepare, `zoom` with neither "
        "camera nor fit frames the selection first (select with object_select).\n"
        "- Preview layers, as the layer slider shows them, 1-based: `layer` (up to this layer, keeping the bottom), "
        "`layer_range` [first, last] ([n, n] shows one layer), `layer_z` (up to the first layer whose top reaches this "
        "height, mm) or `layer_z_range` [low, high] in mm; one of them. Refused with out_of_range past the print.\n"
        "- Preview colour-by: `view_type` picks the Preview combo (feature_type, color_print, speed, actual_speed, "
        "acceleration, jerk, height, width, volumetric_flow_rate, actual_volumetric_flow_rate, layer_time_linear, "
        "layer_time_logarithmic, fan_speed, temperature, pressure_advance), as a click on that combo does, and remembers "
        "it for the \"Last used\" preference. Needs a sliced Preview (same not_sliced / not_ready rules as the layer "
        "fields).\n"
        "- `user_mode` switches Simple / Advanced / Developer (the Process tab's pages), as Preferences does. develop "
        "turns Preferences > Developer mode on (from Simple it also picks Advanced, where the Developer lines show); "
        "simple and advanced turn Developer mode off. It may be given alone and reads back simple, advanced or develop.\n"
        "- `settings_view` picks what the settings pages show, as the selector above them does: basic, advanced, bambu or custom.\n"
        "- `custom_view` changes what the Custom view hides, as its \"Customize view\" window does, whichever view is shown: `base` (the view "
        "it starts from), `reset` (hide nothing; comes first), `show` and `hide`, lists of {type: process (default), filament or printer, page} "
        "for a page, with `section` for one of its sections (English titles, any case; the extruder pages are \"extruder\"; a section "
        "without a title is \"#1\", \"#2\" ...), or {type, setting: a key} for its row. All or nothing: `no_such_page`, `no_such_section`, "
        "`no_such_setting` and `last_page` (one page stays) change nothing. The reply has the layout. A setting that is changed or not saved "
        "shows although it is hidden.\n"
        "- On Prepare, `gizmo` opens a tool of the 3D view on the selection as its toolbar button does (supports, seam, color, "
        "fuzzy_skin, inset and no_top_layers are the painting tools; `none` closes the open tool); refused where the button is grey. canvas_state reads its "
        "handles, canvas_drag uses it, widget_list lists its panel. The Text, SVG and Paint Split tools have no name here.\n"
        "The reply reads the view back as app_state's `view` gives it: tab, user_mode, settings_view, camera (type, zoom) and on the "
        "Preview view_type plus layers [first, last, count] with z [bottom, top] in mm. The 3D view draws a moment later: "
        "`app_wait {for:\"idle\"}`, then `window_screenshot {target:\"canvas\"}` pictures it.",
        object_schema({{"tab", enum_prop({"prepare", "preview", "assemble"}, "The tab or view to show; default the one on screen.")},
                       {"camera", enum_prop({"iso", "top", "bottom", "front", "rear", "left", "right"}, "View preset.")},
                       {"fit", enum_prop({"selection", "plate", "bed", "objects"}, "Frame this, after camera.")},
                       {"zoom", prop("number", "Zoom by this factor (0.05 to 50), after camera and fit.")},
                       {"zoom_at", {{"type", "array"}, {"items", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}}, {"minItems", 2}, {"maxItems", 2},
                                    {"description", "With zoom: zoom toward this point of the 3D view, [x, y] as fractions of its width and height "
                                                    "from the top left ([0.5, 0.5] = the middle), as the wheel does with Zoom to mouse position."}}},
                       {"gizmo", enum_prop({"none", "move", "rotate", "scale", "lay_on_face", "cut", "mesh_boolean", "supports", "seam", "fuzzy_skin",
                                            "color", "texture", "measure", "assembly", "simplify", "brim_ears", "sculpt", "edit", "split_to_fit", "inset",
                                            "no_top_layers"},
                                           "Prepare only: the tool to open on the selection.")},
                       {"view_type", preview_view_type_enum_prop()},
                       {"user_mode", enum_prop({"simple", "advanced", "develop"}, "App user mode: Simple, Advanced or Developer (Process pages).")},
                       {"settings_view", enum_prop({"basic", "advanced", "bambu", "custom"}, "What the settings pages show.")},
                       {"custom_view",
                        {{"type", "object"},
                         {"description", "Change what the Custom settings view hides."},
                         {"additionalProperties", false},
                         {"properties",
                          {{"base", enum_prop({"basic", "advanced", "bambu"}, "The view it starts from.")},
                           {"reset", prop("boolean", "Hide nothing, before show and hide.")},
                           {"show", custom_view_entries("Pages, sections and settings to show.")},
                           {"hide", custom_view_entries("Pages, sections and settings to hide.")}}}}},
                       {"layer", {{"type", "integer"}, {"minimum", 1}, {"description", "Preview: show layers up to this one (1-based)."}}},
                       {"layer_range", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}}}, {"minItems", 2}, {"maxItems", 2},
                                        {"description", "Preview: [first, last] layers, 1-based."}}},
                       {"layer_z", {{"type", "number"}, {"minimum", 0}, {"description", "Preview: show layers up to the first whose top reaches this height (mm)."}}},
                       {"layer_z_range", {{"type", "array"}, {"items", {{"type", "number"}, {"minimum", 0}}}, {"minItems", 2}, {"maxItems", 2},
                                          {"description", "Preview: [low, high] heights in mm."}}}}),
        [](const json& args, ToolContext& ctx) {
            const std::string tab       = arg_string(args, "tab");
            const std::string gizmo     = arg_string(args, "gizmo");
            const std::string camera    = arg_string(args, "camera");
            const std::string fit       = arg_string(args, "fit");
            const std::string view_type = arg_string(args, "view_type");
            const std::string user_mode = arg_string(args, "user_mode");
            const std::string settings_view = arg_string(args, "settings_view");
            const json        custom_view   = args.is_object() && args.contains("custom_view") ? args["custom_view"] : json();
            const bool        zoomed = args.is_object() && args.contains("zoom");
            const double      zoom   = arg_double(args, "zoom", 0.0);
            // Edge: zoom toward a point of the view, as the wheel with "Zoom to mouse position" (gizmos up close on a big part).
            const bool zoom_at = args.is_object() && args.contains("zoom_at");
            double     at_x = 0.5, at_y = 0.5;
            if (zoom_at) {
                const json& at = args["zoom_at"];
                if (!zoomed || !at.is_array() || at.size() != 2 || !at[0].is_number() || !at[1].is_number())
                    fail("invalid_argument", "zoom_at is [x, y] (0 to 1) and needs zoom");
                at_x = at[0].get<double>();
                at_y = at[1].get<double>();
                if (!(at_x >= 0.0 && at_x <= 1.0 && at_y >= 0.0 && at_y <= 1.0))
                    fail("invalid_argument", "zoom_at values must be between 0 and 1");
            }
            const bool layers = has_layer_request(args);
            if (zoomed && !(zoom >= 0.05 && zoom <= 50.0))
                fail("invalid_argument", "zoom must be between 0.05 and 50");
            if (!view_type.empty()) {
                libvgcode::EViewType parsed;
                if (!GCodeViewer::view_type_from_config_name(view_type, parsed))
                    fail("invalid_argument", "view_type is not a known Preview colour-by name");
            }
            if (!user_mode.empty() && user_mode != "simple" && user_mode != "advanced" && user_mode != "develop")
                fail("invalid_argument", "user_mode is simple, advanced or develop");
            if (!settings_view.empty() && !settings_view_by_name(settings_view))
                fail("invalid_argument", "settings_view is basic, advanced, bambu or custom");
            if (tab.empty() && gizmo.empty() && camera.empty() && fit.empty() && !zoomed && !layers && view_type.empty() &&
                user_mode.empty() && settings_view.empty() && custom_view.is_null())
                fail("invalid_argument", "Give tab, or a camera, layer, view_type, user_mode, settings_view, custom_view or gizmo field");
            if (tab == "assemble" && !Slic3r::AgentTestMode::enabled())
                fail("not_test_mode", "The Assembly View is shown in agent test mode only");
            if (!gizmo.empty() && (tab == "preview" || tab == "assemble"))
                fail("invalid_argument", "gizmo applies to the Prepare tab only");
            if ((layers || !view_type.empty()) && (tab == "prepare" || tab == "assemble"))
                fail("invalid_argument", "The layer and view_type fields apply to the Preview tab");
            if (fit == "selection" && tab == "preview")
                fail("invalid_argument", "fit selection applies to the Prepare tab");
            if (tab == "assemble" && !fit.empty() && fit != "objects")
                fail("invalid_argument", "The Assembly View has no plates and no bed: fit objects");
            if (layers) {
                // Checked before anything changes; the layers themselves are known once the Preview shows them.
                const LayerPick shape = resolve_layer_request(args, {1.0}, {0, 0});
                if (!shape.ok && shape.code == "invalid_argument")
                    fail(shape.code, shape.message);
            }
            const bool need_canvas = !tab.empty() || !gizmo.empty() || !camera.empty() || !fit.empty() || zoomed || layers ||
                                     !view_type.empty();
            if (tab == "assemble")
                go_to_prepare_for_assembly(ctx);
            json reply = ctx.run_ui([tab, gizmo, camera, fit, zoomed, zoom, zoom_at, at_x, at_y, layers, view_type, user_mode,
                                     settings_view, custom_view, need_canvas] {
                json out = json::object();
                if (!user_mode.empty()) {
                    // Edge (MCP gaps-08): develop is Preferences > Developer mode on top of Advanced (save_mode(comDevelop)
                    // sets both); simple / advanced turn the flag off, so a check can enter and leave Developer mode.
                    const int mode = user_mode == "develop"  ? int(comDevelop) :
                                     user_mode == "advanced" ? int(comAdvanced) :
                                                               int(comSimple);
                    const bool dev_before = wxGetApp().developer_mode_on();
                    // Simple with the Developer flag on already reads simple: the flag still has to go.
                    if (wxGetApp().get_mode_str() != user_mode || (mode != int(comDevelop) && dev_before)) {
                        if (mode != int(comDevelop))
                            wxGetApp().app_config->set_bool("developer_mode", false);
                        wxGetApp().save_mode(mode);
                    }
                    // The Work List tab comes and goes with Developer mode, as with the Preferences checkbox.
                    if (dev_before != wxGetApp().developer_mode_on())
                        if (MainFrame* mf = wxGetApp().mainframe)
                            mf->update_worklist_tab();
                    out["user_mode"] = wxGetApp().get_mode_str();
                }
                if (!custom_view.is_null()) {
                    GUI_App& app = wxGetApp();
                    app.custom_view().refresh();
                    CustomViewLayout before = app.custom_view().layout();
                    before.base             = app.custom_view_base();
                    CustomViewNames  names;
                    CustomViewEditor editor(read_custom_view_catalogue(names), before, app.developer_mode_on(),
                                            app.preset_bundle != nullptr && app.preset_bundle->is_bbl_vendor());
                    if (const CustomViewRefusal refusal = edit_custom_view(editor, custom_view); !refusal.code.empty())
                        throw ToolFailure(refusal.message, {{"code", refusal.code}, {"name", refusal.page}});
                    app.settings_view_revealed().clear();
                    app.change_custom_view([&editor](CustomViewLayout& layout) { layout = editor.layout(); }, true);
                }
                if (!settings_view.empty())
                    wxGetApp().save_view_choice(*settings_view_by_name(settings_view));
                if (!custom_view.is_null() || settings_view == "custom")
                    out["custom_view"] = custom_view_json();
                if (!need_canvas)
                    return out;

                Plater&    plater = ui_plater();
                MainFrame* frame  = wxGetApp().mainframe;
                if (frame == nullptr || frame->m_tabpanel == nullptr)
                    fail("not_ready", "The main window is not up yet");
                const int  on_screen = frame->m_tabpanel->GetSelection();
                const bool assembly  = on_screen == MainFrame::tp3DEditor && assemble_shown(plater);
                std::string shown    = tab;
                if (shown.empty())
                    shown = layers || !view_type.empty() || on_screen == MainFrame::tpPreview ? "preview" :
                            assembly && gizmo.empty()                                        ? "assemble" :
                            on_screen == MainFrame::tp3DEditor                               ? "prepare" :
                                                                                               "";
                if (shown.empty()) {
                    if (!gizmo.empty())
                        shown = "prepare";
                    else
                        fail("not_shown", "Neither Prepare nor Preview is shown: give tab");
                }
                // The app asks to close the file when a person clicks the Prepare tab then.
                if (shown == "assemble" || (shown == "prepare" && on_screen != MainFrame::tp3DEditor))
                    refuse_in_gcode_viewer();
                if (shown == "assemble") {
                    if (!fit.empty() && fit != "objects")
                        fail("invalid_argument", "The Assembly View has no plates and no bed: fit objects");
                    if (!assembly && !plater.has_assmeble_view())
                        fail("not_offered", "The Assembly View button is grey: no object has several parts or an assembly place");
                }
                if (shown == "preview") {
                    if (!gizmo.empty())
                        fail("invalid_argument", "gizmo applies to the Prepare tab only");
                    if (fit == "selection")
                        fail("invalid_argument", "fit selection applies to the Prepare tab");
                    PartPlate* plate = plater.get_partplate_list().get_curr_plate();
                    if (on_screen != MainFrame::tpPreview && !plater.only_gcode_mode() && (plate == nullptr || !plate->is_slice_result_valid()))
                        fail("not_sliced", "The current plate is not sliced, and the Preview tab would slice it: call plate_slice first");
                    if (on_screen != MainFrame::tpPreview)
                        frame->select_tab(MainFrame::tpPreview);
                } else {
                    if (on_screen != MainFrame::tp3DEditor)
                        frame->select_tab(MainFrame::tp3DEditor);
                    // As the Assembly View button of Prepare, and the return button of that view.
                    if (shown == "assemble" && !assembly)
                        plater.select_view_3D("Assemble");
                    else if (shown == "prepare" && assembly)
                        plater.select_view_3D("3D");
                }
                GLCanvas3D* canvas = shown == "preview"  ? plater.get_preview_canvas3D() :
                                     shown == "assemble" ? plater.get_assmeble_canvas3D() :
                                                           plater.get_view3D_canvas3D();
                out["tab"]         = shown;
                if (canvas == nullptr)
                    return out;
                Camera& cam = plater.get_camera();
                if (!camera.empty()) {
                    canvas->select_view(camera);
                    out["camera_view"] = camera;
                }
                if (!fit.empty()) {
                    if (fit == "selection") {
                        if (canvas->get_selection().is_empty())
                            fail("invalid_argument", "fit selection frames the selection, and nothing is selected");
                        canvas->zoom_to_selection();
                    } else if (fit == "plate")
                        canvas->zoom_to_plate();
                    else if (fit == "bed")
                        canvas->zoom_to_bed();
                    else if (shown == "preview")
                        canvas->zoom_to_gcode();
                    else
                        canvas->zoom_to_volumes();
                    out["fit"] = fit;
                }
                if (zoomed) {
                    // As before camera and fit existed: on Prepare, zoom alone frames the selection first.
                    if (shown == "prepare" && camera.empty() && fit.empty()) {
                        if (canvas->get_selection().is_empty())
                            fail("invalid_argument", "zoom frames the selection, and nothing is selected; give fit or camera to zoom the view as it is");
                        canvas->zoom_to_selection();
                    }
                    const double old_zoom = cam.get_zoom();
                    // The point under [at_x, at_y] on the target plane, from the middle of the view (frustum symmetric).
                    const std::array<int, 4>& viewport = cam.get_viewport();
                    const Vec3d offset = ((at_x - 0.5) * double(viewport[2]) * cam.get_dir_right() +
                                          (0.5 - at_y) * double(viewport[3]) * cam.get_dir_up()) * cam.get_inv_zoom();
                    cam.set_zoom(old_zoom * zoom);
                    // Keep that point where it was on screen, as GLCanvas3D::on_mouse_wheel() does.
                    if (zoom_at && cam.get_zoom() > 0.0) {
                        cam.set_target(cam.get_target() + offset * (1.0 - old_zoom / cam.get_zoom()));
                        out["zoom_at"] = json::array({at_x, at_y});
                    }
                }
                // Edge: a picture of the Move / Rotate / Scale tool up close (gui-self-check); no mouse needed.
                if (!gizmo.empty()) {
                    GLGizmosManager& gizmos = canvas->get_gizmos_manager();
                    const GLGizmosManager::EType type = GLGizmosManager::EType(canvas_tool_type(gizmo));
                    // open_gizmo() closes a tool that is already open; leave it open instead.
                    if (gizmos.get_current_type() != type) {
                        if (type == GLGizmosManager::Undefined)
                            gizmos.reset_all_states();
                        else if (const GLGizmoBase* tool = gizmos.get_gizmo(type); tool == nullptr || !tool->is_selectable() || !gizmos.open_gizmo(type))
                            fail("invalid_argument", "The " + gizmo + " tool cannot open on this selection");
                        // Edge (mcp gaps 21): a panel hides itself for the frame it is measured in and settles in the next, so
                        // these two are drawn here and the first widget_list has it.
                        if (Slic3r::AgentTestMode::enabled())
                            for (int frame_no = 0; frame_no < 2 && canvas->get_wxglcanvas() != nullptr && canvas->get_wxglcanvas()->IsShownOnScreen() &&
                                                   !GLCanvas3D::is_frame_in_progress(); ++frame_no) {
                                canvas->set_as_dirty();
                                canvas->render();
                            }
                    }
                    out["gizmo"] = gizmo;
                }
                if (!view_type.empty()) {
                    GCodeViewer& viewer = canvas->get_gcode_viewer();
                    if (!viewer.has_data())
                        fail("not_sliced", "The Preview shows no toolpaths yet: plate_slice, then app_wait {for:\"idle\"}");
                    libvgcode::EViewType type;
                    if (!GCodeViewer::view_type_from_config_name(view_type, type))
                        fail("invalid_argument", "view_type is not a known Preview colour-by name");
                    // As the Preview's colour-by combo does (GCodeViewer::render_legend): the type, the "Last used"
                    // preference, then the moves slider, whose stops follow the view type. The combo also unfolds the
                    // legend (m_fold, private); the tool leaves the legend folded or not as a person left it.
                    viewer.select_view_type(type);
                    if (AppConfig* config = wxGetApp().app_config; config != nullptr)
                        config->set("preview_last_view_type", view_type);
                    viewer.update_moves_slider();
                    out["view_type"] = view_type;
                }
                canvas->set_as_dirty();
                canvas->request_extra_frame();
                return out;
            });
            if (layers) {
                // After the tab switch: the Preview fills its slider in events of its own.
                ctx.run_ui([args] {
                    GLCanvas3D* canvas = ui_plater().get_preview_canvas3D();
                    IMSlider*   slider = canvas != nullptr ? canvas->get_gcode_viewer().get_layers_slider() : nullptr;
                    if (slider == nullptr || slider->GetSliderValues().empty())
                        fail("not_sliced", "The Preview shows no layers yet: app_wait {for:\"idle\"} and call again");
                    const std::vector<double>& zs   = slider->GetSliderValues();
                    const LayerPick            pick = resolve_layer_request(args, zs, {slider->GetLowerValue(), slider->GetHigherValue()});
                    if (!pick.ok)
                        fail(pick.code, pick.message);
                    slider->SetSelectionSpan(pick.span.first, pick.span.last);
                    // What the next frame would do with the dirty slider, done now so a picture taken next shows it.
                    canvas->set_volumes_z_range({slider->GetLowerValueD(), slider->GetHigherValueD()});
                    GCodeViewer& viewer = canvas->get_gcode_viewer();
                    if (viewer.has_data())
                        viewer.set_layers_z_range({static_cast<unsigned int>(slider->GetLowerValue()), static_cast<unsigned int>(slider->GetHigherValue())});
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                    return json();
                });
            }
            json state = ctx.run_ui([] { return view_state(); });
            for (auto it = state.begin(); it != state.end(); ++it)
                if (!reply.contains(it.key()))
                    reply[it.key()] = it.value();
            return ToolResult::ok(std::move(reply));
        });
    catalog.add(view);
}

}}} // namespace Slic3r::GUI::Mcp
