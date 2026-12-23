#ifndef slic3r_GUI_SkipObjectsDesk_hpp_
#define slic3r_GUI_SkipObjectsDesk_hpp_

// Skip objects P3: the desktop's Skip objects window and the Device tab's buttons (SkipObjectsDialog).
// This is the part that needs no wx: reading the answers of the calls the window shares with the phone
// (RemoteControl::objects, the control route, a row's skip_objects), the drawing's geometry, the hit
// test, the selection rules and which hub id the Device tab's printer goes by. The window only draws
// and clicks; every rule a person could notice is here and unit tested ([SkipObjects]).
//
// The model is the app's skip screen (skip_objects_v1_contract.md section 5): the bed from above with
// each object's outline (a dot when it has none), skipped objects crossed out and not selectable, the
// object printing now highlighted, a list beside the drawing, "Skip N objects?" to confirm, and every
// object left refused before anything is sent.

#include "SkipObjects.hpp"

#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Desk {

// The contract's fallback when an answer carries no message of its own.
constexpr const char* FALLBACK_MESSAGE = "Skipping objects isn't available for this print.";
// A send the route refused without saying why.
constexpr const char* REFUSED_MESSAGE  = "The printer didn't accept the command.";
// The radius of the nearest-centre hit test, in bed millimetres.
constexpr double      HIT_RADIUS_MM    = 8.0;

// ---- the list (GET /api/printers/{id}/objects, through RemoteControl::objects) -------------------------

struct Item
{
    std::string        id;           // the printer's own name: what a skip sends back
    std::string        name;         // the display name
    bool               has_center { false };
    Point              center;
    std::vector<Point> polygon;      // empty when the print has no outlines
    bool               skipped { false };
    bool               current { false };
};

struct View
{
    int               status { 0 };  // the route's status; 0 = the answer could not be read
    std::string       error;         // the refusal's code when status is not 200
    std::string       message;       // the refusal's message, or (200) why nothing can be skipped
    std::string       printer_id, printer_name, kind, source;
    bool              printing { false };
    bool              can_skip { false };
    std::string       reason;        // 200 with can_skip false: not_printing
    Bed               bed;
    std::vector<Item> items;

    bool ok() const { return status == 200; }
    int  left() const;               // objects not skipped
    int  skipped() const;
    int  find(const std::string& id) const; // index, -1 when absent
};
// The route's answer. Anything that doesn't parse is status 0 with FALLBACK_MESSAGE; a refusal keeps
// its code and message (FALLBACK_MESSAGE when it has none).
View parse_view(int status, const std::string& body);

// ---- geometry ---------------------------------------------------------------------------------------------

// What the drawing shows, in bed millimetres: the bed when known, else the objects' outlines and
// centres plus `margin_mm` all round. Unknown when there is nothing to place.
Bed   drawing_extent(const View& v, double margin_mm = 10.0);
// Even-odd point in polygon; false for fewer than three points.
bool  point_in_polygon(const std::vector<Point>& polygon, const Point& p);
// The centre a dot and the nearest-centre test use: the object's centre, else its outline's bounds'.
bool  item_center(const Item& item, Point& out);
// The polygon's area (mm^2, whichever way it winds); 0 for fewer than three points.
double polygon_area(const std::vector<Point>& polygon);
// The object under a point of the bed: the one whose outline holds it (a selectable one before a
// skipped one, then the smallest), else the nearest centre within `radius_mm` (selectable first).
// -1: none.
int   hit_test(const View& v, const Point& mm, double radius_mm = HIT_RADIUS_MM);

// Bed millimetres (y up, the front of the bed at the bottom) to the drawing's pixels (y down), fitted
// and centred in a width x height area with `margin_px` all round, the aspect kept.
struct Transform
{
    bool   valid { false };
    double scale { 1 };     // pixels per mm
    double ox { 0 }, oy { 0 };
    Bed    extent;
    void  to_px(const Point& mm, double& x, double& y) const;
    Point to_mm(double x, double y) const;
};
Transform fit(const Bed& extent, double width_px, double height_px, double margin_px);

// ---- selection ---------------------------------------------------------------------------------------------

// The ids picked, as the view spells them.
using Selection = std::set<std::string>;

// An object can be picked while the print can skip objects and it is not skipped yet.
bool selectable(const View& v, int index);
// Picks or drops the object. False (and nothing changes) for one that can't be picked.
bool toggle(Selection& sel, const View& v, int index);
// After a refresh: drops the ids the printer no longer lists, or now lists as skipped.
void keep_valid(Selection& sel, const View& v);
// Whether the Skip button may send: Nothing picked, CannotSkip (not printing, a refusal), WouldSkipAll
// (every object left: that is Stop, refused before sending with the hub's own wording).
enum class Pick { Ok, Nothing, CannotSkip, WouldSkipAll };
Pick check(const Selection& sel, const View& v);
// The picked ids in the printer's order, as the skip sends them.
std::vector<std::string> ordered(const Selection& sel, const View& v);

// ---- the Device tab's button -------------------------------------------------------------------------------

// A row's skip_objects ({available, total, skipped} or {available false, reason, message}) as the
// button shows it: enabled when available, else disabled with the row's message as its tooltip.
struct ButtonState
{
    bool        known { false };  // a row was read
    std::string target;           // the hub id it was read for (what the window then opens)
    bool        enable { false };
    std::string reason, message;
    int         total { 0 }, skipped { 0 };
};
ButtonState button_state(const nlohmann::json& row);

// When a button asks again: the thing it is about changed (`key`), or `period_ms` went by.
struct Throttle
{
    std::string key;
    long long   at { -1 };
    bool        due(const std::string& k, long long now_ms, long long period_ms) const;
    void        mark(const std::string& k, long long now_ms);
};
// What a Bambu row depends on: the printer, its state and connection, the job it names, and s_obj.
std::string push_key(const Bambu::Push& p);

// ---- the skip (the control route, through RemoteAccess::monitor_skip_objects) ------------------------------

struct SendAnswer
{
    bool        ok { false };
    int         job { 0 };
    bool        dry_run { false };
    std::string code, message; // a refusal's
};
SendAnswer parse_send(int status, const std::string& body);

// GET /api/jobs/{id} (RemoteAccess::monitor_job) while the window follows the skip like a pause.
struct JobAnswer
{
    bool        finished { false };
    bool        ok { false };
    std::string message; // the job's error when it failed
};
JobAnswer parse_job(int status, const std::string& body);

// ---- which hub id the Device tab's printer goes by -----------------------------------------------------------

// A print-host Device tab: the device picked carries the preset's own address -> "host" (the preset's
// print host); another device -> "ph:<id>" (read-only here, as for the phone); no device -> "host".
// Addresses as PrintHostDevices::normalize_address gives them.
std::string printhost_target(const std::string& preset_address, const std::string& picked_id, const std::string& picked_address);
// The Snapmaker U1 page (the Device tab's connect): "connect" when the PC reaches it on the LAN, else
// the LAN list's "sm:<sn>" of the printer the Device tab connected when the list has it, else "connect"
// (whose refusal then says why).
std::string snapmaker_target(bool connect_on_lan, const std::string& lan_id);

}}}} // namespace Slic3r::GUI::SkipObjects::Desk

#endif // slic3r_GUI_SkipObjectsDesk_hpp_
