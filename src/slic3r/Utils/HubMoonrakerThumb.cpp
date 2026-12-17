#include "HubMoonrakerThumb.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace Slic3r {
namespace HubMoonrakerThumb {

using nlohmann::json;

std::vector<Thumb> parse_metadata(const std::string& body)
{
    std::vector<Thumb> out;
    json               j;
    try { j = json::parse(body); } catch (...) { return out; }
    if (!j.is_object()) return out;
    // Moonraker's HTTP answer wraps it in "result"; a JSON-RPC relay may hand the result itself.
    const json& r = j.contains("result") && j["result"].is_object() ? j["result"] : j;
    if (!r.contains("thumbnails") || !r["thumbnails"].is_array()) return out;
    for (const json& t : r["thumbnails"]) {
        if (!t.is_object() || !t.contains("relative_path") || !t["relative_path"].is_string()) continue;
        Thumb th;
        th.relative_path = t["relative_path"].get<std::string>();
        if (th.relative_path.empty()) continue;
        if (t.contains("width") && t["width"].is_number()) th.width = t["width"].get<int>();
        if (t.contains("height") && t["height"].is_number()) th.height = t["height"].get<int>();
        if (t.contains("size") && t["size"].is_number()) th.size = t["size"].get<long long>();
        out.push_back(std::move(th));
    }
    return out;
}

std::string largest(const std::vector<Thumb>& thumbs)
{
    const Thumb* best = nullptr;
    for (const Thumb& t : thumbs) {
        if (!best) { best = &t; continue; }
        const long long a = (long long) t.width * t.height, b = (long long) best->width * best->height;
        if (a > b || (a == b && t.size > best->size)) best = &t;
    }
    return best ? best->relative_path : std::string();
}

std::string encode_component(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string        out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                          c == '.' || c == '~';
        if (keep) out += (char) c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string metadata_path(const std::string& job) { return "/server/files/metadata?filename=" + encode_component(job); }

// Split on '/', refusing anything that is not a plain relative path. "." segments are dropped.
// A ':' is refused where it could be a scheme (relative_path: "data:", "http://"); a job's own file
// name may hold one, and it is encoded like any other character.
static bool plain_segments(const std::string& path, std::vector<std::string>& out, bool allow_colon)
{
    if (path.empty() || path[0] == '/' || path.find('\\') != std::string::npos ||
        (!allow_colon && path.find(':') != std::string::npos))
        return false;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t      slash = path.find('/', start);
        const std::string seg   = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (seg == "..") return false;
        if (!seg.empty() && seg != ".") out.push_back(seg);
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

std::string thumbnail_path(const std::string& job, const std::string& relative_path)
{
    std::vector<std::string> job_segs, rel_segs;
    if (!plain_segments(job, job_segs, true) || job_segs.empty()) return "";
    if (!plain_segments(relative_path, rel_segs, false) || rel_segs.empty()) return "";
    job_segs.pop_back(); // the file itself: its folder is what relative_path is relative to
    std::string out = "/server/files/gcodes";
    for (const std::string& s : job_segs) out += "/" + encode_component(s);
    for (const std::string& s : rel_segs) out += "/" + encode_component(s);
    return out;
}

bool is_png(const std::string& b)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (b.size() < 8) return false;
    for (int i = 0; i < 8; ++i)
        if ((unsigned char) b[i] != sig[i]) return false;
    return true;
}

Cache::Cache(HttpGet get, Spawn spawn) : Cache(std::move(get), std::move(spawn), Limits()) {}

Cache::Cache(HttpGet get, Spawn spawn, Limits limits)
    : m_get(std::move(get)), m_spawn(std::move(spawn)), m_limits(limits), m_shared(std::make_shared<Shared>())
{}

std::string Cache::get(const std::string& printer, const std::string& base_url, const std::string& job, long long now_ms)
{
    if (printer.empty() || job.empty() || base_url.empty()) return "";
    unsigned generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        auto                        it = m_shared->entries.find(printer);
        if (it != m_shared->entries.end() && it->second.job == job) {
            Entry& e = it->second;
            if (e.state == State::Ready) {
                e.used_ms = now_ms;
                return e.png;
            }
            if (e.state == State::Pending || now_ms < e.next_try_ms) return "";
            // Failed or none, and the wait is over: try again, keeping the backoff it has earned.
            e.state      = State::Pending;
            e.generation = ++m_shared->next_generation;
            generation   = e.generation;
        } else {
            // A printer seen for the first time, or a new job: whatever was held is the old job's.
            Entry e;
            e.job        = job;
            e.state      = State::Pending;
            e.used_ms    = now_ms;
            e.generation = ++m_shared->next_generation;
            generation   = e.generation;
            m_shared->entries[printer] = std::move(e);
        }
        ++m_shared->fetches;
    }
    std::shared_ptr<Shared> sh     = m_shared;
    HttpGet                 http   = m_get;
    Limits                  limits = m_limits;
    try {
        m_spawn([sh, http, limits, printer, base_url, job, generation, now_ms]() {
            fetch(sh, http, limits, printer, base_url, job, generation, now_ms);
        });
    } catch (...) {
        // No thread to run it on: count it as a failure so it is retried later, not never.
        std::lock_guard<std::mutex> lock(sh->mutex);
        auto                        it = sh->entries.find(printer);
        if (it != sh->entries.end() && it->second.generation == generation) {
            it->second.state       = State::Failed;
            it->second.backoff_ms  = limits.first_backoff_ms;
            it->second.next_try_ms = now_ms + limits.first_backoff_ms;
        }
    }
    // A spawn that ran at once (the tests) may have the picture already.
    return peek(printer, job);
}

std::string Cache::peek(const std::string& printer, const std::string& job) const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    auto                        it = m_shared->entries.find(printer);
    if (it == m_shared->entries.end() || it->second.job != job || it->second.state != State::Ready) return "";
    return it->second.png;
}

void Cache::fetch(std::shared_ptr<Shared> sh, HttpGet get, Limits limits, std::string printer, std::string base_url, std::string job,
                  unsigned generation, long long started_ms)
{
    State       result = State::Failed;
    std::string png;
    try {
        std::string body;
        if (get(base_url + metadata_path(job), 1024 * 1024, body)) {
            const std::string rel  = largest(parse_metadata(body));
            const std::string path = rel.empty() ? std::string() : thumbnail_path(job, rel);
            if (path.empty()) {
                result = State::None; // the printer answered: this file has no picture we may fetch
            } else {
                std::string bytes;
                if (get(base_url + path, limits.max_image, bytes) && bytes.size() <= limits.max_image && is_png(bytes)) {
                    png    = std::move(bytes);
                    result = State::Ready;
                }
            }
        }
    } catch (...) {
        result = State::Failed;
    }

    std::lock_guard<std::mutex> lock(sh->mutex);
    auto                        it = sh->entries.find(printer);
    // The printer moved on to another job (or another fetch took over) while this one ran.
    if (it == sh->entries.end() || it->second.generation != generation || it->second.job != job) return;
    Entry& e = it->second;
    e.state  = result;
    if (result == State::Ready) {
        e.png        = std::move(png);
        e.backoff_ms = 0;
        e.used_ms    = std::max(e.used_ms, started_ms);
        evict_locked(*sh, limits, printer);
    } else if (result == State::None) {
        e.png.clear();
        e.next_try_ms = started_ms + limits.none_retry_ms;
    } else {
        e.png.clear();
        e.backoff_ms  = e.backoff_ms <= 0 ? limits.first_backoff_ms : std::min(limits.max_backoff_ms, e.backoff_ms * 2);
        e.next_try_ms = started_ms + e.backoff_ms;
    }
}

void Cache::evict_locked(Shared& sh, const Limits& limits, const std::string& keep)
{
    for (;;) {
        size_t bytes = 0, ready = 0;
        auto   oldest = sh.entries.end();
        for (auto it = sh.entries.begin(); it != sh.entries.end(); ++it) {
            if (it->second.state != State::Ready) continue;
            bytes += it->second.png.size();
            ++ready;
            if (it->first != keep && (oldest == sh.entries.end() || it->second.used_ms < oldest->second.used_ms)) oldest = it;
        }
        if ((bytes <= limits.max_bytes && ready <= limits.max_entries) || oldest == sh.entries.end()) return;
        sh.entries.erase(oldest);
    }
}

int Cache::fetches_started() const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    return m_shared->fetches;
}

size_t Cache::bytes() const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    size_t                      n = 0;
    for (const auto& kv : m_shared->entries) n += kv.second.png.size();
    return n;
}

size_t Cache::entries() const
{
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    return m_shared->entries.size();
}

} // namespace HubMoonrakerThumb
} // namespace Slic3r
