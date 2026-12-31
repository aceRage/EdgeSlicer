// Edge: the pointer and the keys in the 3D view, for a hidden test copy: canvas_state reads what is there (the open
// tool, its handles, what lies under a place), canvas_click and canvas_drag press, move and release a mouse button in it
// and turn the wheel, canvas_key presses a key, and canvas_field_set types into a field of a panel (widget_set does it).
//
// How the input travels: GLCanvas3D::agent_send_mouse() makes a wxMouseEvent and gives it to the canvas window, whose
// handler (GLCanvas3D::on_mouse()) cannot tell it from one wx made: the ImGui windows, the toolbars, the open tool and
// the scene take their turn in the same order. Between two events the view is drawn, as it is between a hand's, because
// drawing is what finds the handle or part under the pointer. What that code asks the system for beside the event comes
// from the simulated pointer (AgentPointer.hpp, CanvasInput.hpp). No real pointer is moved and no real key is pressed.
//
// The limits:
// - agent test mode only, asked here and again where the event is made;
// - change_tool: refused behind a modal dialog and while a slice or job holds the project, before every single event.
//   What a press opens blocks the call as any command's dialog does (blocked_by_dialog);
// - a call that ends early, whatever ends it, lets go of the button and the keys (let_go_of()); only canvas_key
//   {action: "down"} leaves a modifier down, for the calls after it (AgentPointer::hold());
// - keys go to the view alone, never to the window's shortcuts: KeyRules.hpp says which are pressed. A text field of a
//   panel that has the keys takes no copy, cut or paste: the clipboard is the person's at this computer;
// - what a click starts is stopped where everything in test mode is: at the functions that open a connection, start a
//   send or start a program (libslic3r/AgentTestMode.hpp).

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/CanvasRules.hpp"
#include "slic3r/GUI/Mcp/KeyRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/Tools/PaintStates.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/UiRefs.hpp"
#include "slic3r/GUI/Mcp/WindowCapture.hpp"
#include "slic3r/GUI/AgentPointer.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoRotate.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/IMSlider.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Model.hpp"

#include <imgui/imgui_internal.h>
#include <nlohmann/json.hpp>

#include <wx/defs.h>
#include <wx/glcanvas.h>
#include <wx/weakref.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// In the order of GLGizmosManager::EType.
const char* const kToolNames[] = {"move",    "rotate",  "scale",    "lay_on_face", "cut",       "mesh_boolean", "supports", "seam",
                                  "fuzzy_skin", "color", "texture", "text",        "svg",       "measure",      "assembly", "simplify",
                                  "brim_ears", "sculpt", "edit",    "cad_fillet",  "split_to_fit", "paint_split", "inset",
                                  "no_top_layers"};
static_assert(sizeof(kToolNames) / sizeof(kToolNames[0]) == std::size_t(GLGizmosManager::Undefined), "a name for every tool");

} // namespace

std::string canvas_tool_name(int type)
{
    return type >= 0 && type < int(GLGizmosManager::Undefined) ? kToolNames[type] : "none";
}

int canvas_tool_type(const std::string& name)
{
    for (int i = 0; i < int(GLGizmosManager::Undefined); ++i)
        if (name == kToolNames[i])
            return i;
    return int(GLGizmosManager::Undefined);
}

namespace {

void require_canvas_input()
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "The canvas commands work only in agent test mode");
#ifndef _WIN32
    fail("unsupported", "The canvas commands are checked on Windows only in this build");
#endif
}

json vec_json(const Vec3d& v)
{
    const auto r = [](double d) { return std::round(d * 10000.) / 10000. + 0.; };
    return {r(v.x()), r(v.y()), r(v.z())};
}

GLCanvas3D& canvas_on_screen()
{
    GLCanvas3D* canvas = shown_canvas();
    if (canvas == nullptr)
        fail("not_shown", "No 3D view is on screen; show Prepare or Preview first (view_set {tab})");
    if (GLCanvas3D::is_frame_in_progress())
        fail("busy", "The 3D view is being drawn; call again");
    return *canvas;
}

void draw(GLCanvas3D& canvas)
{
    canvas.set_as_dirty();
    canvas.render();
}

ViewCamera camera_of(const Camera& camera)
{
    ViewCamera out;
    out.view       = camera.get_view_matrix().matrix();
    out.projection = camera.get_projection_matrix().matrix();
    out.viewport   = camera.get_viewport();
    return out;
}

const char* canvas_name(GLCanvas3D& canvas)
{
    switch (canvas.get_canvas_type()) {
    case GLCanvas3D::CanvasView3D: return "prepare";
    case GLCanvas3D::CanvasPreview: return "preview";
    case GLCanvas3D::CanvasAssembleView: return "assemble";
    default: return "other";
    }
}

// ---- what lies over the scene -----------------------------------------------------------------

struct Panel
{
    std::string name;
    float       x = 0.f, y = 0.f, w = 0.f, h = 0.f;

    bool contains(double px, double py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

// The ImGui windows of the last frame that take the mouse, topmost first, and the view cube, which is none.
std::vector<Panel> panels_of(GLCanvas3D& canvas)
{
    std::vector<Panel>        out;
    const ImGuiContext* const context = ImGui::GetCurrentContext();
    if (context == nullptr)
        return out;
    std::map<std::string, std::string> given; // names the app gave a window (ImGuiWrapper::name_window())
    for (const ImGuiWrapper::RecordedItem& item : wxGetApp().imgui()->recorded_items(&canvas))
        if (!item.window_name.empty())
            given[item.window] = item.window_name;
    for (int i = context->Windows.Size - 1; i >= 0; --i) {
        const ImGuiWindow& w = *context->Windows[i];
        if (!w.Active || w.Hidden || w.RootWindow != &w || (w.Flags & (ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_Tooltip)) != 0)
            continue;
        const ImRect r     = w.Rect();
        const auto   known = given.find(w.Name);
        std::string  name  = known != given.end() ? known->second : imgui_window_label(w.Name);
        out.push_back({name.empty() ? "panel" : std::move(name), r.Min.x, r.Min.y, r.GetWidth(), r.GetHeight()});
    }
    if (wxGetApp().show_3d_navigator()) {
        const float size = 128.f * canvas.get_scale() * float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
        out.push_back({"view cube", 0.f, float(canvas.get_canvas_size().get_height()) - size, size, size});
    }
    return out;
}

// The name of the panel's control at the pixel, if one is there.
std::string control_at(GLCanvas3D& canvas, double x, double y)
{
    for (const ImGuiWrapper::RecordedItem& item : wxGetApp().imgui()->recorded_items(&canvas))
        if (!item.clipped && x >= item.x && x < item.x + item.w && y >= item.y && y < item.y + item.h) {
            std::string name = item.name.empty() ? clean_imgui_label(item.label) : item.name;
            if (!name.empty())
                return name;
        }
    return {};
}

// ---- the open tool ----------------------------------------------------------------------------

struct Handle
{
    int                id = -1;
    bool               fallback = false; // hit only where no other handle is
    std::string        name;
    Vec3d              center = Vec3d::Zero(); // where the tool's drag is measured from
    std::vector<Vec3d> points;                 // the middle of each piece it is drawn from
};

std::vector<Handle> handles_of(GLCanvas3D& canvas)
{
    std::vector<Handle>   out;
    const std::string     tool    = canvas_tool_name(canvas.get_gizmos_manager().get_current_type());
    const bool            grabber = tool == "move" || tool == "rotate" || tool == "scale";
    for (const bool fallback : {false, true}) {
        const auto* items = canvas.get_raycasters_for_picking(fallback ? SceneRaycaster::EType::FallbackGizmo : SceneRaycaster::EType::Gizmo);
        if (items == nullptr)
            continue;
        for (const auto& item : *items) {
            if (item == nullptr || !item->is_active() || item->get_raycaster() == nullptr)
                continue;
            const int   id     = SceneRaycaster::decode_id(fallback ? SceneRaycaster::EType::FallbackGizmo : SceneRaycaster::EType::Gizmo, item->get_id());
            const Vec3d middle = item->get_transform() * item->get_raycaster()->get_mesh()->bounding_box().center();
            auto        it     = std::find_if(out.begin(), out.end(), [&](const Handle& h) { return h.id == id && h.fallback == fallback; });
            if (it == out.end()) {
                Handle h;
                h.id       = id;
                h.fallback = fallback;
                h.name     = (fallback ? "f" : "") + handle_name(tool, id);
                // A grabber's first piece is its cube, drawn around the grabber's centre (GLGizmoBase::Grabber::render()).
                h.center = grabber ? Vec3d(item->get_transform().translation()) : middle;
                out.push_back(std::move(h));
                it = std::prev(out.end());
            }
            it->points.push_back(middle);
        }
    }
    return out;
}

// ---- what is under a pixel --------------------------------------------------------------------

json part_json(const GLVolume& v, Plater& plater)
{
    json out{{"what", "part"}};
    if (v.is_wipe_tower || v.object_idx() < 0 || v.object_idx() >= int(plater.model().objects.size())) {
        out["what"] = v.is_wipe_tower ? "prime_tower" : "other";
        return out;
    }
    const ModelObject& object = *plater.model().objects[std::size_t(v.object_idx())];
    out["object"]   = v.object_idx();
    out["instance"] = v.instance_idx();
    out["part"]     = v.volume_idx();
    out["name"]     = object.name;
    if (v.volume_idx() >= 0 && v.volume_idx() < int(object.volumes.size()) && object.volumes.size() > 1)
        out["part_name"] = object.volumes[std::size_t(v.volume_idx())]->name;
    if (v.is_modifier)
        out["model_part"] = false;
    return out;
}

json probe_json(GLCanvas3D& canvas, Plater& plater, const GLCanvas3D::AgentProbe& p)
{
    if (!p.toolbar.empty()) {
        json out{{"what", "toolbar"}, {"toolbar", p.toolbar}};
        if (p.gizmo >= 0)
            out["button"] = canvas_tool_name(p.gizmo);
        else if (!p.button.empty())
            out["button"] = p.button;
        return out;
    }
    switch (p.type) {
    case SceneRaycaster::EType::Gizmo:
    case SceneRaycaster::EType::FallbackGizmo: {
        const std::string tool = canvas_tool_name(canvas.get_gizmos_manager().get_current_type());
        return {{"what", "handle"}, {"handle", (p.type == SceneRaycaster::EType::FallbackGizmo ? "f" : "") + handle_name(tool, p.id)}};
    }
    case SceneRaycaster::EType::Volume: {
        if (p.id < 0 || p.id >= int(canvas.get_volumes().volumes.size()))
            break;
        json out        = part_json(*canvas.get_volumes().volumes[std::size_t(p.id)], plater);
        out["position"] = vec_json(p.position);
        out["normal"]   = vec_json(p.normal);
        return out;
    }
    case SceneRaycaster::EType::Bed: {
        static const char* const icons[] = {"", "delete", "orient", "arrange", "lock", "settings", "name", "move_to_front", "history"};
        const int                count   = int(PartPlate::GRABBER_COUNT);
        json                     out{{"what", "plate"}, {"plate", p.id / count}, {"position", vec_json(p.position)}};
        if (const int icon = p.id % count; icon > 0 && icon < int(sizeof(icons) / sizeof(icons[0])))
            out["button"] = icons[icon];
        return out;
    }
    default: break;
    }
    return {{"what", "nothing"}};
}

json under_pixel(GLCanvas3D& canvas, Plater& plater, double x, double y)
{
    for (const Panel& panel : panels_of(canvas))
        if (panel.contains(x, y)) {
            json out{{"what", "panel"}, {"panel", panel.name}};
            if (const std::string control = control_at(canvas, x, y); !control.empty())
                out["control"] = control;
            return out;
        }
    return probe_json(canvas, plater, canvas.agent_probe(Vec2d(x, y)));
}

// ---- a caller's place to a pixel --------------------------------------------------------------

struct Resolved
{
    ScreenPoint at;          // whole pixels
    int         volume = -1; // on this part's surface
    std::string handle;      // on this handle
    bool        fallback = false;
    int         handle_id = -1;
    json        info;        // what the reply says
};

[[noreturn]] void refuse_place(const std::string& code, const std::string& message, json details = json::object())
{
    details["code"] = code;
    throw ToolFailure(message, std::move(details));
}

json pixel_json(const ScreenPoint& p) { return {{"x", int(std::lround(p.x))}, {"y", int(std::lround(p.y))}}; }

ScreenPoint to_canvas(GLCanvas3D& canvas, const Vec3d& world)
{
    const Size                       size = canvas.get_canvas_size();
    const std::optional<ScreenPoint> p    = project_point(camera_of(wxGetApp().plater()->get_camera()), world);
    if (!p)
        refuse_place("outside_view", "That place is behind the camera", {{"position", vec_json(world)}});
    if (!on_canvas(*p, size.get_width(), size.get_height()))
        refuse_place("outside_view", "That place is outside the 3D view as the camera stands (view_set turns and zooms it)",
                     {{"position", vec_json(world)}, {"at", pixel_json(*p)}, {"width", size.get_width()}, {"height", size.get_height()}});
    return *p;
}

void refuse_covered(GLCanvas3D& canvas, Plater& plater, const ScreenPoint& p)
{
    for (const Panel& panel : panels_of(canvas))
        if (panel.contains(p.x, p.y))
            refuse_place("under_panel", "That place is under " + panel.name + "; turn, pan or zoom the view",
                         {{"covered_by", {{"what", "panel"}, {"panel", panel.name}}}, {"at", pixel_json(p)}});
    const GLCanvas3D::AgentProbe probe = canvas.agent_probe(Vec2d(p.x, p.y));
    if (!probe.toolbar.empty())
        refuse_place("under_panel", "That place is under the " + probe.toolbar + " toolbar; turn, pan or zoom the view",
                     {{"covered_by", probe_json(canvas, plater, probe)}, {"at", pixel_json(p)}});
}

// The pixels around `exact`, the nearest first.
std::vector<ScreenPoint> pixels_near(const ScreenPoint& exact, int radius)
{
    std::vector<ScreenPoint> out;
    const double             cx = std::round(exact.x), cy = std::round(exact.y);
    for (int dy = -radius; dy <= radius; ++dy)
        for (int dx = -radius; dx <= radius; ++dx)
            out.push_back({cx + dx, cy + dy});
    const auto distance2 = [&exact](const ScreenPoint& p) { return (p.x - exact.x) * (p.x - exact.x) + (p.y - exact.y) * (p.y - exact.y); };
    std::stable_sort(out.begin(), out.end(), [&distance2](const ScreenPoint& a, const ScreenPoint& b) { return distance2(a) < distance2(b); });
    return out;
}

// The parts a place on an object may lie on: indexes into the canvas's volumes.
std::vector<int> parts_of(GLCanvas3D& canvas, Plater& plater, const CanvasTarget& t)
{
    if (t.object >= int(plater.model().objects.size()))
        fail("no_such_object", "No object " + std::to_string(t.object) + " (object_list)");
    std::vector<int> out;
    const auto&      volumes = canvas.get_volumes().volumes;
    for (int i = 0; i < int(volumes.size()); ++i) {
        const GLVolume& v = *volumes[std::size_t(i)];
        if (!v.is_wipe_tower && v.object_idx() == t.object && v.instance_idx() == t.instance && v.volume_idx() >= 0 && v.mesh_raycaster &&
            (t.part >= 0 ? v.volume_idx() == t.part : !v.is_modifier))
            out.push_back(i);
    }
    if (out.empty())
        fail("no_such_part", "The 3D view shows no such part or instance of object " + std::to_string(t.object));
    return out;
}

// The surface point a Surface or Direction place means, and the volume it is on.
std::pair<Vec3d, int> surface_point(GLCanvas3D& canvas, Plater& plater, const CanvasTarget& t)
{
    const std::vector<int> parts   = parts_of(canvas, plater, t);
    const auto&            volumes = canvas.get_volumes().volumes;
    Vec3d                  found   = Vec3d::Zero();
    int                    on      = -1;
    if (t.kind == CanvasTarget::Kind::Surface) {
        double nearest = 0.;
        for (const int i : parts) {
            const GLVolume&   v     = *volumes[std::size_t(i)];
            const Transform3d world = v.world_matrix();
            const Vec3d       asked = t.object_space ? Vec3d(v.get_instance_transformation().get_matrix() * t.position) : t.position;
            const Vec3d       p     = world * v.mesh_raycaster->get_closest_point((world.inverse() * asked).cast<float>()).cast<double>();
            if (const double d = (p - asked).norm(); on < 0 || d < nearest)
                nearest = d, found = p, on = i;
        }
        if (nearest > 1.)
            refuse_place("not_on_surface", "That point is not on the object's surface; the nearest surface point is given",
                         {{"nearest", vec_json(found)}, {"distance", nearest}});
        return {found, on};
    }
    BoundingBoxf3 box;
    for (const int i : parts)
        box.merge(volumes[std::size_t(i)]->transformed_bounding_box());
    double outermost = 0.;
    for (const int i : parts) {
        const GLVolume&   v     = *volumes[std::size_t(i)];
        const Transform3d world = v.world_matrix(), local = world.inverse();
        const Vec3d       from  = box.center() + t.direction * (box.size().norm() + 1.);
        for (const AABBMesh::hit_result& hit : v.mesh_raycaster->get_aabb_mesh().query_ray_hits(local * from, (local.linear() * -t.direction).normalized())) {
            const Vec3d p = world * hit.position();
            if (const double out = p.dot(t.direction); on < 0 || out > outermost)
                outermost = out, found = p, on = i;
        }
    }
    if (on < 0)
        refuse_place("not_on_surface", "The object has no surface that way from its middle; give a position",
                     {{"middle", vec_json(box.center())}});
    return {found, on};
}

// `first`: a press or click lands here, so it must reach what it names. A later stop of a drag only steers it.
Resolved resolve(GLCanvas3D& canvas, Plater& plater, const CanvasTarget& t, bool first)
{
    const Camera&             camera  = plater.get_camera();
    const Size                size    = canvas.get_canvas_size();
    const auto                shown   = [&size](const ScreenPoint& p) { return on_canvas(p, size.get_width(), size.get_height()); };
    const auto                rounded = [](const ScreenPoint& p) { return ScreenPoint{std::round(p.x), std::round(p.y)}; };
    const std::vector<Handle> handles = t.kind == CanvasTarget::Kind::Handle ? handles_of(canvas) : std::vector<Handle>();
    Resolved                  out;

    if (t.kind == CanvasTarget::Kind::Pixel) {
        out.at = rounded({t.x, t.y});
        if (!shown(out.at))
            refuse_place("outside_view", "That pixel is outside the 3D view", {{"width", size.get_width()}, {"height", size.get_height()}});
        out.info = pixel_json(out.at);
        return out;
    }

    if (t.kind == CanvasTarget::Kind::World) {
        out.at = rounded(to_canvas(canvas, t.position));
        if (first)
            refuse_covered(canvas, plater, out.at);
        out.info             = pixel_json(out.at);
        out.info["position"] = vec_json(t.position);
        return out;
    }

    if (t.kind == CanvasTarget::Kind::Handle) {
        const int  tool = int(canvas.get_gizmos_manager().get_current_type());
        json       names = json::array();
        const auto it    = std::find_if(handles.begin(), handles.end(), [&t](const Handle& h) { return h.name == t.handle; });
        for (std::size_t i = 0; i < handles.size() && i < 50; ++i)
            names.push_back(handles[i].name);
        if (it == handles.end())
            refuse_place("no_such_handle", tool == int(GLGizmosManager::Undefined) ? "No tool is open (view_set {gizmo})" :
                                                                                    "The open tool has no handle " + t.handle,
                         {{"tool", canvas_tool_name(tool)}, {"handles", names}});
        if (t.turn || !t.offset.isZero()) {
            Vec3d goal = it->center + t.offset;
            if (t.turn) {
                const auto* rotate = tool == int(GLGizmosManager::Rotate) ?
                                         dynamic_cast<const GLGizmoRotate3D*>(canvas.get_gizmos_manager().get_current()) : nullptr;
                if (rotate == nullptr || it->id < 0 || it->id > 2)
                    fail("invalid_argument", "turn is for a ring of the rotate tool");
                const GLGizmoRotate& ring = rotate->ring(it->id);
                goal = turned_about(it->center, ring.get_ring_center(), ring.get_world_axis(), *t.turn, t.reach, ring.get_ring_radius());
            }
            out.at = rounded(to_canvas(canvas, goal));
            if (first)
                refuse_covered(canvas, plater, out.at);
            out.info             = pixel_json(out.at);
            out.info["position"] = vec_json(goal);
            return out;
        }
        std::vector<Vec3d> points{it->center};
        points.insert(points.end(), it->points.begin(), it->points.end());
        json       covered;
        const auto panels = panels_of(canvas);
        for (const Vec3d& point : points) {
            const std::optional<ScreenPoint> p = project_point(camera_of(camera), point);
            if (!p || !shown(*p))
                continue;
            for (const ScreenPoint& pixel : pixels_near(*p, 2)) {
                if (!shown(pixel))
                    continue;
                if (std::any_of(panels.begin(), panels.end(), [&pixel](const Panel& panel) { return panel.contains(pixel.x, pixel.y); })) {
                    covered = under_pixel(canvas, plater, pixel.x, pixel.y);
                    break;
                }
                const GLCanvas3D::AgentProbe probe = canvas.agent_probe(Vec2d(pixel.x, pixel.y));
                if (probe.toolbar.empty() && probe.id == it->id &&
                    probe.type == (it->fallback ? SceneRaycaster::EType::FallbackGizmo : SceneRaycaster::EType::Gizmo)) {
                    out.at        = pixel;
                    out.handle    = it->name;
                    out.handle_id = it->id;
                    out.fallback  = it->fallback;
                    out.info      = pixel_json(pixel);
                    out.info["handle"]   = it->name;
                    out.info["position"] = vec_json(it->center);
                    return out;
                }
                if (covered.is_null())
                    covered = probe_json(canvas, plater, probe);
            }
        }
        if (covered.is_null())
            to_canvas(canvas, it->center); // refuses with outside_view
        refuse_place(covered.is_object() && covered.value("what", std::string()) == "panel" ? "under_panel" : "hidden",
                     "Handle " + it->name + " cannot be reached in this view; turn the camera (view_set)", {{"covered_by", covered}});
    }

    // On an object's surface.
    const std::pair<Vec3d, int> on     = surface_point(canvas, plater, t);
    const Vec3d                 point  = on.first;
    const int                   volume = on.second;
    const ScreenPoint           exact  = to_canvas(canvas, point);
    refuse_covered(canvas, plater, rounded(exact));
    const Vec3d forward = camera.get_dir_forward();
    const auto  on_part = [volume](const GLCanvas3D::AgentProbe& p) { return p.type == SceneRaycaster::EType::Volume && p.id == volume; };
    const auto  hidden  = [&](const GLCanvas3D::AgentProbe& p) {
        const json by = probe_json(canvas, plater, p);
        refuse_place("hidden", on_part(p) ? "That point is on the side of the part that faces away from the camera; turn the view (view_set {camera})" :
                                            "Something is in front of that point; turn the view (view_set {camera})",
                      {{"covered_by", by}, {"position", vec_json(point)}, {"at", pixel_json(exact)}});
    };
    const GLCanvas3D::AgentProbe there = canvas.agent_probe(Vec2d(exact.x, exact.y));
    const bool                   met   = on_part(there);
    if (there.id >= 0 && there.type != SceneRaycaster::EType::Bed &&
        (!met && (there.type != SceneRaycaster::EType::Volume || (there.position - point).dot(forward) < 0.01)))
        hidden(there);
    if (met && (there.position - point).dot(forward) < -0.05)
        hidden(there);
    // The pointer stands on whole pixels: the nearest one whose ray still meets the part close to the point.
    const double close = std::max(0.3, 8. * camera.get_inv_zoom());
    for (const ScreenPoint& pixel : pixels_near(exact, 2)) {
        if (!shown(pixel))
            continue;
        const GLCanvas3D::AgentProbe p = canvas.agent_probe(Vec2d(pixel.x, pixel.y));
        if (!p.toolbar.empty() || !on_part(p) || (p.position - point).norm() > close)
            continue;
        out.at     = pixel;
        out.volume = volume;
        out.info   = pixel_json(pixel);
        out.info.update(probe_json(canvas, plater, p));
        out.info.erase("what");
        return out;
    }
    hidden(there);
    return out;
}

// ---- before and after -------------------------------------------------------------------------

struct Snapshot
{
    struct Placed
    {
        std::size_t              id = 0;
        Geometry::Transformation trafo;
    };
    struct Object
    {
        std::size_t         id = 0;
        std::string         name;
        std::vector<Placed> instances, volumes;
    };
    struct Paint
    {
        std::size_t                             volume = 0;
        PaintKind                               kind = PaintKind::Supports;
        TriangleSelector::TriangleSplittingData data;
    };
    std::vector<Object> objects;
    std::vector<Paint>  paint; // of the selected object, while a painting tool is open
    json                selection;
    json                camera;
    std::string         tool;
    json                sliders; // Preview's: the layers and the moves shown
    std::size_t         undo_steps = 0;
    std::string         undo_label;
};

json selection_of(GLCanvas3D& canvas)
{
    const Selection&                                     selection = canvas.get_selection();
    const auto&                                          volumes   = canvas.get_volumes().volumes;
    std::map<std::pair<int, int>, std::vector<int>>      picked;
    std::map<std::pair<int, int>, std::size_t>           all;
    json                                                 out = json::array();
    for (const GLVolume* v : volumes)
        if (!v->is_wipe_tower)
            ++all[{v->object_idx(), v->instance_idx()}];
    for (const unsigned int i : selection.get_volume_idxs())
        if (i < volumes.size()) {
            const GLVolume& v = *volumes[i];
            if (v.is_wipe_tower)
                out.push_back({{"prime_tower", true}});
            else
                picked[{v.object_idx(), v.instance_idx()}].push_back(v.volume_idx());
        }
    for (auto& [where, parts] : picked) {
        json one{{"object", where.first}, {"instance", where.second}};
        if (parts.size() < all[where]) {
            std::sort(parts.begin(), parts.end());
            one["parts"] = parts;
        }
        out.push_back(std::move(one));
    }
    return out;
}

json camera_json(const Camera& camera)
{
    return {{"zoom", std::round(camera.get_zoom() * 1000.) / 1000.}, {"forward", vec_json(camera.get_dir_forward())}, {"position", vec_json(camera.get_position())}};
}

Snapshot take_snapshot(GLCanvas3D& canvas, Plater& plater)
{
    Snapshot out;
    for (const ModelObject* object : plater.model().objects) {
        Snapshot::Object o;
        o.id   = object->id().id;
        o.name = object->name;
        for (const ModelInstance* instance : object->instances)
            o.instances.push_back({instance->id().id, instance->get_transformation()});
        for (const ModelVolume* volume : object->volumes)
            o.volumes.push_back({volume->id().id, volume->get_transformation()});
        out.objects.push_back(std::move(o));
    }
    GLGizmosManager& gizmos = canvas.get_gizmos_manager();
    const int        object = canvas.get_selection().get_object_idx();
    if (gizmos.is_paint_gizmo() && object >= 0 && object < int(plater.model().objects.size()))
        for (const ModelVolume* volume : plater.model().objects[std::size_t(object)]->volumes)
            for (const PaintKind kind : kPaintKinds)
                out.paint.push_back({volume->id().id, kind, annotation_of(*volume, kind).get_data()});
    out.selection = selection_of(canvas);
    out.camera    = camera_json(plater.get_camera());
    out.tool      = canvas_tool_name(gizmos.get_current_type());
    if (canvas.get_canvas_type() == GLCanvas3D::CanvasPreview) {
        const auto ends = [](IMSlider* slider) -> json {
            if (slider == nullptr)
                return nullptr;
            return json::array({slider->GetLowerValue(), slider->GetHigherValue()});
        };
        out.sliders = {{"layers", ends(canvas.get_gcode_viewer().get_layers_slider())}, {"moves", ends(canvas.get_gcode_viewer().get_moves_slider())}};
    }
    const UndoRedo::Stack& stack = plater.undo_redo_stack_main();
    for (const UndoRedo::Snapshot& s : stack.snapshots())
        if (s.timestamp < stack.active_snapshot_time())
            ++out.undo_steps;
    plater.undo_redo_topmost_string_getter(true, out.undo_label);
    return out;
}

json place_json(const Geometry::Transformation& t)
{
    return {{"offset", vec_json(t.get_offset())}, {"rotation", vec_json(short_angles(t.get_rotation() * (180. / PI)))}, {"scale", vec_json(t.get_scaling_factor())}};
}

void placed_changes(const std::vector<Snapshot::Placed>& before, const std::vector<Snapshot::Placed>& after, const json& what, const char* key, json& out)
{
    for (std::size_t i = 0; i < after.size(); ++i) {
        const auto was = std::find_if(before.begin(), before.end(), [&](const Snapshot::Placed& p) { return p.id == after[i].id; });
        if (was == before.end() || was->trafo.get_matrix().matrix().isApprox(after[i].trafo.get_matrix().matrix(), 1e-9))
            continue;
        json one      = what;
        one[key]      = i;
        one["before"] = place_json(was->trafo);
        one["after"]  = place_json(after[i].trafo);
        out.push_back(std::move(one));
    }
}

// What differs; a key is there only when something of its kind changed.
json changes_json(const Snapshot& before, const Snapshot& after, Plater& plater)
{
    json out = json::object(), moved = json::array(), painted = json::array();
    for (std::size_t i = 0; i < after.objects.size(); ++i) {
        const Snapshot::Object& now = after.objects[i];
        const auto              was = std::find_if(before.objects.begin(), before.objects.end(), [&now](const Snapshot::Object& o) { return o.id == now.id; });
        if (was == before.objects.end())
            continue;
        const json what{{"object", i}, {"name", now.name}};
        placed_changes(was->instances, now.instances, what, "instance", moved);
        placed_changes(was->volumes, now.volumes, what, "part", moved);
    }
    if (!moved.empty())
        out["moved"] = std::move(moved);
    if (before.objects.size() != after.objects.size())
        out["object_count"] = {{"before", before.objects.size()}, {"after", after.objects.size()}};

    for (std::size_t i = 0; i < plater.model().objects.size(); ++i) {
        const ModelObject& object = *plater.model().objects[i];
        for (std::size_t part = 0; part < object.volumes.size(); ++part) {
            const ModelVolume& volume = *object.volumes[part];
            for (const Snapshot::Paint& was : before.paint) {
                if (was.volume != volume.id().id)
                    continue;
                const TriangleSelector::TriangleSplittingData& now = annotation_of(volume, was.kind).get_data();
                if (now == was.data)
                    continue;
                json one{{"object", i}, {"part", part}, {"kind", paint_kind_name(was.kind)}};
                if (volume.mesh().facets_count() > k_max_paint_facets || object.instances.empty())
                    one["note"] = "changed; too many facets to count";
                else {
                    const Transform3d world = object.instances.front()->get_matrix() * volume.get_matrix();
                    one["before"] = painted_states_json(volume, was.kind, was.data, world);
                    one["after"]  = painted_states_json(volume, was.kind, now, world);
                }
                painted.push_back(std::move(one));
            }
        }
    }
    if (!painted.empty())
        out["painted"] = std::move(painted);
    if (before.selection != after.selection)
        out["selection"] = {{"before", before.selection}, {"after", after.selection}};
    if (before.camera != after.camera)
        out["camera"] = {{"before", before.camera}, {"after", after.camera}};
    if (before.tool != after.tool)
        out["tool"] = {{"before", before.tool}, {"after", after.tool}};
    if (before.sliders != after.sliders)
        out["sliders"] = {{"before", before.sliders}, {"after", after.sliders}};
    return out;
}

json held_json(const AgentPointer::Held& held)
{
    json out = json::array();
    if (held.shift)
        out.push_back("shift");
    if (held.ctrl)
        out.push_back("ctrl");
    if (held.alt)
        out.push_back("alt");
    return out;
}

// ---- the gesture ------------------------------------------------------------------------------

constexpr int kMaxGestureMs = 60000;

struct Gesture
{
    std::vector<CanvasTarget> places;
    std::string               button;
    bool                      twice = false, shift = false, ctrl = false, alt = false, trace = false;
    int                       steps = 12, step_ms = 0, hold_ms = 0;
    int                       notches = 0; // button "wheel"
    std::string               sent;        // what the reply says was sent, when it is no click, drag or move
};

struct Run
{
    wxWeakRef<wxWindow>      window;
    GLCanvas3D*              canvas = nullptr; // while `window` lives
    AgentPointer::State      pointer;
    Snapshot                 before;
    std::vector<Resolved>    places;
    std::vector<ScreenPoint> moves;
    json                     landed = json(nullptr);
    json                     trace  = json::array();
    json                     extra  = json::object(); // what a key or a typed value adds to the reply
    unsigned                 field  = 0;              // the panel's input a value was typed into
    bool                     pressed = false;         // a key went down in the view
    std::atomic<bool>        released{false};
};

GLCanvas3D& canvas_of(Run& run)
{
    if (run.window.get() == nullptr || shown_canvas() != run.canvas)
        fail("view_changed", "The 3D view that took the first event is no longer on screen");
    return *run.canvas;
}

wxEventType button_event(const std::string& button, int what) // 0 down, 1 up, 2 double click
{
    if (button == "right")
        return what == 0 ? wxEVT_RIGHT_DOWN : what == 1 ? wxEVT_RIGHT_UP : wxEVT_RIGHT_DCLICK;
    if (button == "middle")
        return what == 0 ? wxEVT_MIDDLE_DOWN : what == 1 ? wxEVT_MIDDLE_UP : wxEVT_MIDDLE_DCLICK;
    return what == 0 ? wxEVT_LEFT_DOWN : what == 1 ? wxEVT_LEFT_UP : wxEVT_LEFT_DCLICK;
}

void set_button(AgentPointer::State& s, const std::string& button, bool down)
{
    (button == "right" ? s.right : button == "middle" ? s.middle : s.left) = down;
}

// What the view holds after an event, for `trace`.
json note_of(GLCanvas3D& canvas)
{
    GLGizmosManager& gizmos = canvas.get_gizmos_manager();
    json             out{{"tool", canvas_tool_name(gizmos.get_current_type())}};
    if (const GLGizmoBase* tool = gizmos.get_current(); tool != nullptr) {
        out["hover_handle"]  = tool->get_hover_id();
        out["tool_dragging"] = gizmos.is_dragging();
    }
    out["hover_part"]    = canvas.get_first_hover_volume_idx();
    out["dragged_part"]  = canvas.get_move_volume_id();
    out["panel_has_it"]  = wxGetApp().imgui()->want_mouse();
    return out;
}

void send(Run& run, const Gesture& g, wxEventType type, const char* name)
{
    GLCanvas3D& canvas = canvas_of(run);
    if (!canvas.agent_send_mouse(type, run.pointer))
        fail("not_test_mode", "The canvas takes simulated input only in agent test mode");
    if (g.trace && run.trace.size() < 200) {
        json line    = run.window.get() != nullptr ? note_of(canvas) : json::object();
        line["sent"] = name;
        line["x"]    = int(run.pointer.x);
        line["y"]    = int(run.pointer.y);
        run.trace.push_back(std::move(line));
    }
}

// The held keys, pressed or let go one after the other, as a hand's. One canvas_key holds down stays down.
void send_keys(Run& run, const Gesture& g, bool down)
{
    const AgentPointer::Held kept = AgentPointer::held();
    const auto               one  = [&](bool wanted, bool keep, bool& held, int key) {
        if (!wanted || held == down || (keep && !down))
            return;
        held = down;
        run.canvas->agent_send_key(key, down, run.pointer);
    };
    one(g.ctrl, kept.ctrl, run.pointer.ctrl, WXK_CONTROL);
    one(g.shift, kept.shift, run.pointer.shift, WXK_SHIFT);
    one(g.alt, kept.alt, run.pointer.alt, WXK_ALT);
}

void move_to(Run& run, const Gesture& g, const ScreenPoint& to)
{
    run.pointer.x = to.x;
    run.pointer.y = to.y;
    if (!run.pointer.inside) {
        run.pointer.inside = true;
        send(run, g, wxEVT_ENTER_WINDOW, "enter");
    }
    send(run, g, wxEVT_MOTION, "move");
    draw(canvas_of(run));
}

// Whatever ended the call early, no button and no key stays down. Not a closure of the call: those are refused while
// a dialog is open, and the button must come up all the same.
void let_go_of(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g)
{
    ctx.runtime().post_ui([run, g] {
        if (run->window.get() != nullptr) {
            const bool held = run->pointer.any_button();
            run->pointer.left = run->pointer.middle = run->pointer.right = false;
            if (held) {
                run->canvas->agent_send_mouse(button_event(g.button, 1), run->pointer);
                if (run->window.get() != nullptr && run->canvas->has_mouse_capture())
                    run->canvas->mouse_up_cleanup();
            }
            if (run->window.get() != nullptr)
                send_keys(*run, g, false);
        }
        AgentPointer::end_input();
        AgentPointer::take_deferred_menu(); // a gesture that failed opens none
        run->window.Release(); // on the UI thread, where the window keeps its list of such references
        run->released = true;
    });
    for (int i = 0; i < 300 && !run->released; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void wait_ms(ToolContext& ctx, int ms)
{
    for (; ms > 0; ms -= 20) {
        if (ctx.cancelled())
            fail("cancelled", "The call was stopped");
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(ms, 20)));
    }
    if (ctx.cancelled())
        fail("cancelled", "The call was stopped");
}

void refuse_while_working(Plater& plater)
{
    if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
        fail("slicing", "A slice or job is running: wait for it (app_wait) first");
}

// The view the call works in, drawn as it is now.
GLCanvas3D& take_canvas(Run& run)
{
    refuse_while_working(ui_plater());
    if (AgentPointer::input_active()) // two calls at once would press and move the one pointer in turns
        fail("busy", "Another click, drag or key is still being sent; wait for it (app_wait {for:\"job\"})");
    GLCanvas3D& canvas = canvas_on_screen();
    draw(canvas);
    run.canvas = &canvas;
    run.window = canvas.get_wxglcanvas();
    return canvas;
}

// Everything is placed and nothing refused: the state before, and the pointer where the last command left it.
void begin_input(Run& run)
{
    GLCanvas3D& canvas = *run.canvas;
    run.before = take_snapshot(canvas, ui_plater());
    if (AgentPointer::engaged() && AgentPointer::state().canvas == canvas.get_wxglcanvas())
        run.pointer = AgentPointer::state();
    const AgentPointer::Held held = AgentPointer::held();
    run.pointer.canvas = canvas.get_wxglcanvas();
    run.pointer.left = run.pointer.middle = run.pointer.right = false;
    run.pointer.shift = held.shift;
    run.pointer.ctrl  = held.ctrl;
    run.pointer.alt   = held.alt;
    AgentPointer::begin_input();
}

void send_gesture(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g)
{
    // Everything is placed before anything is sent: a refused place leaves the project as it was.
    ctx.run_ui([run, &g]() -> json {
        GLCanvas3D& canvas = take_canvas(*run);
        Plater&     plater = ui_plater();
        std::vector<ScreenPoint> stops;
        for (std::size_t i = 0; i < g.places.size(); ++i) {
            try {
                run->places.push_back(resolve(canvas, plater, g.places[i], i == 0));
            } catch (const ToolFailure& e) {
                json details = e.details.is_object() ? e.details : json::object();
                if (g.places.size() > 1)
                    details["path_index"] = i;
                throw ToolFailure(e.what(), std::move(details));
            }
            stops.push_back(run->places.back().at);
        }
        run->moves = drag_moves(stops, g.steps);
        if (int(run->moves.size()) > kMaxCanvasEvents)
            fail("invalid_argument", "That drag has more than " + std::to_string(kMaxCanvasEvents) + " moves; give fewer steps or places");
        // job_cancel stops slices and exports, not this: no drag holds the button for longer than a person would wait.
        if (const long long ms = (long long)(run->moves.size()) * g.step_ms + g.hold_ms; ms > kMaxGestureMs)
            fail("invalid_argument", "That drag would take " + std::to_string(ms / 1000) + " s; at most " + std::to_string(kMaxGestureMs / 1000) +
                                         " s (moves times step_ms, plus hold_ms)");
        begin_input(*run);
        if (g.places.empty()) { // the pointer leaves the view
            if (run->pointer.inside) {
                run->pointer.inside = false;
                send(*run, g, wxEVT_LEAVE_WINDOW, "leave");
                draw(canvas);
            }
            return {};
        }
        send_keys(*run, g, true);
        move_to(*run, g, run->places.front().at);
        return {};
    });
    if (g.places.empty())
        return;

    // Drawing finds what is under the pointer; a frame can be late (the view was moving, a tool just opened).
    const Resolved& start = run->places.front();
    bool            on_it = false;
    for (int i = 0; i < 3 && !on_it; ++i) {
        on_it = ctx.run_ui([run, &g, &start]() -> json {
            GLCanvas3D& canvas = canvas_of(*run);
            draw(canvas);
            if (wxGetApp().imgui()->want_mouse())
                return start.handle_id < 0 && start.volume < 0;
            if (start.handle_id >= 0) {
                const GLGizmoBase* tool = canvas.get_gizmos_manager().get_current();
                if (tool == nullptr || tool->get_hover_id() != start.handle_id) {
                    move_to(*run, g, start.at);
                    return false;
                }
            }
            return true;
        }).get<bool>();
    }
    if (!on_it)
        fail("hidden", start.handle_id >= 0 ? "The pointer is on handle " + start.handle + ", but the tool does not take it" :
                                              "A panel takes the pointer at that place");
    if (g.button == "none")
        return;
    if (g.button == "wheel") {
        for (int i = 0; i < std::abs(g.notches); ++i)
            ctx.run_ui([run, &g, i]() -> json {
                GLCanvas3D& canvas = canvas_of(*run);
                if (i == 0)
                    run->landed = under_pixel(canvas, ui_plater(), run->pointer.x, run->pointer.y);
                if (!canvas.agent_send_wheel(g.notches > 0 ? 1 : -1, run->pointer))
                    fail("not_test_mode", "The canvas takes simulated input only in agent test mode");
                draw(canvas_of(*run));
                return {};
            });
        ctx.run_ui([run, &g]() -> json {
            send_keys(*run, g, false);
            draw(canvas_of(*run));
            return {};
        });
        return;
    }

    const auto press = [&](int what, const char* name, bool down) {
        ctx.run_ui([run, &g, what, name, down]() -> json {
            GLCanvas3D& canvas = canvas_of(*run);
            Plater&     plater = ui_plater();
            const json  under  = down && run->landed.is_null() ? under_pixel(canvas, plater, run->pointer.x, run->pointer.y) : json();
            set_button(run->pointer, g.button, down);
            if (!under.is_null())
                run->landed = under;
            send(*run, g, button_event(g.button, what), name);
            if (run->window.get() != nullptr && shown_canvas() == run->canvas)
                draw(*run->canvas);
            return {};
        });
    };
    press(0, "down", true);
    if (g.twice) {
        press(1, "up", false);
        press(2, "double click", true);
    }
    if (g.places.size() > 1) {
        for (const ScreenPoint& to : run->moves) {
            wait_ms(ctx, g.step_ms);
            ctx.run_ui([run, &g, to]() -> json {
                move_to(*run, g, to);
                return {};
            });
        }
        // A hand comes to rest in moves of less than a pixel, and the rotate and scale tools apply the angle or size
        // of the move before (GLGizmoRotate3D::on_mouse(), GLGizmoScale3D::on_mouse()): without another move at the
        // last place they would stay one of these steps short.
        ctx.run_ui([run, &g]() -> json {
            move_to(*run, g, run->moves.back());
            return {};
        });
    }
    wait_ms(ctx, g.hold_ms);
    press(1, "up", false);
    ctx.run_ui([run, &g]() -> json {
        send_keys(*run, g, false);
        draw(canvas_of(*run));
        return {};
    });
}

// ---- keys -------------------------------------------------------------------------------------

static_assert(int(WXK_SHIFT) == 306 && int(WXK_ALT) == 307 && int(WXK_CONTROL) == 308 && int(WXK_END) == 312 && int(WXK_HOME) == 313 &&
                  int(WXK_LEFT) == 314 && int(WXK_UP) == 315 && int(WXK_RIGHT) == 316 && int(WXK_DOWN) == 317 && int(WXK_PAGEUP) == 366 &&
                  int(WXK_PAGEDOWN) == 367 && int(WXK_DELETE) == 127 && int(WXK_BACK) == 8 && int(WXK_TAB) == 9 && int(WXK_RETURN) == 13 &&
                  int(WXK_ESCAPE) == 27 && int(WXK_SPACE) == 32 && int(WXK_CONTROL_A) == 1,
              "the key codes KeyRules.cpp names are wx's");

// A press as the system sends it: the key, and its character when the view did not keep the key to itself.
void key_down(Run& run, const KeyPress& key)
{
    bool taken = false;
    if (!canvas_of(run).agent_send_key(key.code, true, run.pointer, &taken))
        fail("not_test_mode", "The canvas takes simulated input only in agent test mode");
    run.pressed = true;
    if (!taken && key.ch != 0)
        canvas_of(run).agent_send_char(key.ch, key.unicode, run.pointer);
    draw(canvas_of(run));
}

void key_up(Run& run, const KeyPress& key)
{
    canvas_of(run).agent_send_key(key.code, false, run.pointer);
    draw(canvas_of(run));
}

// The panel's text field that has the keys: its id, or 0.
ImGuiID typing_in()
{
    const ImGuiContext* const context = ImGui::GetCurrentContext();
    return context != nullptr && context->ActiveId != 0 && context->ActiveId == context->InputTextState.ID ? context->ActiveId : 0;
}

struct KeyCall
{
    KeyPress    key;
    std::string action = "press"; // press, down, up
    int         repeat = 1;
};

void send_key_call(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g, KeyCall& call)
{
    ctx.run_ui([run, &g, &call]() -> json {
        GLCanvas3D& canvas = take_canvas(*run);
        if (const std::string why = canvas_key_refusal(call.key, canvas.get_gizmos_manager().is_running()); !why.empty())
            fail("refused_shortcut", why);
        AgentPointer::Held held = AgentPointer::held();
        if (!call.key.modifier && held.any()) { // what is held counts as if it were given
            const char* const let_go = "; a modifier is held (canvas_key {action:\"up\"} lets it go)";
            KeyPress          with;
            std::string       err;
            if (!parse_key(call.key.name, call.key.shift || held.shift, call.key.ctrl || held.ctrl, call.key.alt || held.alt, with, err))
                fail("invalid_argument", err + let_go);
            if (const std::string why = canvas_key_refusal(with, canvas.get_gizmos_manager().is_running()); !why.empty())
                fail("refused_shortcut", why + let_go);
            call.key = with;
        }
        if (const ImGuiID typing = typing_in(); typing != 0)
            for (const ImGuiWrapper::RecordedItem& item : wxGetApp().imgui()->recorded_items(&canvas))
                if (item.id == typing && secret_input(item.kind, item.name, item.label))
                    fail("unsupported", "A field that holds a secret has the keys: nothing is typed into it");
        if (typing_in() != 0 && clipboard_key(call.key))
            fail("clipboard", "A text field of a panel has the keys: copy, cut and paste there use the clipboard of the person at this computer. "
                              "widget_set types a value");
        begin_input(*run);
        if (call.key.modifier && call.action != "press") {
            const bool down = call.action == "down";
            bool&      kept = call.key.code == WXK_SHIFT ? held.shift : call.key.code == WXK_CONTROL ? held.ctrl : held.alt;
            bool&      now  = call.key.code == WXK_SHIFT ? run->pointer.shift : call.key.code == WXK_CONTROL ? run->pointer.ctrl : run->pointer.alt;
            if (kept == down)
                run->extra["note"] = down ? "It was held already" : "It was not held";
            kept = now = down;
            AgentPointer::hold(held);
            canvas.agent_send_key(call.key.code, down, run->pointer);
            draw(canvas_of(*run));
            return {};
        }
        send_keys(*run, g, true);
        draw(canvas_of(*run));
        return {};
    });
    if (call.key.modifier && call.action != "press")
        return;
    if (!call.key.modifier) {
        // A key held down repeats its press and comes up once: one undo step for the arrows.
        for (int i = 0; i < call.repeat; ++i)
            ctx.run_ui([run, &call]() -> json {
                key_down(*run, call.key);
                return {};
            });
        ctx.run_ui([run, &call]() -> json {
            key_up(*run, call.key);
            return {};
        });
        // The view waits half a second for the second digit of filament 10 to 16.
        if (call.key.name == "1" && !call.key.ctrl)
            wait_ms(ctx, 700);
    }
    ctx.run_ui([run, &g]() -> json {
        send_keys(*run, g, false);
        draw(canvas_of(*run));
        return {};
    });
}

// ---- a value typed into a field of a panel ----------------------------------------------------

struct FieldCall
{
    std::string ref, text, commit;
};

struct Field
{
    unsigned    id = 0;
    std::string name;
    bool        multiline = false;
};

std::optional<ImGuiWrapper::RecordedItem> recorded_field(GLCanvas3D& canvas, unsigned id)
{
    for (const ImGuiWrapper::RecordedItem& item : wxGetApp().imgui()->recorded_items(&canvas))
        if (item.id == id)
            return item;
    return std::nullopt;
}

// The text in the field while it is edited.
std::string edited_text()
{
    const ImGuiInputTextState& state = ImGui::GetCurrentContext()->InputTextState;
    std::string                out(std::size_t(state.CurLenA) + 1, '\0');
    if (state.CurLenW > 0)
        ImTextStrToUtf8(out.data(), int(out.size()), state.TextW.Data, state.TextW.Data + state.CurLenW);
    return out.c_str();
}

// A character sent while no field has the keys would be a shortcut of the view, so this is asked before each.
void require_typing(const Field& field, const char* when)
{
    if (typing_in() != field.id || !wxGetApp().imgui()->want_text_input())
        throw ToolFailure("The field " + field.name + " lost the keys " + when + "; nothing more was typed", {{"code", "not_active"}, {"when", when}});
}

void send_field_call(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g, const FieldCall& call, Field& field)
{
    ctx.run_ui([&ctx, run, &call, &field]() -> json {
        GLCanvas3D& canvas = take_canvas(*run);
        const auto  target = ctx.runtime().inspector().imgui_target(call.ref);
        if (!target || target->first != &canvas)
            fail("stale_ref", "That field is not in the 3D view on screen; call widget_list again");
        const auto item = recorded_field(canvas, target->second);
        if (!item)
            fail("stale_ref", "That field is not drawn any more; call widget_list again");
        field.id        = item->id;
        field.name      = item->name.empty() ? imgui_label_name(item->label) : item->name;
        field.multiline = item->kind == "input_multiline";
        if (item->disabled)
            fail("disabled", "The field " + field.name + " is disabled");
        if (item->clipped) // a field out of its panel's visible part reports no more than its place
            fail("not_shown", "The field " + field.name + " is scrolled out of its panel (canvas_click {button:\"wheel\"} over the panel scrolls it)");
        if (item->kind == "input_readonly")
            fail("read_only", "The field " + field.name + " is read-only");
        if (secret_input(item->kind, item->name, item->label))
            fail("unsupported", "That field holds a secret: nothing is typed into it");
        if (item->kind != "input" && !field.multiline)
            fail("unsupported", "widget_set types into an input of a panel; " + field.name + " is no input: canvas_click and canvas_drag work it as a mouse would");
        if (!field.multiline && call.text.find('\n') != std::string::npos)
            fail("invalid_arguments", "The field takes one line");
        if (field.multiline && call.commit == "enter")
            fail("invalid_arguments", "Enter starts a new line in this field; commit it with focus");
        const ScreenPoint at{std::round(item->x + item->w / 2.f), std::round(item->y + item->h / 2.f)};
        const Size        size = canvas.get_canvas_size();
        if (!on_canvas(at, size.get_width(), size.get_height()))
            fail("not_shown", "The field " + field.name + " is past the edge of the 3D view");
        run->places.push_back({});
        run->places.back().at   = at;
        run->places.back().info = pixel_json(at);
        run->extra["field"]        = field.name;
        run->extra["value_before"] = item->value;
        begin_input(*run);
        if (run->pointer.shift || run->pointer.ctrl || run->pointer.alt)
            fail("invalid_argument", "A modifier is held; canvas_key {action:\"up\"} lets it go before a value is typed");
        return {};
    });
    ctx.run_ui([run, &g]() -> json {
        move_to(*run, g, run->places.front().at);
        draw(canvas_of(*run));
        return {};
    });
    for (const bool down : {true, false})
        ctx.run_ui([run, &g, down]() -> json {
            run->pointer.left = down;
            send(*run, g, down ? wxEVT_LEFT_DOWN : wxEVT_LEFT_UP, down ? "down" : "up");
            draw(canvas_of(*run));
            draw(canvas_of(*run));
            return {};
        });

    // Ctrl+A, then the text over the selection, or Delete for an empty one.
    KeyPress    all, erase;
    std::string err;
    parse_key("a", false, true, false, all, err);
    parse_key("delete", false, false, false, erase, err);
    Gesture with_ctrl = g;
    with_ctrl.ctrl    = true;
    ctx.run_ui([run, &with_ctrl, &all, &field]() -> json {
        require_typing(field, "after the click");
        send_keys(*run, with_ctrl, true);
        key_down(*run, all);
        return {};
    });
    ctx.run_ui([run, &with_ctrl, &all, &field]() -> json {
        key_up(*run, all);
        send_keys(*run, with_ctrl, false);
        draw(canvas_of(*run));
        require_typing(field, "after Ctrl+A");
        const ImGuiInputTextState& state = ImGui::GetCurrentContext()->InputTextState;
        if (state.CurLenW > 0 && std::abs(state.Stb.select_end - state.Stb.select_start) != state.CurLenW)
            fail("not_selected", "Ctrl+A did not select the field's text; nothing was typed");
        return {};
    });
    const wxString text = from_u8(call.text);
    if (text.empty()) {
        ctx.run_ui([run, &erase, &field]() -> json {
            require_typing(field, "before Delete");
            key_down(*run, erase);
            return {};
        });
        ctx.run_ui([run, &erase]() -> json {
            key_up(*run, erase);
            return {};
        });
    }
    for (std::size_t from = 0; from < text.length(); from += 32)
        ctx.run_ui([run, &text, &field, from]() -> json {
            for (std::size_t i = from; i < std::min(from + 32, std::size_t(text.length())); ++i) {
                require_typing(field, "while typing");
                const int c = int(wxChar(text[i]));
                canvas_of(*run).agent_send_char(c, c, run->pointer);
            }
            draw(canvas_of(*run));
            return {};
        });
    ctx.run_ui([run, &call, &field]() -> json {
        draw(canvas_of(*run));
        require_typing(field, "after typing");
        // A number field drops what is no part of a number, and takes either decimal sign.
        const auto same = [](std::string a, std::string b) {
            std::replace(a.begin(), a.end(), ',', '.');
            std::replace(b.begin(), b.end(), ',', '.');
            return a == b;
        };
        if (const std::string now = edited_text(); !same(now, call.text)) {
            KeyPress    escape;
            std::string why;
            parse_key("escape", false, false, false, escape, why);
            key_down(*run, escape); // the field takes it, and has its old text again
            key_up(*run, escape);
            throw ToolFailure("The field " + field.name + " does not take that text; it was left as it was",
                              {{"code", "invalid_arguments"}, {"it_took", now}});
        }
        return {};
    });
    if (call.commit == "none")
        return;
    if (call.commit == "enter") {
        KeyPress enter;
        parse_key("enter", false, false, false, enter, err);
        ctx.run_ui([run, &enter, &field]() -> json {
            require_typing(field, "before Enter");
            key_down(*run, enter);
            return {};
        });
        ctx.run_ui([run, &enter]() -> json {
            key_up(*run, enter);
            return {};
        });
    } else
        ctx.run_ui([run]() -> json {
            canvas_of(*run).agent_leave_focus();
            return {};
        });
    // The panel stores the value in the frame after the one its field was left in.
    ctx.run_ui([run, &field]() -> json {
        draw(canvas_of(*run));
        draw(canvas_of(*run));
        if (typing_in() == field.id)
            fail("not_committed", "The field " + field.name + " still has the keys; its value is not stored");
        return {};
    });
}

ToolResult reply_to(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g, const json& ended);

using SendAll = std::function<void(const std::shared_ptr<Run>&)>;

ToolResult perform(ToolContext& ctx, const Gesture& g, const SendAll& send_all = {})
{
    const auto run = std::make_shared<Run>();
    json       ended;
    try {
        if (send_all)
            send_all(run);
        else
            send_gesture(ctx, run, g);
    } catch (const ToolFailure& e) {
        if (run->canvas == nullptr)
            throw; // refused before anything was looked at
        let_go_of(ctx, run, g);
        const std::string code = e.details.is_object() ? e.details.value("code", std::string()) : std::string();
        // The press did what it was for, and that took the view away (a toolbar's tab, a closed project), or the key
        // opened a dialog, which has the keyboard now.
        if (code == "view_changed" && !run->landed.is_null())
            ended = "the view was replaced before the gesture ended; the button was let go";
        else if (code == "dialog_open" && run->pressed && run->field == 0 && !g.sent.empty() && g.sent != "text")
            ended = "the key opened a dialog; app_state.dialogs names it and dialog_answer answers it";
        else
            throw;
    } catch (...) {
        if (run->canvas != nullptr)
            let_go_of(ctx, run, g);
        throw;
    }
    try {
        return reply_to(ctx, run, g, ended);
    } catch (...) { // the app is closing, or the reply could not be made: the next call must not find this one still open
        let_go_of(ctx, run, g);
        throw;
    }
}

// Waits until what the gesture started is done and drawn, and says what is different.
ToolResult reply_to(ToolContext& ctx, const std::shared_ptr<Run>& run, const Gesture& g, const json& ended)
{
    // The canvas's own events (a selection to the object list, a drag's end) are in the queue before each of these
    // closures; an airbrush stroke is baked in the background and lands later, and a button may have started a job
    // (arrange, orient).
    AutomationRuntime& runtime = ctx.runtime();
    bool               settled = false, dialog = false;
    int                quiet = 0;
    for (int waited = 0; waited < 20000 && !settled && !dialog && !ctx.cancelled(); waited += 30) {
        const json now = ctx.observe_ui([run, &runtime]() -> json {
            if (runtime.modals().any_open())
                return {{"dialog", true}};
            GLCanvas3D* canvas = run->window.get() != nullptr && shown_canvas() == run->canvas ? run->canvas : nullptr;
            if (canvas == nullptr)
                return {{"pending", false}};
            if (GLCanvas3D::is_frame_in_progress())
                return {{"pending", true}};
            draw(*canvas);
            return {{"pending", canvas->get_gizmos_manager().paint_pending() || !ui_plater().get_ui_job_worker().is_idle()}};
        });
        dialog = now.value("dialog", false);
        quiet  = now.value("pending", false) ? 0 : quiet + 1;
        settled = quiet >= 2;
        if (!settled && !dialog)
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    json out = ctx.observe_ui([run, &g, settled, dialog]() -> json {
        json        reply{{"sent", !g.sent.empty() ? g.sent.c_str() : g.button == "none" ? "move" : g.places.size() > 1 ? "drag" : g.twice ? "double click" : "click"}};
        json        places = json::array();
        GLCanvas3D* canvas = run->window.get() != nullptr && shown_canvas() == run->canvas ? run->canvas : nullptr;
        for (const Resolved& r : run->places)
            places.push_back(r.info);
        if (places.size() == 1)
            reply["at"] = places.front();
        else if (!places.empty()) {
            reply["path"]  = places;
            reply["moves"] = run->moves.size();
        }
        if (!run->landed.is_null())
            reply["landed_on"] = run->landed;
        reply.update(run->extra);
        if (const AgentPointer::Held held = AgentPointer::held(); held.any())
            reply["held"] = held_json(held);
        if (canvas != nullptr) {
            Plater&        plater = ui_plater();
            const Snapshot after  = take_snapshot(*canvas, plater);
            if (run->field != 0)
                for (const ImGuiWrapper::RecordedItem& item : wxGetApp().imgui()->recorded_items(canvas))
                    if (item.id == run->field)
                        reply["value"] = item.value;
            reply["changes"]      = changes_json(run->before, after, plater);
            reply["tool"]         = after.tool;
            reply["selection"]    = after.selection;
            json undo{{"steps_added", int(after.undo_steps) - int(run->before.undo_steps)}};
            if (!after.undo_label.empty())
                undo["top"] = after.undo_label;
            reply["undo"] = undo;
        }
        AgentPointer::end_input();
        // The right-click menu the gesture asked for opens now that the gesture is over: it waits for menu_choose, and
        // this command must not wait with it.
        if (AgentPointer::DeferredMenu menu = AgentPointer::take_deferred_menu(); menu.open) {
            reply["menu"] = menu.name;
            wxGetApp().CallAfter(std::move(menu.open));
        }
        run->window.Release();
        reply["settled"] = settled;
        if (dialog)
            reply["dialog_open"] = true;
        if (g.trace)
            reply["trace"] = run->trace;
        return reply;
    });
    if (!ended.is_null())
        out["note"] = ended;
    return ToolResult::ok(std::move(out));
}

// ---- arguments --------------------------------------------------------------------------------

const char* const kPlaceHelp =
    "A place in the 3D view, one of: {x, y} canvas pixels as in window_screenshot {target:\"canvas\"}; {object, position:[x,y,z]} the point of the "
    "object's surface nearest to it, at most 1 mm away (`space` world, the default, or object); {object, direction} the outermost surface point that "
    "way from its middle: top, bottom, front, rear, left, right or [x,y,z]; {handle} a handle of the open tool from canvas_state, with offset:[dx,dy,dz] "
    "in mm beside it, or, for a ring of the rotate tool, turn: degrees (reach: distance from the ring's middle in ring radii); {position:[x,y,z]} a "
    "point of the scene, whatever is there. `part` (as in paint_facets) and `instance` narrow an object.";

json number_array(const char* description)
{
    return {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", description}};
}

json place_schema(const std::string& description)
{
    json schema = object_schema({{"x", prop("number", "Pixels from the left")},
                                 {"y", prop("number", "Pixels from the top")},
                                 {"object", prop("integer", "Object index from object_list")},
                                 {"part", prop("integer", "Part index in the object")},
                                 {"instance", prop("integer", "Instance index; default 0")},
                                 {"position", number_array("[x, y, z] in mm")},
                                 {"space", enum_prop({"world", "object"}, "What position is measured in; default world")},
                                 {"direction", {{"type", {"string", "array"}}, {"description", "top, bottom, front, rear, left, right or [x, y, z]"}}},
                                 {"handle", prop("string", "A handle's name from canvas_state")},
                                 {"offset", number_array("[dx, dy, dz] in mm from the handle, world axes")},
                                 {"turn", prop("number", "Degrees about the ring's axis, counter-clockwise seen against it")},
                                 {"reach", prop("number", "With turn: distance from the ring's middle in ring radii (0.5: 45 degree steps, "
                                                          "1.05: 5 degree steps, 1.15 the handle's own and no steps, the default)")}});
    schema["description"] = description;
    return schema;
}

CanvasTarget read_place(const json& value, const std::string& where)
{
    CanvasTarget out;
    std::string  err;
    if (!parse_canvas_target(value, out, err))
        fail("invalid_argument", where + ": " + err);
    return out;
}

Gesture read_common(const json& args)
{
    Gesture g;
    g.button  = arg_string(args, "button", "left");
    g.shift   = arg_bool(args, "shift", false);
    g.ctrl    = arg_bool(args, "ctrl", false);
    g.alt     = arg_bool(args, "alt", false);
    g.trace   = arg_bool(args, "trace", false);
    g.hold_ms = arg_int(args, "hold_ms", 0);
    if (g.button != "left" && g.button != "right" && g.button != "middle" && g.button != "none" && g.button != "wheel")
        fail("invalid_argument", "button is left, right or middle");
    if (g.hold_ms < 0 || g.hold_ms > 10000)
        fail("invalid_argument", "hold_ms is 0 to 10000");
    return g;
}

const char* const kReplyHelp =
    "The reply comes once the view has taken everything and is drawn again (`settled`; an airbrush stroke and a job a button "
    "started, like arrange, are waited for, at most 20 s): "
    "`landed_on` what the press met, `changes` what is different (moved: offset, rotation in degrees and scale before and after; painted: per state "
    "triangle_count, area and box; selection; camera; tool), `undo` the steps added. ";
const char* const kRefusalHelp =
    "Refused before anything is sent: `outside_view`, `hidden` (with covered_by), `under_panel`, `not_on_surface` (with the nearest point), "
    "`no_such_handle`, `slicing`, `not_shown`. A right-click opens the view's menu: `menu` names it, menu_list reads it and menu_choose answers it. No real "
    "pointer moves and no real key is pressed.";

} // namespace

void register_canvas_tools(CommandCatalog& catalog)
{
    const std::string group = "The 3D view";

    NativeCommand state = inspect_tool(
        "canvas_state", L("Read the 3D view"),
        "Reads what a pointer would find in the 3D view on screen (Prepare, Preview or Assemble): its size in pixels, the open tool and its handles with "
        "their pixels (move and rotate: x, y, z; scale: +x, -x, +x+y ...; other tools: numbers) and whether each can be reached, the ImGui panels over the "
        "scene, the selection, and with `at` what is under one place: a panel's control, a toolbar button, a handle, a part with the surface point and "
        "its outward normal, a plate or one of its buttons, or nothing. `toolbars` lists the canvas toolbars' buttons with their pixels. A panel's "
        "controls and their places are in widget_list, in the same pixels. It only reads. view_set {gizmo} opens and closes a tool.",
        object_schema({{"at", place_schema(kPlaceHelp)}, {"toolbars", prop("boolean", "List the toolbar buttons too")}}),
        [](const json& args, ToolContext& ctx) {
            require_canvas_input();
            std::optional<CanvasTarget> at;
            if (args.is_object() && args.contains("at"))
                at = read_place(args["at"], "at");
            const bool toolbars = arg_bool(args, "toolbars", false);
            return ToolResult::ok(ctx.run_ui([at, toolbars]() -> json {
                Plater&     plater = ui_plater();
                GLCanvas3D& canvas = canvas_on_screen();
                draw(canvas);
                const Size       size   = canvas.get_canvas_size();
                const Camera&    camera = plater.get_camera();
                GLGizmosManager& gizmos = canvas.get_gizmos_manager();
                json             out{{"canvas", canvas_name(canvas)},
                         {"width", size.get_width()},
                         {"height", size.get_height()},
                         {"mm_per_pixel", camera.get_inv_zoom()},
                         {"camera", camera_json(camera)},
                         {"tool", canvas_tool_name(gizmos.get_current_type())},
                         {"selection", selection_of(canvas)}};
                if (gizmos.is_dragging())
                    out["tool_dragging"] = true;
                if (gizmos.paint_pending())
                    out["paint_pending"] = true;
                json handles = json::array();
                for (const Handle& h : handles_of(canvas)) {
                    if (handles.size() >= 100) {
                        out["handles_left_out"] = true;
                        break;
                    }
                    CanvasTarget t;
                    t.kind   = CanvasTarget::Kind::Handle;
                    t.handle = h.name;
                    json one{{"name", h.name}, {"position", vec_json(h.center)}};
                    try {
                        one.update(pixel_json(resolve(canvas, plater, t, true).at));
                    } catch (const ToolFailure& e) {
                        one["refused"] = e.details.value("code", std::string());
                    }
                    handles.push_back(std::move(one));
                }
                if (!handles.empty())
                    out["handles"] = std::move(handles);
                json panels = json::array();
                for (const Panel& p : panels_of(canvas))
                    panels.push_back({{"name", p.name}, {"x", int(p.x)}, {"y", int(p.y)}, {"w", int(p.w)}, {"h", int(p.h)}});
                out["panels"] = std::move(panels);
                if (AgentPointer::engaged() && AgentPointer::state().canvas == canvas.get_wxglcanvas() && AgentPointer::state().inside)
                    out["pointer"] = {{"x", int(AgentPointer::state().x)}, {"y", int(AgentPointer::state().y)}};
                if (const AgentPointer::Held held = AgentPointer::held(); held.any())
                    out["held"] = held_json(held);
                if (toolbars) {
                    // The bars lie along the top edge, the sidebar's button in a corner: look where a click would.
                    json                                      buttons = json::array();
                    std::set<std::string>                     seen;
                    for (const int y : {12, 24, 36})
                        for (int x = 0; x < size.get_width(); x += 4) {
                            const GLCanvas3D::AgentProbe p    = canvas.agent_probe(Vec2d(x, y));
                            const std::string            name = p.gizmo >= 0 ? canvas_tool_name(p.gizmo) : p.button;
                            if (!p.toolbar.empty() && !name.empty() && seen.insert(p.toolbar + "/" + name).second)
                                buttons.push_back({{"toolbar", p.toolbar}, {"button", name}, {"x", x + 4}, {"y", y}});
                        }
                    out["toolbars"] = std::move(buttons);
                }
                if (at) {
                    try {
                        const Resolved r = resolve(canvas, plater, *at, true);
                        out["at"]        = pixel_json(r.at);
                        out["at"].update(under_pixel(canvas, plater, r.at.x, r.at.y));
                    } catch (const ToolFailure& e) {
                        json refused       = e.details.is_object() ? e.details : json::object();
                        refused["message"] = e.what();
                        out["at"]          = {{"refused", std::move(refused)}};
                    }
                }
                return out;
            }));
        });
    state.group = group;
    catalog.add(state);

    catalog.add(change_tool(
        "canvas_click", L("Click in the 3D view"), group,
        std::string("Clicks in the 3D view as a hand would, for a test copy: the panels, the toolbars, the open tool and the scene take it in their usual "
                    "order. A plain click selects, `ctrl` adds to the selection, a click on empty space clears it; in a painting tool a click dabs. "
                    "`button` none only moves the pointer there (hover) and, without `at`, out of the view. `button` wheel turns the wheel there by "
                    "`notches` (1 away from the hand: zooms in; -1 towards it; `ctrl`, `shift` and `alt` as a tool uses them): the camera zooms, a tool "
                    "changes its brush, Preview's layer and move sliders move (`sliders` in `changes`), a panel scrolls. ") +
            kReplyHelp + kRefusalHelp,
        object_schema({{"at", place_schema(kPlaceHelp)},
                       {"button", enum_prop({"left", "right", "middle", "none", "wheel"}, "Default left")},
                       {"notches", prop("integer", "Needed with button wheel: 1 to 50 away from the hand, -1 to -50 towards it")},
                       {"double", prop("boolean", "Double click")},
                       {"shift", prop("boolean", "Hold Shift")},
                       {"ctrl", prop("boolean", "Hold Ctrl")},
                       {"alt", prop("boolean", "Hold Alt")},
                       {"hold_ms", prop("integer", "Keep the button down this long, 0 to 10000")},
                       {"trace", prop("boolean", "Also reply what the view held after each event")}}),
        [](const json& args, ToolContext& ctx) {
            require_canvas_input();
            Gesture g = read_common(args);
            g.twice   = arg_bool(args, "double", false);
            g.notches = arg_int(args, "notches", 0);
            if (g.button == "wheel") {
                if (!valid_notches(g.notches))
                    fail("invalid_argument", "Give notches with button wheel: 1 to 50 or -1 to -50");
                if (g.twice || g.hold_ms != 0)
                    fail("invalid_argument", "The wheel takes no double and no hold_ms");
                g.sent = "wheel";
            } else if (g.notches != 0)
                fail("invalid_argument", "notches goes with button wheel");
            if (args.is_object() && args.contains("at"))
                g.places.push_back(read_place(args["at"], "at"));
            else if (g.button != "none")
                fail("invalid_argument", "at is required");
            return perform(ctx, g);
        }));

    catalog.add(change_tool(
        "canvas_drag", L("Drag in the 3D view"), group,
        std::string("Presses a mouse button at the first place of `path`, moves through the others and lets go at the last, in the 3D view of a test copy: "
                    "a tool's handle ([{handle:\"x\"}, {handle:\"x\", offset:[20,0,0]}]; `shift` snaps as by hand), a brush stroke over an object's surface, a part, a "
                    "rectangle (`shift` on empty space), or the camera (right and middle button). An axis handle follows the pointer exactly only when the "
                    "camera looks square at its axis (view_set {camera:\"top\"} for x and y). ") +
            kReplyHelp + kRefusalHelp + " Every surface place of the path must be in view; path_index says which was not.",
        object_schema({{"path", {{"type", "array"}, {"items", place_schema("A place")}, {"minItems", 2}, {"maxItems", 200}, {"description", kPlaceHelp}}},
                       {"button", enum_prop({"left", "right", "middle"}, "Default left")},
                       {"shift", prop("boolean", "Hold Shift")},
                       {"ctrl", prop("boolean", "Hold Ctrl")},
                       {"alt", prop("boolean", "Hold Alt")},
                       {"steps", prop("integer", "Mouse moves between two places, 1 to 200; default 12")},
                       {"step_ms", prop("integer", "Wait before each move, 0 to 1000; an airbrush sprays by time; the whole drag takes at most 60 s")},
                       {"hold_ms", prop("integer", "Keep the button down this long at the end, 0 to 10000")},
                       {"trace", prop("boolean", "Also reply what the view held after each event")}},
                      {"path"}),
        [](const json& args, ToolContext& ctx) {
            require_canvas_input();
            Gesture g = read_common(args);
            if (g.button == "none" || g.button == "wheel")
                fail("invalid_argument", "button is left, right or middle");
            g.steps   = arg_int(args, "steps", 12);
            g.step_ms = arg_int(args, "step_ms", 0);
            if (g.steps < 1 || g.steps > 200)
                fail("invalid_argument", "steps is 1 to 200");
            if (g.step_ms < 0 || g.step_ms > 1000)
                fail("invalid_argument", "step_ms is 0 to 1000");
            const json path = args.is_object() && args.contains("path") ? args["path"] : json();
            if (!path.is_array() || path.size() < 2 || path.size() > 200)
                fail("invalid_argument", "path is 2 to 200 places");
            for (std::size_t i = 0; i < path.size(); ++i)
                g.places.push_back(read_place(path[i], "path[" + std::to_string(i) + "]"));
            return perform(ctx, g);
        }));

    catalog.add(change_tool(
        "canvas_key", L("Press a key in the 3D view"), group,
        std::string("Presses a key in the 3D view of a test copy as if it had the keyboard: a panel's text field that is being edited, the open tool and "
                    "the view take it in their usual order. `key`: a character, or enter, escape, tab, space, backspace, delete, left, right, up, down, "
                    "home, end, pageup, pagedown; `shift`, `ctrl` and `alt` are held with it. Arrows move the selection 10 mm (`shift` 1 mm), pageup and "
                    "pagedown turn it, delete, ctrl+a, c, x, v, z, y, d, k edit, ctrl+0 to 7 pick a view, a letter opens its tool, a digit sets the "
                    "filament, tab goes to Preview (which slices the plate) and back; in Preview the arrows move the layers and moves shown. `repeat` holds it down for that many presses and one release (one "
                    "undo step). `key` shift, ctrl or alt with `action` down stays held for the canvas commands after it until `action` up "
                    "(canvas_state shows `held`). ") +
            kReplyHelp +
            "Refused with `refused_shortcut`: the shortcuts of the window and the system (ctrl+g, ctrl+shift+g, ctrl+r, ctrl+s, function keys, alt+letter "
            "...), which this view never sees; with `clipboard`: ctrl+c, x, v while a panel's text field is edited. No real key is pressed.",
        object_schema({{"key", prop("string", "The key, for example delete, left, z")},
                       {"shift", prop("boolean", "Hold Shift")},
                       {"ctrl", prop("boolean", "Hold Ctrl")},
                       {"alt", prop("boolean", "Hold Alt")},
                       {"repeat", prop("integer", "Presses before the release, 1 to 50; default 1")},
                       {"action", enum_prop({"press", "down", "up"}, "down and up hold and let go of key shift, ctrl or alt; default press")}},
                      {"key"}),
        [](const json& args, ToolContext& ctx) {
            require_canvas_input();
            KeyCall     call;
            std::string err;
            if (!parse_key(arg_string(args, "key"), arg_bool(args, "shift", false), arg_bool(args, "ctrl", false), arg_bool(args, "alt", false), call.key, err))
                fail("invalid_argument", err);
            call.action = arg_string(args, "action", "press");
            call.repeat = arg_int(args, "repeat", 1);
            if (call.action != "press" && !call.key.modifier)
                fail("invalid_argument", "action down and up are for key shift, ctrl or alt; repeat holds another key down");
            if (call.repeat < 1 || call.repeat > kMaxKeyRepeat || (call.key.modifier && call.repeat != 1))
                fail("invalid_argument", "repeat is 1 to 50, and 1 for a modifier");
            // Whatever the view shows: those never are its keys.
            if (const std::string why = canvas_key_refusal(call.key, true); !why.empty())
                fail("refused_shortcut", why);
            Gesture g;
            g.sent  = "key " + std::string(call.action == "press" ? "" : call.action + " ") + call.key.name;
            g.shift = call.key.shift || (call.key.modifier && call.key.code == WXK_SHIFT);
            g.ctrl  = call.key.ctrl || (call.key.modifier && call.key.code == WXK_CONTROL);
            g.alt   = call.key.alt || (call.key.modifier && call.key.code == WXK_ALT);
            return perform(ctx, g, [&](const std::shared_ptr<Run>& run) { send_key_call(ctx, run, g, call); });
        }));

    // What widget_set {ref} of a panel's input does, as a job of its own: the clicks and keys of a call that changes the
    // project, refused behind a dialog. Not listed: widget_set is the way in.
    NativeCommand field_set = change_tool(
        "canvas_field_set", L("Type into a field of the 3D view"), group,
        "Types a value into an input of a panel in the 3D view, by its `ref` from widget_list. Use widget_set, which calls this.",
        object_schema({{"ref", prop("string", "The input's ref from widget_list")},
                       {"text", prop("string", "The text")},
                       {"commit", enum_prop({"focus", "enter", "none"}, "Default focus")}},
                      {"ref", "text"}),
        [](const json& args, ToolContext& ctx) {
            require_canvas_input();
            FieldCall call{arg_string(args, "ref"), arg_string(args, "text"), arg_string(args, "commit", "focus")};
            if (call.commit != "focus" && call.commit != "enter" && call.commit != "none")
                fail("invalid_arguments", "commit is focus (default), enter or none");
            if (call.text.size() > 1000)
                fail("invalid_arguments", "At most 1000 bytes of text are typed");
            Gesture g;
            g.sent = "text";
            Field      field;
            ToolResult result = perform(ctx, g, [&](const std::shared_ptr<Run>& run) {
                send_field_call(ctx, run, g, call, field);
                run->extra["commit"] = call.commit;
                run->field           = field.id;
            });
            return result;
        });
    field_set.listed = false;
    catalog.add(field_set);
}

}}} // namespace Slic3r::GUI::Mcp
