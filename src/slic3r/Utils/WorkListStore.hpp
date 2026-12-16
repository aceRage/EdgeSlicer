#ifndef slic3r_WorkListStore_hpp_
#define slic3r_WorkListStore_hpp_

// The Work List's store (tests/design_work_list_queue.md, PR 2, section 6.2): the hub owns it, at
// <datadir>/hub/worklist/:
//
//   worklist.json   the document (WorkList::Document): jobs in order, rules, plate tokens, settings
//   files/<id>/     the job's frozen payload (+ thumbnail.png)
//   history.json    finished rows (pointers into the G-code archive)
//
// Single writer: the hub process, through RemoteHub's loopback control plane (/hub/worklist*).
// Every write is atomic (temp file + rename); a file that cannot be read is renamed aside and the
// list starts empty with a notice; a job found in Sending at load becomes Unknown. Every change
// bumps `rev`, and every edit names the rev it was made against (409 `stale` otherwise).
//
// No wx, no network, no clock (callers pass `now`): tests drive it on a temp directory
// (tests/slic3rutils/worklist_store_tests.cpp). Nothing here sends a print.

#include "WorkList.hpp"

#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {

// An answer for the HTTP layer: status code and a JSON body.
struct Reply
{
    int            status { 200 };
    nlohmann::json body = nlohmann::json::object();
};

// The loopback control plane's routes under /hub/worklist (RemoteHub::handle_hub). `rest` is the
// path after "/hub/worklist"; `id` is the job id (checked) or the still percent-encoded printer
// id segment (the hub decodes it; the store checks it).
struct Route
{
    enum class Kind { None, List, History, Add, Edit, Move, Remove, Pause, PlateClear };
    Kind        kind { Kind::None };
    std::string id;
};
Route parse_route(const std::string& method, const std::string& rest);

class Store
{
public:
    explicit Store(const std::string& dir);

    // Reads the files (or starts empty and paused), applies the restart recovery, writes back what
    // recovery changed. Safe to call again.
    void load(Time now);

    const std::string& dir() const { return m_dir; }

    // GET: {rev, paused, jobs[display rows], rules, plate_tokens, settings, notice?, caps}.
    Reply list(Time now) const;
    // GET history: {rows[]}.
    Reply history() const;

    // POST jobs: {rev, file: <local path of a sliced .gcode / .gcode.3mf>, thumbnail?: <.png>,
    //             job: {title, plate_number, plate_name, project_title, sliced_for, filaments,
    //                   estimated_time_s, target, options, mapping, start, not_before, hold, note,
    //                   input_hash}}
    // `printer_row` is the hub's row for a printer-targeted job (null when the hub has none): a
    // job for a printer of another model is refused here (D8), and so is a printer nobody knows.
    Reply add(const nlohmann::json& body, const nlohmann::json& printer_row, const std::string& source, Time now);
    // POST jobs/<id>: {rev, hold?, target?, start?, not_before?, note?}.
    Reply edit(const std::string& id, const nlohmann::json& body, const nlohmann::json& printer_row, Time now);
    // POST jobs/<id>/move: {rev, before: <job id> | ""}.
    Reply move(const std::string& id, const nlohmann::json& body);
    // POST jobs/<id>/remove: {rev}. Not while it is sending or printing.
    Reply remove(const std::string& id, const nlohmann::json& body, Time now);
    // POST pause: {paused: bool}. Pausing and resuming are always allowed (no rev needed).
    Reply set_paused(const nlohmann::json& body);
    // POST printers/<id>/plate_clear: the person says the plate is clear. `printer_row` is the
    // hub's row for it (null when none); `stale` rows and rows that are not watched are refused.
    Reply plate_clear(const std::string& printer_id, const nlohmann::json& printer_row, const std::string& by, Time now);

    // For tests and the hub's own log.
    Document           snapshot() const;
    std::string        notice() const;
    std::string        payload_path(const std::string& job_id) const; // "" when none

    // A store whose files could not be written stays usable in memory; writes report 500.
    static std::string sha256_file(const std::string& path);

private:
    bool        save_locked();
    void        save_history_locked();
    Reply       stale_locked() const;
    nlohmann::json list_locked(Time now) const;
    std::string job_dir(const std::string& id) const;
    void        drop_payload(const std::string& id);
    std::string new_job_id();

    std::string             m_dir;
    mutable std::mutex      m_mutex;
    Document                m_doc;
    std::vector<HistoryRow> m_history;
    std::string             m_notice;
    unsigned                m_seq { 0 };
};

} // namespace WorkList
} // namespace Slic3r

#endif
