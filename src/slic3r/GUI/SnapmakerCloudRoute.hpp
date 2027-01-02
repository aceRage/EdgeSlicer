#ifndef slic3r_SnapmakerCloudRoute_hpp_
#define slic3r_SnapmakerCloudRoute_hpp_

// The second way to a Snapmaker U1 for the Work List: through the Device tab's live session with the
// Snapmaker cloud, when the printer's own LAN card does not answer (tests/design_work_list_queue.md,
// D21 as changed on 2026-12-29). A person's Start only; nothing here ever starts by itself.
//
// The target is always a printer's serial, never "whatever the Device tab is connected to": every
// request is published to that serial or not at all, and only on the session the send began with.
// The Device tab's printer is never switched from here.
//
// How a file gets there, as the Device page itself does it: it is stored on Snapmaker's servers under
// the signed-in account (user/device/upload/create, the bytes, .../completed), the printer is told to
// fetch it (server.files.pull with auto_start off) and says when it has it, and only then come the
// toolhead map and the start, each its own request.
//
// Everything but live_session() / live_storage() works on the two interfaces below, so the tests run
// it against a fake session (tests/slic3rutils/snapmaker_cloud_route_tests.cpp).

#include "SnapmakerLan.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace GUI {
namespace SnapmakerCloudRoute {

// ---- the session ------------------------------------------------------------------------------------

enum class Sent {
    Refused,  // nothing was published: the session is gone, or it is another printer's now
    NoAnswer, // published (or it cannot be told), and no answer came
    Answered,
};

class Session
{
public:
    virtual ~Session() = default;
    // The serial this session is connected to now; "" once it is gone or the Device tab has another one.
    virtual std::string serial() = 0;
    // One JSON-RPC request to `serial` and to no other printer. `reply` is {"data": result} or
    // {"error": ...}. Blocks for up to `timeout_ms`: never on the GUI thread.
    virtual Sent request(const std::string& serial, const std::string& method, const nlohmann::json& params, int timeout_ms,
                         nlohmann::json& reply) = 0;
    // The printers' notify_file_pull_progress params, with the serial each came from; nullptr stops it.
    // Called on another thread.
    virtual void watch_pull(std::function<void(const std::string& serial, const nlohmann::json& params)> on_progress) = 0;
    // Whether the printer's news can be heard, made so again when the connection was lost meanwhile. Blocks.
    virtual bool keep_watch() { return true; }
    // Why the last request was not sent or not answered, in words for the person; "" = nothing to add.
    virtual std::string why() { return std::string(); }
};

// The Device tab's session when it goes through the Snapmaker cloud, bound to the host object it is now;
// nullptr when there is none. Any thread.
std::shared_ptr<Session> live_session();
// Tests: what live_session() answers instead. An empty function puts the real one back.
void set_session_source(std::function<std::shared_ptr<Session>()> source);

// ---- what the printer says ----------------------------------------------------------------------------

struct State
{
    bool                                answered { false };
    long long                           at { 0 }; // when it answered, seconds since the epoch
    SnapmakerLan::Status                st;
    std::vector<SnapmakerLan::Toolhead> heads;
};

// "a&b%20c=x,y" (the LAN query) as printer.objects.query params: {"objects": {"a": null, "b c": ["x","y"]}}.
nlohmann::json query_params(const std::string& query);
// One question to the printer, not cached.
State          read_state(Session& session, const std::string& serial, int timeout_ms);

// What the "connect" row of /api/printers says about the printer: row["cloud"] = {serial, status_at,
// watched, print_status, task, toolheads, ...}, the LAN card's own fields. Only for a row of the Snapmaker
// cloud whose lan_id is the session's serial and whose printer answered; otherwise the row is left alone,
// so nothing takes it for a reachable printer. Asks every few seconds while somebody looks at the printers or
// a job is out (`watching`), else about once a minute. Never on the GUI thread.
void describe_row(nlohmann::json& row, bool watching);
// What the last such row called the printer, else "The Snapmaker U1".
std::string    name_of(const std::string& serial);
// The row fields of a State (describe_row's "cloud" object).
nlohmann::json state_json(const std::string& serial, const State& state);

// ---- storing the file ---------------------------------------------------------------------------------

class Storage
{
public:
    virtual ~Storage() = default;
    // Stores the file for the printer `serial`; `url` is where the printer fetches it.
    virtual bool put(const std::string& path, const std::string& filename, const std::string& serial, std::function<void(int)> progress,
                     std::string& url, std::string& error) = 0;
};

struct HttpAnswer
{
    unsigned    status { 0 }; // 0 = no answer
    std::string body, headers, error;
};
using HttpCall = std::function<HttpAnswer(const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers,
                                          const std::string& body)>;

constexpr size_t PART_SIZE = 5u * 1024 * 1024; // the page's: a bigger file goes up in parts of this size

std::string base64_sha256(const std::string& bytes);
// "etag: "abc"" among response headers -> abc.
std::string etag_of(const std::string& headers);

// Snapmaker's upload service. `api` is https://id.snapmaker.com/api or its Chinese twin.
class AccountStorage : public Storage
{
public:
    AccountStorage(std::string api, std::string token, HttpCall call) : m_api(std::move(api)), m_token(std::move(token)), m_call(std::move(call)) {}
    bool put(const std::string& path, const std::string& filename, const std::string& serial, std::function<void(int)> progress, std::string& url,
             std::string& error) override;

private:
    // `path` under /user/device/.
    bool ask(const std::string& path, const nlohmann::json& body, nlohmann::json& data, std::string& error);
    // The account's own id of the printer `serial`: the upload service wants that one, not the serial.
    bool find_device(const std::string& serial, std::string& device_id, std::string& error);
    std::string m_api, m_token;
    HttpCall    m_call;
};

// The signed-in account's storage; nullptr when nobody is signed in. GUI thread.
std::shared_ptr<Storage> live_storage();

// ---- a print ------------------------------------------------------------------------------------------

struct Job
{
    std::string serial, printer_name;
    std::string path, filename;  // the file on this PC and its name on the printer
    std::string mapping_script;  // SnapmakerLan::mapping_script
};

struct Limits
{
    int state_ms { 10000 };        // one status question
    int request_ms { 30000 };      // pull, toolhead map, start
    int pull_silence_ms { 180000 }; // no word about the download for this long: given up
    int follow_ms { 1500 };        // between the looks after the start
    int follow_count { 6 };
    int metadata_tries { 10 };     // a big file is read a while before the printer can say its size
    // From the first upload to the start. Past it nothing is started: the plate was confirmed long ago, and
    // the hub gives a send up after 20 minutes (WorkList::SEND_DEADLINE_S).
    long long total_ms { 18 * 60 * 1000 };
};

// What a caller may ask of a send besides the usual.
struct Options
{
    bool start { true }; // false: the file goes to the printer and nothing is started, whatever the printer is doing
    std::function<bool()> cancelled;     // asked between the steps and while the printer fetches the file; true ends the send
    // Right before the file leaves this PC: true = it goes another way after all, and nothing is sent here.
    std::function<bool()> another_way;
    // A start that was not confirmed: look at the printer before saying so (follow_count times). It was idle before, so a
    // print of this file is this one.
    bool look_after_start { false };
};

struct Outcome
{
    bool ok { false };
    bool cancelled { false };   // Options::cancelled ended it, before the start
    bool another_way { false }; // Options::another_way took it
    // The session went away or is another printer's now, before the start went out: nothing was started,
    // the job goes back to Waiting.
    bool returned { false };
    // The start went out and was not confirmed. Never repeated by itself.
    bool start_in_doubt { false };
    bool on_printer { false };  // the printer has the file
    bool left { false };        // the file has left this PC
    std::string error;
    std::string filename;       // the printer's name for it
    std::string printer_state;
};

using Progress = std::function<void(int percent, const std::string& text)>;

// Why `state` does not allow a start now ("" = it does): no answer, busy, an error, or no word on what it does.
std::string not_ready(const State& state, const std::string& name);

// The whole send. The session's serial is checked right before the file leaves this PC, before the
// download is asked for and before the start; every request names the serial again. `on_arrived` runs
// once the printer has the file.
Outcome run_print(const Job& job, Session& session, Storage& storage, const Progress& progress, const std::function<void()>& on_arrived = {},
                  const Limits& limits = {}, const Options& options = {});

} // namespace SnapmakerCloudRoute
} // namespace GUI
} // namespace Slic3r

#endif
