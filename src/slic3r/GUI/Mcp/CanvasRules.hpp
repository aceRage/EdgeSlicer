#pragma once

// Edge: the window-less part of the canvas commands (canvas_state, canvas_click, canvas_drag; Tools/CanvasTools.cpp):
// how a caller names a place in the 3D view, where a point of the scene is on screen, which pixels a drag goes
// through, and what a tool's handles are called. No wx, no OpenGL and no application here.

#include "libslic3r/Point.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// ---- places -----------------------------------------------------------------------------------

struct CanvasTarget
{
    enum class Kind {
        Pixel,     // x, y: canvas pixels
        World,     // position: a point of the scene, whatever is there
        Surface,   // object (part, instance) and position (space): the point of its surface nearest to it
        Direction, // object (part, instance) and direction: its outermost surface point that way from its middle
        Handle     // handle, with offset in mm, or turn in degrees at reach
    };
    Kind        kind = Kind::Pixel;
    double      x = 0., y = 0.;
    int         object = -1, part = -1, instance = 0; // part -1: any model part
    Vec3d       position = Vec3d::Zero();
    bool        object_space = false; // position is in the object's own coordinates
    Vec3d       direction = Vec3d::Zero(); // of length 1, world
    std::string handle;
    Vec3d       offset = Vec3d::Zero(); // world, mm
    std::optional<double> turn;  // degrees
    double                reach = 0.; // with turn: distance from the ring's middle in ring radii; 0: the handle's own
};

// Reads one place. False, with `err` saying why, when the fields do not name exactly one.
bool parse_canvas_target(const nlohmann::json& value, CanvasTarget& out, std::string& err);

// "top", "bottom", "front", "rear", "left", "right" as view_set's cameras name them, as the outward direction.
std::optional<Vec3d> direction_of(const std::string& name);

// ---- projection -------------------------------------------------------------------------------

struct ViewCamera
{
    Matrix4d           view = Matrix4d::Identity(), projection = Matrix4d::Identity();
    std::array<int, 4> viewport{0, 0, 0, 0};
};

struct ScreenPoint
{
    double x = 0., y = 0.; // canvas pixels from the top left, not rounded
};
// Nothing for a point behind a perspective camera.
std::optional<ScreenPoint> project_point(const ViewCamera& camera, const Vec3d& world);
// Whether a pointer can be there: pixels 0 to width - 1 and 0 to height - 1.
bool on_canvas(const ScreenPoint& p, int width, int height);

// ---- movement ---------------------------------------------------------------------------------

constexpr int kMaxCanvasEvents = 2000; // mouse moves of one drag

// The whole pixels the pointer goes through from the first stop to the last, `steps` moves to a leg, without the
// first; each stop itself is met exactly. A leg shorter than its steps has fewer moves, and a stop on the same pixel
// as the one before has none, but a drag always ends with a move onto its last stop.
std::vector<ScreenPoint> drag_moves(const std::vector<ScreenPoint>& stops, int steps);

// `from` turned about the line through `center` along `axis` by `degrees`, counter-clockwise looking against the
// axis, and brought to `reach` ring radii from the center (0: as far as it was).
Vec3d turned_about(const Vec3d& from, const Vec3d& center, const Vec3d& axis, double degrees, double reach, double radius);

// Degrees about x, y and z as Geometry::extract_rotation() gives them, as the smaller of the two triples that mean the
// same turn: (180, -180, 150) is (0, 0, -30).
Vec3d short_angles(const Vec3d& degrees);

// ---- handles ----------------------------------------------------------------------------------

// The name of handle `id` of the tool `gizmo` ("move", "rotate", "scale"): "x", "+x", "-x-y"; a number for any other.
std::string handle_name(const std::string& gizmo, int id);

}}} // namespace Slic3r::GUI::Mcp
