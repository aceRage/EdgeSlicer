// The window-less part of the canvas commands. It includes no wx header: it is a unit of the library
// libslic3r_automation, which is built without wx.

#include "CanvasRules.hpp"

#include <Eigen/Geometry>

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

bool read_vector(const json& value, Vec3d& out)
{
    if (!value.is_array() || value.size() != 3)
        return false;
    for (int i = 0; i < 3; ++i) {
        if (!value[std::size_t(i)].is_number())
            return false;
        out[i] = value[std::size_t(i)].get<double>();
        if (!std::isfinite(out[i]) || std::abs(out[i]) > 1e6)
            return false;
    }
    return true;
}

bool has(const json& value, const char* key) { return value.contains(key); }

// The first field present that does not belong to this kind of place.
const char* stray(const json& value, std::initializer_list<const char*> allowed)
{
    for (const char* key : {"x", "y", "object", "part", "instance", "position", "space", "direction", "handle", "offset", "turn", "reach"})
        if (has(value, key) && std::none_of(allowed.begin(), allowed.end(), [key](const char* a) { return std::string(a) == key; }))
            return key;
    return nullptr;
}

const std::vector<std::string>* handle_names(const std::string& gizmo)
{
    static const std::vector<std::string> axes{"x", "y", "z"};
    static const std::vector<std::string> scale{"-x", "+x", "-y", "+y", "-z", "+z", "-x-y", "+x-y", "+x+y", "-x+y"};
    if (gizmo == "move" || gizmo == "rotate")
        return &axes;
    return gizmo == "scale" ? &scale : nullptr;
}

} // namespace

std::optional<Vec3d> direction_of(const std::string& name)
{
    if (name == "top") return Vec3d(0., 0., 1.);
    if (name == "bottom") return Vec3d(0., 0., -1.);
    if (name == "front") return Vec3d(0., -1., 0.);
    if (name == "rear") return Vec3d(0., 1., 0.);
    if (name == "left") return Vec3d(-1., 0., 0.);
    if (name == "right") return Vec3d(1., 0., 0.);
    return {};
}

bool parse_canvas_target(const json& value, CanvasTarget& out, std::string& err)
{
    out = CanvasTarget();
    const auto refuse = [&err](const std::string& why) {
        err = why;
        return false;
    };
    const auto only = [&](const char* what, std::initializer_list<const char*> allowed) {
        if (const char* key = stray(value, allowed))
            return refuse(std::string(what) + " takes no " + key);
        return true;
    };
    if (!value.is_object())
        return refuse("A place is an object: {x, y}, {object, position}, {object, direction}, {handle} or {position}");

    if (has(value, "x") || has(value, "y")) {
        if (!only("A place in pixels {x, y}", {"x", "y"}))
            return false;
        if (!has(value, "x") || !has(value, "y") || !value["x"].is_number() || !value["y"].is_number())
            return refuse("A place in pixels needs both x and y");
        out.kind = CanvasTarget::Kind::Pixel;
        out.x    = value["x"].get<double>();
        out.y    = value["y"].get<double>();
        if (!std::isfinite(out.x) || !std::isfinite(out.y))
            return refuse("x and y are canvas pixels");
        return true;
    }

    if (has(value, "handle")) {
        if (!only("A handle", {"handle", "offset", "turn", "reach"}))
            return false;
        if (!value["handle"].is_string() || value["handle"].get<std::string>().empty())
            return refuse("handle is a handle's name from canvas_state");
        out.kind   = CanvasTarget::Kind::Handle;
        out.handle = value["handle"].get<std::string>();
        if (has(value, "offset") && !read_vector(value["offset"], out.offset))
            return refuse("offset is [dx, dy, dz] in mm");
        if (has(value, "turn")) {
            if (has(value, "offset"))
                return refuse("A handle takes offset or turn, not both");
            if (!value["turn"].is_number() || !std::isfinite(value["turn"].get<double>()))
                return refuse("turn is an angle in degrees");
            out.turn = value["turn"].get<double>();
        }
        if (has(value, "reach")) {
            if (!out.turn)
                return refuse("reach goes with turn");
            if (!value["reach"].is_number() || !(value["reach"].get<double>() > 0. && value["reach"].get<double>() <= 10.))
                return refuse("reach is a distance in ring radii, above 0 and at most 10");
            out.reach = value["reach"].get<double>();
        }
        return true;
    }

    if (has(value, "object")) {
        if (!only("A place on an object", {"object", "part", "instance", "position", "space", "direction"}))
            return false;
        const auto index = [&](const char* key, int& to) {
            if (!has(value, key))
                return true;
            if (!value[key].is_number_integer() || value[key].get<long long>() < 0 || value[key].get<long long>() > 1000000)
                return refuse(std::string(key) + " is an index from object_list");
            to = value[key].get<int>();
            return true;
        };
        if (!index("object", out.object) || !index("part", out.part) || !index("instance", out.instance))
            return false;
        if (has(value, "position") == has(value, "direction"))
            return refuse("A place on an object needs position or direction, one of them");
        if (has(value, "position")) {
            out.kind = CanvasTarget::Kind::Surface;
            if (!read_vector(value["position"], out.position))
                return refuse("position is [x, y, z] in mm");
            if (has(value, "space")) {
                if (value["space"] != "world" && value["space"] != "object")
                    return refuse("space is world or object");
                out.object_space = value["space"] == "object";
            }
            return true;
        }
        if (has(value, "space"))
            return refuse("space goes with position; a direction is in the world's axes");
        out.kind = CanvasTarget::Kind::Direction;
        if (value["direction"].is_string()) {
            const std::optional<Vec3d> named = direction_of(value["direction"].get<std::string>());
            if (!named)
                return refuse("direction is top, bottom, front, rear, left, right or [x, y, z]");
            out.direction = *named;
            return true;
        }
        if (!read_vector(value["direction"], out.direction) || out.direction.norm() < 1e-6)
            return refuse("direction is top, bottom, front, rear, left, right or [x, y, z], not all zero");
        out.direction.normalize();
        return true;
    }

    if (has(value, "position")) {
        if (!only("A point of the scene {position}", {"position"}))
            return false;
        out.kind = CanvasTarget::Kind::World;
        if (!read_vector(value["position"], out.position))
            return refuse("position is [x, y, z] in mm");
        return true;
    }
    return refuse("A place needs x and y, handle, object or position");
}

std::optional<ScreenPoint> project_point(const ViewCamera& camera, const Vec3d& world)
{
    const Vec4d clip = camera.projection * (camera.view * Vec4d(world.x(), world.y(), world.z(), 1.));
    if (!(clip.w() > 1e-12))
        return {};
    ScreenPoint out;
    out.x = camera.viewport[0] + camera.viewport[2] * (clip.x() / clip.w() + 1.) / 2.;
    out.y = camera.viewport[3] - (camera.viewport[1] + camera.viewport[3] * (clip.y() / clip.w() + 1.) / 2.);
    if (!std::isfinite(out.x) || !std::isfinite(out.y))
        return {};
    return out;
}

bool on_canvas(const ScreenPoint& p, int width, int height)
{
    const double x = std::round(p.x), y = std::round(p.y);
    return x >= 0. && y >= 0. && x < double(width) && y < double(height);
}

std::vector<ScreenPoint> drag_moves(const std::vector<ScreenPoint>& stops, int steps)
{
    std::vector<ScreenPoint> out;
    if (stops.size() < 2)
        return out;
    steps            = std::max(1, steps);
    const auto whole = [](double x, double y) { return ScreenPoint{std::round(x), std::round(y)}; };
    ScreenPoint last = whole(stops.front().x, stops.front().y);
    for (std::size_t leg = 1; leg < stops.size(); ++leg) {
        const ScreenPoint from = whole(stops[leg - 1].x, stops[leg - 1].y), to = whole(stops[leg].x, stops[leg].y);
        for (int i = 1; i <= steps; ++i) {
            const double      t = double(i) / steps;
            const ScreenPoint p = i == steps ? to : whole(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t);
            if (p.x == last.x && p.y == last.y)
                continue;
            out.push_back(p);
            last = p;
        }
    }
    if (out.empty())
        out.push_back(last);
    return out;
}

Vec3d turned_about(const Vec3d& from, const Vec3d& center, const Vec3d& axis, double degrees, double reach, double radius)
{
    const Vec3d unit = axis.normalized();
    Vec3d       arm  = from - center;
    arm -= unit * arm.dot(unit); // in the ring's plane
    if (reach > 0. && arm.norm() > 0.)
        arm *= reach * radius / arm.norm();
    return center + Eigen::AngleAxisd(degrees * M_PI / 180., unit) * arm;
}

Vec3d short_angles(const Vec3d& degrees)
{
    const auto  wrap  = [](double d) { return std::remainder(d, 360.); };
    const Vec3d as_is(wrap(degrees.x()), wrap(degrees.y()), wrap(degrees.z()));
    // Rz * Ry * Rx: the same turn is also (x + 180, 180 - y, z + 180).
    const Vec3d other(wrap(degrees.x() + 180.), wrap(180. - degrees.y()), wrap(degrees.z() + 180.));
    return other.cwiseAbs().sum() + 1e-6 < as_is.cwiseAbs().sum() ? other : as_is;
}

std::string handle_name(const std::string& gizmo, int id)
{
    const std::vector<std::string>* names = handle_names(gizmo);
    return names != nullptr && id >= 0 && id < int(names->size()) ? (*names)[std::size_t(id)] : std::to_string(id);
}

}}} // namespace Slic3r::GUI::Mcp
