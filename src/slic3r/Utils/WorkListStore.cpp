#include "WorkListStore.hpp"
#include "WorkListCompat.hpp"
#include "WorkListDispatch.hpp"
#include "WorkListDispatcher.hpp"

#include <algorithm>
#include <cctype>
#include <random>
#include <set>
#include <sstream>

#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <openssl/evp.h>

namespace Slic3r {
namespace WorkList {

namespace fs = boost::filesystem;
using json   = nlohmann::json;

static constexpr std::uintmax_t MAX_THUMBNAIL_BYTES = 4u << 20;
static constexpr size_t         MAX_NOTE            = 1000;
static constexpr size_t         MAX_TITLE           = 300;

// UTF-8 strings in, UTF-8 strings out, whatever the process's narrow code page is.
static fs::path upath(const std::string& s)
{
#ifdef _WIN32
    return fs::path(boost::nowide::widen(s));
#else
    return fs::path(s);
#endif
}

static std::string ustr(const fs::path& p)
{
#ifdef _WIN32
    return boost::nowide::narrow(p.wstring());
#else
    return p.string();
#endif
}

static bool read_text(const fs::path& p, std::string& out)
{
    boost::nowide::ifstream f(ustr(p), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

static bool write_atomic(const fs::path& p, const std::string& data, unsigned seq)
{
    const fs::path tmp = upath(ustr(p) + ".tmp." + std::to_string(seq));
    {
        boost::nowide::ofstream f(ustr(tmp), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << data;
        f.flush();
        if (!f) return false;
    }
    boost::system::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

static std::string sval(const json& j, const char* key)
{
    if (!j.is_object()) return std::string();
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

static json error_body(const std::string& code, const std::string& text) { return json{ { "error", text }, { "code", code } }; }
static Reply err(int status, const std::string& code, const std::string& text) { return Reply{ status, error_body(code, text) }; }

static std::string lower_ascii_name(std::string s)
{
    for (char& c : s) c = (char) std::tolower((unsigned char) c);
    return s;
}

static bool ends_with(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// A file name the store keeps: the extension stays, everything odd becomes '_'.
static std::string safe_name(const std::string& name)
{
    const std::string l   = lower_ascii_name(name);
    const std::string ext = ends_with(l, ".gcode.3mf") ? ".gcode.3mf" : ".gcode";
    std::string       stem = name.substr(0, name.size() - std::min(name.size(), ext.size()));
    std::string       out;
    for (unsigned char c : stem) out += (std::isalnum(c) || c == '-' || c == '_' || c == '.') && c < 128 ? (char) c : '_';
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.size() > 100) out.resize(100);
    if (out.empty()) out = "job";
    return out + ext;
}

std::string Store::sha256_file(const std::string& path)
{
    boost::nowide::ifstream f(path, std::ios::binary);
    if (!f) return std::string();
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return std::string();
    std::string out;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1) {
        std::vector<char> buf(1 << 16);
        bool              ok = true;
        while (f) {
            f.read(buf.data(), (std::streamsize) buf.size());
            const std::streamsize n = f.gcount();
            if (n > 0 && EVP_DigestUpdate(ctx, buf.data(), (size_t) n) != 1) { ok = false; break; }
        }
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int  len = 0;
        if (ok && EVP_DigestFinal_ex(ctx, md, &len) == 1) {
            static const char* hexd = "0123456789abcdef";
            for (unsigned int i = 0; i < len; ++i) {
                out += hexd[md[i] >> 4];
                out += hexd[md[i] & 15];
            }
        }
    }
    EVP_MD_CTX_free(ctx);
    return out;
}

Route parse_route(const std::string& method, const std::string& rest)
{
    Route r;
    const bool get = method == "GET", post = method == "POST";
    if (get && (rest.empty() || rest == "/")) r.kind = Route::Kind::List;
    else if (get && rest == "/history") r.kind = Route::Kind::History;
    else if (post && rest == "/jobs") r.kind = Route::Kind::Add;
    else if (post && rest == "/pause") r.kind = Route::Kind::Pause;
    else if (post && rest == "/tickets/redeem") r.kind = Route::Kind::Redeem;
    else if ((post || get) && rest.compare(0, 6, "/jobs/") == 0) {
        std::string tail = rest.substr(6), verb;
        const size_t slash = tail.find('/');
        if (slash != std::string::npos) {
            verb = tail.substr(slash + 1);
            tail = tail.substr(0, slash);
        }
        if (!valid_job_id(tail)) return Route();
        r.id = tail;
        if (get) {
            if (verb == "payload") r.kind = Route::Kind::Payload;
            else return Route();
        } else if (verb.empty()) r.kind = Route::Kind::Edit;
        else if (verb == "move") r.kind = Route::Kind::Move;
        else if (verb == "remove") r.kind = Route::Kind::Remove;
        else if (verb == "start") r.kind = Route::Kind::Start;
        else if (verb == "outcome") r.kind = Route::Kind::Outcome;
        else if (verb == "handoff") r.kind = Route::Kind::HandOff;
        else if (verb == "requeue") r.kind = Route::Kind::Requeue;
        else if (verb == "printed") r.kind = Route::Kind::Printed;
        else return Route();
    } else if (post && rest == "/settings") {
        r.kind = Route::Kind::Settings; // PR 7
    } else if (post && rest.compare(0, 10, "/printers/") == 0) {
        // printers/<id>/plate_clear, PR 7: printers/<id>/rule, printers/<id>/resume
        const size_t slash = rest.find_last_of('/');
        if (slash <= 10) return Route();
        const std::string verb = rest.substr(slash + 1);
        r.id                   = rest.substr(10, slash - 10);
        if (r.id.empty() || r.id.size() > 400 || r.id.find('/') != std::string::npos) return Route();
        if (verb == "plate_clear") r.kind = Route::Kind::PlateClear;
        else if (verb == "rule") r.kind = Route::Kind::Rule;
        else if (verb == "resume") r.kind = Route::Kind::Resume;
        else return Route();
    }
    return r;
}

Store::Store(const std::string& dir) : m_dir(dir) {}

std::string Store::job_dir(const std::string& id) const { return ustr(upath(m_dir) / "files" / upath(id)); }

std::string Store::payload_path(const std::string& job_id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const Job& j : m_doc.jobs)
        if (j.id == job_id && !j.payload_name.empty()) return ustr(upath(job_dir(j.id)) / upath(j.payload_name));
    return std::string();
}

void Store::drop_payload(const std::string& id)
{
    if (!valid_job_id(id)) return; // never a path outside files/
    boost::system::error_code ec;
    fs::remove_all(upath(job_dir(id)), ec);
}

std::string Store::new_job_id()
{
    static const char* hexd = "0123456789abcdef";
    std::random_device rd;
    std::string        id;
    for (int i = 0; i < 4; ++i) {
        unsigned v = rd() ^ (++m_seq * 2654435761u);
        for (int k = 0; k < 4; ++k, v >>= 4) id += hexd[v & 15];
    }
    return id;
}

void Store::load(Time now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    boost::system::error_code   ec;
    fs::create_directories(upath(m_dir) / "files", ec);
    m_doc = Document();
    m_notice.clear();
    const fs::path file = upath(m_dir) / "worklist.json";
    std::string    text;
    if (fs::exists(file, ec) && read_text(file, text)) {
        ParseResult r = parse_document(text);
        if (!r.ok) {
            // Garbage never throws and is never lost: set aside, start empty (and paused).
            const fs::path aside = upath(ustr(file) + ".broken-" + std::to_string(now));
            fs::rename(file, aside, ec);
            m_notice = "The Work List file could not be read (" + r.error + "); it was set aside as " + ustr(aside.filename()) +
                       " and the list starts empty.";
        } else {
            m_doc = std::move(r.doc);
            if (r.dropped_jobs > 0)
                m_notice = std::to_string(r.dropped_jobs) + " job(s) in the Work List file could not be read and were left out.";
            std::set<std::string> was_sending; // PR 8: a person's send interrupted by the stop
            for (const Job& j : m_doc.jobs)
                if (j.state == State::Sending) was_sending.insert(j.id);
            const int unknown = recover_after_restart(m_doc);
            // PR 7: a stagger stamp from the future (a clock set back) starts the gap fresh.
            if (m_doc.last_start_at > now + CLOCK_SKEW_S) m_doc.last_start_at = now;
            // An automatic send interrupted by the stop: its lane waits for a person (design 9).
            // PR 8: so does a person's send that this restart made Unknown.
            for (const Job& j : m_doc.jobs)
                if (j.state == State::Unknown && (j.attempt.trigger == "auto" || was_sending.count(j.id)) && !j.attempt.printer.empty()) {
                    Rule& rl = m_doc.rules[j.attempt.printer];
                    if (!rl.lane_paused) {
                        rl.lane_paused       = true;
                        rl.lane_pause_reason = "An automatic send was interrupted when the hub stopped.";
                    }
                }
            if (unknown > 0) {
                if (!m_notice.empty()) m_notice += " ";
                m_notice += std::to_string(unknown) +
                            " job(s) were being sent when the hub stopped. Check the printer, then mark each one as printed or queue it again.";
                ++m_doc.rev;
                save_locked();
            }
        }
    }
    m_history.clear();
    std::string htext;
    if (read_text(upath(m_dir) / "history.json", htext)) {
        m_history                 = parse_history(htext);
        const size_t before       = m_history.size();
        prune_history(m_history, now);
        if (m_history.size() != before) save_history_locked();
    }
}

bool Store::save_locked() { return write_atomic(upath(m_dir) / "worklist.json", document_to_json(m_doc).dump(1), ++m_seq); }

void Store::save_history_locked() { write_atomic(upath(m_dir) / "history.json", history_to_json(m_history).dump(1), ++m_seq); }

json Store::list_locked(Time now) const
{
    json o;
    o["rev"]    = m_doc.rev;
    o["paused"] = m_doc.paused;
    o["jobs"]   = json::array();
    for (const Job& j : m_doc.jobs) o["jobs"].push_back(job_display_json(j));
    o["rules"] = json::object();
    for (const auto& kv : m_doc.rules)
        o["rules"][kv.first] = { { "auto_start", kv.second.auto_start }, { "lane_paused", kv.second.lane_paused },
                                 { "lane_pause_reason", kv.second.lane_pause_reason } };
    // PR 7: why each automatic job waits, as the last scheduler tick saw it (memory only).
    for (json& row : o["jobs"]) {
        const auto w = m_auto_waits.find(row.value("id", std::string()));
        if (w != m_auto_waits.end()) {
            row["auto_wait"] = { { "reason", block_name(w->second.reason) }, { "printer_name", w->second.printer },
                                 { "text", wait_text(w->second.reason, w->second.printer) } };
            // Follow-up on #1566: no window, and the hub cannot start a hidden EdgeSlicer for it either.
            if (w->second.reason == Block::NeedsSlicer && m_doc.settings.hidden_dispatcher && !m_dispatcher_blocked.empty()) {
                row["auto_wait"]["dispatcher_blocked"] = m_dispatcher_blocked;
                row["auto_wait"]["text"] = "Waiting: no EdgeSlicer window is open, and the hidden one cannot start it: " + m_dispatcher_blocked +
                                           ". Open EdgeSlicer on this PC once to fix that.";
            }
        }
    }
    o["plate_tokens"] = json::object();
    for (const auto& kv : m_doc.tokens) {
        const PlateToken& t       = kv.second;
        const bool        spent   = t.used || t.voided;
        const bool        expired = now - t.created > TOKEN_MAX_AGE_S;
        o["plate_tokens"][kv.first] = { { "created", t.created }, { "by", t.by }, { "age_s", now > t.created ? now - t.created : 0 },
                                        { "active", !spent && !expired }, { "used", t.used }, { "voided", t.voided },
                                        { "void_reason", t.void_reason } };
    }
    // PR 5: the last dry run per job, and whether a dispatch is in flight.
    for (json& row : o["jobs"]) {
        const auto d = m_dry_runs.find(row.value("id", std::string()));
        if (d != m_dry_runs.end()) row["dry_run"] = d->second;
    }
    o["dispatch_running"] = dispatch_running_locked(now);
    json quiet = nullptr;
    if (m_doc.settings.quiet.start_min >= 0)
        quiet = { { "start_min", m_doc.settings.quiet.start_min }, { "end_min", m_doc.settings.quiet.end_min } };
    o["settings"]      = { { "stagger_s", m_doc.settings.stagger_s }, { "quiet_hours", quiet },
                           { "hidden_dispatcher", m_doc.settings.hidden_dispatcher } }; // PR 10
    if (m_doc.settings.hidden_dispatcher && !m_dispatcher_blocked.empty()) o["dispatcher_blocked"] = m_dispatcher_blocked;
    o["last_start_at"] = m_doc.last_start_at;
    o["caps"]     = { { "open_jobs", open_jobs(m_doc) }, { "max_open_jobs", MAX_OPEN_JOBS }, { "payload_bytes", payload_bytes(m_doc) },
                      { "max_payload_bytes", MAX_PAYLOAD_BYTES } };
    if (!m_notice.empty()) o["notice"] = m_notice;
    return o;
}

Reply Store::list(Time now) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return Reply{ 200, list_locked(now) };
}

Reply Store::list(Time now, const json& rows) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    json o = list_locked(now);
    annotate_list(o, m_doc, rows, now);
    return Reply{ 200, o };
}

Reply Store::history() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return Reply{ 200, history_to_json(m_history) };
}

Document Store::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_doc;
}

std::string Store::notice() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_notice;
}

Reply Store::stale_locked() const
{
    json b    = error_body("stale", "The Work List changed since this list was read.");
    b["rev"]  = m_doc.rev;
    b["list"] = list_locked(0);
    return Reply{ 409, b };
}

#define WL_CHECK_REV(body)                                                                                     \
    do {                                                                                                       \
        const RevCheck rc_ = check_rev(m_doc.rev, (body));                                                     \
        if (rc_ == RevCheck::Missing) return err(400, "rev_required", "Say which revision of the list this change was made on."); \
        if (rc_ == RevCheck::Stale) return stale_locked();                                                     \
    } while (0)

// The target of a job, checked against what the hub knows (D8, D21).
static Reply check_target(const Job& j, const json& printer_row, Time now)
{
    if (!j.target_printer.empty()) {
        if (!printer_row.is_object()) return err(404, "unknown_printer", "That printer is not known to this hub.");
        const Printer p = printer_from_row(printer_row, now);
        if (!capability(p).can_target) return err(400, "not_a_target", "That printer cannot take Work List jobs.");
        // A file whose model could not be read may only go to one named printer (it never starts
        // by itself); otherwise the printer must be the model the file was sliced for.
        if (!j.model.empty() && !model_matches(j.model, p.model))
            return err(409, "model_mismatch", "This file was sliced for " + j.model + ", and that printer is a " + p.model + ".");
        return Reply{};
    }
    if (j.model.empty()) return err(400, "model_unknown", "The printer model of this file is not known: pick one printer for it.");
    if (!model_matches(j.target_model, j.model))
        return err(409, "model_mismatch", "This file was sliced for " + j.model + ", not for " + j.target_model + ".");
    return Reply{};
}

Reply Store::add(const json& body, const json& printer_row, const std::string& source, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    const std::string file  = sval(body, "file");
    const std::string thumb = sval(body, "thumbnail");
    const json        meta  = body.contains("job") && body["job"].is_object() ? body["job"] : json::object();

    // The file first (outside the lock: it may be big).
    boost::system::error_code ec;
    const fs::path            src = upath(file);
    if (file.empty() || !fs::is_regular_file(src, ec)) return err(400, "no_file", "The file to queue was not found.");
    const std::string name = ustr(src.filename());
    const std::string lname = lower_ascii_name(name);
    if (!ends_with(lname, ".gcode") && !ends_with(lname, ".gcode.3mf"))
        return err(400, "not_sliced", "Only sliced files (.gcode, .gcode.3mf) can be queued.");
    const std::uintmax_t size = fs::file_size(src, ec);
    if (ec || size == 0) return err(400, "no_file", "The file to queue is empty or cannot be read.");
    if (!thumb.empty()) {
        const fs::path t = upath(thumb);
        if (!ends_with(lower_ascii_name(thumb), ".png") || !fs::is_regular_file(t, ec) || fs::file_size(t, ec) > MAX_THUMBNAIL_BYTES)
            return err(400, "bad_thumbnail", "The thumbnail must be a PNG file under 4 MB.");
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    switch (can_add(m_doc, (std::uint64_t) size)) {
    case CapCheck::TooManyJobs:
        return err(409, "too_many_jobs", "The Work List holds " + std::to_string(MAX_OPEN_JOBS) + " open jobs, its limit. Remove some first.");
    case CapCheck::TooManyBytes: return err(409, "too_many_bytes", "The Work List's queued files would pass 10 GB, its limit. Remove some first.");
    case CapCheck::Ok: break;
    }

    json jj = meta;
    std::string id;
    do id = new_job_id();
    while (std::any_of(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& x) { return x.id == id; }));
    jj["id"]    = id;
    jj["state"] = "queued";
    jj.erase("attempt");
    jj.erase("block_reason");
    jj.erase("payload");
    jj.erase("finished_at");
    Job j;
    if (!job_from_json(jj, j)) return err(400, "bad_target", "The job needs one printer (sm:, ph: or a Bambu serial) or one printer model.");
    if (j.title.empty()) j.title = name;
    if (j.title.size() > MAX_TITLE) j.title.resize(MAX_TITLE);
    if (j.note.size() > MAX_NOTE) j.note.resize(MAX_NOTE);
    if (j.model.empty()) j.auto_start = false; // never by itself (design 7.2)
    j.created = now;
    j.source  = source == "phone" ? "phone" : "desktop";
    {
        const Reply t = check_target(j, printer_row, now);
        if (t.status != 200) return t;
    }

    // Copy the payload into files/<id>/ and fingerprint the copy.
    const fs::path dir = upath(job_dir(id));
    fs::create_directories(dir, ec);
    j.payload_name       = safe_name(name);
    const fs::path dst   = dir / upath(j.payload_name);
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        drop_payload(id);
        return err(500, "copy_failed", "The file could not be copied into the Work List: " + ec.message());
    }
    j.payload_size   = (std::uint64_t) size;
    j.payload_sha256 = sha256_file(ustr(dst));
    if (!thumb.empty()) {
        fs::copy_file(upath(thumb), dir / "thumbnail.png", fs::copy_options::overwrite_existing, ec);
        j.has_thumbnail = !ec;
    }
    m_doc.jobs.push_back(j);
    ++m_doc.rev;
    if (!save_locked()) {
        m_doc.jobs.pop_back();
        --m_doc.rev;
        drop_payload(id);
        return err(500, "write_failed", "The Work List could not be saved.");
    }
    return Reply{ 200, { { "ok", true }, { "id", id }, { "rev", m_doc.rev }, { "job", job_display_json(j) } } };
}

Reply Store::edit(const std::string& id, const json& body, const json& printer_row, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    if (!is_waiting(it->state)) return err(409, "not_editable", "Only a job that has not been sent yet can be changed.");
    Job j = *it;
    if (body.contains("hold")) {
        if (!body["hold"].is_boolean()) return err(400, "bad_request", "hold must be true or false.");
        j.hold = body["hold"].get<bool>();
    }
    if (body.contains("start")) {
        const std::string s = body["start"].is_string() ? body["start"].get<std::string>() : std::string();
        if (s != "manual" && s != "auto") return err(400, "bad_request", "start must be manual or auto.");
        if (s == "auto" && j.model.empty()) return err(409, "model_unknown", "A file whose printer model is not known never starts by itself.");
        j.auto_start = s == "auto";
    }
    if (body.contains("not_before")) {
        if (!body["not_before"].is_number_integer() || body["not_before"].get<long long>() < 0)
            return err(400, "bad_request", "not_before must be a time in seconds, or 0.");
        j.not_before = body["not_before"].get<long long>();
    }
    if (body.contains("note")) {
        if (!body["note"].is_string()) return err(400, "bad_request", "note must be text.");
        j.note = body["note"].get<std::string>();
        if (j.note.size() > MAX_NOTE) j.note.resize(MAX_NOTE);
    }
    if (body.contains("target")) {
        const json& t = body["target"];
        if (!t.is_object()) return err(400, "bad_target", "target must be {printer} or {model}.");
        j.target_printer = sval(t, "printer");
        j.target_model   = j.target_printer.empty() ? sval(t, "model") : std::string();
        if (!j.target_printer.empty() && !valid_target_id(j.target_printer))
            return err(400, "bad_target", "That printer cannot take Work List jobs.");
        if (j.target_printer.empty() && j.target_model.empty()) return err(400, "bad_target", "target must be {printer} or {model}.");
        const Reply c = check_target(j, j.target_printer.empty() ? json() : printer_row, now);
        if (c.status != 200) return c;
    }
    // The decision is re-made by whoever evaluates next; an edited job waits as Queued.
    j.state        = State::Queued;
    j.block_reason = Block::None;
    *it            = j;
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "job", job_display_json(j) } } };
}

Reply Store::move(const std::string& id, const json& body)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    const std::string before = body.contains("before") && body["before"].is_string() ? body["before"].get<std::string>() : std::string();
    if (!move_before(m_doc.jobs, id, before)) return err(404, "no_job", "No such job (or it cannot move before itself).");
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

Reply Store::remove(const std::string& id, const json& body, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    if (it->state == State::Sending || it->state == State::Printing)
        return err(409, "busy", "This job is on its way to the printer or printing; stop it on the printer card first.");
    // Something that was tried leaves a History row; a job that never left the list does not.
    if (it->state == State::Failed || it->state == State::Cancelled || it->state == State::Unknown) {
        HistoryRow h = history_row(*it);
        if (h.finished_at == 0) h.finished_at = now;
        m_history.push_back(h);
        prune_history(m_history, now);
        save_history_locked();
    }
    m_doc.jobs.erase(it);
    drop_payload(id);
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

Reply Store::set_paused(const json& body)
{
    if (!body.is_object() || !body.contains("paused") || !body["paused"].is_boolean())
        return err(400, "bad_request", "paused must be true or false.");
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool p = body["paused"].get<bool>();
    if (p != m_doc.paused) {
        m_doc.paused = p;
        ++m_doc.rev;
        if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    }
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "paused", m_doc.paused } } };
}

Reply Store::plate_clear(const std::string& printer_id, const json& printer_row, const std::string& by, Time now)
{
    if (!valid_target_id(printer_id)) return err(400, "not_a_target", "That printer cannot take Work List jobs.");
    if (!printer_row.is_object()) return err(404, "unknown_printer", "That printer is not known to this hub.");
    if (printer_row.contains("stale") && !(printer_row["stale"].is_boolean() && !printer_row["stale"].get<bool>()))
        return err(409, "status_unknown", "The printer's status is out of date; wait until it reports again.");
    const Printer p = printer_from_row(printer_row, now);
    if (p.id != printer_id) return err(404, "unknown_printer", "That printer is not known to this hub.");
    if (!can_confirm_plate(p)) {
        const std::string why = state_busy(p.state) ? "The printer is busy; the plate can be confirmed once it is idle or finished."
                                                    : "The printer's status is not known right now; the plate can be confirmed once it reports.";
        return err(409, "plate_not_offered", why);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_doc.tokens[printer_id] = make_token(p, by, now);
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "printer", printer_id }, { "created", now } } };
}

// ---- PR 5: a person's Start, the dispatch ticket, following the printer ----------------------------------

static Time wl_int(const json& j, const char* key, Time def)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) return def;
    return j[key].get<Time>();
}

static bool wl_true(const json& j, const char* key) { return j.is_object() && j.contains(key) && j[key].is_boolean() && j[key].get<bool>(); }

// The words a refused Start shows (the page maps the code too; this is the fallback text).
static std::string start_refusal_text(Block b)
{
    switch (b) {
    case Block::OnHold: return "This job is on hold. Release the hold first.";
    case Block::ModelMismatch: return "This file was sliced for another printer model.";
    case Block::ManualOnly: return "This printer cannot be started from the Work List. Use Hand off or Export.";
    case Block::LanePaused: return "This printer's lane is paused after a failed or cancelled print.";
    case Block::NeedsSlicer: return "Starting needs an EdgeSlicer window open on this PC.";
    case Block::PrinterOffline: return "The printer is offline.";
    case Block::StatusUnknown: return "The printer's status is not known right now. Wait until it reports again.";
    case Block::PrinterBusy: return "The printer is busy.";
    case Block::NeedsAttention: return "The printer reports an error, or the job needs a look.";
    case Block::NozzleMismatch: return "The printer's nozzle does not match the one this file was sliced for.";
    case Block::FilamentMismatch: return "The filament loaded does not match this file.";
    case Block::PlateNotCleared: return "The plate-clear confirmation is not valid any more. Check the plate and tick it again.";
    case Block::DispatchBusy: return "Another job is being sent right now. Try again in a moment.";
    default: return "This job cannot start right now.";
    }
}

bool Store::dispatch_running_locked(Time now) const
{
    for (const InFlight& f : m_inflight) {
        const Time limit = f.redeemed ? SEND_DEADLINE_S : TICKET_TTL_S;
        if (now <= 0 || now - f.made <= limit) return true;
    }
    return false;
}

bool Store::dispatch_running(Time now) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return dispatch_running_locked(now);
}

// Done / HandedOff (and "It printed"): the job leaves the list for History, its payload is dropped.
void Store::finish_to_history_locked(size_t index, Time now)
{
    if (index >= m_doc.jobs.size()) return;
    HistoryRow h = history_row(m_doc.jobs[index]);
    if (h.finished_at == 0) h.finished_at = now;
    m_history.push_back(h);
    prune_history(m_history, now);
    save_history_locked();
    const std::string id = m_doc.jobs[index].id;
    m_doc.jobs.erase(m_doc.jobs.begin() + (std::ptrdiff_t) index);
    drop_payload(id);
    m_dry_runs.erase(id);
}

Reply Store::start(const std::string& id, const json& body, const json& printer_row, bool executor_available, Time now, const json& rows)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    if (!wl_true(body, "confirm")) return err(400, "confirm_required", "Starting needs the confirm sheet's Start.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    Job& job = *it;
    if (!is_waiting(job.state)) return err(409, "not_startable", "Only a job waiting in the list can be started.");
    // Which printer: the job's own, or the one the person picked for a pool job.
    std::string printer = job.target_printer;
    const std::string asked = sval(body, "printer");
    if (printer.empty()) printer = asked;
    else if (!asked.empty() && asked != printer) return err(409, "wrong_printer", "This job is for another printer.");
    if (printer.empty()) {
        // PR 6: a pool job resolves to a free, compatible printer of its model - but the plate tick
        // is about one printer the person looked at, so the answer names it and the person starts
        // there (the confirm sheet preselects the same one).
        Reply r = err(400, "printer_required", "Pick the printer this job should start on.");
        if (is_pool(job) && rows.is_array()) {
            const Pool pool = resolve_pool(job, rows, m_doc, now);
            if (!pool.printer.empty()) {
                r.body["suggested"] = pool.printer;
                r.body["error"]     = pool.text + " Check its plate and start the job on it.";
            } else if (!pool.text.empty()) {
                r.status        = 409;
                r.body["code"]  = block_name(pool.block);
                r.body["error"] = pool.text;
            }
            r.body["compat"] = pool_json(pool);
        }
        return r;
    }
    if (!valid_target_id(printer)) return err(400, "not_a_target", "That printer cannot take Work List jobs.");
    if (!printer_row.is_object()) return err(404, "unknown_printer", "That printer is not known to this hub.");
    if (printer_row.contains("stale") && !(printer_row["stale"].is_boolean() && !printer_row["stale"].get<bool>()))
        return err(409, "status_unknown", "The printer's status is out of date; wait until it reports again.");
    const Printer p = printer_from_row(printer_row, now);
    if (p.id != printer) return err(404, "unknown_printer", "That printer is not known to this hub.");
    // Bambu without a LAN route (and anything else that cannot be sent): never automated (design 4.1).
    if (!capability(p).can_send)
        return err(409, "manual_only", "This printer cannot be started from the Work List. Use Hand off or Export.");
    // PR 12: only a sheet that said so starts a send through the Snapmaker cloud (the file is stored on
    // Snapmaker's servers). One read while the LAN answered, or the app's, did not.
    if (p.cloud_route && sval(body, "route") != "cloud")
        return err(409, "cloud_route", "This printer answers only through the Snapmaker cloud right now. Press Start on the PC to see what that means and send it.");
    if (!wl_true(body, "plate_clear"))
        return err(400, "plate_not_confirmed", "Tick \"The plate is clear\" after checking the printer's plate.");
    // Another printer of a pool may take it now (PR 6): every refusal of a pool job names it.
    auto suggest = [&](Reply r) {
        if (is_pool(job) && rows.is_array()) {
            const Pool pool = resolve_pool(job, rows, m_doc, now);
            if (!pool.printer.empty() && pool.printer != printer) r.body["suggested"] = pool.printer;
        }
        return r;
    };
    // The click supplies the plate token: offered only while the printer is idle / finished and watched.
    if (!can_confirm_plate(p)) {
        const Block b = !p.online ? Block::PrinterOffline : (state_busy(p.state) ? Block::PrinterBusy : Block::StatusUnknown);
        return suggest(err(409, block_name(b), start_refusal_text(b)));
    }
    const std::string by    = sval(body, "by") == "phone" ? "phone" : "desktop";
    PlateToken        token = make_token(p, by, now);
    const auto        rule_it = m_doc.rules.find(printer);
    const Rule        rule    = rule_it == m_doc.rules.end() ? Rule() : rule_it->second;
    Context           ctx;
    ctx.now                = now;
    ctx.paused             = m_doc.paused;
    ctx.dispatch_running   = dispatch_running_locked(now);
    ctx.executor_available = executor_available;
    if (ctx.dispatch_running) return err(409, block_name(Block::DispatchBusy), start_refusal_text(Block::DispatchBusy));
    // PR 6: the job against this printer, with the mapping the person picked on the sheet.
    Job checked = job;
    override_mapping(checked, body);
    Report report = check_job(checked, p, loaded_from_row(printer_row), row_name(printer_row));
    const Decision d = decide(job, p, rule, &token, report.compat(), ctx, Trigger::Manual);
    if (!d.start) {
        const bool compat_block = d.reason == Block::ModelMismatch || d.reason == Block::NozzleMismatch || d.reason == Block::FilamentMismatch;
        Reply r = err(409, block_name(d.reason), compat_block && !report.text.empty() ? report.text : start_refusal_text(d.reason));
        r.body["compat"] = report_json(report);
        return suggest(r);
    }

    const bool dry_run = wl_true(body, "dry_run");
    InFlight   f;
    f.ticket  = WorkListDispatch::new_ticket();
    f.job_id  = job.id;
    f.printer = printer;
    f.dry_run = dry_run;
    f.made    = now;
    f.cloud_route = p.cloud_route;
    json ov   = json::object();
    for (const char* k : { "mapping", "ams_mapping" })
        if (body.contains(k) && body[k].is_string() && body[k].get<std::string>().size() < 2000) ov[k] = body[k];
    // What the person accepted on the PC's sheet, for the send's own check. The phone has no such sheet.
    if (by != "phone" && body.contains("accept_warnings") && WorkListDispatch::valid_warning_ids(body["accept_warnings"]))
        ov["accept_warnings"] = body["accept_warnings"];
    f.overrides = ov;
    f.attempt_id = WorkListDispatch::new_ticket().substr(0, 12);
    if (!dry_run) {
        // Persisted before anything leaves the PC (design 4.3): a hub that stops now finds Unknown.
        Attempt a;
        a.id         = f.attempt_id;
        a.printer    = printer;
        a.started_at = now;
        a.file       = job.payload_name;
        a.trigger       = "manual";
        a.token_created = token.created;
        a.token_by      = token.by;
        EventArgs ea;
        ea.attempt = a;
        ea.now     = now;
        const Job  before      = job;
        const Time before_last = m_doc.last_start_at;
        m_doc.last_start_at    = now; // the stagger counts from every start (PR 7)
        if (!apply(job, Event::Dispatch, ea)) return err(409, "not_startable", "This job cannot be started now.");
        token.used             = true;
        const auto old_token   = m_doc.tokens.find(printer);
        const bool had_token   = old_token != m_doc.tokens.end();
        const PlateToken saved = had_token ? old_token->second : PlateToken();
        m_doc.tokens[printer]  = token;
        ++m_doc.rev;
        if (!save_locked()) {
            job                 = before;
            m_doc.last_start_at = before_last;
            if (had_token) m_doc.tokens[printer] = saved;
            else m_doc.tokens.erase(printer);
            --m_doc.rev;
            return err(500, "write_failed", "The Work List could not be saved.");
        }
    }
    m_dry_runs.erase(job.id);
    m_inflight.push_back(f);
    return Reply{ 200, { { "ok", true }, { "ticket", f.ticket }, { "attempt", f.attempt_id }, { "printer", printer }, { "dry_run", dry_run },
                         { "rev", m_doc.rev }, { "compat", report_json(report) } } };
}

Reply Store::redeem(const json& body, Time now)
{
    const std::string ticket = sval(body, "ticket");
    if (!WorkListDispatch::valid_ticket(ticket)) return err(400, "bad_ticket", "That is not a dispatch ticket.");
    std::lock_guard<std::mutex> lock(m_mutex);
    auto f = std::find_if(m_inflight.begin(), m_inflight.end(), [&](const InFlight& x) { return x.ticket == ticket; });
    if (f == m_inflight.end() || f->redeemed) return err(410, "ticket_gone", "This ticket was used already or is unknown.");
    if (now - f->made > TICKET_TTL_S) return err(410, "ticket_expired", "This ticket expired.");
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == f->job_id; });
    if (it == m_doc.jobs.end()) {
        m_inflight.erase(f);
        return err(410, "no_job", "The job is gone.");
    }
    if (!f->dry_run && (it->state != State::Sending || it->attempt.id != f->attempt_id)) {
        m_inflight.erase(f);
        return err(409, "not_sending", "The job is no longer being sent.");
    }
    if (f->dry_run && !is_waiting(it->state)) {
        m_inflight.erase(f);
        return err(409, "not_startable", "The job is not waiting any more.");
    }
    f->redeemed = true;
    f->made     = now; // the send deadline counts from here
    const std::string path = it->payload_name.empty() ? std::string() : ustr(upath(job_dir(it->id)) / upath(it->payload_name));
    return Reply{ 200, { { "ok", true }, { "job", job_to_json(*it) }, { "printer", f->printer }, { "attempt", f->attempt_id },
                         { "dry_run", f->dry_run }, { "overrides", f->overrides }, { "payload_path", path },
                         { "trigger", f->automatic ? "auto" : "manual" },
                         { "route", f->cloud_route ? "cloud" : "" },
                         { "token_snapshot", { { "job", f->token_snapshot.job }, { "job_id", f->token_snapshot.job_id },
                                               { "state", f->token_snapshot.state } } },
                         { "payload_name", it->payload_name }, { "payload_size", it->payload_size }, { "payload_sha256", it->payload_sha256 } } };
}

Reply Store::outcome_locked(const std::string& id, const json& body, Time now)
{
    const std::string attempt = sval(body, "attempt"), result = sval(body, "result");
    auto f = std::find_if(m_inflight.begin(), m_inflight.end(), [&](const InFlight& x) { return x.job_id == id && x.attempt_id == attempt; });
    if (f == m_inflight.end()) return err(409, "no_dispatch", "No send of this job is waiting for an answer.");
    const bool dry = f->dry_run;
    m_inflight.erase(f);
    std::string error = plain_reason(sval(body, "error"));
    if (error.size() > 1000) error.resize(1000);
    if (dry) {
        m_dry_runs[id] = { { "ok", result == "dry_run" }, { "error", error }, { "at", now },
                           { "details", body.contains("details") && body["details"].is_object() ? body["details"] : json::object() } };
        return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "dry_run", true } } };
    }
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end() || it->state != State::Sending || it->attempt.id != attempt)
        return err(409, "not_sending", "The job is no longer being sent.");
    EventArgs ea;
    ea.now = now;
    Event e = Event::SendLost;
    if (result == "sent") e = Event::SendOk;
    else if (result == "failed") e = Event::SendFailed;
    // PR 12: nothing was started. An automatic send is tried once, so it fails (and its lane waits) instead.
    else if (result == "returned") e = it->attempt.trigger == "auto" ? Event::SendFailed : Event::SendReturned;
    else if (result == "lost" || result == "dry_run") e = Event::SendLost; // a dry run answer to a real send: look at it
    else return err(400, "bad_result", "result must be sent, failed, returned, lost or dry_run.");
    if (!apply(*it, e, ea)) return err(409, "not_sending", "The job is no longer being sent.");
    it->attempt.error = error;
    // PR 7: an automatic send is tried once. Whatever went wrong, its lane waits for a person.
    if (it->attempt.trigger == "auto" && e != Event::SendOk) {
        const bool lost = e == Event::SendLost;
        pause_lane_locked(it->attempt.printer, lost ? "An automatic send may or may not have reached the printer: check it."
                                                    : "An automatic send failed: " + (error.empty() ? std::string("no reason given") : error));
        notice_locked(lost ? "error" : "failed", "error", lost ? "Work List: check the printer" : "Work List: automatic start failed",
                      (lost ? "The send of \"" + it->title + "\" may have reached the printer. Check it, then mark the job." 
                            : "\"" + it->title + "\" did not start: " + (error.empty() ? std::string("no reason given") : error)) +
                          " Automatic starts on this printer wait until you resume its lane.",
                      lost ? "worklist_unknown" : "worklist_failed", &*it, it->attempt.printer);
    } else if (it->attempt.trigger == "auto") {
        notice_locked("started", "info", "Work List: started", "\"" + it->title + "\" started by itself.", "worklist_started", &*it,
                      it->attempt.printer);
    } else if (e == Event::SendLost) {
        // PR 8: a person's send in doubt (an Elegoo start that timed out after the upload, a start
        // refused after the file went up) pauses the lane as well: nothing more goes to that
        // printer, by hand or by itself, until a person has looked at it and resumed the lane.
        pause_lane_locked(it->attempt.printer, "A send may or may not have reached the printer: check it.");
        notice_locked("error", "error", "Work List: check the printer",
                      "The send of \"" + it->title + "\" may have reached the printer. Check it, then mark the job. "
                      "Nothing more is sent to this printer until you resume its lane.",
                      "worklist_unknown", &*it, it->attempt.printer);
    }
    if (e == Event::SendOk) {
        it->attempt.sent_at = now;
        const std::string file = sval(body, "file");
        if (!file.empty() && file.size() < 400) it->attempt.file = file;
    }
    const std::string archive = e == Event::SendReturned ? std::string() : sval(body, "archive_id");
    const std::string uid     = e == Event::SendReturned ? std::string() : sval(body, "history_uid");
    if (!archive.empty() && archive.size() < 200) it->attempt.archive_id = archive;
    if (!uid.empty() && uid.size() < 200) it->attempt.history_uid = uid;
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "state", state_name(it->state) } } };
}

Reply Store::outcome(const std::string& id, const json& body, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    return outcome_locked(id, body, now);
}

void Store::dispatch_undelivered(const std::string& ticket, const std::string& why, Time now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto f = std::find_if(m_inflight.begin(), m_inflight.end(), [&](const InFlight& x) { return x.ticket == ticket; });
    if (f == m_inflight.end()) return;
    const std::string id = f->job_id, attempt = f->attempt_id;
    // A window that redeemed the ticket may have begun the send although its answer did not arrive.
    const char* result = f->dry_run ? "dry_run_failed" : (f->redeemed ? "lost" : "failed");
    outcome_locked(id, { { "attempt", attempt }, { "result", result }, { "error", why } }, now);
}

Reply Store::payload(const std::string& id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    if (it->payload_name.empty() || !keeps_payload(it->state)) return err(404, "no_payload", "This job has no file any more.");
    const std::string path = ustr(upath(job_dir(it->id)) / upath(it->payload_name));
    boost::system::error_code ec;
    if (!fs::is_regular_file(upath(path), ec)) return err(404, "no_payload", "This job's file is missing.");
    return Reply{ 200, { { "ok", true }, { "path", path }, { "name", it->payload_name }, { "size", it->payload_size },
                         { "sha256", it->payload_sha256 }, { "title", it->title }, { "target_printer", it->target_printer },
                         { "state", state_name(it->state) }, { "job", job_to_json(*it) } } };
}

Reply Store::hand_off(const std::string& id, const json& body, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    EventArgs ea;
    ea.now = now;
    if (!apply(*it, Event::HandOff, ea)) return err(409, "not_waiting", "Only a job waiting in the list can be handed off.");
    finish_to_history_locked((size_t) (it - m_doc.jobs.begin()), now);
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

Reply Store::requeue(const std::string& id, const json& body)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    if (!apply(*it, Event::Requeue, EventArgs())) return err(409, "not_requeueable", "Only a failed, cancelled or unknown job can be queued again.");
    m_dry_runs.erase(id);
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

Reply Store::printed(const std::string& id, const json& body, Time now)
{
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == id; });
    if (it == m_doc.jobs.end()) return err(404, "no_job", "No such job.");
    EventArgs ea;
    ea.now = now;
    if (!apply(*it, Event::ResolvedPrinted, ea)) return err(409, "not_unknown", "Only a job whose send is in doubt can be marked as printed.");
    finish_to_history_locked((size_t) (it - m_doc.jobs.begin()), now);
    ++m_doc.rev;
    if (!save_locked()) return err(500, "write_failed", "The Work List could not be saved.");
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

int Store::observe_printers(const json& rows, Time now)
{
    std::map<std::string, Printer> printers;
    if (rows.is_array())
        for (const json& r : rows)
            if (r.is_object()) {
                Printer p = printer_from_row(r, now);
                // A row the hub marks stale says nothing.
                if (r.contains("stale") && !(r["stale"].is_boolean() && !r["stale"].get<bool>())) p.watched = false;
                if (!p.id.empty()) printers[p.id] = p;
            }
    std::lock_guard<std::mutex> lock(m_mutex);
    // PR 7: when each printer's state began (only watched, online rows are facts; anything else
    // forgets it, so a finished printer seen again starts its cooldown fresh).
    for (const auto& kv : printers) {
        const Printer& p = kv.second;
        if (!p.watched || !p.online || p.state.empty()) { m_state_seen.erase(p.id); continue; }
        auto it = m_state_seen.find(p.id);
        if (it == m_state_seen.end() || it->second.first != p.state) m_state_seen[p.id] = { p.state, now };
    }
    int  changed = 0;
    bool tokens_changed = false;
    // Tickets nobody redeemed: nothing left the PC, the attempt failed.
    for (size_t i = 0; i < m_inflight.size();) {
        const InFlight f = m_inflight[i];
        if (!f.redeemed && now - f.made > TICKET_TTL_S) {
            outcome_locked(f.job_id, { { "attempt", f.attempt_id }, { "result", f.dry_run ? "dry_run_failed" : "failed" },
                                       { "error", "No EdgeSlicer window picked the job up." } }, now);
            changed += f.dry_run ? 0 : 1;
            continue; // outcome_locked removed it
        }
        if (f.redeemed && now - f.made > SEND_DEADLINE_S) {
            outcome_locked(f.job_id, { { "attempt", f.attempt_id }, { "result", f.dry_run ? "dry_run_failed" : "lost" },
                                       { "error", "No word from the EdgeSlicer window that was sending it. Check the printer." } }, now);
            changed += f.dry_run ? 0 : 1;
            continue;
        }
        ++i;
    }
    // Sending jobs with nothing in flight (an executor that never answered after a hub restart is
    // handled by recover_after_restart): Unknown once the deadline has passed.
    for (Job& j : m_doc.jobs)
        if (j.state == State::Sending && now - j.attempt.started_at > SEND_DEADLINE_S + TICKET_TTL_S &&
            std::none_of(m_inflight.begin(), m_inflight.end(), [&](const InFlight& f) { return f.job_id == j.id; })) {
            EventArgs ea;
            ea.now = now;
            if (apply(j, Event::SendLost, ea)) {
                j.attempt.error = "No word from the EdgeSlicer window that was sending it. Check the printer.";
                // PR 8: a person's send in doubt pauses the lane too (as outcome_locked does).
                pause_lane_locked(j.attempt.printer, j.attempt.trigger == "auto" ? "An automatic send got no answer: check the printer."
                                                                                 : "A send got no answer: check the printer.");
                ++changed;
            }
        }
    for (size_t i = 0; i < m_doc.jobs.size();) {
        Job&       j  = m_doc.jobs[i];
        const auto pi = printers.find(j.attempt.printer);
        if (j.state != State::Printing || pi == printers.end()) { ++i; continue; }
        const Follow f = follow(j, pi->second, now);
        EventArgs    ea;
        ea.now = now;
        if (f == Follow::SeenPrinting) {
            j.attempt.seen_printing = true;
            ++changed;
        } else if (f == Follow::Finished && apply(j, Event::PrinterFinished, ea)) {
            finish_to_history_locked(i, now);
            ++changed;
            continue;
        } else if (f == Follow::Failed && apply(j, Event::PrinterFailed, ea)) {
            j.attempt.error = "The printer reported the print as failed.";
            pause_lane_locked(j.attempt.printer, "The last print failed."); // D14
            ++changed;
        } else if (f == Follow::Cancelled && apply(j, Event::PrinterCancelled, ea)) {
            pause_lane_locked(j.attempt.printer, "The last print was cancelled."); // D14
            ++changed;
        }
        ++i;
    }
    for (auto& kv : m_doc.tokens) {
        const auto pi = printers.find(kv.first);
        if (pi == printers.end()) continue;
        const PlateToken before = kv.second;
        observe(kv.second, pi->second, now);
        if (before.voided != kv.second.voided) tokens_changed = true;
    }
    if (changed > 0 || tokens_changed) {
        ++m_doc.rev;
        save_locked();
    }
    return changed;
}

// ---- PR 7: automatic starts ---------------------------------------------------------------------------------

void Store::pause_lane_locked(const std::string& printer, const std::string& why)
{
    if (!valid_target_id(printer)) return;
    Rule& r = m_doc.rules[printer];
    if (r.lane_paused) return; // the first reason stays: it is the one a person has to look at
    r.lane_paused       = true;
    r.lane_pause_reason = why;
}

void Store::notice_locked(const std::string& kind, const std::string& severity, const std::string& title, const std::string& text,
                          const std::string& code, const Job* job, const std::string& printer)
{
    json e = { { "kind", kind }, { "severity", severity }, { "title", title }, { "text", text }, { "code", code },
               { "printer", { { "id", printer } } } };
    if (job) e["job"] = job->title.empty() ? job->id : job->title;
    if (m_outbox.size() < 200) m_outbox.push_back(e);
}

std::vector<json> Store::take_notices()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<json>           out;
    out.swap(m_outbox);
    return out;
}

Reply Store::set_rule(const std::string& printer_id, const json& body, const json& printer_row, const std::string& source, Time now)
{
    // D13: the auto-start switch is the PC's alone; a token / app route never reaches it.
    if (source != "desktop") return err(403, "pc_only", "Automatic start can only be switched at the PC.");
    if (!body.is_object() || !body.contains("auto_start") || !body["auto_start"].is_boolean())
        return err(400, "bad_request", "auto_start must be true or false.");
    if (!valid_target_id(printer_id)) return err(400, "not_a_target", "That printer cannot take Work List jobs.");
    const bool on = body["auto_start"].get<bool>();
    if (on) {
        if (!wl_true(body, "acknowledged"))
            return err(400, "acknowledge_required", "Read and accept the warning before switching automatic start on.");
        if (!printer_row.is_object()) return err(404, "unknown_printer", "That printer is not known to this hub.");
        const Printer p = printer_from_row(printer_row, now);
        if (p.id != printer_id) return err(404, "unknown_printer", "That printer is not known to this hub.");
        if (!auto_rollout(p))
            return err(409, "manual_only", manual_only_reason(p));
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    Rule& r = m_doc.rules[printer_id];
    if (r.auto_start == on) return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "auto_start", on } } };
    const Rule before = r;
    r.auto_start      = on;
    ++m_doc.rev;
    if (!save_locked()) {
        m_doc.rules[printer_id] = before;
        --m_doc.rev;
        return err(500, "write_failed", "The Work List could not be saved.");
    }
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev }, { "auto_start", on } } };
}

Reply Store::resume_lane(const std::string& printer_id, const json& body, const std::string& source)
{
    if (source != "desktop") return err(403, "pc_only", "A paused lane can only be resumed at the PC in this version.");
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    if (!valid_target_id(printer_id)) return err(400, "not_a_target", "That printer cannot take Work List jobs.");
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    auto it = m_doc.rules.find(printer_id);
    if (it == m_doc.rules.end() || !it->second.lane_paused) return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
    const Rule before = it->second;
    it->second.lane_paused = false;
    it->second.lane_pause_reason.clear();
    ++m_doc.rev;
    if (!save_locked()) {
        it->second = before;
        --m_doc.rev;
        return err(500, "write_failed", "The Work List could not be saved.");
    }
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

Reply Store::set_settings(const json& body, const std::string& source)
{
    if (source != "desktop") return err(403, "pc_only", "The Work List's schedule can only be changed at the PC.");
    if (!body.is_object()) return err(400, "bad_request", "The request must be a JSON object.");
    Settings next;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        next = m_doc.settings;
    }
    if (body.contains("quiet_hours")) {
        const json& q = body["quiet_hours"];
        if (q.is_null()) next.quiet = QuietHours();
        else {
            const Time a = wl_int(q, "start_min", -1), b = wl_int(q, "end_min", -1);
            if (a < 0 || a >= 1440 || b < 0 || b >= 1440 || a == b)
                return err(400, "bad_request", "Quiet hours need a start and an end minute of the day (0-1439), not the same.");
            next.quiet = QuietHours{ (int) a, (int) b };
        }
    }
    if (body.contains("stagger_s")) {
        const Time st = wl_int(body, "stagger_s", -1);
        if (st < DEFAULT_STAGGER_S || st > 24 * 3600)
            return err(400, "bad_request", "The gap between automatic starts is 30 seconds at least, a day at most.");
        next.stagger_s = st;
    }
    // PR 10: the hidden dispatcher. On needs the warning acknowledged (as the auto-start switch);
    // off is always allowed.
    if (body.contains("hidden_dispatcher")) {
        if (!body["hidden_dispatcher"].is_boolean()) return err(400, "bad_request", "hidden_dispatcher must be true or false.");
        const bool on = body["hidden_dispatcher"].get<bool>();
        if (on && !(body.contains("acknowledged") && body["acknowledged"].is_boolean() && body["acknowledged"].get<bool>()))
            return err(400, "acknowledge_required", "Starting a hidden EdgeSlicer for automatic jobs needs the warning acknowledged.");
        next.hidden_dispatcher = on;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    WL_CHECK_REV(body);
    const Settings before = m_doc.settings;
    // Only what this request names changes (a concurrent change of another setting is kept).
    if (!body.contains("quiet_hours")) next.quiet = m_doc.settings.quiet;
    if (!body.contains("stagger_s")) next.stagger_s = m_doc.settings.stagger_s;
    if (!body.contains("hidden_dispatcher")) next.hidden_dispatcher = m_doc.settings.hidden_dispatcher;
    m_doc.settings        = next;
    ++m_doc.rev;
    if (!save_locked()) {
        m_doc.settings = before;
        --m_doc.rev;
        return err(500, "write_failed", "The Work List could not be saved.");
    }
    return Reply{ 200, { { "ok", true }, { "rev", m_doc.rev } } };
}

bool Store::wants_watching(Time now) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (dispatch_running_locked(now)) return true;
    for (const Job& j : m_doc.jobs)
        if (j.state == State::Sending || j.state == State::Printing) return true;
    if (m_doc.paused) return false;
    for (const Job& j : m_doc.jobs) {
        if (!j.auto_start || !is_waiting(j.state) || j.hold) continue;
        if (!j.target_printer.empty()) {
            const auto r = m_doc.rules.find(j.target_printer);
            if (r != m_doc.rules.end() && r->second.auto_start) return true;
        } else if (std::any_of(m_doc.rules.begin(), m_doc.rules.end(), [](const std::pair<const std::string, Rule>& r) { return r.second.auto_start; })) {
            return true; // a pool job: any printer with the switch on may be of its model
        }
    }
    return false;
}

bool Store::follows_through_cloud(const json& rows) const
{
    if (!rows.is_array()) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const Job& j : m_doc.jobs) {
        if (j.state != State::Sending && j.state != State::Printing) continue;
        const std::string& on = j.attempt.printer.empty() ? j.target_printer : j.attempt.printer;
        for (const json& row : rows)
            if (sval(row, "id") == on && sval(row, "route") == "cloud") return true;
    }
    return false;
}

// ---- PR 10: the hidden dispatcher ----------------------------------------------------------------------------

bool Store::hidden_dispatcher_on() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_doc.settings.hidden_dispatcher;
}

Store::DispatcherNeed Store::dispatcher_need(const json& rows, Time now, int minute_of_day) const
{
    DispatcherNeed out;
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<PrinterView> views;
    if (rows.is_array())
        for (const json& r : rows) {
            if (!r.is_object()) continue;
            const auto seen = m_state_seen.find(sval(r, "id"));
            views.push_back(printer_view(r, now, seen == m_state_seen.end() ? 0 : seen->second.second));
        }
    Context ctx;
    ctx.now                = now;
    ctx.minute_of_day      = minute_of_day;
    ctx.paused             = m_doc.paused;
    ctx.quiet              = m_doc.settings.quiet;
    ctx.dispatch_running   = false; // a dispatch in flight does not change whether a window is needed
    ctx.last_start_at      = m_doc.last_start_at;
    ctx.stagger_s          = m_doc.settings.stagger_s;
    ctx.executor_available = false;
    const AutoPlan plan    = plan_auto(m_doc, views, ctx);
    out.jobs               = WorkListDispatcher::jobs_needing_window(m_doc, plan, views, now, minute_of_day);
    out.signature          = WorkListDispatcher::signature(m_doc, out.jobs);
    out.transient          = dispatch_running_locked(now) ||
                    std::any_of(m_doc.jobs.begin(), m_doc.jobs.end(), [](const Job& j) { return j.state == State::Sending; }) ||
                    std::any_of(m_auto_waits.begin(), m_auto_waits.end(),
                                [](const std::pair<const std::string, AutoWait>& w) { return WorkListDispatcher::transient_wait(w.second.reason); });
    return out;
}

bool Store::ticket_open(const std::string& ticket, Time now) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const InFlight& f : m_inflight)
        if (f.ticket == ticket) return now - f.made <= (f.redeemed ? SEND_DEADLINE_S : TICKET_TTL_S);
    return false;
}

void Store::set_dispatcher_blocked(const std::string& why)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dispatcher_blocked = why;
}

std::string Store::dispatcher_blocked() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_dispatcher_blocked;
}

bool Store::keeps_hub(Time now) const
{
    if (!hidden_dispatcher_on()) return false;
    return wants_watching(now);
}

Store::AutoTick Store::auto_tick(const json& rows, bool executor_available, Time now, int minute_of_day)
{
    AutoTick out;
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<PrinterView> views;
    if (rows.is_array())
        for (const json& r : rows) {
            if (!r.is_object()) continue;
            const std::string id   = sval(r, "id");
            const auto        seen = m_state_seen.find(id);
            views.push_back(printer_view(r, now, seen == m_state_seen.end() ? 0 : seen->second.second));
        }
    Context ctx;
    ctx.now                = now;
    ctx.minute_of_day      = minute_of_day;
    ctx.paused             = m_doc.paused;
    ctx.quiet              = m_doc.settings.quiet;
    ctx.dispatch_running   = dispatch_running_locked(now);
    ctx.last_start_at      = m_doc.last_start_at;
    ctx.stagger_s          = m_doc.settings.stagger_s;
    ctx.executor_available = executor_available;
    const AutoPlan plan    = plan_auto(m_doc, views, ctx);

    // What each automatic job waits on (the list overlay), and one notification per job and reason.
    auto name_of = [&](const std::string& id) {
        for (const PrinterView& v : views)
            if (v.p.id == id) return v.name;
        return id;
    };
    m_auto_waits.clear();
    for (const auto& kv : plan.waits) {
        AutoWait w = kv.second;
        m_auto_waits[kv.first] = AutoWait{ w.reason, w.printer.empty() ? std::string() : name_of(w.printer) };
        const auto last = m_notified.find(kv.first);
        const Block before = last == m_notified.end() ? Block::None : last->second;
        // Only what was told is remembered: a reason that flickers through "status not known" or
        // "stagger" and back is not told twice.
        if (should_notify(before, w.reason)) {
            const auto jit = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == kv.first; });
            if (jit != m_doc.jobs.end())
                notice_locked("error", "warning", w.reason == Block::PlateNotCleared ? "Work List: plate clear needed" : "Work List: job waiting",
                              "\"" + jit->title + "\": " + wait_text(w.reason, name_of(w.printer)), std::string("worklist_") + block_name(w.reason),
                              &*jit, w.printer);
            m_notified[kv.first] = w.reason;
        }
    }
    for (auto it = m_notified.begin(); it != m_notified.end();)
        it = plan.waits.count(it->first) ? std::next(it) : m_notified.erase(it);
    if (!plan.has_pick) return out;

    auto jit = std::find_if(m_doc.jobs.begin(), m_doc.jobs.end(), [&](const Job& j) { return j.id == plan.pick.job_id; });
    auto tit = m_doc.tokens.find(plan.pick.printer);
    if (jit == m_doc.jobs.end() || tit == m_doc.tokens.end()) return out; // plan_auto never picks without both
    Job&       job       = *jit;
    PlateToken& token    = tit->second;
    InFlight   f;
    f.ticket         = WorkListDispatch::new_ticket();
    f.job_id         = job.id;
    f.printer        = plan.pick.printer;
    f.made           = now;
    f.overrides      = plan.pick.overrides;
    f.attempt_id     = WorkListDispatch::new_ticket().substr(0, 12);
    f.automatic      = true;
    f.token_snapshot = token.snapshot;
    Attempt a;
    a.id            = f.attempt_id;
    a.printer       = plan.pick.printer;
    a.started_at    = now;
    a.file          = job.payload_name;
    a.trigger       = "auto";
    a.token_created = token.created;
    a.token_by      = token.by;
    EventArgs ea;
    ea.attempt = a;
    ea.now     = now;
    const Job        before_job   = job;
    const PlateToken before_token = token;
    const Time       before_last  = m_doc.last_start_at;
    if (!apply(job, Event::Dispatch, ea)) return out;
    // Written down before anything leaves the PC (design 4.3): Sending, the spent token, the stagger.
    token.used          = true;
    m_doc.last_start_at = now;
    ++m_doc.rev;
    if (!save_locked()) {
        job                 = before_job;
        token               = before_token;
        m_doc.last_start_at = before_last;
        --m_doc.rev;
        return out;
    }
    m_dry_runs.erase(job.id);
    m_auto_waits.erase(job.id);
    m_notified.erase(job.id);
    m_inflight.push_back(f);
    out.ticket  = f.ticket;
    out.job_id  = job.id;
    out.printer = f.printer;
    // PR 8b: a Bambu start goes to the window that has the printer selected and connected, and to no
    // other (decide() only let it through with such a window; any other would select the printer).
    if (rows.is_array())
        for (const json& r : rows)
            if (r.is_object() && sval(r, "id") == f.printer && sval(r, "kind") == "bambu" && r.contains("instance") &&
                r["instance"].is_number_integer())
                out.only_pid = (long) r["instance"].get<long long>();
    return out;
}

} // namespace WorkList
} // namespace Slic3r
