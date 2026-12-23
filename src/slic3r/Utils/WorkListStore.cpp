#include "WorkListStore.hpp"

#include <algorithm>
#include <cctype>
#include <random>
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
    else if (post && rest.compare(0, 6, "/jobs/") == 0) {
        std::string tail = rest.substr(6), verb;
        const size_t slash = tail.find('/');
        if (slash != std::string::npos) {
            verb = tail.substr(slash + 1);
            tail = tail.substr(0, slash);
        }
        if (!valid_job_id(tail)) return Route();
        r.id = tail;
        if (verb.empty()) r.kind = Route::Kind::Edit;
        else if (verb == "move") r.kind = Route::Kind::Move;
        else if (verb == "remove") r.kind = Route::Kind::Remove;
        else return Route();
    } else if (post && rest.compare(0, 10, "/printers/") == 0 && rest.size() > 22 &&
               rest.compare(rest.size() - 12, 12, "/plate_clear") == 0) {
        r.id = rest.substr(10, rest.size() - 22);
        if (r.id.empty() || r.id.size() > 400 || r.id.find('/') != std::string::npos) return Route();
        r.kind = Route::Kind::PlateClear;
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
            const int unknown = recover_after_restart(m_doc);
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
    o["plate_tokens"] = json::object();
    for (const auto& kv : m_doc.tokens) {
        const PlateToken& t       = kv.second;
        const bool        spent   = t.used || t.voided;
        const bool        expired = now - t.created > TOKEN_MAX_AGE_S;
        o["plate_tokens"][kv.first] = { { "created", t.created }, { "by", t.by }, { "age_s", now > t.created ? now - t.created : 0 },
                                        { "active", !spent && !expired }, { "used", t.used }, { "voided", t.voided },
                                        { "void_reason", t.void_reason } };
    }
    o["settings"] = { { "stagger_s", m_doc.settings.stagger_s } };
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

} // namespace WorkList
} // namespace Slic3r
