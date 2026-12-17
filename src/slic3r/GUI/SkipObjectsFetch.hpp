#ifndef slic3r_GUI_SkipObjectsFetch_hpp_
#define slic3r_GUI_SkipObjectsFetch_hpp_

// Skip objects P2: Bambu prints EdgeSlicer did not send (started from Bambu Handy, the printer's screen,
// an SD card or another PC). P1 answers from the skip index every Bambu send leaves; a print it has no
// entry for has its .gcode.3mf fetched from the printer's own storage over the LAN, once, and indexed
// the same way (SkipObjects.hpp, IndexEntry::fetched). Later reads use that entry.
//
// The fetch goes over the storage tunnel the Device tab's file browser and the phone's timelapses
// already use (PrinterTimelapse.hpp, Timelapse::TunnelSession): LIST_INFO type "model" on the SD card
// ("" storage) and, on a printer that prints from internal storage, "internal"; then FILE_DOWNLOAD of
// the one file whose name is the running job's. Read-only: those two commands and nothing else.
//
// How careful it is with the printer:
//   * one fetch at a time per printer, and one per print: callers that ask while it runs get "fetching"
//     (or, given a wait, its result when it ends in time);
//   * never on the caller's thread: a fetch runs on a thread of its own, counted with the skip index's
//     (wait_for_pending at exit stops it at its next chunk);
//   * a size cap (FETCH_MAX_BYTES, checked against the listing and every chunk) and a deadline;
//   * a failure is kept FETCH_FAILURE_TTL_S (a busy printer FETCH_BUSY_TTL_S), so a phone polling every
//     few seconds asks the printer again only after that.
//
// The fetched file must be the print that is running: its name is the job's (subtask_name or
// gcode_file), it holds the plate the printer says it runs (or exactly one plate when it doesn't say),
// and the ids the printer reports skipped and the ids labelled in the plate's G-code are all objects of
// that plate. Anything else is refused (job_mismatch) rather than guessed at.
//
// The reasons this adds to the v1 contract (additive: an older app shows `message`):
//   * fetching (409 on GET /objects and action=skip_objects): the file is being read;
//   * fetch_failed: it is not on the printer's storage, too large, the printer was busy, slow or failed;
//   * job_mismatch: the file on the printer is not the print that is running.
// A printer whose storage can't be reached from here at all (no LAN address or access code, no tunnel
// library, firmware without storage browsing) keeps not_from_edgeslicer, with a message saying why.

#include "SkipObjects.hpp"

#define BAMBU_DYNAMIC
#include "Printer/BambuTunnel.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Bambu {

constexpr std::uint64_t FETCH_MAX_BYTES       = 200ull << 20;
constexpr int           FETCH_TIMEOUT_S       = 120;
constexpr int           FETCH_FAILURE_TTL_S   = 300;
constexpr int           FETCH_BUSY_TTL_S      = 30;
// How long GET /objects waits for a fetch it started before it answers "fetching".
constexpr int           FETCH_WAIT_OBJECTS_MS = 2500;

namespace FetchMsg {
constexpr const char* FETCHING      = "Reading the print file from the printer...";
constexpr const char* NOT_ON_STORAGE = "The print's file isn't on the printer's storage, so its objects can't be skipped from here.";
constexpr const char* TOO_BIG       = "The print's file on the printer is larger than 200 MB, so it isn't read from here.";
constexpr const char* NEEDS_LAN     = "Skipping objects on a print EdgeSlicer didn't send needs the printer on the local network: add it "
                                      "on the PC by its IP address and access code.";
constexpr const char* NO_TUNNEL     = "Reading the print's file from the printer needs the storage component of the PC's network "
                                      "plug-in, which isn't installed.";
constexpr const char* NO_BROWSING   = "This printer's firmware doesn't let the PC read its storage, so objects can only be skipped on "
                                      "prints sent from EdgeSlicer.";
constexpr const char* BUSY          = "The printer's storage is busy with another connection. Try again shortly.";
constexpr const char* TIMEOUT       = "The printer took too long to send the print's file. Try again in a few minutes.";
constexpr const char* FAILED        = "The print's file couldn't be read from the printer. Try again in a few minutes.";
constexpr const char* UNREADABLE    = "The print's file on the printer can't be read, so its objects can't be skipped from here.";
constexpr const char* MISMATCH      = "The file on the printer doesn't match the print that is running, so its objects can't be "
                                      "skipped from here.";
} // namespace FetchMsg

// ---- the printer's storage ----

struct StorageFile
{
    std::string   name, path;
    std::string   storage;  // "" = the SD card, "internal"
    std::uint64_t size { 0 };
    std::int64_t  time { 0 };
};
// A LIST_INFO type=model reply ({"file_lists": [{"name", "path", "time", "size"}]}): the .3mf files
// that have a path (old firmware answers a model list with timelapses and no paths).
std::vector<StorageFile> parse_model_list(const nlohmann::json& reply, const std::string& storage);
// The file the push's job runs from: the one whose path is the push's gcode_file, else the newest whose
// name is the job's (is_job_named). -1: none.
int choose_file(const Push& push, const std::vector<StorageFile>& files);

// ---- one fetch ----

enum class FetchKind {
    Ok,
    NoFile,       // no file of the job's name on the printer's storage
    TooBig,
    NoLan,        // no LAN address / access code: a cloud-only printer
    NoTunnel,     // the tunnel library is missing or a placeholder
    NoBrowsing,   // firmware without storage browsing
    NotConnected, // the PC holds no connection to the printer
    Busy,         // the printer has no storage conversation free, or the PC's own is in use
    Timeout,
    Failed,
    Cancelled,    // the app is exiting: nothing is kept
};
struct FetchResult
{
    FetchKind   kind { FetchKind::Failed };
    std::string file_name; // Ok: the printer's file
};
struct FetchLimits
{
    std::uint64_t              max_bytes { FETCH_MAX_BYTES };
    long long                  deadline_ms { 0 }; // on now_ms's clock; 0 = none
    std::function<long long()> now_ms;
    std::function<bool()>      cancelled;
    long long                  remaining_ms() const; // to the deadline, at least 0; a large number with none
    bool                       expired() const { return deadline_ms > 0 && remaining_ms() <= 0; }
    bool                       stop() const { return cancelled && cancelled(); }
};
// Fetches the push's job file into `dest` (the fetcher's temp file; it removes it afterwards). Blocking,
// on the fetch's own thread.
using FetchFn = std::function<FetchResult(const Push& push, const std::string& dest, const FetchLimits& limits)>;

// What a fetch that did not end Ok answers. fetching_refusal() while one runs.
Refusal fetch_refusal(FetchKind kind);
Refusal fetching_refusal();

// The fetched file as the push's job: the plate it runs, the matching checks above, the footprints.
// No refusal: `out` is the job (labels off included: refusal() says labels_off from it). Else 409
// fetch_failed (UNREADABLE) or 409 job_mismatch.
Refusal fetched_job(const std::string& gcode_3mf, const Push& push, Job& out);

// ---- the coordinator ----

class Fetcher
{
public:
    struct Options
    {
        std::string                index_root;          // "" = index_root() when an entry is written
        std::string                temp_dir;            // "" = the system temp folder
        std::chrono::seconds       timeout { FETCH_TIMEOUT_S };
        std::uint64_t              max_bytes { FETCH_MAX_BYTES };
        int                        failure_ttl_s { FETCH_FAILURE_TTL_S };
        int                        busy_ttl_s { FETCH_BUSY_TTL_S };
        size_t                     max_results { 16 };  // kept in memory (jobs and failures), oldest out
        std::function<long long()> now_ms;              // the failure cache's clock; "" = steady_clock
    };
    Fetcher(FetchFn fetch, Options options);
    ~Fetcher();
    Fetcher(const Fetcher&)            = delete;
    Fetcher& operator=(const Fetcher&) = delete;

    // The push's job as fetched from the printer: the job, or a stand-in whose `unavailable` says why
    // not (fetching, or the kept failure). Starts a fetch when this print has no result and the printer
    // none running, then waits up to `wait` for it. Never null. Never blocks longer than `wait`.
    std::shared_ptr<const Job> job(const Push& push, std::chrono::milliseconds wait = std::chrono::milliseconds(0));

    size_t started() const; // fetches started so far
    size_t running() const; // fetches not finished
    // Waits for every running fetch to end. True when none is left.
    bool   wait_idle(std::chrono::milliseconds max) const;

    struct Impl; // SkipObjectsFetch.cpp; its fetch threads share it

private:
    std::shared_ptr<Impl> m;
};

// The key of one print on one printer (printer, names, plate): what one fetch and one result are for.
std::string fetch_key(const Push& push);

// ---- the real fetch, over the storage tunnel ----

struct TunnelTarget
{
    std::string              url;      // bambu:///local/<ip>...; carries the access code: never logged
    std::vector<std::string> storages; // "" = the SD card, "internal"
};
// LIST_INFO type=model on each storage, choose_file, then FILE_DOWNLOAD into `dest`, within `limits`.
// Sends nothing else to the printer.
FetchResult tunnel_fetch(const BambuLib& lib, const TunnelTarget& target, const Push& push, const std::string& dest,
                         const FetchLimits& limits);

}}}} // namespace Slic3r::GUI::SkipObjects::Bambu

#endif // slic3r_GUI_SkipObjectsFetch_hpp_
