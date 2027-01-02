#include "SnapmakerCloudRoute.hpp"

#include "DeviceControls.hpp"
#include "GUI_App.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/MoonRaker.hpp"
#include "slic3r/Utils/MoonrakerProgress.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <thread>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <openssl/evp.h>
#include <openssl/sha.h>

namespace Slic3r {
namespace GUI {
namespace SnapmakerCloudRoute {

using json = nlohmann::json;

static std::string text_of(const json& j, const char* key)
{
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string();
}

// The words of a JSON-RPC error: a sentence, or Moonraker's {code, message}.
static std::string error_words(const json& reply)
{
    if (!reply.is_object() || !reply.contains("error")) return std::string();
    const json& e = reply["error"];
    if (e.is_string()) return e.get<std::string>();
    const std::string m = text_of(e, "message");
    return m.empty() ? "it reported an error" : m;
}

// ---- the live session -----------------------------------------------------------------------------------

namespace {

class DeviceTabSession : public Session
{
public:
    explicit DeviceTabSession(std::shared_ptr<PrintHost> host) : m_host(std::move(host)), m_mqtt(dynamic_cast<Moonraker_Mqtt*>(m_host.get())) {}
    ~DeviceTabSession() override { watch_pull(nullptr); }

    std::string serial() override { return same_host() && m_mqtt->session_connected() ? m_mqtt->get_sn() : std::string(); }

    Sent request(const std::string& serial, const std::string& method, const json& params, int timeout_ms, json& reply) override
    {
        if (!same_host()) return Sent::Refused;
        struct Wait
        {
            std::mutex              mutex;
            std::condition_variable cv;
            bool                    done { false };
            json                    reply;
        };
        auto wait   = std::make_shared<Wait>();
        auto answer = [wait](const json& r) {
            std::lock_guard<std::mutex> lock(wait->mutex);
            if (wait->done) return;
            wait->done  = true;
            wait->reply = r;
            wait->cv.notify_all();
        };
        switch (m_mqtt->request_to_serial(serial, method, params, answer)) {
        case Moonraker_Mqtt::SerialRequest::NotSent: return Sent::Refused;
        case Moonraker_Mqtt::SerialRequest::Failed: return Sent::NoAnswer;
        case Moonraker_Mqtt::SerialRequest::Sent: break;
        }
        std::unique_lock<std::mutex> lock(wait->mutex);
        if (!wait->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&wait]() { return wait->done; })) {
            wait->done = true; // a late answer is not this request's any more
            return Sent::NoAnswer;
        }
        reply = wait->reply;
        // The session's own timeout ("timeout"), or an answer with nothing in it.
        if (!reply.is_object() || reply.value("error", json()) == json("timeout")) return Sent::NoAnswer;
        return Sent::Answered;
    }

    void watch_pull(std::function<void(const std::string&, const json&)> on_progress) override
    {
        if (m_tap != 0) Moonraker_Mqtt::remove_notification_tap(m_tap);
        m_tap = 0;
        if (on_progress)
            m_tap = Moonraker_Mqtt::add_notification_tap([on_progress](const std::string& serial, const std::string& method, const json& params) {
                if (method == "notify_file_pull_progress") on_progress(serial, params);
            });
    }

private:
    bool same_host() const
    {
        std::shared_ptr<PrintHost> now;
        wxGetApp().get_connect_host(now);
        return m_mqtt != nullptr && now == m_host;
    }

    std::shared_ptr<PrintHost> m_host;
    Moonraker_Mqtt*            m_mqtt { nullptr };
    int                        m_tap { 0 };
};

std::mutex                                s_source_mutex;
std::function<std::shared_ptr<Session>()> s_source;

} // namespace

std::shared_ptr<Session> live_session()
{
    {
        std::lock_guard<std::mutex> lock(s_source_mutex);
        if (s_source) return s_source();
    }
    std::shared_ptr<PrintHost> host;
    wxGetApp().get_connect_host(host);
    if (!host || dynamic_cast<Moonraker_Mqtt*>(host.get()) == nullptr || !SnapmakerLan::is_cloud_host(host->get_host())) return nullptr;
    return std::make_shared<DeviceTabSession>(host);
}

void set_session_source(std::function<std::shared_ptr<Session>()> source)
{
    std::lock_guard<std::mutex> lock(s_source_mutex);
    s_source = std::move(source);
}

// ---- what the printer says --------------------------------------------------------------------------------

json query_params(const std::string& query)
{
    json                     objects = json::object();
    std::vector<std::string> parts;
    boost::split(parts, query, boost::is_any_of("&"), boost::token_compress_on);
    for (const std::string& part : parts) {
        const size_t eq   = part.find('=');
        std::string  name = boost::replace_all_copy(part.substr(0, eq), "%20", " ");
        if (name.empty()) continue;
        if (eq == std::string::npos) {
            objects[name] = nullptr;
            continue;
        }
        std::vector<std::string> fields;
        boost::split(fields, part.substr(eq + 1), boost::is_any_of(","), boost::token_compress_on);
        objects[name] = fields;
    }
    return json{ { "objects", objects } };
}

State read_state(Session& session, const std::string& serial, int timeout_ms)
{
    State out;
    json  reply;
    if (session.request(serial, "printer.objects.query", query_params(SnapmakerLan::status_query()), timeout_ms, reply) != Sent::Answered) return out;
    if (!reply.contains("data") || !reply["data"].is_object() || !reply["data"].contains("status") || !reply["data"]["status"].is_object()) return out;
    const json& status = reply["data"]["status"];
    out.answered       = true;
    out.at             = (long long) std::time(nullptr);
    out.st.online      = true;
    out.st.age_ms      = 0;
    SnapmakerLan::read_status(status, out.st);
    out.heads = SnapmakerLan::toolheads_of(status);
    const MoonrakerProgress::Estimate e = MoonrakerProgress::estimate(MoonrakerProgress::parse_sample(status), MoonrakerProgress::FileMeta());
    out.st.progress    = e.fraction;
    out.st.left_time_s = e.left_s;
    return out;
}

json state_json(const std::string& serial, const State& s)
{
    json j;
    j["serial"]       = serial;
    j["status_at"]    = s.at;
    j["watched"]      = s.answered;
    j["status"]       = s.st.state;
    j["print_status"] = s.st.state;
    j["printing"]     = s.st.printing();
    j["task"]         = s.st.filename;
    j["percent"]      = (int) (s.st.progress * 100 + 0.5);
    j["left_time_s"]  = s.st.left_time_s;
    j["layer"]        = s.st.layer;
    j["total_layers"] = s.st.total_layers;
    j["toolheads"]    = SnapmakerLan::toolheads_json(s.heads);
    if (s.st.state == "error") j["print_error"] = { { "code", "error" }, { "message", s.st.message } };
    else j["print_error"] = nullptr;
    return j;
}

namespace {
std::mutex  s_state_mutex;
std::string s_state_serial;
State       s_state;
std::map<std::string, std::string> s_names; // serial -> the row's name
bool        s_asking { false };
long long   s_asked_ms { -1 };

constexpr long long STATE_TTL_MS  = 4000;  // as a LAN card's (Presence::PROBE_TTL_MS)
constexpr long long IDLE_TTL_MS   = 40000; // nobody looks: only so that the row stays true
constexpr long long SILENCE_S     = 60;    // Presence::SILENCE_MS: no answer for this long is offline
constexpr int       ROW_BUDGET_MS = 2500;  // what one /api/printers waits

long long steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

std::string name_of(const std::string& serial)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    const auto                  it = s_names.find(serial);
    return it == s_names.end() ? std::string("The Snapmaker U1") : it->second;
}

void describe_row(json& row, bool watching)
{
    if (!row.is_object() || text_of(row, "id") != "connect" || text_of(row, "via") != "cloud") return;
    const std::string lan_id = text_of(row, "lan_id");
    if (lan_id.size() <= 3 || lan_id.compare(0, 3, "sm:") != 0) return;
    const std::string        serial  = lan_id.substr(3);
    std::shared_ptr<Session> session = live_session();
    if (!session || session->serial() != serial) return;

    bool ask = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        const long long             now = steady_ms();
        if (!text_of(row, "name").empty()) s_names[serial] = text_of(row, "name");
        if (s_state_serial != serial) {
            s_state_serial = serial;
            s_state        = State();
            s_asked_ms     = -1;
        }
        // One question at a time, whoever polls: the others get the last answer.
        if (!s_asking && (s_asked_ms < 0 || now - s_asked_ms >= (watching ? STATE_TTL_MS : IDLE_TTL_MS))) {
            ask        = true;
            s_asking   = true;
            s_asked_ms = now;
        }
    }
    if (ask) {
        State got;
        try {
            got = read_state(*session, serial, ROW_BUDGET_MS);
        } catch (...) {}
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_asking = false;
        if (got.answered && s_state_serial == serial) s_state = got;
    }
    std::lock_guard<std::mutex> lock(s_state_mutex);
    if (s_state_serial != serial || !s_state.answered || (long long) std::time(nullptr) - s_state.at > SILENCE_S) return;
    row["cloud"] = state_json(serial, s_state);
}

// ---- storing the file -------------------------------------------------------------------------------------

std::string base64_sha256(const std::string& bytes)
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
    unsigned char out[4 * ((SHA256_DIGEST_LENGTH + 2) / 3) + 1];
    const int     n = EVP_EncodeBlock(out, digest, SHA256_DIGEST_LENGTH);
    return std::string(reinterpret_cast<const char*>(out), (size_t) n);
}

std::string etag_of(const std::string& headers)
{
    std::vector<std::string> lines;
    boost::split(lines, headers, boost::is_any_of("\r\n"), boost::token_compress_on);
    for (const std::string& line : lines) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos || !boost::iequals(boost::trim_copy(line.substr(0, colon)), "etag")) continue;
        std::string v = boost::trim_copy(line.substr(colon + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        return v;
    }
    return std::string();
}

bool AccountStorage::ask(const std::string& path, const json& body, json& data, std::string& error)
{
    const HttpAnswer a = m_call("POST", m_api + "/user/device/" + path,
                                { { "Accept", "application/json" },
                                  { "Content-Type", "application/json" },
                                  { "Authorization", m_token.compare(0, 7, "Bearer ") == 0 ? m_token : "Bearer " + m_token } },
                                body.dump());
    if (a.status == 0) {
        error = "Snapmaker's upload service did not answer";
        return false;
    }
    // 0 and 200 are its yes. The HTTP status is no more than a hint: what it makes, it answers with 201.
    const json r     = json::parse(a.body, nullptr, false);
    long long  code  = a.status;
    bool       coded = false;
    if (r.is_object() && r.contains("code")) {
        const std::string said = r["code"].is_number_integer() ? r["code"].dump() : text_of(r, "code");
        coded = !said.empty() && said.size() <= 18 && said.find_first_not_of("0123456789", said[0] == '-' && said.size() > 1 ? 1 : 0) == std::string::npos;
        if (coded) code = std::stoll(said);
    }
    const bool good = coded ? code == 0 || code == 200 : a.status >= 200 && a.status < 300;
    if (!good || !r.is_object())
        BOOST_LOG_TRIVIAL(warning) << "[SnapmakerCloudRoute] " << path << " failed: HTTP " << a.status << ", code " << (coded ? std::to_string(code) : "none");
    if (a.status == 401 || a.status == 403 || (coded && (code == 401 || (code >= 100000 && code <= 199999)))) {
        error = "the Snapmaker account did not accept the upload; sign in again on the Device tab";
        return false;
    }
    if (!good) {
        std::string msg = text_of(r, "msg");
        if (!m_token.empty()) boost::replace_all(msg, m_token, "***");
        error = "Snapmaker's upload service refused the file (" + std::to_string(code) + ")" + (msg.empty() ? std::string() : ": " + msg);
        return false;
    }
    if (!r.is_object()) {
        error = "Snapmaker's upload service gave an answer EdgeSlicer could not read";
        return false;
    }
    data = r.contains("data") ? r["data"] : json();
    return true;
}

bool AccountStorage::find_device(const std::string& serial, std::string& device_id, std::string& error)
{
    // The body the Device tab's page sends: every filter empty.
    json body, rows;
    for (const char* k : { "name", "mac", "sn", "productName", "productCode", "pageIndex", "pageRows" }) body[k] = nullptr;
    if (!ask("list", body, rows, error)) return false;
    if (rows.is_array())
        for (const json& row : rows) {
            if (!row.is_object() || serial.empty() || text_of(row, "sn") != serial || !row.contains("deviceId")) continue;
            const json& id = row["deviceId"];
            device_id      = id.is_string() ? id.get<std::string>() : id.is_number_integer() ? id.dump() : std::string();
            if (!device_id.empty()) return true;
        }
    error = "the signed-in Snapmaker account does not list this printer";
    return false;
}

static bool https(const std::string& url) { return url.compare(0, 8, "https://") == 0; }

bool AccountStorage::put(const std::string& path, const std::string& filename, const std::string& serial, std::function<void(int)> progress,
                         std::string& url, std::string& error)
{
    // The checksums first, a part at a time: a sliced file can be hundreds of MB.
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "the job's file could not be read";
        return false;
    }
    std::vector<std::string> sums;
    std::string              part(PART_SIZE, '\0');
    size_t                   size = 0;
    std::string              whole;
    {
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        bool        ok  = ctx != nullptr && EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1;
        while (ok) {
            in.read(&part[0], (std::streamsize) PART_SIZE);
            const size_t n = (size_t) in.gcount();
            if (n == 0) break;
            size += n;
            ok = EVP_DigestUpdate(ctx, part.data(), n) == 1;
            sums.push_back(base64_sha256(part.substr(0, n)));
        }
        unsigned char digest[SHA256_DIGEST_LENGTH];
        ok = ok && EVP_DigestFinal_ex(ctx, digest, nullptr) == 1;
        if (ctx) EVP_MD_CTX_free(ctx);
        if (!ok || size == 0) {
            error = "the job's file could not be read";
            return false;
        }
        unsigned char out[4 * ((SHA256_DIGEST_LENGTH + 2) / 3) + 1];
        whole = std::string(reinterpret_cast<const char*>(out), (size_t) EVP_EncodeBlock(out, digest, SHA256_DIGEST_LENGTH));
    }
    const bool parts = size > PART_SIZE;

    std::string device_id;
    if (!find_device(serial, device_id, error)) return false;

    json create = { { "fileName", filename }, { "checkSum", whole }, { "contentType", "application/octet-stream" }, { "deviceId", device_id } };
    if (parts) {
        create["uploadParts"] = json::array();
        for (size_t i = 0; i < sums.size(); ++i) create["uploadParts"].push_back({ { "partNumber", (int) i + 1 }, { "checkSum", sums[i] } });
    }
    json data;
    if (!ask("upload/create", create, data, error)) return false;

    auto read_part = [&](size_t index, std::string& bytes) {
        boost::nowide::ifstream f(path, std::ios::binary);
        f.seekg((std::streamoff) (index * PART_SIZE));
        bytes.assign(std::min(PART_SIZE, size - index * PART_SIZE), '\0');
        f.read(&bytes[0], (std::streamsize) bytes.size());
        return (size_t) f.gcount() == bytes.size();
    };
    // One retry per part: the address it goes to stays good for a while.
    auto send = [&](const std::string& to, const std::string& bytes, const std::string& sum, std::string& etag) {
        if (!https(to)) return false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            const HttpAnswer a = m_call("PUT", to, { { "Content-Type", "application/octet-stream" }, { "x-amz-checksum-sha256", sum } }, bytes);
            if (a.status >= 200 && a.status < 300) {
                etag = etag_of(a.headers);
                return true;
            }
            BOOST_LOG_TRIVIAL(warning) << "[SnapmakerCloudRoute] storing a part failed: HTTP " << a.status << " " << a.error;
        }
        return false;
    };

    json        done;
    std::string bytes, etag;
    if (!parts) {
        if (!read_part(0, bytes) || !send(text_of(data, "url"), bytes, whole, etag)) {
            error = "the file could not be stored on Snapmaker's servers";
            return false;
        }
        done = create;
    } else {
        const std::string upload_id = text_of(data, "uploadId");
        auto              give_up   = [&](const std::string& why) {
            json        unused;
            std::string ignored;
            if (!upload_id.empty()) ask("upload/cancel", { { "uploadId", upload_id } }, unused, ignored);
            error = why;
            return false;
        };
        if (!data.is_object() || upload_id.empty() || !data.contains("uploadParts") || !data["uploadParts"].is_array() ||
            data["uploadParts"].size() != sums.size())
            return give_up("Snapmaker's upload service gave an answer EdgeSlicer could not read");
        size_t n = 0;
        for (json& p : data["uploadParts"]) {
            const long long number = p.is_object() && p.contains("partNumber") && p["partNumber"].is_number_integer() ? p["partNumber"].get<long long>() : 0;
            if (number < 1 || (size_t) number > sums.size()) return give_up("Snapmaker's upload service gave an answer EdgeSlicer could not read");
            const size_t i = (size_t) number - 1;
            if (!read_part(i, bytes) || !send(text_of(p, "url"), bytes, sums[i], etag) || etag.empty())
                return give_up("the file could not be stored on Snapmaker's servers");
            p["etag"] = etag;
            if (progress) progress((int) (++n * 100 / sums.size()));
        }
        done             = data;
        done["checkSum"] = whole;
        done["fileName"] = filename;
        done["deviceId"] = device_id;
        done.erase("method");
        done.erase("contentType");
    }
    json stored;
    if (!ask("upload/completed", done, stored, error)) return false;
    for (const char* k : { "url", "filePath" })
        if (url.empty() && https(text_of(stored, k))) url = text_of(stored, k);
    if (url.empty()) {
        error = "Snapmaker's upload service did not say where the file is";
        return false;
    }
    if (progress) progress(100);
    return true;
}

std::shared_ptr<Storage> live_storage()
{
    const std::string token = wxGetApp().sm_get_userinfo()->get_user_token();
    if (token.empty() || !wxGetApp().app_config) return nullptr;
    const bool china = wxGetApp().app_config->get_country_code() == "CN";
    auto       call  = [](const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body) {
        HttpAnswer a;
        Http       http = method == "PUT" ? Http::put2(url) : Http::post(url);
        http.clear_headers(); // nothing of this PC goes along
        for (const auto& h : headers) http.header(h.first, h.second);
        http.timeout_connect(15)
            .timeout_max(method == "PUT" ? 900 : 60)
            .follow_redirects(false)
            .set_post_body(body)
            .on_header_callback([&a](std::string h) { a.headers = std::move(h); })
            .on_complete([&a](std::string b, unsigned s) { a.body = std::move(b); a.status = s; })
            .on_error([&a](std::string b, std::string e, unsigned s) { a.body = std::move(b); a.error = std::move(e); a.status = s; })
            .perform_sync();
        return a;
    };
    return std::make_shared<AccountStorage>(china ? "https://api.snapmaker.cn/api" : "https://id.snapmaker.com/api", token, call);
}

// ---- a print ----------------------------------------------------------------------------------------------

std::string not_ready(const State& s, const std::string& name)
{
    if (!s.answered) return name + " did not answer through the Snapmaker cloud, so what it is doing is not known";
    if (s.st.printing()) return name + " is " + (s.st.state == "paused" ? "paused mid-print" : "printing") + " (" + s.st.filename + ")";
    if (s.st.state.empty()) return name + " did not say what it is doing";
    if (s.st.state == "error") return name + " reports an error" + (s.st.message.empty() ? std::string() : ": " + s.st.message);
    return std::string();
}

namespace {

// What the printer said about its download, from watch_pull's thread.
struct Pull
{
    std::mutex              mutex;
    std::condition_variable cv;
    unsigned                news { 0 };
    int                     percent { 0 };
    bool                    ready { false };
    bool                    started { false };
    std::string             path, error;

    void hear(const json& params)
    {
        const json p = params.is_array() && !params.empty() ? params.front() : params;
        const std::string state = text_of(p, "state");
        std::lock_guard<std::mutex> lock(mutex);
        if (ready || !error.empty()) return;
        if (state == "ready") {
            path  = text_of(p, "path");
            ready = true;
        } else if (state == "downloading" || state == "extracting") {
            if (p.contains("percent") && p["percent"].is_number()) percent = std::max(0, std::min(100, (int) p["percent"].get<double>()));
        } else if (state == "started") {
            // "Done, and its print started". Ours is asked for with auto_start off, so this is another
            // download's - or a firmware that starts anyway. Which one, a person has to look.
            started = true;
            error   = "the printer says that it started a print by itself; check what it is printing";
        } else if (state == "error" || state == "check_error" || state == "extract_error" || state == "save_error" || state == "cancel" ||
                   state == "timeout" || state == "file_in_use") {
            const std::string words = text_of(p, "message");
            error = "the printer could not fetch the file" + (words.empty() ? " (" + state + ")" : ": " + words);
        } else {
            return; // pending, and words we do not know
        }
        ++news;
        cv.notify_all();
    }
};

bool same_file(const std::string& a, const std::string& b)
{
    return boost::filesystem::path(a).filename() == boost::filesystem::path(b).filename();
}

struct Watching
{
    Session& session;
    Watching(Session& s, const std::string& serial, std::shared_ptr<Pull> pull) : session(s)
    {
        session.watch_pull([serial, pull](const std::string& from, const json& params) {
            if (from == serial) pull->hear(params);
        });
    }
    ~Watching() { session.watch_pull(nullptr); }
};

} // namespace

Outcome run_print(const Job& job, Session& session, Storage& storage, const Progress& progress, const std::function<void()>& on_arrived,
                  const Limits& limits, const Options& options)
{
    Outcome    out;
    const auto say  = [&](int pct, const std::string& text) { if (progress) progress(pct, text); };
    const auto fail = [&](const std::string& why) {
        out.error = why;
        return out;
    };
    // Nothing was started: the person selects the printer again and presses Start.
    const auto give_back = [&]() {
        out.returned = true;
        out.error    = session.why();
        if (out.error.empty())
            out.error = "Not started: the Device tab is no longer connected to " + job.printer_name + " through the Snapmaker cloud.";
        return out;
    };
    const auto stopped = [&]() {
        out.cancelled = options.cancelled && options.cancelled();
        return out.cancelled;
    };
    // What stands against going on, by what the printer says it is doing.
    const auto against = [&](const State& s) { return options.start || !s.answered ? not_ready(s, job.printer_name) : std::string(); };
    const auto here = [&]() { return session.serial() == job.serial; };

    const long long began = steady_ms();
    if (!here()) return give_back();
    State state = read_state(session, job.serial, limits.state_ms);
    if (!here()) return give_back();
    if (const std::string why = against(state); !why.empty()) return fail(why + ", so nothing was sent");
    // Without its news nobody would learn that it has the file.
    if (!session.keep_watch()) return give_back();

    // 1. The file, to Snapmaker's servers.
    if (stopped()) return out;
    if (options.another_way && options.another_way()) {
        out.another_way = true;
        return out;
    }
    say(2, "uploading " + job.filename);
    std::string url, error;
    if (!here()) return give_back();
    out.left = true;
    if (!storage.put(job.path, job.filename, job.serial, [&](int pct) { say(2 + pct * 58 / 100, "uploading " + std::to_string(pct) + "%"); }, url, error))
        return stopped() ? out : fail(error.empty() ? std::string("the upload failed") : error);
    if (stopped()) return out;

    // 2. The printer fetches it. It never starts by itself: auto_start stays off.
    long long size = 0;
    {
        boost::nowide::ifstream f(job.path, std::ios::binary | std::ios::ate);
        size = f ? (long long) f.tellg() : 0;
    }
    if (!here()) return give_back();
    say(61, "the printer is fetching the file");
    auto pull = std::make_shared<Pull>();
    {
        Watching watching(session, job.serial, pull);
        json     params = { { "type", "gcode" }, { "url", url }, { "auto_start", false } };
        if (size > 0) params["size"] = size;
        json reply;
        switch (session.request(job.serial, "server.files.pull", params, limits.request_ms, reply)) {
        case Sent::Refused: return give_back();
        case Sent::NoAnswer: return fail("the printer did not answer when it was told to fetch the file; nothing was started");
        case Sent::Answered: break;
        }
        if (reply.contains("error")) return fail("the printer would not fetch the file: " + error_words(reply));
        if (reply.contains("data") && text_of(reply["data"], "state") == "error") return fail("the printer would not fetch the file");

        unsigned                     seen = 0;
        std::unique_lock<std::mutex> lock(pull->mutex);
        auto                         last_news = std::chrono::steady_clock::now();
        while (!pull->ready && pull->error.empty()) {
            pull->cv.wait_for(lock, std::chrono::milliseconds(std::min(1000, limits.pull_silence_ms)));
            const int pct = pull->percent;
            if (pull->news != seen) {
                seen      = pull->news;
                last_news = std::chrono::steady_clock::now();
            }
            if (pull->ready || !pull->error.empty()) break;
            lock.unlock();
            if (!here()) return give_back();
            if (stopped()) return out;
            session.keep_watch(); // whatever it says: the silence below ends it
            say(61 + pct * 30 / 100, "the printer is fetching the file, " + std::to_string(pct) + "%");
            lock.lock();
            if (std::chrono::steady_clock::now() - last_news > std::chrono::milliseconds(limits.pull_silence_ms))
                return fail("the printer did not say that it has the file; nothing was started");
        }
        if (pull->started) {
            out.start_in_doubt = true;
            return fail(pull->error);
        }
        if (!pull->error.empty()) return fail(pull->error + "; nothing was started");
        out.filename = pull->path;
    }
    if (out.filename.compare(0, 7, "gcodes/") == 0) out.filename = out.filename.substr(7);
    while (!out.filename.empty() && out.filename.front() == '/') out.filename.erase(out.filename.begin());
    if (out.filename.empty()) return fail("the printer did not say what it called the file; nothing was started");

    // 3. That it is our file: the page may have had it fetch another one at the same moment.
    {
        long long there = -1;
        for (int i = 0; i < limits.metadata_tries && there < 0; ++i) {
            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(limits.follow_ms));
            json reply;
            const Sent sent = session.request(job.serial, "server.files.metadata", { { "filename", out.filename } }, limits.state_ms, reply);
            if (sent == Sent::Refused) return give_back();
            if (sent == Sent::Answered && reply.contains("data") && reply["data"].is_object() && reply["data"].contains("size") &&
                reply["data"]["size"].is_number())
                there = (long long) reply["data"]["size"].get<double>();
        }
        if (there < 0) return fail("the printer did not confirm the file it fetched; nothing was started");
        if (size > 0 && there != size) return fail("the file the printer has is not the one that was sent; nothing was started");
    }
    out.on_printer = true;
    if (on_arrived) on_arrived();
    if (!options.start) {
        out.ok = true;
        say(100, "uploaded");
        return out;
    }

    // 4. The last look before anything moves: the upload may have taken minutes.
    if (steady_ms() - began > limits.total_ms)
        return fail("the transfer took too long, so the print was not started (the file is on the printer)");
    if (!here()) return give_back();
    state = read_state(session, job.serial, limits.state_ms);
    if (!here()) return give_back();
    if (stopped()) return out;
    if (const std::string why = not_ready(state, job.printer_name); !why.empty()) return fail(why + ", so the print was not started (the file is on the printer)");

    say(95, "setting the toolheads");
    if (!job.mapping_script.empty()) {
        json reply;
        switch (session.request(job.serial, "printer.gcode.script", { { "script", job.mapping_script } }, limits.request_ms, reply)) {
        case Sent::Refused: return give_back();
        case Sent::NoAnswer: return fail("the printer did not confirm which toolheads to use, so the print was not started (the file is on the printer)");
        case Sent::Answered: break;
        }
        if (reply.contains("error")) return fail("the printer refused the toolhead mapping: " + error_words(reply) + " (the file is on the printer)");
    }

    // 5. The start: once, whatever comes back.
    if (!here()) return give_back();
    if (stopped()) return out;
    say(97, "starting the print");
    json       reply;
    const Sent sent = session.request(job.serial, "printer.print.start", { { "filename", out.filename } }, limits.request_ms, reply);
    if (sent == Sent::Refused) return give_back();
    if (sent == Sent::NoAnswer || reply.contains("error")) {
        for (int i = 0; options.look_after_start && i < limits.follow_count; ++i) {
            say(98, "the printer did not confirm the start, looking at it");
            std::this_thread::sleep_for(std::chrono::milliseconds(limits.follow_ms));
            const State after = read_state(session, job.serial, limits.state_ms);
            if (after.answered && after.st.printing() && same_file(after.st.filename, out.filename)) {
                out.printer_state = after.st.state;
                out.ok            = true;
                say(100, "printing");
                return out;
            }
        }
        out.start_in_doubt = true; // as over the LAN: a start that failed may still have run
        return fail(sent == Sent::NoAnswer ? std::string("the printer did not answer the print start (the file is on the printer)")
                                           : "the printer refused the print start: " + error_words(reply) + " (the file is on the printer)");
    }

    // What the printer itself says a moment later, as the LAN send does.
    for (int i = 0; i < limits.follow_count; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(limits.follow_ms));
        const State after = read_state(session, job.serial, limits.state_ms);
        if (!after.answered) continue;
        out.printer_state = after.st.state;
        if (after.st.printing()) break;
        if (after.st.state == "error") {
            out.start_in_doubt = true;
            return fail("the printer refused the print" + (after.st.message.empty() ? std::string() : ": " + after.st.message));
        }
    }
    out.ok = true;
    say(100, out.printer_state == "printing" ? "printing" : "sent");
    return out;
}

} // namespace SnapmakerCloudRoute
} // namespace GUI
} // namespace Slic3r
