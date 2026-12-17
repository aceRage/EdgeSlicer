#pragma once

// The running job's picture off a Moonraker printer (the Snapmaker U1 first), for the hub's
// /printers/<id>/thumbnail.png when no G-code archive record matches the job - a file sent from
// another PC, the printer's own screen, or an upload this PC never archived.
//
//   GET /server/files/metadata?filename=<job>   -> result.thumbnails[] {width, height, size, relative_path}
//   the largest of them, then
//   GET /server/files/gcodes/<dir of job>/<relative_path>
//
// No wx, no Http: the HTTP GET and the thread a fetch runs on are handed in, so the tests drive it
// with a fake. Everything here is safe to call from any thread.

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {
namespace HubMoonrakerThumb {

struct Thumb
{
    int         width { 0 };
    int         height { 0 };
    long long   size { 0 };
    std::string relative_path; // as Moonraker gives it, relative to the G-code file's folder
};

// result.thumbnails of a /server/files/metadata answer. Entries without a usable relative_path
// (Moonraker's own data: URLs, or nothing) are left out. A body that does not parse gives none.
std::vector<Thumb> parse_metadata(const std::string& body);
// The relative_path of the largest picture (width x height, then file size); "" when there is none.
std::string largest(const std::vector<Thumb>& thumbs);
// RFC 3986 percent-encoding of everything but the unreserved characters; '/' is encoded too.
std::string encode_component(const std::string& s);
// "/server/files/metadata?filename=<job>", the job encoded as one query value.
std::string metadata_path(const std::string& job);
// "/server/files/gcodes/<dir of job>/<relative_path>", each segment encoded on its own. "" when
// either part could leave the gcodes root or is not a plain relative path: "..", an absolute path,
// a backslash, a scheme ("data:", "http:"), an empty job.
std::string thumbnail_path(const std::string& job, const std::string& relative_path);
// Is this a PNG (by its signature)?
bool is_png(const std::string& bytes);

// One picture per printer, for the job it is running. get() never waits on the printer: it answers
// what is cached and, when there is nothing yet, starts one fetch on `spawn` and answers "".
class Cache
{
public:
    // A GET of base_url + path. true with the body on a 2xx answer; false otherwise.
    using HttpGet = std::function<bool(const std::string& url, size_t max_bytes, std::string& body)>;
    // Runs a fetch off the caller's thread (the hub: a detached std::thread; the tests: at once).
    using Spawn = std::function<void(std::function<void()>)>;

    struct Limits
    {
        size_t    max_image       = 2u * 1024 * 1024; // one picture
        size_t    max_bytes       = 8u * 1024 * 1024; // every picture together
        size_t    max_entries     = 32;               // printers with a picture held
        long long first_backoff_ms = 60 * 1000;       // after a failed fetch
        long long max_backoff_ms   = 15 * 60 * 1000;  // the backoff doubles up to this
        long long none_retry_ms    = 30 * 60 * 1000;  // the printer has no picture for the job
    };

    Cache(HttpGet get, Spawn spawn);
    Cache(HttpGet get, Spawn spawn, Limits limits);

    // The picture of `job` on `printer`, or "" (not fetched yet, being fetched, failed, none).
    // A job other than the one cached drops the old picture and fetches the new one.
    std::string get(const std::string& printer, const std::string& base_url, const std::string& job, long long now_ms);
    // What is cached for that printer and job, without starting anything.
    std::string peek(const std::string& printer, const std::string& job) const;

    // For the tests.
    int    fetches_started() const;
    size_t bytes() const;
    size_t entries() const;

private:
    enum class State { Pending, Ready, Failed, None };
    struct Entry
    {
        std::string job;
        State       state { State::Pending };
        std::string png;
        long long   next_try_ms { 0 };
        long long   backoff_ms { 0 };
        long long   used_ms { 0 };
        unsigned    generation { 0 };
    };
    struct Shared
    {
        mutable std::mutex           mutex;
        std::map<std::string, Entry> entries;
        unsigned                     next_generation { 0 };
        int                          fetches { 0 };
    };
    static void fetch(std::shared_ptr<Shared> sh, HttpGet get, Limits limits, std::string printer, std::string base_url,
                      std::string job, unsigned generation, long long started_ms);
    static void evict_locked(Shared& sh, const Limits& limits, const std::string& keep);

    HttpGet                 m_get;
    Spawn                   m_spawn;
    Limits                  m_limits;
    std::shared_ptr<Shared> m_shared; // shared with fetches still in flight
};

} // namespace HubMoonrakerThumb
} // namespace Slic3r
