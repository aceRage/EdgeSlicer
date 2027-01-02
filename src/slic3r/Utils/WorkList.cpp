#include "WorkList.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace Slic3r {
namespace WorkList {

using json = nlohmann::json;

// ---- small JSON readers that never throw ------------------------------------------------------------

static std::string str_of(const json& j, const char* key, const std::string& def = std::string())
{
    if (!j.is_object()) return def;
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : def;
}

static bool bool_of(const json& j, const char* key, bool def)
{
    if (!j.is_object()) return def;
    auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : def;
}

static long long int_of(const json& j, const char* key, long long def)
{
    if (!j.is_object()) return def;
    auto it = j.find(key);
    if (it == j.end()) return def;
    if (it->is_number_integer()) return it->get<long long>();
    if (it->is_number_float()) {
        const double d = it->get<double>();
        if (std::isfinite(d) && d > -9.0e18 && d < 9.0e18) return (long long) d;
    }
    return def;
}

static double num_of(const json& j, const char* key, double def)
{
    if (!j.is_object()) return def;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return def;
    const double d = it->get<double>();
    return std::isfinite(d) ? d : def;
}

static std::string lower(std::string s)
{
    for (char& c : s) c = (char) std::tolower((unsigned char) c);
    return s;
}

static std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char) s[b])) ++b;
    while (e > b && std::isspace((unsigned char) s[e - 1])) --e;
    return s.substr(b, e - b);
}

// ---- states -------------------------------------------------------------------------------------------

static const std::pair<State, const char*> STATE_NAMES[] = {
    { State::Queued, "queued" },       { State::Blocked, "blocked" },     { State::Ready, "ready" },
    { State::Sending, "sending" },     { State::Printing, "printing" },   { State::Done, "done" },
    { State::Failed, "failed" },       { State::Cancelled, "cancelled" }, { State::HandedOff, "handed_off" },
    { State::Unknown, "unknown" },
};

const char* state_name(State s)
{
    for (const auto& p : STATE_NAMES)
        if (p.first == s) return p.second;
    return "unknown";
}

State state_from_name(const std::string& name)
{
    for (const auto& p : STATE_NAMES)
        if (name == p.second) return p.first;
    return State::Unknown;
}

bool is_terminal(State s) { return s == State::Done || s == State::Failed || s == State::Cancelled || s == State::HandedOff; }
bool is_open(State s) { return s != State::Done && s != State::HandedOff; }
bool is_waiting(State s) { return s == State::Queued || s == State::Blocked || s == State::Ready; }
bool keeps_payload(State s) { return s != State::Done && s != State::HandedOff; }

bool can_transition(State from, State to)
{
    switch (from) {
    case State::Queued:
    case State::Blocked:
    case State::Ready:
        return is_waiting(to) || to == State::Sending || to == State::Cancelled || to == State::HandedOff;
    case State::Sending: return to == State::Printing || to == State::Failed || to == State::Unknown;
    case State::Printing: return to == State::Done || to == State::Failed || to == State::Cancelled;
    case State::Failed:
    case State::Cancelled: return to == State::Queued;
    case State::Unknown: return to == State::Queued || to == State::Done;
    case State::Done:
    case State::HandedOff: return false;
    }
    return false;
}

// ---- block reasons ------------------------------------------------------------------------------------

static const std::pair<Block, const char*> BLOCK_NAMES[] = {
    { Block::None, "" },
    { Block::PrinterBusy, "printer_busy" },
    { Block::PrinterOffline, "printer_offline" },
    { Block::StatusUnknown, "status_unknown" },
    { Block::PlateNotCleared, "plate_not_cleared" },
    { Block::FilamentMismatch, "filament_mismatch" },
    { Block::FilamentNotChecked, "filament_not_checked" },
    { Block::NozzleMismatch, "nozzle_mismatch" },
    { Block::ModelMismatch, "model_mismatch" },
    { Block::NotBefore, "not_before" },
    { Block::NoPrinterOfModel, "no_printer_of_model" },
    { Block::NeedsSlicer, "needs_slicer" },
    { Block::ManualOnly, "manual_only" },
    { Block::LanePaused, "lane_paused" },
    { Block::NeedsAttention, "needs_attention" },
    { Block::WorkListPaused, "worklist_paused" },
    { Block::OnHold, "on_hold" },
    { Block::QuietHours, "quiet_hours" },
    { Block::AutoStartOff, "auto_start_off" },
    { Block::ManualStart, "manual_start" },
    { Block::DispatchBusy, "dispatch_busy" },
    { Block::Stagger, "stagger" },
    { Block::Cooldown, "cooldown" },
    { Block::NozzleNotChecked, "nozzle_not_checked" },
    { Block::NotSelected, "not_selected" },
    { Block::CloudRoute, "cloud_route" },
};

const char* block_name(Block b)
{
    for (const auto& p : BLOCK_NAMES)
        if (p.first == b) return p.second;
    return "needs_attention";
}

Block block_from_name(const std::string& name)
{
    for (const auto& p : BLOCK_NAMES)
        if (name == p.second) return p.first;
    return Block::NeedsAttention;
}

bool block_passable(Block b)
{
    return b == Block::FilamentMismatch || b == Block::FilamentNotChecked || b == Block::NozzleMismatch || b == Block::NozzleNotChecked ||
           b == Block::NotBefore;
}

// ---- printers -----------------------------------------------------------------------------------------

std::string normalise_state(const std::string& word)
{
    const std::string w = lower(trim(word));
    if (w == "printing" || w == "running") return "printing";
    if (w == "paused" || w == "pause" || w == "pausing") return "paused";
    if (w == "prepare" || w == "preparing" || w == "slicing" || w == "starting") return "preparing";
    if (w == "finish" || w == "finished" || w == "complete" || w == "completed") return "finished";
    if (w == "failed" || w == "error") return "failed";
    if (w == "cancelled" || w == "canceled") return "cancelled";
    if (w == "idle" || w == "standby" || w == "ready" || w == "operational") return "idle";
    return std::string(); // unknown, offline, "" and anything a printer invents later
}

bool state_busy(const std::string& s) { return s == "preparing" || s == "printing" || s == "paused"; }

Printer printer_from_row(const json& row, Time now)
{
    Printer p;
    if (!row.is_object()) return p;
    p.id        = str_of(row, "id");
    p.kind      = str_of(row, "kind");
    p.host_type = lower(str_of(row, "host_type"));
    p.model     = str_of(row, "model_key");
    if (p.model.empty()) p.model = str_of(row, "model");
    p.online    = bool_of(row, "online", false);
    const std::string word = row.contains("print_status") && row["print_status"].is_string() ? str_of(row, "print_status")
                                                                                              : str_of(row, "status");
    p.state       = normalise_state(word);
    p.state_since = int_of(row, "state_since", 0);
    p.job         = str_of(row, "job");
    if (p.job.empty()) p.job = str_of(row, "task");
    p.job_id = str_of(row, "job_id");
    if (row.contains("print_error") && row["print_error"].is_object()) p.has_error = true;
    if (row.contains("error_code") && row["error_code"].is_string() && !row["error_code"].get<std::string>().empty()) p.has_error = true;

    // Watched: the row says so (PR 2 puts it on every row). A row that does not say is not watched.
    p.watched   = bool_of(row, "watched", false);
    p.status_at = int_of(row, "status_at", 0);
    p.cloud_route = p.kind == "snapmaker" && str_of(row, "route") == "cloud";
    if (p.kind == "bambu") {
        // Only the printer's own push is a fact; the cloud list is a status word and nothing more.
        if (str_of(row, "status_source") != "report") p.watched = false;
        if (p.status_at == 0) {
            const double age = num_of(row, "report_age_s", -1);
            if (age >= 0 && now > 0) p.status_at = now - (Time) std::ceil(age);
        }
        const bool lan_mode = bool_of(row, "lan_mode", false);
        const bool code     = bool_of(row, "access_code_set", false);
        const bool sdcard   = bool_of(row, "sdcard", false);
        p.bambu_lan_route   = lan_mode || (code && sdcard);
        // PR 8b. Absent = false / unknown: a row that does not say is not a case that starts by itself.
        p.bambu_lan_mode    = lan_mode;
        p.bambu_access_code = code;
        p.bambu_storage     = sdcard;
        p.bambu_has_ams     = bool_of(row, "has_ams", false);
        p.bambu_ams_mapping = bool_of(row, "ams_mapping", false);
        p.bambu_extruders   = (int) int_of(row, "extruder_count", 0);
        p.bambu_nozzle_rack_known = row.contains("nozzle_rack") && row["nozzle_rack"].is_boolean();
        p.bambu_nozzle_rack = bool_of(row, "nozzle_rack", false);
        p.bambu_full_report = bool_of(row, "full_report", false);
        p.bambu_nozzle_type_known = bool_of(row, "nozzle_type_known", false);
        p.bambu_selected_by_executor = bool_of(row, "selected", false) && int_of(row, "instance", 0) > 0;
        // A firmware update, a calibration or a filament load / unload: the printer is moving or
        // cannot take a job, whatever its print state word says (BambuReprint refuses these too).
        if (bool_of(row, "device_busy", false)) p.state = "preparing";
    }
    // The nozzle diameters (PR 6), from the first source that names every one of them. A list with a
    // nozzle missing is no list: it would compare the wrong extruders (unknown is never a match).
    auto all_of = [](const json& arr, const char* key, std::vector<double>& out) {
        out.clear();
        if (!arr.is_array() || arr.empty()) return false;
        for (const json& n : arr) {
            double d = 0;
            if (n.is_number()) d = n.get<double>();
            else if (n.is_object() && key) d = num_of(n, key, 0);
            if (!(d > 0 && d < 5 && std::isfinite(d))) {
                out.clear();
                return false;
            }
            out.push_back(d);
        }
        return true;
    };
    if (row.contains("nozzle_diameters") && all_of(row["nozzle_diameters"], nullptr, p.nozzles)) {
        // A Bambu row: every nozzle it has, in no extruder order (design 5; RemoteAccess::api_printers).
        p.nozzles_unordered = str_of(row, "nozzle_order") != "extruder";
    } else if (row.contains("nozzles") && all_of(row["nozzles"], "diameter", p.nozzles)) {
    } else if (row.contains("toolheads") && all_of(row["toolheads"], "nozzle", p.nozzles)) {
        // A Snapmaker U1: T1..T4 in extruder order (extruder<N>.nozzle_diameter).
        p.nozzles_by_toolhead = true;
    }
    return p;
}

static bool id_chars(const std::string& s, size_t from, const char* extra);

void apply_cloud_routes(json& rows)
{
    if (!rows.is_array()) return;
    // A card that took the connect row in (U1AccountRows::fold_connect): the same two rows again, the connection with
    // the window and the age of its card.
    for (size_t i = 0, n = rows.size(); i < n; ++i) {
        if (!rows[i].is_object() || !rows[i].contains("cloud_connect")) continue;
        json connect = rows[i]["cloud_connect"];
        rows[i].erase("cloud_connect");
        if (!connect.is_object()) continue;
        for (const char* k : { "instance", "stale", "age_s", "seen_at", "configured" })
            if (rows[i].contains(k)) connect[k] = rows[i][k];
        rows.push_back(std::move(connect));
    }
    auto stale = [](const json& r) { return r.contains("stale") && !(r["stale"].is_boolean() && !r["stale"].get<bool>()); };
    for (size_t i = 0; i < rows.size(); ++i) {
        const json connect = rows[i];
        if (str_of(connect, "id") != "connect" || str_of(connect, "via") != "cloud" || !connect.contains("cloud") || !connect["cloud"].is_object())
            continue;
        const std::string id = str_of(connect, "lan_id");
        if (id.compare(0, 3, "sm:") != 0 || !valid_target_id(id) || str_of(connect["cloud"], "serial") != id.substr(3)) continue;
        size_t card = rows.size();
        for (size_t k = 0; k < rows.size(); ++k)
            if (str_of(rows[k], "id") == id) card = k;
        if (card < rows.size() && bool_of(rows[card], "online", false) && !stale(rows[card])) continue; // the LAN wins
        json row = connect;
        // The name the person knows the printer by is on its own card, when it has one.
        if (card < rows.size())
            for (const char* k : { "name", "alias" })
                if (!str_of(rows[card], k).empty()) row[k] = rows[card][k];
        for (const auto& kv : connect["cloud"].items())
            if (kv.key() != "serial") row[kv.key()] = kv.value();
        row.erase("cloud");
        row["id"]     = id;
        row["kind"]   = "snapmaker";
        row["route"]  = "cloud";
        row["online"] = true;
        if (card < rows.size()) {
            rows[card] = row;
            rows.erase(rows.begin() + (json::difference_type) i);
        } else {
            rows[i] = row;
        }
        return; // one window has such a session
    }
}

static bool id_chars(const std::string& s, size_t from, const char* extra)
{
    if (s.size() <= from) return false;
    for (size_t i = from; i < s.size(); ++i) {
        const unsigned char c = (unsigned char) s[i];
        if (std::isalnum(c)) continue;
        if (c < 128 && std::strchr(extra, (char) c) != nullptr && c != 0) continue;
        return false;
    }
    return true;
}

bool valid_target_id(const std::string& id)
{
    if (id.empty() || id.size() > 132) return false;
    if (id == "host" || id == "connect") return false;
    if (id.compare(0, 3, "sm:") == 0 || id.compare(0, 3, "ph:") == 0) return id_chars(id, 3, "._-");
    return id.size() <= 64 && id_chars(id, 0, ""); // a Bambu serial
}

bool valid_job_id(const std::string& id) { return id.size() <= 64 && id_chars(id, 0, "_-"); }

Capability capability(const Printer& p)
{
    Capability c;
    if (!valid_target_id(p.id)) return c;
    if (p.kind == "bambu") {
        c.can_target = true;
        c.can_send   = p.bambu_lan_route; // without a LAN route: Export / Hand off only (D11)
        c.can_auto   = p.bambu_lan_route;
    } else if (p.kind == "snapmaker") {
        c = { true, true, !p.cloud_route }; // PR 12: through the Snapmaker cloud by hand only
    } else if (p.kind == "printhost") {
        const std::string& t = p.host_type;
        if (t == "moonraker" || t == "klipper" || t == "moonraker_mqtt" || t == "elegoolink") {
            c = { true, true, true };
        } else if (t == "simplyprint" || t == "obico" || t == "flashair" || t.empty()) {
            c = {}; // cloud panels / upload only, or a type we cannot name
        } else {
            // PrusaLink, Creality, FlashForge, Elegoo CC2 (VERIFY first, D12), OctoPrint, Duet,
            // Repetier, ESP3D, MKS, AstroBox (no status probe): a person's Start only.
            c = { true, true, false };
        }
    }
    return c;
}

std::string bambu_manual_reason(const Printer& p)
{
    if (p.kind != "bambu") return "Not a Bambu Lab printer.";
    // Order: the first thing the owner would have to change.
    if (!p.bambu_lan_mode)
        return "This Bambu Lab printer is bound to a Bambu account. The Work List starts a Bambu printer by itself only in "
               "LAN-only mode (its own network connection from this PC, never the cloud). Start its jobs by hand.";
    if (!p.bambu_access_code) return "Enter this printer's access code on the PC (Device tab) first. Until then its jobs start by hand.";
    if (p.bambu_extruders <= 0 || !p.bambu_nozzle_rack_known)
        return "This printer has not reported its nozzles to an EdgeSlicer window yet. Select it on the Device tab, then try again.";
    if (p.bambu_nozzle_rack)
        return "A Bambu Lab H2C picks its nozzles from the rack when the print starts, so the Work List cannot check the nozzle a "
               "job will use. Start its jobs by hand.";
    if (p.bambu_extruders > 1)
        return "On a two-nozzle Bambu Lab printer the Work List cannot yet check which side each filament was sliced for. Start "
               "its jobs by hand.";
    if (!p.bambu_nozzle_type_known)
        return "This printer has not reported its nozzle type (stainless or hardened), so the Work List cannot check the filament "
               "is safe for it. Set the nozzle on the printer or the Device tab; until then its jobs start by hand.";
    if (!p.bambu_has_ams || !p.bambu_ams_mapping)
        return "This printer has no AMS that maps slots, and an external spool cannot be checked slot by slot. Start its jobs by hand.";
    if (!p.bambu_storage) return "This printer reports no usable SD card or storage. A LAN print is uploaded to it first.";
    return std::string();
}

bool auto_rollout(const Printer& p)
{
    if (!capability(p).can_auto) return false;
    if (p.kind == "snapmaker") return true;
    if (p.kind == "bambu") return bambu_manual_reason(p).empty(); // PR 8b
    return p.kind == "printhost" && (p.host_type == "moonraker" || p.host_type == "klipper");
}

std::string manual_only_reason(const Printer& p)
{
    if (auto_rollout(p)) return std::string();
    if (p.kind == "printhost" && p.host_type == "elegoolink")
        return "An Elegoo Centauri Carbon does not report its nozzle size, and its CANVAS trays cannot be checked slot by slot, so the "
               "Work List cannot check a job against it. Start its jobs by hand.";
    if (p.kind == "bambu") {
        const std::string why = bambu_manual_reason(p);
        return why.empty() ? std::string("This Bambu Lab printer starts only by hand.") : why;
    }
    if (p.cloud_route)
        return "This printer is reached through the Snapmaker cloud right now. The Work List starts it by itself only over your own network; "
               "start its jobs by hand.";
    return "This printer type starts only by hand in this version (Snapmaker U1, Moonraker / Klipper printers and Bambu Lab printers "
           "in LAN-only mode can start by themselves).";
}

// ---- plate token ----------------------------------------------------------------------------------------

const char* token_verdict_name(TokenVerdict v)
{
    switch (v) {
    case TokenVerdict::Valid: return "valid";
    case TokenVerdict::Missing: return "missing";
    case TokenVerdict::Used: return "used";
    case TokenVerdict::Voided: return "voided";
    case TokenVerdict::Expired: return "expired";
    case TokenVerdict::FutureDated: return "future_dated";
    case TokenVerdict::SnapshotChanged: return "snapshot_changed";
    case TokenVerdict::WatchGap: return "watch_gap";
    case TokenVerdict::PrinterBusy: return "printer_busy";
    }
    return "missing";
}

Snapshot snapshot_of(const Printer& p) { return Snapshot{ p.job, p.job_id, p.state }; }

bool can_confirm_plate(const Printer& p)
{
    if (!p.watched || !p.online) return false;
    return p.state == "idle" || p.state == "finished" || p.state == "failed" || p.state == "cancelled";
}

PlateToken make_token(const Printer& p, const std::string& by, Time now)
{
    PlateToken t;
    t.printer_id   = p.id;
    t.created      = now;
    t.by           = by == "phone" ? "phone" : "desktop";
    t.snapshot     = snapshot_of(p);
    t.last_watched = now;
    return t;
}

static bool printer_job_id(const std::string& id) { return !id.empty() && id != "0"; }

// A watch gap can be bridged only by the printer's own job id: a name and a state can repeat (the
// same file printed again while nobody watched), a job id does not.
static bool reconfirmable(const PlateToken& t, const Printer& p)
{
    return printer_job_id(t.snapshot.job_id) && p.job_id == t.snapshot.job_id && snapshot_of(p) == t.snapshot;
}

static void void_token(PlateToken& t, const char* why)
{
    t.voided      = true;
    t.void_reason = why;
}

void observe(PlateToken& t, const Printer& p, Time now)
{
    if (t.used || t.voided || p.id != t.printer_id) return;
    if (!p.watched || !p.online) return; // nothing known: the gap grows
    if (state_busy(p.state)) return void_token(t, "print_observed");
    if (!(snapshot_of(p) == t.snapshot)) return void_token(t, "snapshot_changed");
    if (now - t.last_watched > TOKEN_WATCH_GAP_S && !reconfirmable(t, p)) return void_token(t, "watch_gap");
    if (now > t.last_watched) t.last_watched = now;
}

TokenVerdict check_token(const PlateToken* t, const Printer& p, Time now)
{
    if (!t || t->printer_id.empty() || t->printer_id != p.id) return TokenVerdict::Missing;
    if (t->used) return TokenVerdict::Used;
    if (t->voided) return TokenVerdict::Voided;
    if (t->created <= 0 || t->created > now + CLOCK_SKEW_S) return TokenVerdict::FutureDated;
    if (now - t->created > TOKEN_MAX_AGE_S) return TokenVerdict::Expired;
    if (p.watched && p.online) {
        if (state_busy(p.state)) return TokenVerdict::PrinterBusy;
        if (!(snapshot_of(p) == t->snapshot)) return TokenVerdict::SnapshotChanged;
    }
    if (now - t->last_watched > TOKEN_WATCH_GAP_S && !(p.watched && p.online && reconfirmable(*t, p)))
        return TokenVerdict::WatchGap;
    return TokenVerdict::Valid;
}

// ---- jobs -----------------------------------------------------------------------------------------------

bool is_pool(const Job& j) { return j.target_printer.empty() && !j.target_model.empty(); }

bool model_matches(const std::string& job_model, const std::string& printer_model)
{
    const std::string a = lower(trim(job_model)), b = lower(trim(printer_model));
    return !a.empty() && a == b;
}

const char* check_name(Check c)
{
    switch (c) {
    case Check::Ok: return "ok";
    case Check::Mismatch: return "mismatch";
    case Check::NotChecked: return "not_checked";
    }
    return "not_checked";
}

static bool wl_same_diameter(double a, double b) { return std::fabs(a - b) < 0.01; }

static bool wl_has_diameter(const std::vector<double>& v, double d)
{
    return std::any_of(v.begin(), v.end(), [d](double x) { return wl_same_diameter(x, d); });
}

Check nozzle_check(const std::vector<double>& job, const std::vector<double>& printer, bool unordered)
{
    if (printer.empty()) return Check::NotChecked; // the printer does not say: "Nozzle not checked" (D9)
    if (job.empty()) return Check::NotChecked;     // the file does not say
    if (unordered) {
        for (double d : job)
            if (!wl_has_diameter(printer, d)) return Check::Mismatch;
        return Check::Ok;
    }
    if (job.size() == printer.size()) {
        for (size_t i = 0; i < job.size(); ++i)
            if (!wl_same_diameter(job[i], printer[i])) return Check::Mismatch;
        return Check::Ok;
    }
    for (double d : job)
        if (!wl_has_diameter(printer, d)) return Check::Mismatch;
    auto uniform = [](const std::vector<double>& v) {
        return std::all_of(v.begin(), v.end(), [&v](double x) { return wl_same_diameter(x, v.front()); });
    };
    if (uniform(job) && uniform(printer)) return Check::Ok; // every nozzle is the one the file needs
    return Check::NotChecked;                               // depends on the toolhead the mapping picks
}

bool nozzles_match(const std::vector<double>& job, const std::vector<double>& printer, bool unordered)
{
    return nozzle_check(job, printer, unordered) != Check::Mismatch;
}

bool lane_includes(const Job& j, const Printer& p)
{
    if (!j.target_printer.empty()) return j.target_printer == p.id;
    return is_pool(j) && model_matches(j.target_model, p.model);
}

// ---- the start decision ----------------------------------------------------------------------------------

bool in_quiet_hours(const QuietHours& q, int m)
{
    if (q.start_min < 0 || q.end_min < 0 || q.start_min >= 1440 || q.end_min >= 1440 || q.start_min == q.end_min) return false;
    if (q.start_min < q.end_min) return m >= q.start_min && m < q.end_min;
    return m >= q.start_min || m < q.end_min; // over midnight
}

Decision decide(const Job& job, const Printer& p, const Rule& rule, const PlateToken* token, const Compat& compat,
                const Context& ctx, Trigger trigger)
{
    const bool autostart = trigger == Trigger::Auto;
    const Time now       = ctx.now;
    if (!is_waiting(job.state)) return Decision::no(Block::NeedsAttention);
    if (job.hold) return Decision::no(Block::OnHold);
    // The target. A printer-targeted job only ever goes to its printer; a pool job to its model.
    if (!job.target_printer.empty() && job.target_printer != p.id) return Decision::no(Block::NeedsAttention);
    if (job.target_printer.empty() && !is_pool(job)) return Decision::no(Block::NeedsAttention);
    // A file whose model could not be read (design 7.2) may only go to one named printer and never
    // starts by itself; a person's Start onto that printer is allowed.
    const bool unread_model = job.model.empty() && !job.target_printer.empty() && trigger == Trigger::Manual;
    if (!unread_model && !model_matches(job.model.empty() ? job.target_model : job.model, p.model))
        return Decision::no(Block::ModelMismatch);
    if (!lane_includes(job, p)) return Decision::no(Block::ModelMismatch); // a pool of another model

    // Rule 2 (type) and rule 1 (switches, schedule).
    const Capability cap = capability(p);
    if (!cap.can_target || !cap.can_send) return Decision::no(Block::ManualOnly);
    if (autostart) {
        if (ctx.paused) return Decision::no(Block::WorkListPaused);
        if (!job.auto_start) return Decision::no(Block::ManualStart);
        if (p.cloud_route) return Decision::no(Block::CloudRoute);
        if (!cap.can_auto || !auto_rollout(p)) return Decision::no(Block::ManualOnly);
        if (!rule.auto_start) return Decision::no(Block::AutoStartOff);
    }
    if (rule.lane_paused) return Decision::no(Block::LanePaused);
    if (!ctx.executor_available) return Decision::no(Block::NeedsSlicer);

    // Rule 3: a watched, fresh status. Unknown is never idle.
    if (!p.online) return Decision::no(Block::PrinterOffline);
    if (!p.watched) return Decision::no(Block::StatusUnknown);
    if (p.status_at <= 0 || p.status_at > now + CLOCK_SKEW_S || now - p.status_at > STATUS_FRESH_S)
        return Decision::no(Block::StatusUnknown);
    // Rule 4: idle or finished.
    if (state_busy(p.state)) return Decision::no(Block::PrinterBusy);
    if (p.state.empty()) return Decision::no(Block::StatusUnknown);
    if ((p.state == "failed" || p.state == "cancelled") && p.has_error) return Decision::no(Block::PrinterBusy);
    if (p.has_error) return Decision::no(Block::NeedsAttention);
    // PR 8b: a Bambu printer is sent to by itself only through the window whose live LAN session this
    // row is, and only while that window has it selected: the send never selects (and so never
    // connects, or switches a Device tab to) another printer (D2).
    if (autostart && p.kind == "bambu" && !p.bambu_selected_by_executor) return Decision::no(Block::NotSelected);

    // Rule 6: compatibility (section 5). Job-specific blocks come before the printer-wide plate
    // wait, so that a later job may pass them (D10).
    // (On a U1 the check went by toolhead: the position of a size in the two lists says nothing.)
    if ((!p.nozzles_by_toolhead && !nozzles_match(job.nozzles, p.nozzles, p.nozzles_unordered)) || compat.nozzle == Check::Mismatch)
        return Decision::no(Block::NozzleMismatch);
    if (compat.filament == Check::Mismatch) return Decision::no(Block::FilamentMismatch);
    // PR 7: an automatic start needs every check done. A file or a printer that does not say its
    // nozzle, a printer that lists no slots: a person's Start only (the brief: any "not checked"
    // blocks auto-start; start_without_slot_data does not pass it in this version).
    if (autostart && (job.nozzles.empty() || p.nozzles.empty() || compat.nozzle != Check::Ok))
        return Decision::no(Block::NozzleNotChecked);
    // PR 8b: on a Bambu printer only one nozzle against one nozzle is a fact the hub can check (an
    // unordered set says nothing about which extruder holds which).
    if (autostart && p.kind == "bambu" && (p.nozzles.size() != 1 || job.nozzles.size() != 1))
        return Decision::no(Block::NozzleNotChecked);
    if (autostart && compat.filament != Check::Ok) return Decision::no(Block::FilamentNotChecked);
    // D9: colour exact (or as the job says) for an automatic start; a person's Start shows the sheet.
    if (autostart && compat.colour == Check::Mismatch) return Decision::no(Block::FilamentMismatch);
    if (autostart && compat.colour == Check::NotChecked) return Decision::no(Block::FilamentNotChecked);
    if (autostart) {
        if (job.not_before > 0 && now < job.not_before) return Decision::no(Block::NotBefore);
        if (in_quiet_hours(ctx.quiet, ctx.minute_of_day)) return Decision::no(Block::QuietHours);
        if (p.state == "finished" && (p.state_since <= 0 || now - p.state_since < FINISHED_COOLDOWN_S))
            return Decision::no(Block::Cooldown);
    }

    // Rule 5: one plate confirmation per print. The manual click supplies a fresh one.
    if (check_token(token, p, now) != TokenVerdict::Valid) return Decision::no(Block::PlateNotCleared);

    // Rule 7: one dispatch at a time, and the stagger between automatic starts.
    if (ctx.dispatch_running) return Decision::no(Block::DispatchBusy);
    if (autostart && ctx.last_start_at > 0 && now - ctx.last_start_at < ctx.stagger_s) return Decision::no(Block::Stagger);
    return Decision::go();
}

Block executor_recheck(const Printer& p, const Snapshot& s, Time now)
{
    if (!p.online) return Block::PrinterOffline;
    if (!p.watched) return Block::StatusUnknown;
    if (p.status_at <= 0 || p.status_at > now + CLOCK_SKEW_S || now - p.status_at > STATUS_FRESH_S) return Block::StatusUnknown;
    if (state_busy(p.state)) return Block::PrinterBusy;
    if (p.state.empty()) return Block::StatusUnknown;
    if (p.has_error) return Block::NeedsAttention;
    // Anything printed since the plate was confirmed (here or from another PC) changes the last job.
    if (!(snapshot_of(p) == s)) return Block::PlateNotCleared;
    return Block::None;
}

// ---- order and lanes ---------------------------------------------------------------------------------------

bool move_before(std::vector<Job>& jobs, const std::string& id, const std::string& before_id)
{
    if (id == before_id) return false;
    auto from = std::find_if(jobs.begin(), jobs.end(), [&](const Job& j) { return j.id == id; });
    if (from == jobs.end()) return false;
    if (!before_id.empty() && std::none_of(jobs.begin(), jobs.end(), [&](const Job& j) { return j.id == before_id; })) return false;
    Job moved = std::move(*from);
    jobs.erase(from);
    auto to = before_id.empty() ? jobs.end() : std::find_if(jobs.begin(), jobs.end(), [&](const Job& j) { return j.id == before_id; });
    jobs.insert(to, std::move(moved));
    return true;
}

int pick_candidate(const std::vector<Job>& jobs, const Printer& p, const std::function<Decision(const Job&)>& eval, Block* stopped_by)
{
    Block first_passed = Block::None;
    auto  stop         = [&](Block b) {
        if (stopped_by) *stopped_by = b;
        return -1;
    };
    for (size_t i = 0; i < jobs.size(); ++i) {
        const Job& j = jobs[i];
        // A job of ours on this printer, wherever it sits in the order: the printer is busy.
        if ((j.state == State::Sending || j.state == State::Printing) && j.attempt.printer == p.id) return stop(Block::PrinterBusy);
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        const Job& j = jobs[i];
        if (!lane_includes(j, p) || !is_waiting(j.state) || j.hold) continue;
        const Decision d = eval(j);
        if (d.start) {
            if (stopped_by) *stopped_by = first_passed;
            return (int) i;
        }
        // A pool job this printer cannot take just is not this printer's (the next one may).
        if (is_pool(j) && (block_passable(d.reason) || d.reason == Block::ModelMismatch)) {
            if (first_passed == Block::None) first_passed = d.reason;
            continue;
        }
        if (block_passable(d.reason)) {
            if (first_passed == Block::None) first_passed = d.reason;
            continue;
        }
        return stop(d.reason);
    }
    if (stopped_by) *stopped_by = first_passed;
    return -1;
}

// ---- state machine -----------------------------------------------------------------------------------------

static bool go_to(Job& j, State to)
{
    if (!can_transition(j.state, to)) return false;
    j.state = to;
    return true;
}

bool apply(Job& j, Event e, const EventArgs& a)
{
    switch (e) {
    case Event::Evaluate: {
        if (!is_waiting(j.state)) return false;
        if (a.decision.start) {
            j.state        = State::Ready;
            j.block_reason = Block::None;
        } else if (a.decision.reason == Block::None || a.decision.reason == Block::OnHold) {
            j.state        = State::Queued; // "On hold" is a Queued job with hold set
            j.block_reason = Block::None;
        } else {
            j.state        = State::Blocked;
            j.block_reason = a.decision.reason;
        }
        return true;
    }
    case Event::Dispatch:
        if (a.attempt.id.empty() || a.attempt.printer.empty() || !go_to(j, State::Sending)) return false;
        j.attempt = a.attempt;
        if (j.attempt.started_at == 0) j.attempt.started_at = a.now;
        j.block_reason = Block::None;
        return true;
    case Event::SendOk: return j.state == State::Sending && go_to(j, State::Printing);
    case Event::SendFailed:
        if (j.state != State::Sending || !go_to(j, State::Failed)) return false;
        j.finished_at = a.now;
        return true;
    case Event::SendLost: return j.state == State::Sending && go_to(j, State::Unknown);
    case Event::SendReturned:
        // The one way back from Sending without a person, so not in can_transition(): the executor says for
        // certain that no start left this PC.
        if (j.state != State::Sending) return false;
        j.state        = State::Queued;
        j.attempt      = Attempt();
        j.block_reason = Block::None;
        return true;
    case Event::PrinterFinished:
    case Event::PrinterFailed:
    case Event::PrinterCancelled: {
        if (j.state != State::Printing) return false;
        const State to = e == Event::PrinterFinished ? State::Done : (e == Event::PrinterFailed ? State::Failed : State::Cancelled);
        if (!go_to(j, to)) return false;
        j.finished_at = a.now;
        return true;
    }
    case Event::UserCancel:
        if (!is_waiting(j.state) || !go_to(j, State::Cancelled)) return false;
        j.finished_at = a.now;
        return true;
    case Event::HandOff:
        if (!is_waiting(j.state) || !go_to(j, State::HandedOff)) return false;
        j.finished_at = a.now;
        return true;
    case Event::Requeue:
        if (!(j.state == State::Failed || j.state == State::Cancelled || j.state == State::Unknown) || !go_to(j, State::Queued)) return false;
        j.attempt      = Attempt();
        j.finished_at  = 0;
        j.block_reason = Block::None;
        return true;
    case Event::ResolvedPrinted:
        if (j.state != State::Unknown || !go_to(j, State::Done)) return false;
        j.finished_at = a.now;
        return true;
    }
    return false;
}

// ---- following a started job (PR 5) --------------------------------------------------------------------

// The stem of a job or file name: no folders, no .gcode / .gcode.3mf / .3mf, lower case, trimmed.
static std::string follow_stem(const std::string& name)
{
    std::string s = name;
    const size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    s = lower(trim(s));
    for (const char* ext : { ".gcode.3mf", ".3mf", ".gcode" }) {
        const size_t n = std::strlen(ext);
        if (s.size() > n && s.compare(s.size() - n, n, ext) == 0) {
            s.resize(s.size() - n);
            break;
        }
    }
    return trim(s);
}

std::string plain_reason(std::string text)
{
    static const std::string hint = "force=1";
    for (size_t at = text.find(hint); at != std::string::npos; at = text.find(hint)) {
        const size_t sep  = at == 0 ? std::string::npos : text.find_last_of(";,", at - 1);
        size_t       stop = text.find_first_of(";.,", at);
        if (stop == std::string::npos) stop = text.size();
        text.erase(sep == std::string::npos ? at : sep, stop - (sep == std::string::npos ? at : sep));
    }
    return text;
}

bool job_name_matches(const std::string& printer_job, const std::string& sent_file)
{
    const std::string a = follow_stem(printer_job), b = follow_stem(sent_file);
    if (a.empty() || b.empty()) return true;
    if (a == b) return true;
    // A name the printer cut short: the longer one starts with the shorter, and the shorter is not
    // a mere fragment.
    const std::string& shortn = a.size() < b.size() ? a : b;
    const std::string& longn  = a.size() < b.size() ? b : a;
    return shortn.size() >= 16 && longn.compare(0, shortn.size(), shortn) == 0;
}

const char* follow_name(Follow f)
{
    switch (f) {
    case Follow::None: return "none";
    case Follow::SeenPrinting: return "seen_printing";
    case Follow::Finished: return "finished";
    case Follow::Failed: return "failed";
    case Follow::Cancelled: return "cancelled";
    }
    return "none";
}

Follow follow(const Job& j, const Printer& p, Time now)
{
    if (j.state != State::Printing || j.attempt.printer.empty() || p.id != j.attempt.printer) return Follow::None;
    if (!p.watched || !p.online) return Follow::None;
    if (p.status_at <= 0 || p.status_at > now + CLOCK_SKEW_S || now - p.status_at > FOLLOW_FRESH_S) return Follow::None;
    const bool ours = job_name_matches(p.job, j.attempt.file);
    if (state_busy(p.state)) {
        if (ours) return j.attempt.seen_printing ? Follow::None : Follow::SeenPrinting;
        return j.attempt.seen_printing ? Follow::Finished : Follow::None;
    }
    if (!j.attempt.seen_printing) return Follow::None; // still the previous print's state
    if (p.state == "finished" || p.state == "idle") return Follow::Finished;
    if (p.state == "failed") return Follow::Failed;
    if (p.state == "cancelled") return Follow::Cancelled;
    return Follow::None; // "" (unknown): wait for a word
}

// ---- JSON -----------------------------------------------------------------------------------------------------

static json nozzles_json(const std::vector<double>& v)
{
    json a = json::array();
    for (double d : v) a.push_back(d);
    return a;
}

static std::vector<double> nozzles_from(const json& j, const char* key)
{
    std::vector<double> out;
    if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return out;
    for (const json& n : j[key])
        if (n.is_number() && std::isfinite(n.get<double>()) && n.get<double>() > 0) out.push_back(n.get<double>());
    return out;
}

json job_to_json(const Job& j)
{
    json o;
    o["id"]            = j.id;
    o["created"]       = j.created;
    o["title"]         = j.title;
    o["plate_number"]  = j.plate_number;
    o["plate_name"]    = j.plate_name;
    o["project_title"] = j.project_title;
    o["payload"]       = { { "name", j.payload_name }, { "size", j.payload_size }, { "sha256", j.payload_sha256 },
                           { "thumbnail", j.has_thumbnail } };
    json fil = json::array();
    for (const Filament& f : j.filaments) {
        fil.push_back({ { "index", f.index }, { "type", f.type }, { "colour", f.colour }, { "grams", f.grams } });
        if (f.tool >= 0) fil.back()["tool"] = f.tool;
        if (f.nozzle > 0) fil.back()["nozzle"] = f.nozzle;
        if (!f.flow.empty()) fil.back()["flow"] = f.flow;
    }
    o["sliced_for"]       = { { "printer_model", j.model }, { "nozzles", nozzles_json(j.nozzles) }, { "bed_type", j.bed_type } };
    o["filaments"]        = fil;
    o["estimated_time_s"] = j.estimated_time_s;
    o["target"]           = j.target_printer.empty() ? json{ { "model", j.target_model } } : json{ { "printer", j.target_printer } };
    o["options"]          = j.options.is_object() ? j.options : json::object();
    o["mapping"]          = j.mapping;
    o["start"]            = j.auto_start ? "auto" : "manual";
    o["not_before"]       = j.not_before;
    o["hold"]             = j.hold;
    o["state"]            = state_name(j.state);
    o["block_reason"]     = block_name(j.block_reason);
    o["attempt"] = { { "id", j.attempt.id }, { "printer", j.attempt.printer }, { "started_at", j.attempt.started_at },
                     { "archive_id", j.attempt.archive_id }, { "history_uid", j.attempt.history_uid },
                     { "file", j.attempt.file }, { "seen_printing", j.attempt.seen_printing }, { "sent_at", j.attempt.sent_at },
                     { "error", j.attempt.error }, { "trigger", j.attempt.trigger }, { "token_created", j.attempt.token_created },
                     { "token_by", j.attempt.token_by } };
    o["source"]      = j.source;
    o["input_hash"]  = j.input_hash;
    o["note"]        = j.note;
    o["finished_at"] = j.finished_at;
    return o;
}

bool job_from_json(const json& in, Job& j)
{
    j = Job();
    if (!in.is_object()) return false;
    j.id = str_of(in, "id");
    if (!valid_job_id(j.id)) return false;
    j.created       = int_of(in, "created", 0);
    j.title         = str_of(in, "title");
    j.plate_number  = (int) int_of(in, "plate_number", 0);
    j.plate_name    = str_of(in, "plate_name");
    j.project_title = str_of(in, "project_title");
    if (in.contains("payload") && in["payload"].is_object()) {
        const json& p    = in["payload"];
        j.payload_name   = str_of(p, "name");
        const long long s = int_of(p, "size", 0);
        j.payload_size   = s > 0 ? (std::uint64_t) s : 0;
        j.payload_sha256 = str_of(p, "sha256");
        j.has_thumbnail  = bool_of(p, "thumbnail", false);
    }
    if (in.contains("sliced_for") && in["sliced_for"].is_object()) {
        const json& s = in["sliced_for"];
        j.model       = str_of(s, "printer_model");
        j.nozzles     = nozzles_from(s, "nozzles");
        j.bed_type    = str_of(s, "bed_type");
    }
    if (in.contains("filaments") && in["filaments"].is_array())
        for (const json& f : in["filaments"]) {
            if (!f.is_object()) continue;
            Filament fl;
            fl.index  = (int) int_of(f, "index", 0);
            fl.type   = str_of(f, "type");
            fl.colour = str_of(f, "colour");
            fl.grams  = num_of(f, "grams", 0);
            const long long tool = int_of(f, "tool", -1);
            fl.tool   = tool >= 0 && tool < 64 ? (int) tool : -1;
            const double nozzle = num_of(f, "nozzle", 0);
            fl.nozzle = std::isfinite(nozzle) && nozzle > 0 && nozzle < 5 ? nozzle : 0;
            fl.flow   = str_of(f, "flow");
            j.filaments.push_back(fl);
        }
    j.estimated_time_s = int_of(in, "estimated_time_s", 0);
    if (in.contains("target") && in["target"].is_object()) {
        j.target_printer = str_of(in["target"], "printer");
        j.target_model   = str_of(in["target"], "model");
    }
    if (!j.target_printer.empty()) {
        if (!valid_target_id(j.target_printer)) return false;
        j.target_model.clear();
    } else if (trim(j.target_model).empty()) {
        return false;
    }
    if (in.contains("options") && in["options"].is_object()) j.options = in["options"];
    if (in.contains("mapping") && (in["mapping"].is_object() || in["mapping"].is_array() || in["mapping"] == "auto"))
        j.mapping = in["mapping"];
    j.auto_start   = str_of(in, "start") == "auto";
    j.not_before   = int_of(in, "not_before", 0);
    j.hold         = bool_of(in, "hold", false);
    j.state        = state_from_name(str_of(in, "state", "queued"));
    j.block_reason = j.state == State::Blocked ? block_from_name(str_of(in, "block_reason")) : Block::None;
    if (in.contains("attempt") && in["attempt"].is_object()) {
        const json& a        = in["attempt"];
        j.attempt.id         = str_of(a, "id");
        j.attempt.printer    = str_of(a, "printer");
        j.attempt.started_at = int_of(a, "started_at", 0);
        j.attempt.archive_id = str_of(a, "archive_id");
        j.attempt.history_uid = str_of(a, "history_uid");
        j.attempt.file          = str_of(a, "file");
        j.attempt.seen_printing = bool_of(a, "seen_printing", false);
        j.attempt.sent_at       = int_of(a, "sent_at", 0);
        j.attempt.error         = plain_reason(str_of(a, "error"));
        j.attempt.trigger       = str_of(a, "trigger") == "auto" ? "auto" : "manual";
        j.attempt.token_created = int_of(a, "token_created", 0);
        j.attempt.token_by      = str_of(a, "token_by");
    }
    j.source      = str_of(in, "source", "desktop") == "phone" ? "phone" : "desktop";
    j.input_hash  = str_of(in, "input_hash");
    j.note        = str_of(in, "note");
    j.finished_at = int_of(in, "finished_at", 0);
    return true;
}

json job_display_json(const Job& j)
{
    json o = job_to_json(j);
    // Only display fields leave the hub (design 9, privacy): the payload's name inside files/, its
    // hash and the mapping internals stay behind.
    o["payload"] = { { "size", j.payload_size }, { "thumbnail", j.has_thumbnail } };
    o["mapping"] = j.mapping.is_string() ? j.mapping : json("fixed");
    o.erase("input_hash");
    o["pool"] = is_pool(j);
    return o;
}

static json rule_json(const Rule& r)
{
    return { { "auto_start", r.auto_start }, { "start_without_slot_data", r.start_without_slot_data }, { "lane_paused", r.lane_paused },
             { "lane_pause_reason", r.lane_pause_reason } };
}

static json token_json(const PlateToken& t)
{
    return { { "printer_id", t.printer_id }, { "created", t.created }, { "by", t.by },
             { "snapshot", { { "job", t.snapshot.job }, { "job_id", t.snapshot.job_id }, { "state", t.snapshot.state } } },
             { "last_watched", t.last_watched }, { "used", t.used }, { "voided", t.voided }, { "void_reason", t.void_reason } };
}

json document_to_json(const Document& d)
{
    json o;
    o["version"] = DOC_VERSION;
    o["rev"]     = d.rev;
    o["paused"]  = d.paused;
    o["jobs"]    = json::array();
    for (const Job& j : d.jobs) o["jobs"].push_back(job_to_json(j));
    o["rules"] = json::object();
    for (const auto& kv : d.rules) o["rules"][kv.first] = rule_json(kv.second);
    o["plate_tokens"] = json::object();
    for (const auto& kv : d.tokens) o["plate_tokens"][kv.first] = token_json(kv.second);
    json q = json::object();
    if (d.settings.quiet.start_min >= 0) q = { { "start_min", d.settings.quiet.start_min }, { "end_min", d.settings.quiet.end_min } };
    o["settings"] = { { "stagger_s", d.settings.stagger_s }, { "quiet_hours", q }, { "hidden_dispatcher", d.settings.hidden_dispatcher } };
    o["last_start_at"] = d.last_start_at;
    return o;
}

ParseResult parse_document(const std::string& text)
{
    ParseResult r;
    const json  j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        r.error = "not a Work List file";
        return r;
    }
    if (!j.contains("jobs") || !j["jobs"].is_array()) {
        r.error = "no job list";
        return r;
    }
    Document& d = r.doc;
    d.rev       = std::max(0LL, int_of(j, "rev", 0));
    d.paused    = bool_of(j, "paused", true);
    d.last_start_at = std::max(0LL, int_of(j, "last_start_at", 0));
    for (const json& jj : j["jobs"]) {
        Job job;
        if (!job_from_json(jj, job) ||
            std::any_of(d.jobs.begin(), d.jobs.end(), [&](const Job& x) { return x.id == job.id; })) {
            ++r.dropped_jobs;
            continue;
        }
        d.jobs.push_back(std::move(job));
    }
    if (j.contains("rules") && j["rules"].is_object())
        for (auto it = j["rules"].begin(); it != j["rules"].end(); ++it) {
            if (!valid_target_id(it.key()) || !it.value().is_object()) continue;
            Rule rl;
            rl.auto_start              = bool_of(it.value(), "auto_start", false);
            rl.start_without_slot_data = bool_of(it.value(), "start_without_slot_data", false);
            rl.lane_paused             = bool_of(it.value(), "lane_paused", false);
            rl.lane_pause_reason       = plain_reason(str_of(it.value(), "lane_pause_reason"));
            d.rules[it.key()]          = rl;
        }
    if (j.contains("plate_tokens") && j["plate_tokens"].is_object())
        for (auto it = j["plate_tokens"].begin(); it != j["plate_tokens"].end(); ++it) {
            const json& v = it.value();
            if (!valid_target_id(it.key()) || !v.is_object()) continue;
            PlateToken t;
            t.printer_id = str_of(v, "printer_id");
            if (t.printer_id != it.key()) continue;
            t.created = int_of(v, "created", 0);
            t.by      = str_of(v, "by", "desktop");
            if (v.contains("snapshot") && v["snapshot"].is_object())
                t.snapshot = Snapshot{ str_of(v["snapshot"], "job"), str_of(v["snapshot"], "job_id"), str_of(v["snapshot"], "state") };
            t.last_watched = int_of(v, "last_watched", 0);
            // A token whose flags cannot be read is spent: fail closed.
            t.used        = bool_of(v, "used", true);
            t.voided      = bool_of(v, "voided", true);
            t.void_reason = str_of(v, "void_reason");
            d.tokens[it.key()] = t;
        }
    if (j.contains("settings") && j["settings"].is_object()) {
        const json& s = j["settings"];
        const long long st = int_of(s, "stagger_s", DEFAULT_STAGGER_S);
        d.settings.stagger_s = st < DEFAULT_STAGGER_S ? DEFAULT_STAGGER_S : std::min<long long>(st, 24 * 3600);
        if (s.contains("quiet_hours") && s["quiet_hours"].is_object()) {
            const long long a = int_of(s["quiet_hours"], "start_min", -1), b = int_of(s["quiet_hours"], "end_min", -1);
            if (a >= 0 && a < 1440 && b >= 0 && b < 1440) d.settings.quiet = QuietHours{ (int) a, (int) b };
        }
        // PR 10: anything but a real true is off (fail closed).
        d.settings.hidden_dispatcher = s.contains("hidden_dispatcher") && s["hidden_dispatcher"].is_boolean() && s["hidden_dispatcher"].get<bool>();
    }
    r.ok = true;
    return r;
}

int recover_after_restart(Document& d)
{
    int n = 0;
    for (Job& j : d.jobs)
        if (j.state == State::Sending) {
            j.state = State::Unknown; // never re-sent without a person
            ++n;
        }
    return n;
}

json history_to_json(const std::vector<HistoryRow>& rows)
{
    json a = json::array();
    for (const HistoryRow& h : rows)
        a.push_back({ { "job_id", h.job_id }, { "title", h.title }, { "printer", h.printer }, { "result", state_name(h.result) },
                      { "created", h.created }, { "started_at", h.started_at }, { "finished_at", h.finished_at },
                      { "archive_id", h.archive_id } });
    return json{ { "version", DOC_VERSION }, { "rows", a } };
}

std::vector<HistoryRow> parse_history(const std::string& text)
{
    std::vector<HistoryRow> out;
    const json              j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("rows") || !j["rows"].is_array()) return out;
    for (const json& r : j["rows"]) {
        if (!r.is_object()) continue;
        HistoryRow h;
        h.job_id = str_of(r, "job_id");
        if (!valid_job_id(h.job_id)) continue;
        h.title       = str_of(r, "title");
        h.printer     = str_of(r, "printer");
        h.result      = state_from_name(str_of(r, "result"));
        h.created     = int_of(r, "created", 0);
        h.started_at  = int_of(r, "started_at", 0);
        h.finished_at = int_of(r, "finished_at", 0);
        h.archive_id  = str_of(r, "archive_id");
        out.push_back(h);
    }
    return out;
}

void prune_history(std::vector<HistoryRow>& rows, Time now)
{
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [&](const HistoryRow& h) { return h.finished_at > 0 && now - h.finished_at > HISTORY_MAX_AGE_S; }),
               rows.end());
    std::stable_sort(rows.begin(), rows.end(), [](const HistoryRow& a, const HistoryRow& b) { return a.finished_at > b.finished_at; });
    if (rows.size() > HISTORY_MAX_ROWS) rows.resize(HISTORY_MAX_ROWS);
}

HistoryRow history_row(const Job& j)
{
    HistoryRow h;
    h.job_id      = j.id;
    h.title       = j.title;
    h.printer     = j.attempt.printer.empty() ? j.target_printer : j.attempt.printer;
    h.result      = j.state;
    h.created     = j.created;
    h.started_at  = j.attempt.started_at;
    h.finished_at = j.finished_at;
    h.archive_id  = j.attempt.archive_id;
    return h;
}

// ---- revisions and caps ---------------------------------------------------------------------------------------

RevCheck check_rev(long long current, const json& body)
{
    if (!body.is_object() || !body.contains("rev") || !body["rev"].is_number_integer()) return RevCheck::Missing;
    return body["rev"].get<long long>() == current ? RevCheck::Ok : RevCheck::Stale;
}

std::size_t open_jobs(const Document& d)
{
    return (std::size_t) std::count_if(d.jobs.begin(), d.jobs.end(), [](const Job& j) { return is_open(j.state); });
}

std::uint64_t payload_bytes(const Document& d)
{
    std::uint64_t n = 0;
    for (const Job& j : d.jobs)
        if (keeps_payload(j.state)) n += j.payload_size;
    return n;
}

CapCheck can_add(const Document& d, std::uint64_t new_payload_bytes)
{
    if (open_jobs(d) + 1 > MAX_OPEN_JOBS) return CapCheck::TooManyJobs;
    const std::uint64_t held = payload_bytes(d);
    if (new_payload_bytes > MAX_PAYLOAD_BYTES || held > MAX_PAYLOAD_BYTES - new_payload_bytes) return CapCheck::TooManyBytes;
    return CapCheck::Ok;
}

} // namespace WorkList
} // namespace Slic3r
