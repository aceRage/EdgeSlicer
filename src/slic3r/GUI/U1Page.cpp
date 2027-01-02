#include "U1Page.hpp"

#include "I18N.hpp"
#include "SnapmakerLan.hpp"
#include "libslic3r/format.hpp"
#include "slic3r/Utils/HomeTabLogic.hpp" // base64
#include "slic3r/Utils/PrinterStorage.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <thread>

namespace Slic3r {
namespace GUI {
namespace U1Page {

using steady = std::chrono::steady_clock;

namespace {

// Seconds each thing is waited for. A script is answered once it has run.
constexpr int ASK_S = 5, LIST_S = 15, SEND_S = 30, HOME_S = 120, TOOL_S = 60;
// A target below this is off, and below COLD_EXTRUSION the extruder is asked about.
constexpr int    LOWEST         = 20;
constexpr double COLD_EXTRUSION = 170.0;
constexpr size_t LISTED_FILES   = 30;
constexpr size_t THUMB_LIMIT    = 512 * 1024; // of a picture in the file list

const json& at(const json& j, const std::string& key)
{
    static const json none;
    if (!j.is_object())
        return none;
    const auto it = j.find(key);
    return it == j.end() ? none : *it;
}
const json& at(const json& j, size_t i)
{
    static const json none;
    return j.is_array() && i < j.size() ? j[i] : none;
}
std::string text(const json& j) { return j.is_string() ? j.get<std::string>() : std::string(); }
double      number(const json& j, double none = 0)
{
    const double n = j.is_number() ? j.get<double>() : none;
    return std::isfinite(n) ? n : none;
}
bool starts(const std::string& s, const char* with) { return s.rfind(with, 0) == 0; }

// "extruder" -> 0, "extruder2" -> 2, anything else -> -1.
int extruder_index(const std::string& object)
{
    if (!starts(object, "extruder"))
        return -1;
    const std::string rest = object.substr(8);
    if (rest.empty())
        return 0;
    return rest.size() == 1 && std::isdigit((unsigned char) rest[0]) ? rest[0] - '0' : -1;
}
std::string extruder_key(size_t index) { return index == 0 ? "extruder" : "extruder" + std::to_string(index); }

// A name that may stand in a G-code command: the printer's own object names are words.
bool word(const std::string& s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-' || c == '.'; });
}

std::string not_here() { return _u8L("This printer cannot do that from here."); }
std::string moving() { return _u8L("The printer is printing: the axes and the extruder cannot be moved now."); }
std::string changing() { return _u8L("There is a print on the printer: its toolheads cannot be changed now."); }
std::string needs_network() { return _u8L("Needs the printer on your network."); }
std::string check_first()
{
    return _u8L("Before you go on, look at the printer: the bed and the space around the toolhead should be clear, and nobody's hands near it.");
}

// An address in a printer's answer made whole against the printer's own; only http and https.
std::string absolute(const std::string& base, const std::string& path)
{
    if (path.empty() || std::any_of(path.begin(), path.end(), [](unsigned char c) { return c <= 0x20; }))
        return {};
    if (starts(path, "http://") || starts(path, "https://"))
        return path;
    if (path.find("://") != std::string::npos || base.empty() || path[0] != '/' || starts(path, "//"))
        return {};
    return base + path;
}

// A picture as the page shows it; empty for bytes that are none.
std::string picture_data(const std::string& bytes)
{
    const char* kind = starts(bytes, "\xFF\xD8\xFF") ? "image/jpeg" : starts(bytes, "\x89PNG") ? "image/png" : nullptr;
    return kind == nullptr ? std::string() : std::string("data:") + kind + ";base64," + HomeTab::base64(bytes);
}

// A path the printer named, from its root: "/files/camera/monitor.jpg".
bool printer_path(const std::string& path)
{
    return path.size() < 1024 && !path.empty() && path[0] == '/' && path.find("..") == std::string::npos &&
           std::none_of(path.begin(), path.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f || c == '\\'; });
}

std::string why_of(const Answer& a, const std::string& printer)
{
    if (a.kind == Answer::Kind::Silent)
        return Slic3r::format(_u8L("%1% does not answer."), printer) + (a.error.empty() ? std::string() : "\n" + a.error);
    return a.error;
}

} // namespace

// ---- who it is ------------------------------------------------------------------------------------------------------

Identity identity(Link& link, std::string& why, int timeout_s)
{
    const Answer a = link.request("machine.system_info", json::object(), timeout_s);
    if (!a.ok()) {
        const bool answered = a.kind == Answer::Kind::Refused || a.kind == Answer::Kind::NoMethod;
        if (answered && !link.on_network() && !link.serial().empty())
            return Identity::Same;
        why = why_of(a, link.name());
        return answered ? Identity::Unknown : Identity::Silent;
    }
    const json& info    = at(a.result, "system_info").is_object() ? at(a.result, "system_info") : a.result;
    const json& product = at(info, "product_info").is_object() ? at(info, "product_info") : info;
    const std::string serial = text(at(product, "serial_number"));
    if (!link.on_network() && !link.serial().empty() && (serial.empty() || boost::iequals(serial, link.serial())))
        return Identity::Same; // the account spells a serial number its own way
    if (serial.empty() || link.serial().empty()) {
        why = Slic3r::format(_u8L("%1% cannot be told from another printer: its serial number is not known. Nothing is sent to it."), link.name());
        return Identity::Unknown;
    }
    if (serial == link.serial())
        return Identity::Same;
    why = Slic3r::format(_u8L("Another printer answers in the place of %1%, so nothing is sent to it. Add the printer again at its current address."),
                         link.name());
    return Identity::Other;
}

// ---- what it has ----------------------------------------------------------------------------------------------------

Caps parse_caps(const json& objects, const json& webcams, const std::string& address)
{
    Caps                     caps;
    std::vector<std::string> names;
    if (at(objects, "objects").is_array())
        for (const json& o : at(objects, "objects"))
            if (o.is_string())
                names.push_back(o.get<std::string>());
    const auto has = [&names](const std::string& n) { return std::find(names.begin(), names.end(), n) != names.end(); };

    for (size_t i = 0; i < 10 && has(extruder_key(i)); ++i)
        caps.heaters.push_back({ extruder_key(i), "T" + std::to_string(i + 1), TOOLHEAD_MAX });
    caps.tools = (int) caps.heaters.size();
    if (has("heater_bed"))
        caps.heaters.push_back({ "heater_bed", _u8L("Bed"), BED_MAX });
    if (has("fan"))
        caps.fans.push_back({ "fan", _u8L("Part") });
    for (const std::string& n : names) {
        if (starts(n, "fan_generic ") && word(n.substr(12)))
            caps.fans.push_back({ n, n == "fan_generic cavity_fan" ? _u8L("Cham") : n.substr(12) });
        else if (caps.light.empty() && starts(n, "led ") && word(n.substr(4)))
            caps.light = n;
    }
    caps.slots     = has("print_task_config");
    caps.timelapse = !address.empty();

    // The printer's own firmware lists no webcam and has a call of its own; another firmware lists a plain stream, or
    // camera-streamer's page.
    caps.camera = Caps::Camera::Frames;
    if (!address.empty() && at(webcams, "webcams").is_array())
        for (const json& cam : at(webcams, "webcams")) {
            if (at(cam, "enabled").is_boolean() && !at(cam, "enabled").get<bool>())
                continue;
            const std::string url     = absolute(address, text(at(cam, "stream_url")));
            const std::string service = text(at(cam, "service"));
            std::string       plain   = url;
            while (!plain.empty() && plain.back() == '/')
                plain.pop_back();
            if (url.empty())
                continue;
            if (service.empty() || starts(service, "mjpegstreamer"))
                caps.camera = Caps::Camera::Stream;
            else if (service == "webrtc-camerastreamer" && plain == address + "/webcam/webrtc")
                caps.camera = Caps::Camera::Page;
            else
                continue;
            caps.camera_url = url;
            break;
        }
    return caps;
}

json caps_json(const Caps& caps)
{
    json heaters = json::array(), fans = json::array();
    for (const Heater& h : caps.heaters)
        heaters.push_back({ { "id", h.id }, { "label", h.label }, { "max", h.max } });
    for (const Fan& f : caps.fans)
        fans.push_back({ { "id", f.id }, { "label", f.label } });
    const char* camera = caps.camera == Caps::Camera::Frames ? "frames" : caps.camera == Caps::Camera::Stream ? "stream" :
                         caps.camera == Caps::Camera::Page   ? "page" :
                                                               "";
    return { { "heaters", heaters },
             { "fans", fans },
             { "light", !caps.light.empty() },
             { "speed", { { "min", SPEED_MIN }, { "max", SPEED_MAX } } },
             { "tools", caps.tools },
             { "filaments", caps.slots ? filament_list() : json::array() },
             { "timelapse", caps.timelapse },
             { "network", caps.network },
             { "camera", { { "kind", camera }, { "url", caps.camera_url } } } };
}

// ---- what it shows --------------------------------------------------------------------------------------------------

json query_objects(const Caps& caps)
{
    json q = { { "print_stats", nullptr }, { "display_status", nullptr }, { "virtual_sdcard", nullptr }, { "gcode_move", nullptr }, { "toolhead", nullptr } };
    for (const Heater& h : caps.heaters)
        q[h.id] = nullptr;
    for (const Fan& f : caps.fans)
        q[f.id] = nullptr;
    if (!caps.light.empty())
        q[caps.light] = nullptr;
    if (caps.slots)
        q["print_task_config"] = nullptr;
    return q;
}

Reading parse_reading(const Caps& caps, const json& answer, const MoonrakerProgress::FileMeta& meta)
{
    const json& s = at(answer, "status").is_object() ? at(answer, "status") : answer;
    Reading     r;
    const json& stats = at(s, "print_stats");
    const std::string state = text(at(stats, "state"));
    r.state   = state == "printing" ? "printing" : state == "paused" ? "paused" : state == "complete" ? "finished" : state == "cancelled" ? "cancelled" :
                state == "error"    ? "error" :
                                      "idle";
    r.file    = text(at(stats, "filename"));
    r.message = text(at(stats, "message"));
    if (r.on_job() || r.state == "finished") {
        const MoonrakerProgress::Estimate e = MoonrakerProgress::estimate(MoonrakerProgress::parse_sample(s), meta);
        r.percent      = r.state == "finished" ? 100 : e.percent;
        r.left_s       = r.on_job() ? e.left_s : 0;
        r.layer        = (int) number(at(at(stats, "info"), "current_layer"));
        r.total_layers = (int) number(at(at(stats, "info"), "total_layer"));
    }
    for (const Heater& h : caps.heaters)
        if (at(at(s, h.id), "temperature").is_number())
            r.heaters[h.id] = { number(at(at(s, h.id), "temperature")), number(at(at(s, h.id), "target")) };
    for (const Fan& f : caps.fans)
        if (at(at(s, f.id), "speed").is_number())
            r.fans[f.id] = std::min(100, std::max(0, (int) std::lround(number(at(at(s, f.id), "speed")) * 100.0)));
    if (!caps.light.empty() && at(at(s, caps.light), "color_data").is_array()) {
        r.light = 0;
        for (const json& led : at(at(s, caps.light), "color_data"))
            if (led.is_array())
                for (const json& channel : led)
                    if (number(channel) > 0)
                        r.light = 1;
    }
    if (at(at(s, "gcode_move"), "speed_factor").is_number())
        r.speed = (int) std::lround(number(at(at(s, "gcode_move"), "speed_factor")) * 100.0);
    r.homed_known = at(at(s, "toolhead"), "homed_axes").is_string();
    r.homed       = text(at(at(s, "toolhead"), "homed_axes"));
    r.extruder    = text(at(at(s, "toolhead"), "extruder"));
    if (caps.slots)
        for (const SnapmakerLan::Toolhead& head : SnapmakerLan::toolheads_of(s)) {
            const std::string key = extruder_key((size_t) head.index);
            Slot              slot;
            slot.name   = "T" + std::to_string(head.index + 1);
            slot.type   = head.type;
            slot.color  = head.color;
            slot.detail = head.vendor + (head.vendor.empty() || head.sub_type.empty() ? "" : " ") + head.sub_type;
            slot.loaded = head.loaded;
            slot.active = r.on_job() && r.extruder == key;
            slot.held   = text(at(at(s, key), "state")) == "ACTIVATE";
            const json& edit = at(at(at(s, "print_task_config"), "filament_edit"), (size_t) head.index);
            slot.edit        = edit.is_boolean() && edit.get<bool>();
            r.slots.push_back(slot);
        }
    return r;
}

std::string state_said(const std::string& state)
{
    if (state == "idle") return _u8L("Idle");
    if (state == "preparing") return _u8L("Preparing");
    if (state == "printing") return _u8L("Printing");
    if (state == "paused") return _u8L("Paused");
    if (state == "finished") return _u8L("Finished");
    if (state == "cancelled") return _u8L("Canceled");
    if (state == "error") return _u8L("Error");
    return _u8L("Unknown");
}

std::string time_left(int seconds)
{
    if (seconds <= 0)
        return {};
    const int   minutes = (seconds + 30) / 60;
    const int   days    = minutes / 1440;
    std::string out     = days > 0 ? std::to_string(days) + "d" : std::string();
    return out + std::to_string(minutes % 1440 / 60) + "h" + std::to_string(minutes % 60) + "m";
}

json reading_json(const Caps& caps, const Reading& r)
{
    json heaters = json::array(), fans = json::array(), slots = json::array();
    for (const Heater& h : caps.heaters)
        if (const auto it = r.heaters.find(h.id); it != r.heaters.end())
            heaters.push_back({ { "id", h.id }, { "now", it->second.first }, { "target", it->second.second } });
    for (const Fan& f : caps.fans)
        if (const auto it = r.fans.find(f.id); it != r.fans.end())
            fans.push_back({ { "id", f.id }, { "percent", it->second } });
    for (const Slot& s : r.slots)
        slots.push_back({ { "name", s.name }, { "type", s.type }, { "color", s.color }, { "detail", s.detail },
                          { "loaded", s.loaded }, { "active", s.active }, { "held", s.held }, { "edit", s.edit } });
    return { { "state", r.state },
             { "said", state_said(r.state) },
             { "file", r.file },
             { "message", r.message },
             { "percent", r.percent < 0 ? json() : json(r.percent) },
             { "left_text", time_left(r.left_s) },
             { "layer", r.layer },
             { "total_layers", r.total_layers },
             { "heaters", heaters },
             { "fans", fans },
             { "speed", r.speed < 0 ? json() : json(r.speed) },
             { "light", r.light < 0 ? json() : json(r.light == 1) },
             { "slots", slots } };
}

// ---- what it is told ------------------------------------------------------------------------------------------------

namespace {

struct FilamentKind { const char* vendor; const char* type; std::vector<const char*> subs; };

// What Snapmaker's page offers for a toolhead: by maker, each type with its kinds. An empty kind is the type alone.
const std::vector<FilamentKind>& filaments()
{
    static const std::vector<FilamentKind> all = {
        { "Snapmaker", "PLA", { "Matte", "SnapSpeed", "Silk", "Basic", "Support" } },
        { "Snapmaker", "ABS", { "" } },
        { "Snapmaker", "PVA", { "" } },
        { "Snapmaker", "PETG", { "", "HF" } },
        { "Snapmaker", "TPU", { "90A", "95A", "95A HF" } },
        { "Polymaker", "PLA", { "PolyLite", "PolyTerra", "PolySonic" } },
        { "Polymaker", "PETG", { "PolyLite" } },
        { "Polymaker", "ABS", { "PolyLite" } },
        { "Generic", "PLA", { "", "Support", "Silk" } },
        { "Generic", "PETG", { "", "HF" } },
        { "Generic", "ABS", { "" } },
        { "Generic", "TPU", { "95A", "95A HF", "90A" } },
        { "Generic", "ASA", { "" } },
        { "Generic", "BVOH", { "" } },
        { "Generic", "EVA", { "" } },
        { "Generic", "HIPS", { "" } },
        { "Generic", "PA", { "" } },
        { "Generic", "PA-CF", { "" } },
        { "Generic", "PC", { "" } },
        { "Generic", "PCTG", { "" } },
        { "Generic", "PE", { "" } },
        { "Generic", "PE-CF", { "" } },
        { "Generic", "PETG-CF", { "" } },
        { "Generic", "PHA", { "" } },
        { "Generic", "PLA-CF", { "" } },
        { "Generic", "PVA", { "" } },
    };
    return all;
}

// A type and its kind as that page writes them: "Silk PLA", "TPU 95A", "Support for PLA".
std::string filament_name(const std::string& type, const std::string& sub)
{
    if (sub.empty())
        return type;
    if (sub == "Support")
        return "Support for " + type;
    if (sub == "90A" || sub == "95A" || sub == "95A HF" || sub == "HF")
        return type + " " + sub;
    return sub + " " + type;
}

int toolhead_arg(const json& args)
{
    const json& index = at(args, "index");
    if (!index.is_number_integer() || index.get<long long>() < 0 || index.get<long long>() > 9)
        throw Refusal(not_here());
    return index.get<int>();
}

int whole_arg(const json& args, const char* key)
{
    const json& value = at(args, key);
    if (!value.is_number() || !std::isfinite(value.get<double>()))
        throw Refusal(not_here());
    return (int) std::lround(std::min(10000.0, std::max(-10000.0, value.get<double>())));
}

// Tenths of a millimetre, as G-code writes them whatever the system's decimal sign.
std::string millimetres(int tenths)
{
    const int   n   = std::abs(tenths);
    std::string out = (tenths < 0 ? "-" : "") + std::to_string(n / 10);
    return n % 10 == 0 ? out : out + "." + std::to_string(n % 10);
}
std::string with_sign(int tenths) { return (tenths > 0 ? "+" : "") + millimetres(tenths); }

} // namespace

json filament_list()
{
    json out = json::array();
    for (const FilamentKind& f : filaments())
        for (const char* sub : f.subs)
            out.push_back({ { "vendor", f.vendor }, { "type", f.type }, { "sub", sub }, { "name", filament_name(f.type, sub) } });
    return out;
}

Command command_of(const json& args)
{
    const std::string action = text(at(args, "action"));
    Command           c;
    if (action == "pause") {
        c.kind = Command::Kind::Pause;
    } else if (action == "resume") {
        c.kind = Command::Kind::Resume;
    } else if (action == "stop") {
        c.kind = Command::Kind::Stop;
    } else if (action == "temperature") {
        c.kind   = Command::Kind::Temperature;
        c.target = text(at(args, "heater"));
        c.value  = whole_arg(args, "target");
    } else if (action == "fan") {
        c.kind   = Command::Kind::Fan;
        c.target = text(at(args, "fan"));
        c.value  = std::min(100, std::max(0, whole_arg(args, "percent")));
    } else if (action == "speed") {
        c.kind  = Command::Kind::Speed;
        c.value = whole_arg(args, "value");
    } else if (action == "light") {
        if (!at(args, "on").is_boolean())
            throw Refusal(not_here());
        c.kind  = Command::Kind::Light;
        c.value = at(args, "on").get<bool>() ? 1 : 0;
    } else if (action == "jog" || action == "extrude") {
        const double mm = number(at(args, "mm"));
        c.value         = (int) std::lround(std::min(1000.0, std::max(-1000.0, mm)) * 10.0);
        const int step  = std::abs(c.value);
        const bool exact = std::abs(mm * 10.0 - c.value) < 1e-6;
        if (action == "extrude") {
            c.kind = Command::Kind::Extrude;
            if (!exact || step != 100)
                throw Refusal(not_here());
        } else {
            c.kind                 = Command::Kind::Jog;
            const std::string axis = text(at(args, "axis"));
            if (!exact || (step != 1 && step != 10 && step != 100) || (axis != "x" && axis != "y" && axis != "z"))
                throw Refusal(not_here());
            c.target = std::string(1, (char) std::toupper((unsigned char) axis[0]));
        }
    } else if (action == "home") {
        c.kind = Command::Kind::Home;
        c.flag = text(at(args, "axes")) == "xy";
    } else if (action == "tool") {
        c.kind  = Command::Kind::Tool;
        c.index = toolhead_arg(args);
        c.flag  = at(args, "park").is_boolean() && at(args, "park").get<bool>();
    } else if (action == "filament") {
        c.kind   = Command::Kind::Filament;
        c.index  = toolhead_arg(args);
        c.vendor = text(at(args, "vendor"));
        c.type   = text(at(args, "type"));
        c.sub    = text(at(args, "sub"));
        c.color  = text(at(args, "color"));
        if (!c.color.empty() && c.color[0] == '#')
            c.color.erase(0, 1);
        for (char& ch : c.color)
            ch = (char) std::toupper((unsigned char) ch);
        // Only what is on the list and a colour: nothing else can stand between the command's quotes.
        const bool colour = c.color.size() == 6 && std::all_of(c.color.begin(), c.color.end(), [](unsigned char ch) { return std::isxdigit(ch); });
        const bool listed = std::any_of(filaments().begin(), filaments().end(), [&c](const FilamentKind& f) {
            return c.vendor == f.vendor && c.type == f.type &&
                   std::any_of(f.subs.begin(), f.subs.end(), [&c](const char* sub) { return c.sub == sub; });
        });
        if (!colour || !listed)
            throw Refusal(_u8L("The printer does not know this filament."));
    } else {
        throw Refusal(not_here());
    }
    return c;
}

Confirm gate(Command& c, const Caps& caps, const Reading& r, const std::string& printer)
{
    using Kind = Command::Kind;
    const auto ask = [](std::string title, std::string line, bool check) {
        Confirm out { std::move(title), { std::move(line) }, _u8L("Confirm") };
        if (check)
            out.lines.push_back(check_first());
        return out;
    };
    const auto set = [&printer](const std::string& what, const std::string& value) {
        return Slic3r::format(_u8L("Set %1% to %2% on %3%?"), what, value, printer);
    };
    const std::string head = "T" + std::to_string(c.index + 1);
    switch (c.kind) {
    case Kind::Pause:
        if (r.state != "printing")
            throw Refusal(_u8L("The printer is not printing, so there is nothing to pause."));
        return ask(_u8L("Pause"), Slic3r::format(_u8L("Pause the print on %1%?"), printer), false);
    case Kind::Resume:
        if (r.state != "paused")
            throw Refusal(_u8L("The printer has no paused print to resume."));
        return ask(_u8L("Resume"), Slic3r::format(_u8L("Resume the print on %1%?"), printer), true);
    case Kind::Stop:
        if (!r.on_job())
            throw Refusal(_u8L("The printer is not printing, so there is nothing to stop."));
        return ask(_u8L("Cancel print"), _u8L("Are you sure you want to cancel this print?"), false);
    case Kind::Temperature: {
        const auto cap = std::find_if(caps.heaters.begin(), caps.heaters.end(), [&c](const Heater& h) { return h.id == c.target; });
        if (cap == caps.heaters.end())
            throw Refusal(not_here());
        if (c.value < 0)
            throw Refusal(_u8L("A temperature below 0 °C cannot be set."));
        if (c.value > 0)
            c.value = std::min(cap->max, std::max(LOWEST, c.value));
        return ask(_u8L("Confirm"), set(cap->label, c.value == 0 ? _u8L("Off") : std::to_string(c.value) + " °C"), c.value > 0);
    }
    case Kind::Fan: {
        const auto cap = std::find_if(caps.fans.begin(), caps.fans.end(), [&c](const Fan& f) { return f.id == c.target; });
        if (cap == caps.fans.end())
            throw Refusal(not_here());
        return ask(_u8L("Confirm"), set(cap->label, std::to_string(c.value) + " %"), false);
    }
    case Kind::Speed:
        c.value = std::min(SPEED_MAX, std::max(SPEED_MIN, c.value));
        return ask(_u8L("Confirm"), set(_u8L("Speed"), std::to_string(c.value) + " %"), false);
    case Kind::Light:
        if (caps.light.empty())
            throw Refusal(not_here());
        return ask(_u8L("Confirm"), set(_u8L("Lamp"), c.value ? _u8L("On") : _u8L("Off")), false);
    case Kind::Jog: {
        if (r.moving())
            throw Refusal(moving());
        Confirm out = ask(_u8L("Confirm"), Slic3r::format(_u8L("Move %1% by %2% mm on %3%?"), c.target, with_sign(c.value), printer), false);
        if (!r.homed_known || r.homed.find((char) std::tolower((unsigned char) c.target[0])) == std::string::npos)
            out.lines.push_back(_u8L("This axis is not homed: the printer does not know where it stands and may move past its end. Home it first."));
        out.lines.push_back(check_first());
        return out;
    }
    case Kind::Home:
        if (r.moving())
            throw Refusal(moving());
        return ask(_u8L("Go Home"), Slic3r::format(c.flag ? _u8L("Home X and Y on %1%?") : _u8L("Home all axes on %1%?"), printer), true);
    case Kind::Tool:
        if (c.index >= caps.tools)
            throw Refusal(not_here());
        // A paused job included: it goes on with the toolhead it left off with.
        if (r.on_job())
            throw Refusal(changing());
        return c.flag ? ask(_u8L("Park Extruder"), Slic3r::format(_u8L("Put toolhead %1% back on %2%?"), head, printer), true) :
                        ask(_u8L("Pick Extruder"), Slic3r::format(_u8L("Pick up toolhead %1% on %2%?"), head, printer), true);
    case Kind::Filament: {
        if (c.index >= caps.tools)
            throw Refusal(not_here());
        if (r.on_job())
            throw Refusal(changing());
        const auto slot = std::find_if(r.slots.begin(), r.slots.end(), [&head](const Slot& s) { return s.name == head; });
        if (slot == r.slots.end() || !slot->loaded)
            throw Refusal(_u8L("Current filament not loaded, please load filament first"));
        if (!slot->edit)
            throw Refusal(_u8L("The printer has read this spool itself: what it holds is not changed from here."));
        return ask(_u8L("Edit Filament"), set(head, c.vendor + " " + filament_name(c.type, c.sub) + ", #" + c.color), false);
    }
    case Kind::Extrude: {
        if (caps.tools == 0)
            throw Refusal(not_here());
        if (r.moving())
            throw Refusal(moving());
        const bool  load = c.value > 0;
        const std::string mm = millimetres(std::abs(c.value));
        std::string line = load ? Slic3r::format(_u8L("Push %1% mm of filament through the nozzle on %2%?"), mm, printer) :
                                  Slic3r::format(_u8L("Draw %1% mm of filament back from the nozzle on %2%?"), mm, printer);
        // Not the toolhead picked on the page, but the one the printer has in use.
        if (const int used = extruder_index(r.extruder); used >= 0)
            line = "T" + std::to_string(used + 1) + ": " + line;
        const auto nozzle = r.heaters.find(r.extruder);
        if (nozzle == r.heaters.end() || nozzle->second.first < COLD_EXTRUSION)
            return { _u8L("Warning"), { _u8L("Please heat the nozzle to above 170°C before loading or unloading filament."), line },
                     load ? _u8L("Still load") : _u8L("Still unload") };
        return ask(_u8L("Extruder"), line, false);
    }
    }
    throw Refusal(not_here());
}

std::string script_of(const Command& c, const Caps& caps)
{
    const std::string index = std::to_string(c.index);
    switch (c.kind) {
    case Command::Kind::Temperature: return "SET_HEATER_TEMPERATURE HEATER=" + c.target + " TARGET=" + std::to_string(c.value);
    case Command::Kind::Fan: {
        if (c.target == "fan")
            return "M106 S" + std::to_string((c.value * 255 + 50) / 100);
        const std::string hundredths = std::to_string(c.value % 100);
        return "SET_FAN_SPEED FAN=" + c.target.substr(12) + " SPEED=" + std::to_string(c.value / 100) + "." + (hundredths.size() < 2 ? "0" : "") + hundredths;
    }
    case Command::Kind::Speed: return "M220 S" + std::to_string(c.value);
    case Command::Kind::Light: return "SET_LED LED=" + caps.light.substr(4) + " WHITE=" + std::to_string(c.value);
    case Command::Kind::Jog: return "G91\nG1 " + c.target + millimetres(c.value) + (c.target == "Z" ? " F1800" : " F3600") + "\nG90";
    case Command::Kind::Home: return c.flag ? "G28 X Y" : "G28";
    case Command::Kind::Tool: return c.flag ? "PARK_EXTRUDER" + (c.index == 0 ? std::string() : index) : "T" + index + " A0";
    case Command::Kind::Extrude: return "M83\nG1 E" + millimetres(c.value) + " F300";
    case Command::Kind::Filament:
        return "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER='" + index + "' FILAMENT_TYPE='" + c.type + "' FILAMENT_SUBTYPE='" + c.sub +
               "' FILAMENT_COLOR_RGBA='" + c.color + "FF' SAVE='1' VENDOR='" + c.vendor + "'";
    default: return {};
    }
}

// ---- the page's words -----------------------------------------------------------------------------------------------

json texts()
{
    static const char* const words[] = {
        L("All files"), L("Back"), L("Bed"), L("Camera"), L("Cancel"), L("Close"), L("Color"), L("Confirm"), L("Connecting..."), L("Control"),
        L("Add by IP address"), L("Edit Filament"), L("Empty"), L("Extruder"), L("Fan"), L("Filament"), L("Files"), L("Go Home"), L("Heated Bed"), L("Info"),
        L("Lamp"), L("Layer"), L("Loading file list..."), L("Loading..."), L("Log in"), L("N/A"), L("Needs the printer on your network."), L("No files"),
        L("Offline"), L("Open Snapmaker's page"), L("Park Extruder"), L("Pause"),
        L("Pick Extruder"), L("Play"), L("Printing Task"), L("Refresh"), L("Remaining Time"), L("Resume"), L("Sent to the printer."),
        L("Show it through the Snapmaker account instead"), L("Snapmaker account"), L("Speed"),
        L("Step"), L("Stop"), L("The film could not be played here."), L("The printer's files could not be listed."),
        L("There are no G-code files on the printer."), L("Time-lapse"), L("Tool"), L("Toolheads"), L("Try again"), L("Vendor"),
    };
    json out = json::object();
    for (const char* w : words)
        out[w] = _u8L(w);
    return out;
}

// ---- the camera -----------------------------------------------------------------------------------------------------

struct Monitors::State
{
    struct Monitor
    {
        std::shared_ptr<Link> link;
        std::string           path;
        steady::time_point    asked, came, changed, renew_at;
        unsigned long long    seq { 0 };
        size_t                picture { 0 };
        bool                  ended { false };
    };
    Times                                           times;
    mutable std::mutex                              mutex;
    std::condition_variable                         woken;
    std::map<std::string, std::shared_ptr<Monitor>> running;
};

namespace {

// camera.start_monitor; the picture's path under the printer. Throws Refusal.
std::string begin_monitor(Link& link)
{
    const Answer a = link.request("camera.start_monitor", { { "domain", "lan" }, { "interval", 0 }, { "expect_pw", true } }, ASK_S);
    if (a.kind == Answer::Kind::NoMethod)
        throw Refusal(_u8L("This printer's firmware does not offer its camera on the local network."));
    if (!a.ok())
        throw Refusal(why_of(a, link.name()));
    const std::string url = text(at(a.result, "url"));
    if (text(at(a.result, "state")) != "success")
        throw Refusal(_u8L("The printer could not start its camera."));
    const bool sealed = url.size() > 4 && url.compare(url.size() - 4, 4, ".enc") == 0;
    if (sealed || !printer_path(url) || url.find_first_of("?#%") != std::string::npos) {
        link.request("camera.stop_monitor", { { "domain", "lan" } }, ASK_S); // it runs, and nobody here can look
        throw Refusal(_u8L("The printer named no camera picture that can be shown here."));
    }
    return "server" + url;
}

void end_monitor(Link& link, int within_s) { link.request("camera.stop_monitor", { { "domain", "lan" } }, within_s); }

} // namespace

Monitors::Monitors() : Monitors(Times()) {}
Monitors::Monitors(Times times) : m(std::make_shared<State>()) { m->times = times; }

size_t Monitors::running() const
{
    std::lock_guard<std::mutex> lock(m->mutex);
    return m->running.size();
}

json Monitors::start(std::shared_ptr<Link> link)
{
    auto monitor  = std::make_shared<State::Monitor>();
    monitor->link = link;
    monitor->path = begin_monitor(*link);
    const auto now = steady::now();
    monitor->asked = monitor->came = monitor->changed = now;
    monitor->renew_at                                 = now + m->times.renew;
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        std::shared_ptr<State::Monitor>& place = m->running[link->id()];
        if (place) // the printer has one: this start took the place of the one before
            place->ended = true;
        place = monitor;
    }
    m->woken.notify_all();
    // Looks after it until it is stopped. Holds what it needs: it may outlive this object by one answer.
    std::thread([state = m, monitor]() {
        const std::string            id   = monitor->link->id();
        const auto                   tick = std::min<std::chrono::milliseconds>(state->times.unseen / 10, std::chrono::seconds(1));
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!monitor->ended) {
            const auto now = steady::now();
            if (now - monitor->asked > state->times.unseen) {
                monitor->ended = true;
                if (const auto it = state->running.find(id); it != state->running.end() && it->second == monitor)
                    state->running.erase(it);
                lock.unlock();
                end_monitor(*monitor->link, ASK_S);
                return;
            }
            if (now >= monitor->renew_at) {
                lock.unlock();
                std::string path;
                try {
                    path = begin_monitor(*monitor->link);
                } catch (const Refusal&) {}
                lock.lock();
                if (monitor->ended) {
                    // Stopped while it was asked for again: the stop may have come first.
                    const bool another = state->running.count(id) > 0;
                    lock.unlock();
                    if (!another && !path.empty())
                        end_monitor(*monitor->link, ASK_S);
                    return;
                }
                if (!path.empty())
                    monitor->path = path;
                monitor->renew_at = steady::now() + (path.empty() ? state->times.retry : state->times.renew);
            }
            state->woken.wait_for(lock, tick);
        }
    }).detach();
    return { { "pace", 250 } };
}

json Monitors::frame(Link& link)
{
    std::shared_ptr<State::Monitor> monitor;
    std::string                     path;
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        const auto it = m->running.find(link.id());
        if (it == m->running.end())
            throw Refusal(_u8L("The camera is not running."));
        monitor        = it->second;
        monitor->asked = steady::now();
        path           = monitor->path;
    }
    std::string       error;
    const std::string bytes   = link.picture(path, error);
    const std::string picture = picture_data(bytes);
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        const auto now = steady::now();
        if (!picture.empty()) {
            monitor->came     = now;
            const size_t hash = std::hash<std::string>()(bytes);
            if (monitor->seq == 0 || hash != monitor->picture) {
                monitor->picture = hash;
                monitor->changed = now;
                return { { "seq", ++monitor->seq }, { "picture", picture } };
            }
            if (now - monitor->changed < m->times.still)
                return { { "seq", monitor->seq }, { "picture", nullptr } };
            error = _u8L("The printer's camera sends the same picture again and again.");
        } else if (now - monitor->came < m->times.patience) {
            return { { "seq", monitor->seq }, { "picture", nullptr } };
        } else if (error.empty()) {
            error = _u8L("The printer's camera sent no picture.");
        }
    }
    stop(link);
    throw Refusal(error);
}

void Monitors::stop(Link& link)
{
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        const auto it = m->running.find(link.id());
        if (it == m->running.end())
            return;
        it->second->ended = true;
        m->running.erase(it);
    }
    m->woken.notify_all();
    end_monitor(link, ASK_S);
}

void Monitors::stop_all()
{
    std::map<std::string, std::shared_ptr<State::Monitor>> all;
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        all.swap(m->running);
        for (auto& one : all)
            one.second->ended = true;
    }
    m->woken.notify_all();
    for (auto& one : all)
        end_monitor(*one.second->link, 2);
}

// ---- the page's messages --------------------------------------------------------------------------------------------

bool parse_message(const std::string& message, Ask& out)
{
    static const std::string head = "u1_call:";
    if (message.size() > 8192 || message.compare(0, head.size(), head) != 0)
        return false;
    const json j = json::parse(message.substr(head.size()), nullptr, false);
    out.n        = text(at(j, "n"));
    out.id       = text(at(j, "id"));
    out.call     = text(at(j, "call"));
    out.args     = at(j, "args").is_object() ? at(j, "args") : json::object();
    return !out.n.empty() && out.n.size() <= 40 && !out.id.empty() && !out.call.empty() &&
           std::all_of(out.n.begin(), out.n.end(), [](unsigned char c) { return std::isalnum(c) || c == '-'; });
}

// ---- the calls ------------------------------------------------------------------------------------------------------

Session::Session() = default;
Session::Session(Monitors::Times times) : m_monitors(times) {}

json Session::call(const std::shared_ptr<Link>& link, const std::string& name, const json& args)
{
    if (name == "texts")
        return texts();
    if (!link)
        throw Refusal(_u8L("This printer is not in the list any more."));
    if (name == "read")
        return read(*link, at(args, "refresh").is_boolean() && at(args, "refresh").get<bool>());
    if (name == "command")
        return command(*link, args);
    if (name == "files")
        return files(*link);
    if (name == "plate")
        return plate(*link, text(at(args, "file")), 300, Link::PICTURE_LIMIT);
    if (name == "thumb")
        return plate(*link, text(at(args, "file")), std::min(300, std::max(16, whole_arg(args, "width"))), THUMB_LIMIT);
    if (name == "films")
        return films(*link);
    if (name == "camera")
        return camera(link, text(at(args, "action")));
    throw Refusal(not_here());
}

Caps Session::caps_of(Link& link, bool refresh)
{
    if (!refresh) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Known&                k = m_known[link.key()];
        if (k.has_caps)
            return k.caps;
    }
    const Answer objects = link.request("printer.objects.list", json::object(), ASK_S);
    if (!objects.ok())
        throw Refusal(why_of(objects, link.name()));
    Caps caps;
    if (link.on_network()) {
        const Answer webcams = link.request("server.webcams.list", json::object(), ASK_S);
        caps                 = parse_caps(objects.result, webcams.result, link.address());
    } else {
        caps         = parse_caps(objects.result, json(), std::string());
        caps.camera  = Caps::Camera::None;
        caps.network = false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    Known&                      k = m_known[link.key()];
    k.caps                        = caps;
    k.has_caps                    = true;
    return caps;
}

Reading Session::reading_of(Link& link, const Caps& caps)
{
    const Answer a = link.request("printer.objects.query", { { "objects", query_objects(caps) } }, ASK_S);
    if (!a.ok())
        throw Refusal(why_of(a, link.name()));
    const json& status = at(a.result, "status");
    if (!at(status, "print_stats").is_object())
        throw Refusal(_u8L("The printer did not report its print state (is Klipper running?)."));
    // What the slicer wrote into the file, for the percent and the time left: asked once for each file, a few times
    // when that fails.
    const std::string           file = MoonrakerProgress::parse_sample(status).metadata_filename();
    MoonrakerProgress::FileMeta meta;
    bool                        ask = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Known&                      k = m_known[link.key()];
        if (k.meta_file != file) {
            k.meta_file  = file;
            k.meta_tries = 0;
            k.meta       = MoonrakerProgress::FileMeta();
        }
        meta = k.meta;
        ask  = !file.empty() && !meta.valid && k.meta_tries < 3;
        k.meta_tries += ask ? 1 : 0;
    }
    if (ask) {
        const Answer m = link.request("server.files.metadata", { { "filename", file } }, ASK_S);
        if (m.ok()) {
            meta = MoonrakerProgress::parse_metadata(m.result);
            std::lock_guard<std::mutex> lock(m_mutex);
            Known&                      k = m_known[link.key()];
            if (k.meta_file == file)
                k.meta = meta;
        }
    }
    return parse_reading(caps, status, meta);
}

json Session::read(Link& link, bool refresh)
{
    const std::string id  = link.key();
    const char*       way = link.on_network() ? "lan" : "account";
    bool              same;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        same = m_known[id].same;
    }
    std::string why;
    try {
        if (refresh || !same) {
            if (identity(link, why) != Identity::Same)
                throw Refusal(why);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_known[id].same = true;
        }
        const Caps    caps    = caps_of(link, refresh || !same);
        const Reading reading = reading_of(link, caps);
        return { { "online", true }, { "name", link.name() }, { "way", way }, { "said", state_said(reading.state) }, { "error", "" },
                 { "caps", caps_json(caps) }, { "reading", reading_json(caps, reading) } };
    } catch (const Refusal& e) {
        why = e.what();
    }
    // Asked who it is again when it is back: another printer may have its address by then.
    std::lock_guard<std::mutex> lock(m_mutex);
    m_known[id].same = false;
    return { { "online", false }, { "name", link.name() }, { "way", way }, { "said", _u8L("Offline") }, { "error", why }, { "caps", nullptr },
             { "reading", nullptr } };
}

json Session::command(Link& link, const json& args)
{
    Command           c         = command_of(args);
    const bool        confirmed = at(args, "confirmed").is_boolean() && at(args, "confirmed").get<bool>();
    const Caps        caps      = caps_of(link, false);
    const Reading     reading   = reading_of(link, caps);
    const Confirm     confirm   = gate(c, caps, reading, link.name());
    std::string       why;
    if (!confirmed) {
        if (identity(link, why) != Identity::Same)
            throw Refusal(why);
        return { { "confirm", { { "title", confirm.title }, { "lines", confirm.lines }, { "ok", confirm.ok } } } };
    }

    // One at a time: a second press while the first is on its way is refused, not queued. Pause, Resume and Stop do not
    // wait for a move or a heater.
    const bool        job = c.kind == Command::Kind::Pause || c.kind == Command::Kind::Resume || c.kind == Command::Kind::Stop;
    const std::string key = link.id() + (job ? "|job" : "|script");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        bool&                       sending = m_sending[key];
        if (sending)
            throw Refusal(_u8L("The printer is still busy with the command before this one."));
        sending = true;
    }
    struct Done
    {
        Session& s;
        const std::string& key;
        ~Done()
        {
            std::lock_guard<std::mutex> lock(s.m_mutex);
            s.m_sending[key] = false;
        }
    } done { *this, key };

    // The last thing before it is sent: this is the printer that was added.
    if (identity(link, why) != Identity::Same)
        throw Refusal(why);
    Answer a;
    switch (c.kind) {
    case Command::Kind::Pause: a = link.request("printer.print.pause", json::object(), SEND_S); break;
    case Command::Kind::Resume: a = link.request("printer.print.resume", json::object(), SEND_S); break;
    case Command::Kind::Stop: a = link.request("printer.print.cancel", json::object(), SEND_S); break;
    default:
        a = link.request("printer.gcode.script", { { "script", script_of(c, caps) } },
                         c.kind == Command::Kind::Home ? HOME_S : c.kind == Command::Kind::Tool ? TOOL_S : SEND_S);
    }
    BOOST_LOG_TRIVIAL(info) << "U1Page: command " << text(at(args, "action")) << (a.ok() ? " sent" : " not confirmed by the printer");
    if (a.kind == Answer::Kind::Silent)
        throw Refusal(_u8L("The printer did not answer in time. The command may still run: look at the printer before you send it again."));
    if (a.kind == Answer::Kind::Unsent)
        throw Refusal(_u8L("The command was not sent.") + (a.error.empty() ? std::string() : "\n" + a.error));
    if (!a.ok())
        throw Refusal(Slic3r::format(_u8L("The printer refused the command: %1%"), a.error));
    return { { "sent", text(at(args, "action")) } };
}

json Session::files(Link& link)
{
    if (!link.on_network())
        throw Refusal(needs_network());
    const Answer a = link.request("server.files.list", { { "root", "gcodes" } }, LIST_S);
    if (!a.ok())
        throw Refusal(why_of(a, link.name()));
    std::vector<PrinterStorage::FileEntry> all = PrinterStorage::parse_file_list(a.result);
    std::sort(all.begin(), all.end(), [](const auto& l, const auto& r) { return l.modified > r.modified; });
    if (all.size() > LISTED_FILES)
        all.resize(LISTED_FILES);
    json out = json::array();
    for (const PrinterStorage::FileEntry& f : all)
        out.push_back({ { "name", f.path }, { "size", f.size }, { "modified", f.modified } });
    return { { "files", out } };
}

json Session::plate(Link& link, const std::string& file, int width, size_t limit)
{
    const json none = { { "picture", nullptr } };
    if (!link.on_network() || !PrinterStorage::valid_path(file))
        return none;
    const Answer a = link.request("server.files.metadata", { { "filename", file } }, ASK_S);
    if (a.kind == Answer::Kind::Silent)
        throw Refusal(why_of(a, link.name())); // not known, which is not "has none"
    if (!a.ok())
        return none;
    const PrinterStorage::FileMetadata meta = PrinterStorage::parse_metadata(a.result, file);
    const PrinterStorage::Thumbnail*   best = PrinterStorage::pick_thumbnail(meta.thumbnails, width);
    if (best == nullptr)
        return none;
    std::string       error;
    const std::string bytes   = link.picture("server/files/gcodes/" + best->path, error, limit);
    if (bytes.empty())
        throw Refusal(error);
    const std::string picture = bytes.size() > limit ? std::string() : picture_data(bytes);
    return picture.empty() ? none : json { { "picture", picture } };
}

json Session::films(Link& link)
{
    const std::string address = link.address();
    if (!link.on_network())
        throw Refusal(needs_network());
    if (address.empty())
        throw Refusal(not_here());
    constexpr int ROWS = 20, PAGES = 10;
    json          out = json::array();
    for (int page = 1; page <= PAGES; ++page) {
        const Answer a = link.request("camera.get_timelapse_instance", { { "page_index", page }, { "page_rows", ROWS }, { "thumbnail_direct", true } }, LIST_S);
        if (a.kind == Answer::Kind::NoMethod)
            throw Refusal(_u8L("This printer's firmware does not offer its time-lapses on the local network."));
        if (!a.ok())
            throw Refusal(why_of(a, link.name()));
        const json& some = at(a.result, "instances");
        if (!some.is_array() && page == 1 && text(at(a.result, "state")) != "success")
            throw Refusal(_u8L("The printer did not list its time-lapses."));
        if (!some.is_array() || some.empty())
            break;
        for (const json& one : some) {
            const std::string path = text(at(one, "video_local_url_suffix"));
            if (!printer_path(path))
                continue;
            std::string name = text(at(one, "gcode_name"));
            if (name.empty())
                name = path.substr(path.rfind('/') + 1);
            // The picture as data: a JPEG or PNG, by how its base64 begins, and nothing but base64.
            std::string       data = text(at(one, "thumbnail_base64"));
            const size_t      head = data.rfind("base64,");
            data                   = head == std::string::npos ? data : data.substr(head + 7);
            const char* kind       = starts(data, "/9j/") ? "image/jpeg" : starts(data, "iVBORw0KGgo") ? "image/png" : nullptr;
            const bool  plain      = std::all_of(data.begin(), data.end(), [](unsigned char c) { return std::isalnum(c) || c == '+' || c == '/' || c == '='; });
            out.push_back({ { "name", name },
                            { "time", number(at(one, "unix_timestamp_s")) },
                            { "size", number(at(one, "video_file_size")) },
                            { "length", text(at(one, "video_duration")) },
                            { "picture", kind != nullptr && plain ? json(std::string("data:") + kind + ";base64," + data) : json() },
                            { "url", address + "/server/" + PrinterStorage::encode_path(path.substr(1)) } });
        }
        if (page * ROWS >= number(at(a.result, "total_count")))
            break;
    }
    std::stable_sort(out.begin(), out.end(), [](const json& l, const json& r) { return l["time"].get<double>() > r["time"].get<double>(); });
    return { { "files", out } };
}

json Session::camera(const std::shared_ptr<Link>& link, const std::string& action)
{
    if (!link->on_network())
        throw Refusal(needs_network());
    if (action == "start")
        return m_monitors.start(link);
    if (action == "frame")
        return m_monitors.frame(*link);
    if (action == "stop") {
        m_monitors.stop(*link);
        return json::object();
    }
    // A page of the printer's own: the frame it is shown in says nothing when it does not answer.
    if (action == "check") {
        const Answer a = link->request("server.webcams.list", json::object(), ASK_S);
        if (!a.ok())
            throw Refusal(why_of(a, link->name()));
        return json::object();
    }
    throw Refusal(not_here());
}

} // namespace U1Page
} // namespace GUI
} // namespace Slic3r
