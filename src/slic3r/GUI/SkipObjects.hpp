#ifndef slic3r_GUI_SkipObjects_hpp_
#define slic3r_GUI_SkipObjects_hpp_

// Skipping objects in a running print from the companion app (skip objects v1, P0: Moonraker
// printers). The contract is ~/edgebuild-mac/handoff/skip_objects_v1_contract.md; its fixtures are
// copied into tests/slic3rutils/skip_objects_v1/ and pinned by skip_objects_tests.cpp.
//
//   * GET /api/printers: each row gains `skip_objects` ({available, total, skipped} or
//     {available false, reason, message});
//   * GET /api/printers/{id}/objects: the objects of the running print, with outlines, from
//     Klipper's `exclude_object` status;
//   * POST /api/printers/{id}/control action=skip_objects&ids=A,B&confirm=1[&dry_run=1]: one
//     /printer/gcode/script with an EXCLUDE_OBJECT NAME=<id> line per object.
//
// This file is the part that needs neither wx, the device lists nor the network, so it is unit
// tested on its own: parsing the Moonraker status, the display names, every check the skip makes,
// the script and the JSON. RemoteControl is the glue that finds the printer, reads it and sends.
//
// Where the ids come from: GCode.cpp's get_instance_name labels every instance
// "<object>_id_<n>_copy_<m>" (EXCLUDE_OBJECT_DEFINE NAME=..., with "Exclude objects" on for Klipper),
// and Klipper upper-cases the name, so the printer reports "<OBJECT>_ID_<N>_COPY_<M>".

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace SkipObjects {

// What the /pair feature list carries for this feature.
constexpr const char* PAIR_FEATURE = "printer_skip_objects";

// The objects a /printer/objects/query adds for this feature (after "print_stats&").
std::string moonraker_query();

// ---- the printer's answer ------------------------------------------------------------------------

struct Point
{
    double x { 0 }, y { 0 };
};

struct Object
{
    std::string        id;                   // the printer's own name, as Klipper reports it
    bool               has_center { false };
    Point              center;
    std::vector<Point> polygon;              // empty when the print was sliced without outlines
};

struct State
{
    // The answer carried Klipper's exclude_object status (the module is configured). False for a
    // printer without it: Klipper leaves the object out of the answer or answers it empty.
    bool                     supported { false };
    std::vector<Object>      objects;        // the printer's order
    std::vector<std::string> excluded;       // excluded_objects
    std::string              current;        // current_object ("" = none)

    bool is_excluded(const std::string& id) const; // case-insensitive, as every id comparison here
    int  skipped_count() const;                    // objects of the list that are excluded
};

// `status` is result.status of a /printer/objects/query answer.
State parse_status(const nlohmann::json& status);

// The bed, top-down: toolhead.axis_minimum / axis_maximum in x and y.
struct Bed
{
    bool  known { false };
    Point min, max;
};
Bed            parse_bed(const nlohmann::json& status);
// The bounds of a bed shape (the printer preset's printable_area), for a printer that reports no
// axis limits. Unknown for fewer than three points or no area.
Bed            bed_from_shape(const std::vector<Point>& shape);
// {"min": [x, y], "max": [x, y]}, or null.
nlohmann::json bed_json(const Bed& bed);

// The print_stats states in which objects can be skipped: printing and paused.
bool is_printing_state(const std::string& state);

// ---- display names ---------------------------------------------------------------------------------

// "<base>_ID_<n>_COPY_<m>" at the end of `id` (case-insensitive). False when it does not end that way
// or the base is empty.
bool                     parse_label(const std::string& id, std::string& base, long long& object_id, long long& copy);
// "BENCHY_3DBENCHY" -> "Benchy 3dbenchy": `_` to spaces (runs collapsed, ends trimmed), and each word
// title-cased (first letter upper, the rest lower; bytes outside ASCII are left as they are).
std::string              title_words(const std::string& base);
// One name per id, same order. The base, title-cased; the second and later copies of one object
// (same base and same _ID_<n>), in copy order, get " (2)", " (3)", ...; an id that does not parse is
// its own name.
std::vector<std::string> display_names(const std::vector<std::string>& ids);

// ---- answers ----------------------------------------------------------------------------------------

// The hub's wording: the app shows `message` as is.
namespace Msg {
constexpr const char* NOT_PRINTING   = "Nothing is printing.";
constexpr const char* LABELS_OFF     = "This print was sliced without object labels, so its objects can't be skipped. "
                                       "Turn on \"Exclude objects\" (Klipper) or \"Label objects\" when slicing.";
constexpr const char* NOT_YET        = "Skipping objects on Bambu printers comes in a later update.";
constexpr const char* NO_MODULE      = "This printer can't skip objects: its Klipper configuration has no [exclude_object] section.";
constexpr const char* NOT_KLIPPER    = "Skipping objects works on Klipper (Moonraker) printers only.";
constexpr const char* NOT_ON_LAN     = "Skipping objects needs the printer on the local network.";
constexpr const char* LOGIN_REQUIRED = "This printer requires a login for its LAN API, so its objects can't be skipped from here.";
constexpr const char* OFFLINE        = "The printer is offline.";
constexpr const char* READ_ONLY      = "Objects can't be skipped on this printer from here.";
constexpr const char* NO_IDS         = "Pick at least one object to skip.";
constexpr const char* BAD_ID         = "That isn't an object id this printer reported.";
constexpr const char* CONFIRM        = "Skipping objects can't be undone, so the request needs confirm=1.";
constexpr const char* WOULD_SKIP_ALL = "That would skip every object left. Use Stop instead.";
} // namespace Msg

// A refusal: the HTTP status, the code (`error`) and the message. status 0 = no refusal.
struct Refusal
{
    int         status { 0 };
    std::string code;
    std::string message;
    bool        refused() const { return status != 0; }
};
Refusal        refuse(int status, const std::string& code, const std::string& message);
// {"error": code, "code": status, "message": message}
nlohmann::json error_json(const Refusal& r);

// The row field of GET /api/printers.
nlohmann::json available_json(int total, int skipped);
nlohmann::json unavailable_json(const std::string& reason, const std::string& message);
// A Moonraker printer that answered: not_printing, unsupported (no exclude_object), labels_off
// (printing with no objects), else available with the counts.
nlohmann::json row_json(const std::string& state, const State& s);

// A print-host device of any printer model's list (`ph:<id>`) is read-only here, as it is for pause /
// resume / stop and the settings verbs: its row is unsupported (Msg::READ_ONLY), and GET /objects and
// action=skip_objects answer 501 unsupported. sm:<id>, host and connect can skip objects.
bool           read_only_target(const std::string& printer_id);
// 501 unsupported for a read-only target, else no refusal.
Refusal        target_refusal(const std::string& printer_id);
// The row field for a Moonraker print host that answered: read-only for ph:<id>, else row_json.
nlohmann::json host_row_json(const std::string& printer_id, const std::string& state, const State& s);

// ---- GET /api/printers/{id}/objects -----------------------------------------------------------------

// Whether the route answers 200 for this reading: 501 unsupported without the module, 409 labels_off
// while printing with no objects. Not printing is a 200 with can_skip false.
Refusal        objects_refusal(const std::string& state, const State& s);
// The 200 body. `printer` is {id, name, kind}.
nlohmann::json objects_json(const nlohmann::json& printer, const std::string& state, const State& s, const Bed& bed);

// The instance API path after "/api": "/printers/{id}/objects". `printer` is the id segment as it
// arrived, still percent-encoded. False for every other path.
bool match_route(const std::string& path, std::string& printer);

// ---- POST .../control action=skip_objects ----------------------------------------------------------

// An id as a request may carry it. The contract's pattern is [A-Za-z0-9_]+, but an object's label
// keeps what GCode.cpp's sanitize_instance_name leaves of its name, and an object loaded from
// "3DBenchy.stl" is labelled 3DBENCHY.STL_ID_0_COPY_0 - so this admits any 1..255 bytes without
// whitespace, control characters or the G-code comment starters ';' and '#'. What reaches the
// printer is in any case only a name the printer itself listed (check_against).
bool                     valid_id(const std::string& id);
// The comma-separated list, split and trimmed; empty pieces kept (so "A,,B" fails valid_id).
std::vector<std::string> split_ids(const std::string& csv);
// The checks that need no printer: 400 bad_ids (no ids, too many, or one that fails valid_id) and
// 400 confirm. `ids` receives the ids, duplicates (case-insensitive) dropped.
Refusal                  check_form(const std::string& ids_csv, bool confirm, std::vector<std::string>& ids);
// The checks against a fresh reading, in this order: 501 unsupported, 409 not_printing,
// 409 labels_off, 409 unknown_object, 409 already_skipped, 400 would_skip_all. `out` receives the
// ids in the printer's own spelling, request order.
Refusal                  check_against(const std::vector<std::string>& ids, const std::string& state, const State& s,
                                       std::vector<std::string>& out);
// The G-code: "EXCLUDE_OBJECT NAME=<id>" per id, joined by "\n".
std::string              script(const std::vector<std::string>& ids);

}}} // namespace Slic3r::GUI::SkipObjects

#endif // slic3r_GUI_SkipObjects_hpp_
