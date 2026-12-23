#include "SkipObjectsFetch.hpp"

#include "PrinterTimelapse.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <stdexcept>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Bambu {

// File-local, but in a named namespace: the GUI library is a unity build.
namespace fetch_detail {

namespace bfs = boost::filesystem;
using nlohmann::json;

long long steady_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool ends_with_3mf(const std::string& name)
{
    if (name.size() < 4) return false;
    std::string tail = name.substr(name.size() - 4);
    for (char& c : tail) c = (char) std::tolower((unsigned char) c);
    return tail == ".3mf";
}

std::string str_of(const json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return std::string();
    return j[key].get<std::string>();
}

std::uint64_t u64_of(const json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key)) return 0;
    const json& v = j[key];
    if (v.is_number_unsigned()) return v.get<std::uint64_t>();
    if (v.is_number_integer()) return (std::uint64_t) std::max<std::int64_t>(0, v.get<std::int64_t>());
    if (v.is_number()) return (std::uint64_t) std::max(0.0, v.get<double>());
    return 0;
}

std::shared_ptr<const Job> stand_in(const Refusal& r)
{
    auto j         = std::make_shared<Job>();
    j->unavailable = r;
    return j;
}

const char* kind_name(FetchKind k)
{
    switch (k) {
    case FetchKind::Ok: return "ok";
    case FetchKind::NoFile: return "no file of the job's name";
    case FetchKind::TooBig: return "too large";
    case FetchKind::NoLan: return "no LAN access";
    case FetchKind::NoTunnel: return "no tunnel library";
    case FetchKind::NoBrowsing: return "firmware without storage browsing";
    case FetchKind::NotConnected: return "not connected";
    case FetchKind::Busy: return "busy";
    case FetchKind::Timeout: return "timed out";
    case FetchKind::Failed: return "failed";
    case FetchKind::Cancelled: return "cancelled";
    }
    return "?";
}

} // namespace fetch_detail

using namespace fetch_detail;

// ---- the printer's storage ----

std::vector<StorageFile> parse_model_list(const json& reply, const std::string& storage)
{
    std::vector<StorageFile> out;
    if (!reply.is_object() || !reply.contains("file_lists") || !reply["file_lists"].is_array()) return out;
    for (const json& f : reply["file_lists"]) {
        StorageFile file;
        file.name = str_of(f, "name");
        file.path = str_of(f, "path");
        if (file.name.empty() || file.path.empty() || !ends_with_3mf(file.name)) continue;
        file.storage = storage;
        file.size    = u64_of(f, "size");
        file.time    = (std::int64_t) u64_of(f, "time");
        out.push_back(std::move(file));
    }
    return out;
}

int choose_file(const Push& push, const std::vector<StorageFile>& files)
{
    if (!has_job_name(push)) return -1;
    // The file the printer names itself (a LAN print from the SD card reports its path).
    if (!push.gcode_file.empty())
        for (size_t i = 0; i < files.size(); ++i)
            if (files[i].path == push.gcode_file && is_job_named(push, files[i].name)) return (int) i;
    int best = -1;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!is_job_named(push, files[i].name)) continue;
        if (best < 0 || files[i].time > files[best].time) best = (int) i;
    }
    return best;
}

// ---- one fetch ----

long long FetchLimits::remaining_ms() const
{
    if (deadline_ms <= 0) return 1LL << 40;
    const long long now = now_ms ? now_ms() : steady_now_ms();
    return std::max(0LL, deadline_ms - now);
}

Refusal fetching_refusal() { return refuse(409, "fetching", FetchMsg::FETCHING); }

Refusal fetch_refusal(FetchKind kind)
{
    switch (kind) {
    case FetchKind::Ok: return Refusal();
    case FetchKind::NoFile: return refuse(409, "fetch_failed", FetchMsg::NOT_ON_STORAGE);
    case FetchKind::TooBig: return refuse(409, "fetch_failed", FetchMsg::TOO_BIG);
    case FetchKind::NoLan: return refuse(409, "not_from_edgeslicer", FetchMsg::NEEDS_LAN);
    case FetchKind::NoTunnel: return refuse(501, "not_from_edgeslicer", FetchMsg::NO_TUNNEL);
    case FetchKind::NoBrowsing: return refuse(501, "not_from_edgeslicer", FetchMsg::NO_BROWSING);
    case FetchKind::NotConnected: return refuse(409, "offline", Msg::NOT_CONNECTED);
    case FetchKind::Busy: return refuse(409, "fetch_failed", FetchMsg::BUSY);
    case FetchKind::Timeout: return refuse(504, "fetch_failed", FetchMsg::TIMEOUT);
    case FetchKind::Failed:
    case FetchKind::Cancelled: break;
    }
    return refuse(502, "fetch_failed", FetchMsg::FAILED);
}

Refusal fetched_job(const std::string& gcode_3mf, const Push& push, Job& out)
{
    out = Job();
    const std::vector<SlicePlate> plates = plates_of(gcode_3mf);
    if (plates.empty()) return refuse(409, "fetch_failed", FetchMsg::UNREADABLE);
    // The plate the printer runs: the one it names, or the file's only one when it names none.
    int plate = -2;
    if (push.plate >= 1) {
        for (const SlicePlate& p : plates)
            if (p.index == push.plate) plate = p.index;
        if (plate == -2 && plates.size() == 1 && plates.front().index < 1) plate = -1;
    } else if (plates.size() == 1) {
        plate = plates.front().index >= 1 ? plates.front().index : -1;
    }
    if (plate == -2) return refuse(409, "job_mismatch", FetchMsg::MISMATCH);
    Job job = load_job(gcode_3mf, plate, true);
    if (!job.error.empty()) return refuse(409, "fetch_failed", FetchMsg::UNREADABLE);
    std::set<int> ids;
    for (const SliceObject& o : job.objects) ids.insert(o.identify_id);
    // What the printer has skipped must be objects of this plate, and so must every object the plate's
    // G-code labels: else this is another print of the same name.
    for (int id : push.skipped)
        if (!ids.count(id)) return refuse(409, "job_mismatch", FetchMsg::MISMATCH);
    for (const auto& kv : job.footprints)
        if (!ids.count(kv.first)) return refuse(409, "job_mismatch", FetchMsg::MISMATCH);
    if (job.plate < 1 && push.plate >= 1) job.plate = push.plate;
    out = std::move(job);
    return Refusal();
}

std::string fetch_key(const Push& p)
{
    return p.dev_id + "\n" + p.subtask_name + "\n" + p.gcode_file + "\n" + std::to_string(p.plate);
}

// ---- the coordinator ----

struct Fetcher::Impl
{
    FetchFn                 fetch;
    Options                 o;
    mutable std::mutex      m;
    mutable std::condition_variable cv;
    struct Result
    {
        std::shared_ptr<const Job> job;
        long long                  at { 0 };
        long long                  ttl_ms { 0 }; // 0 = kept until pushed out
    };
    std::map<std::string, Result>      results; // by fetch_key
    std::map<std::string, std::string> running; // dev_id -> fetch_key
    size_t                             started { 0 };

    long long now() const { return o.now_ms ? o.now_ms() : steady_now_ms(); }

    // With m held.
    const Result* fresh(const std::string& key)
    {
        auto it = results.find(key);
        if (it == results.end()) return nullptr;
        if (it->second.ttl_ms > 0 && now() - it->second.at >= it->second.ttl_ms) {
            results.erase(it);
            return nullptr;
        }
        return &it->second;
    }
    void keep(const std::string& key, std::shared_ptr<const Job> job, long long ttl_ms)
    {
        results[key] = Result{ std::move(job), now(), ttl_ms };
        while (results.size() > std::max<size_t>(1, o.max_results)) {
            auto oldest = results.begin();
            for (auto it = results.begin(); it != results.end(); ++it)
                if (it->second.at < oldest->second.at) oldest = it;
            results.erase(oldest);
        }
    }
};

Fetcher::Fetcher(FetchFn fetch, Options options) : m(std::make_shared<Impl>())
{
    m->fetch = std::move(fetch);
    m->o     = std::move(options);
}

Fetcher::~Fetcher() = default;

size_t Fetcher::started() const
{
    std::lock_guard<std::mutex> lock(m->m);
    return m->started;
}

size_t Fetcher::running() const
{
    std::lock_guard<std::mutex> lock(m->m);
    return m->running.size();
}

bool Fetcher::wait_idle(std::chrono::milliseconds max) const
{
    std::unique_lock<std::mutex> lock(m->m);
    return m->cv.wait_for(lock, max, [this]() { return m->running.empty(); });
}

namespace fetch_detail {

// The fetch thread: the file into a temp copy, checked, indexed; the result kept for every caller.
void run_fetch(std::shared_ptr<Fetcher::Impl> impl, Push push, std::string key)
{
    std::shared_ptr<const Job> result;
    long long                  ttl_ms = (long long) impl->o.failure_ttl_s * 1000;
    bool                       keep   = true;
    bfs::path                  dest;
    try {
        boost::system::error_code ec;
        bfs::path                 dir = impl->o.temp_dir.empty() ? bfs::temp_directory_path(ec) : bfs::path(impl->o.temp_dir);
        if (ec) throw std::runtime_error("no temp folder");
        dest = dir / bfs::unique_path("edgeslicer-skipfetch-%%%%-%%%%-%%%%.3mf", ec);
        if (ec) throw std::runtime_error("no temp name");

        FetchLimits limits;
        limits.max_bytes   = impl->o.max_bytes;
        limits.now_ms      = steady_now_ms;
        limits.deadline_ms = steady_now_ms() + (long long) impl->o.timeout.count() * 1000;
        limits.cancelled   = []() { return exiting(); };
        FetchResult r;
        r.kind = FetchKind::Failed;
        if (!has_job_name(push)) r.kind = FetchKind::NoFile; // nothing to look for: the printer isn't asked
        else if (impl->fetch) r = impl->fetch(push, dest.string(), limits);

        if (r.kind == FetchKind::Ok) {
            Job           job;
            const Refusal bad = fetched_job(dest.string(), push, job);
            if (bad.refused()) {
                result = stand_in(bad);
                if (!exiting()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the file fetched from " << push.name << " is refused: " << bad.code;
            } else {
                IndexEntry e;
                if (!index_job(std::move(job), push.dev_id, r.file_name, r.file_name, push.plate, (long long) std::time(nullptr), e))
                    throw std::runtime_error("not indexed");
                e.fetched = true;
                std::string error;
                const std::string root = impl->o.index_root.empty() ? index_root() : impl->o.index_root;
                if (!write_index(root, e, error) && !exiting())
                    BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the fetched job was not indexed: " << error;
                result = std::make_shared<const Job>(std::move(e.job));
                ttl_ms = 0;
                if (!exiting())
                    BOOST_LOG_TRIVIAL(info) << "SkipObjects: fetched the running print's file from " << push.name << ", "
                                            << result->objects.size() << " objects";
            }
        } else if (r.kind == FetchKind::Cancelled) {
            keep = false;
        } else {
            result = stand_in(fetch_refusal(r.kind));
            if (r.kind == FetchKind::Busy) ttl_ms = (long long) impl->o.busy_ttl_s * 1000;
            if (!exiting()) BOOST_LOG_TRIVIAL(info) << "SkipObjects: fetching the print's file from " << push.name << ": " << kind_name(r.kind);
        }
    } catch (const std::exception& ex) {
        result = stand_in(fetch_refusal(FetchKind::Failed));
        if (!exiting()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: fetching the print's file from " << push.name << " failed: " << ex.what();
    } catch (...) {
        result = stand_in(fetch_refusal(FetchKind::Failed));
    }
    if (!dest.empty()) {
        boost::system::error_code ec;
        bfs::remove(dest, ec);
    }
    {
        std::lock_guard<std::mutex> lock(impl->m);
        if (keep && result) impl->keep(key, result, ttl_ms);
        impl->running.erase(push.dev_id);
        impl->cv.notify_all();
    }
    pending_end();
}

} // namespace fetch_detail

std::shared_ptr<const Job> Fetcher::job(const Push& push, std::chrono::milliseconds wait)
{
    const std::string            key = fetch_key(push);
    std::unique_lock<std::mutex> lock(m->m);
    if (const Impl::Result* r = m->fresh(key)) return r->job;
    auto run = m->running.find(push.dev_id);
    if (run == m->running.end()) {
        // One fetch per printer: this print's, started here. Its thread is counted with the skip
        // index's, so the app's exit waits for it (and stops it at its next chunk).
        if (!pending_begin()) return stand_in(fetch_refusal(FetchKind::Failed));
        m->running[push.dev_id] = key;
        ++m->started;
        try {
            std::thread(run_fetch, m, push, key).detach();
        } catch (...) {
            m->running.erase(push.dev_id);
            pending_end();
            return stand_in(fetch_refusal(FetchKind::Failed));
        }
    } else if (run->second != key) {
        // The printer's storage is busy with another print's fetch (the one before): this one is asked
        // for once that ends.
        return stand_in(fetching_refusal());
    }
    if (wait.count() > 0) {
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) {
            if (const Impl::Result* r = m->fresh(key)) return r->job;
            auto it = m->running.find(push.dev_id);
            if (it == m->running.end() || it->second != key) break;
            m->cv.wait_until(lock, until);
        }
        if (const Impl::Result* r = m->fresh(key)) return r->job;
    }
    return stand_in(fetching_refusal());
}

// ---- the real fetch, over the storage tunnel ----

namespace fetch_detail {

FetchKind kind_of_result(int result)
{
    using namespace Timelapse;
    switch (result) {
    case -2: return FetchKind::NoTunnel;
    case ERROR_RES_BUSY: return FetchKind::Busy;
    case FILE_NO_EXIST: return FetchKind::NoFile;
    case FILE_TYPE_ERR: return FetchKind::NoBrowsing;
    case TUNNEL_TIMEOUT: return FetchKind::Timeout;
    default: return FetchKind::Failed;
    }
}

int clamp_ms(long long ms, int cap) { return (int) std::max(1000LL, std::min<long long>(ms, cap)); }

} // namespace fetch_detail

FetchResult tunnel_fetch(const BambuLib& lib, const TunnelTarget& target, const Push& push, const std::string& dest,
                         const FetchLimits& limits)
{
    using namespace Timelapse;
    FetchResult out;
    out.kind = FetchKind::Failed;
    if (target.url.empty()) { out.kind = FetchKind::NoLan; return out; }
    if (target.storages.empty()) { out.kind = FetchKind::NoFile; return out; }
    if (limits.stop()) { out.kind = FetchKind::Cancelled; return out; }

    Timelapse::TunnelSession s(lib);
    int           r = s.open(target.url, clamp_ms(limits.remaining_ms(), 20000));
    if (r != 0) { out.kind = kind_of_result(r); return out; }

    // The model files of each storage. A storage the printer doesn't have (no card, no internal one)
    // is passed over; anything else ends the fetch.
    std::vector<StorageFile> files;
    bool                     listed = false, no_model_type = false;
    for (const std::string& storage : target.storages) {
        if (limits.expired()) { out.kind = FetchKind::Timeout; return out; }
        if (!s.is_open()) {
            r = s.open(target.url, clamp_ms(limits.remaining_ms(), 20000));
            if (r != 0) { out.kind = kind_of_result(r); return out; }
        }
        json req;
        req["type"]        = "model";
        req["api_version"] = 2;
        if (!storage.empty()) req["storage"] = storage;
        std::vector<StorageFile> part;
        r = s.request(LIST_INFO, req, [&part, &storage](const Timelapse::Message& m) {
            if (m.result == SUCCESS || m.result == CONTINUE) {
                std::vector<StorageFile> got = parse_model_list(m.body, storage);
                part.insert(part.end(), got.begin(), got.end());
            }
            return true;
        }, clamp_ms(limits.remaining_ms(), 20000));
        if (r == SUCCESS) {
            listed = true;
            files.insert(files.end(), part.begin(), part.end());
        } else if (r == STORAGE_UNAVAILABLE || r == FILE_NO_EXIST || r == FILE_TYPE_ERR) {
            no_model_type = no_model_type || r == FILE_TYPE_ERR;
            continue;
        }
        else { out.kind = kind_of_result(r); return out; }
    }
    // Firmware that lists no model files on any storage can't be read from here at all.
    if (!listed && no_model_type) { out.kind = FetchKind::NoBrowsing; return out; }
    const int i = choose_file(push, files);
    if (i < 0) { out.kind = FetchKind::NoFile; return out; }
    const StorageFile& f = files[i];
    if (f.size > limits.max_bytes) { out.kind = FetchKind::TooBig; return out; }
    if (!s.is_open()) {
        r = s.open(target.url, clamp_ms(limits.remaining_ms(), 20000));
        if (r != 0) { out.kind = kind_of_result(r); return out; }
    }

    boost::nowide::ofstream file(dest.c_str(), std::ios::binary | std::ios::trunc);
    if (!file) return out;
    bool  too_big = false, late = false, stopped = false, write_failed = false;
    Timelapse::File tf;
    tf.name = f.name;
    tf.path = f.path;
    tf.size = f.size;
    r = Timelapse::download(s, tf, [&](std::uint64_t offset, std::uint64_t total, const unsigned char* data, std::size_t n) {
        if (total > limits.max_bytes || offset + n > limits.max_bytes) { too_big = true; return false; }
        if (limits.stop()) { stopped = true; return false; }
        if (limits.expired()) { late = true; return false; }
        file.write((const char*) data, (std::streamsize) n);
        if (!file) { write_failed = true; return false; }
        return true;
    });
    file.close();
    s.close();
    if (too_big) out.kind = FetchKind::TooBig;
    else if (stopped) out.kind = FetchKind::Cancelled;
    else if (late) out.kind = FetchKind::Timeout;
    else if (write_failed || file.fail()) out.kind = FetchKind::Failed;
    else if (r == SUCCESS) {
        out.kind      = FetchKind::Ok;
        out.file_name = f.name;
    } else
        out.kind = kind_of_result(r);
    return out;
}

}}}} // namespace Slic3r::GUI::SkipObjects::Bambu
