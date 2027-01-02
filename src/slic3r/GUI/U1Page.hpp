#pragma once

// What stands behind the Snapmaker U1's Device page (resources/web/orca/u1.html): what the printer has and shows, the
// commands the page may give it, its files, its camera and its time-lapses.
//
// Ported from our own Rust app (aceRage/EdgeSlicerRS, AGPL-3.0: crates/edge-devices/src/device/{mod,klipper,
// u1_filament,u1_camera,u1_timelapse}.rs). No window and no address here: the printer is behind Link, which passes
// one Moonraker call on. U1LanLink.hpp is the one for a printer reached by its IP address, U1AccountLink.hpp the one
// through the Snapmaker account; which of them a call takes is U1DeviceTab.hpp's to say.
//
// The page's calls (Session::call), all answered off the GUI thread:
//   texts                                  the page's words in the app's language, { "English": "translated" }
//   read    { refresh }                    { online, name, way: "lan" | "account", said, error, caps, reading }
//   command { action, ..., confirmed }     { confirm: { title, lines, ok } } without `confirmed`, { sent } with it
//   files                                  { files: [{ name, size, modified }] }, newest first
//   plate   { file }                       { picture: data URL | null }
//   thumb   { file, width }                the same, for a row of the file list: the smallest one of that width
//   films                                  { files: [{ name, time, size, length, picture, url }] }
//   camera  { action: start|frame|stop|check }
// Whatever cannot be done is a Refusal, whose text is for the person.
//
// Safety: a command is checked against a reading taken for it, the printer must say it is the one that was added (its
// serial number) immediately before anything is sent, and it is sent once: never again by itself and never later.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/Utils/MoonrakerProgress.hpp"

namespace Slic3r {
namespace GUI {
namespace U1Page {

using json = nlohmann::json;

// Why something was not done, in the app's language.
struct Refusal : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct Answer
{
    enum class Kind {
        Ok,
        Silent,   // no answer, or none in time
        Unsent,   // nothing left this computer: there is no way to the printer now
        Refused,  // the printer answered with an error
        NoMethod, // it does not know the call
    };
    Kind        kind { Kind::Silent };
    json        result;
    std::string error;
    bool        ok() const { return kind == Kind::Ok; }

    static Answer good(json result) { return { Kind::Ok, std::move(result), {} }; }
    static Answer bad(Kind kind, std::string why) { return { kind, json(), std::move(why) }; }
};

// The way to one printer. Any thread, several at a time.
class Link
{
public:
    virtual ~Link() = default;
    // The printer's id in the app's lists ("sm:<serial>"): what is remembered about it goes by this.
    virtual std::string id() const = 0;
    virtual std::string name() const = 0;
    // The serial number the printer must report. Empty: unknown, and no command is sent.
    virtual std::string serial() const = 0;
    // "http://<host>[:port]" where the page may load from the printer itself (a webcam's stream, a time-lapse), else
    // empty: the page then does not offer those.
    virtual std::string address() const = 0;
    // False for a way that leads past the local network and takes the plain calls only: no camera, no files.
    virtual bool on_network() const { return true; }
    // What is remembered about the printer itself goes by this: each way learns it for itself.
    virtual std::string key() const { return id(); }
    // One Moonraker call by its JSON-RPC name ("printer.objects.query") and parameters, sent once.
    virtual Answer request(const std::string& method, const json& params, int timeout_s) = 0;
    // A picture the printer serves, by its path ("server/files/gcodes/.thumbs/a.png"). Empty on failure, with `error`; one
    // over `limit` bytes is a failure.
    virtual std::string picture(const std::string& path, std::string& error, size_t limit = PICTURE_LIMIT) = 0;
    static constexpr size_t PICTURE_LIMIT = 8 * 1024 * 1024;
};

// Whether the printer that answers is the one `serial` names.
enum class Identity {
    Same,
    Other,
    Unknown, // it answers, but gives no serial number, or none is known to compare with
    Silent,
};
// Through the account the serial number is part of every question's address, so a printer that does not name its own there
// counts as the right one; one that names another does not.
Identity identity(Link& link, std::string& why, int timeout_s = 5);

// ---- what it has ----

struct Heater { std::string id, label; int max { 0 }; };
struct Fan { std::string id, label; };

struct Caps
{
    enum class Camera { None, Frames, Stream, Page };
    std::vector<Heater> heaters; // the toolheads in order, then the bed
    std::vector<Fan>    fans;
    std::string         light;   // the led object, empty: none
    int                 tools { 0 };
    bool                slots { false };     // print_task_config: what the toolheads hold
    bool                timelapse { false };
    bool                network { true };    // Link::on_network()
    Camera              camera { Camera::None };
    std::string         camera_url;          // Stream, Page
};

constexpr int BED_MAX = 100, TOOLHEAD_MAX = 300, SPEED_MIN = 50, SPEED_MAX = 150;

// From printer.objects.list and server.webcams.list (null when that did not answer).
Caps parse_caps(const json& objects, const json& webcams, const std::string& address);
json caps_json(const Caps& caps);

// ---- what it shows ----

struct Slot
{
    std::string name;            // "T1"
    std::string type, color, detail; // "PLA", "#RRGGBB", "Snapmaker Matte"
    bool        loaded { false };
    bool        active { false }; // printing with it
    bool        held { false };   // picked up
    bool        edit { false };   // the printer lets what it holds be set
};

struct Reading
{
    std::string state { "idle" }; // idle | preparing | printing | paused | finished | cancelled | error
    std::string file, message;
    int         percent { -1 };   // -1: none
    int         left_s { 0 };
    int         layer { 0 }, total_layers { 0 };
    std::map<std::string, std::pair<double, double>> heaters; // id -> now, target
    std::map<std::string, int>                       fans;    // id -> percent
    int         speed { -1 };     // percent, -1: not said
    int         light { -1 };     // 0, 1, -1: not said
    bool        homed_known { false };
    std::string homed;            // "xyz"
    std::string extruder;         // the toolhead in use ("extruder1")
    std::vector<Slot> slots;

    bool on_job() const { return state == "printing" || state == "paused" || state == "preparing"; }
    bool moving() const { return state == "printing" || state == "preparing"; }
};

// The objects one reading asks for (printer.objects.query's "objects").
json    query_objects(const Caps& caps);
Reading parse_reading(const Caps& caps, const json& status, const MoonrakerProgress::FileMeta& meta);
json    reading_json(const Caps& caps, const Reading& reading);
std::string state_said(const std::string& state);
// "1h5m", "2d3h0m"; empty for none.
std::string time_left(int seconds);

// ---- what it is told ----

struct Command
{
    enum class Kind { Pause, Resume, Stop, Temperature, Fan, Speed, Light, Jog, Home, Tool, Filament, Extrude };
    Kind        kind { Kind::Pause };
    std::string target;         // Temperature, Fan: the id; Jog: "X", "Y", "Z"
    int         value { 0 };    // °C, %, 0 / 1, or for Jog and Extrude tenths of a millimetre
    int         index { 0 };    // Tool, Filament: the toolhead from 0
    bool        flag { false }; // Home: X and Y alone; Tool: put it back
    std::string vendor, type, sub, color; // Filament; color "RRGGBB"
};

struct Confirm
{
    std::string              title;
    std::vector<std::string> lines;
    std::string              ok;
};

// From the page's arguments. Throws Refusal for anything the page does not send.
Command command_of(const json& args);
// Whether `command` may be sent to a printer that shows `reading`, and the question to ask first; throws Refusal when it
// may not. A target past a limit is brought to it (the command is changed).
Confirm gate(Command& command, const Caps& caps, const Reading& reading, const std::string& printer);
// The G-code of a command; empty for Pause, Resume and Stop, which are calls of their own.
std::string script_of(const Command& command, const Caps& caps);
// The filaments "Edit Filament" offers: [{ vendor, type, sub, name }].
json filament_list();

// The page's words: { "English": "translated" }.
json texts();

// ---- the camera of a U1 with its own firmware ----
//
// The printer keeps one picture up to date after camera.start_monitor, which is fetched again and again. Nothing is left
// running: a monitor whose pictures nobody asked for is stopped, and all of them at the app's end (stop_all).
class Monitors
{
public:
    struct Times
    {
        std::chrono::milliseconds unseen { 10000 };   // nobody asked for a picture this long: stopped
        std::chrono::milliseconds renew { 240000 };   // asked for again before the printer ends it
        std::chrono::milliseconds retry { 15000 };    // after a renewal that failed
        std::chrono::milliseconds patience { 6000 };  // no picture this long: the camera does not answer
        std::chrono::milliseconds still { 20000 };    // the same picture this long: it is not live
    };
    Monitors();
    explicit Monitors(Times times);

    json start(std::shared_ptr<Link> link); // { pace }, in ms
    json frame(Link& link);                 // { seq, picture }; picture null while there is no newer one
    void stop(Link& link);
    void stop_all();
    size_t running() const;

private:
    struct State;
    std::shared_ptr<State> m;
};

// ---- the page's messages ----
//
// "u1_call:" and { "n": "<token>", "id": "<the printer>", "call": "...", "args": {...} }; `n` comes back with the answer.
struct Ask
{
    std::string n, id, call;
    json        args;
};
bool parse_message(const std::string& message, Ask& out);

// Everything the page asks, for any number of printers. Any thread.
class Session
{
public:
    Session();
    explicit Session(Monitors::Times times);
    // Throws Refusal.
    json call(const std::shared_ptr<Link>& link, const std::string& name, const json& args);
    // The app's end: no camera left running.
    void stop_all() { m_monitors.stop_all(); }
    Monitors& monitors() { return m_monitors; }

private:
    struct Known
    {
        bool same { false };     // the printer has said it is the one that was added
        bool has_caps { false };
        Caps caps;
        std::string                 meta_file;
        int                         meta_tries { 0 };
        MoonrakerProgress::FileMeta meta;
    };
    json    read(Link& link, bool refresh);
    json    command(Link& link, const json& args);
    json    files(Link& link);
    json    plate(Link& link, const std::string& file, int width, size_t limit);
    json    films(Link& link);
    json    camera(const std::shared_ptr<Link>& link, const std::string& action);
    Caps    caps_of(Link& link, bool refresh);
    Reading reading_of(Link& link, const Caps& caps);

    std::mutex                   m_mutex;
    std::map<std::string, Known> m_known;
    std::map<std::string, bool>  m_sending; // printer id and kind of command on its way
    Monitors                     m_monitors;
};

} // namespace U1Page
} // namespace GUI
} // namespace Slic3r
