#ifndef slic3r_GUI_U1AccountRows_hpp_
#define slic3r_GUI_U1AccountRows_hpp_

// The Snapmaker U1s that only the signed-in account leads to, as the phone hub and the Work List get them: rows of
// /api/printers under "sm:<serial>" with via and route "cloud". A printer with a known address on this network is not one of
// them: it is read and told there, whether it answers or not.
//
// What they say is read on a thread of its own, over the connection the Device page uses too (SnapmakerAccount), and only
// for somebody: a phone, the Printers tab or the Work List that looks, or a running print somebody waits for. A request
// gets what is known by then.

#include "SnapmakerAccount.hpp"
#include "U1Page.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace GUI {
namespace U1AccountRows {

// What a poll of the printers may ask of them.
enum class Ask {
    Nothing, // nobody looks: what is known already
    Follow,  // somebody waits for the end of a print: only the printers known to run one, about once a minute
    Look,    // somebody looks at the printers
};

constexpr int LOOK_S   = 9;  // the hub polls every 10 s
constexpr int FOLLOW_S = 55;
constexpr int QUIET_S  = 60; // a printer that is off, or did not answer twice
constexpr int LIST_S   = 300; // the account's list of printers, shared with the Device tab
constexpr int FRESH_S  = 120; // a reading older than this is not what the printer does now
constexpr int EVENT_S  = 200; // the same for the notifications, which must outlast two missed answers while following
constexpr int START_S  = 600; // a start that was sent counts as a running print until the printer was seen printing, or this long

struct Printer
{
    std::string                         id, serial, name, model;
    bool                                online { false };
    bool                                answered { false }; // `st` and `heads` are a reading, `age_s` old
    long long                           at { 0 };           // when it was read, seconds since the epoch
    long long                           age_s { -1 };
    SnapmakerLan::Status                st;
    std::vector<SnapmakerLan::Toolhead> heads;
    bool fresh(long long within_s) const { return answered && age_s <= within_s; }
};

class Board
{
public:
    using Clock = std::chrono::steady_clock;
    explicit Board(std::function<Clock::time_point()> now = {});
    ~Board(); // waits for a question on its way

    // Starts the questions that are due on a thread of its own. `account`: of the person signed in now, nullptr = nobody.
    void ask(const std::shared_ptr<SnapmakerAccount::Account>& account, Ask what);
    // Waits for the answers, up to `ms`. Never on the GUI thread.
    void wait(int ms);
    // The account's printers without an address here, as known. Asks nothing; any thread.
    std::vector<Printer> printers() const;
    bool                 find(const std::string& id, Printer& out) const;

    // A print was started through the account, or may have been: it is followed from now on. Written down beside the other
    // lists of printers, because another window may be the one that reads them for the hub.
    void started(const std::string& serial);
    // The printer was told something: the next question does not wait its turn.
    void told(const std::string& serial);

private:
    struct Seen
    {
        bool                        was_asked { false };
        Clock::time_point           asked {}, read {}, expected {}; // `expected`: a start was sent, until then
        long long                   start { 0 };                    // when, seconds since the epoch
        int                         silent { 0 };                   // questions without an answer, in a row
        SnapmakerCloudRoute::State  state;
    };
    static std::string key_of(const std::string& serial);
    void               expect(const std::string& serial, long long at); // with the mutex
    void               read_starts();
    bool               due(const Seen& seen, bool online, Ask what) const; // with the mutex
    void               read(const std::shared_ptr<SnapmakerAccount::Account>& account, Ask what, bool list);
    Printer            describe(const SnapmakerAccount::CloudPrinter& printer) const; // with the mutex

    const std::function<Clock::time_point()>     m_now;
    mutable std::mutex                           m_mutex;
    std::condition_variable                      m_done;
    std::shared_ptr<SnapmakerAccount::Account>   m_account;
    std::map<std::string, Seen>                  m_seen;
    bool                                         m_reading { false }, m_said { false };
    std::thread                                  m_thread;
};

// The one of this process.
Board& board();

// The rows. Any thread.
std::vector<nlohmann::json> rows(const std::vector<Printer>& printers);
// Puts them into the list of /api/printers, each printer once: the row of the Device tab's own connection ("connect") to
// one of them goes.
void add_rows(nlohmann::json& printers, const std::vector<nlohmann::json>& rows);
// A "connect" row through the Snapmaker cloud whose printer has a card of its own becomes that card's "cloud_connect",
// which the Work List still reads (WorkList::apply_cloud_routes).
void fold_connect(nlohmann::json& printers);

// Pause, resume or stop (`method`: printer.print.*), once. What became of it, for the person; "" = the printer took it.
std::string tell(U1Page::Link& link, const std::string& name, const std::string& method);

// "sm:<serial>" of a printer that only the account leads to. Asks nothing; any thread.
bool        only_account(const std::string& id, SnapmakerAccount::CloudPrinter* out = nullptr);
// Why something that needs the printer on this network is refused, "" for any other printer.
std::string needs_lan(const std::string& id);

// The hub: which of the open windows reads them. One, and the same one while it stays open and signed in, so that the
// account has one connection and not one per window. Never a hidden dispatcher, which takes no start of a person's.
class Reader
{
public:
    void begin(const std::vector<long>& open); // the round's windows, by pid
    // The `account` value of the question to this window: "look", "follow", "known", or "off" for a window that is not it.
    const char* word(long pid, bool dispatcher, bool look, bool follow) const;
    void        said(long pid, bool signed_in);
    long        pid() const { return m_pid; }

private:
    long m_pid { 0 };
};
// The window's side of it; without the word (a page or an app that asks the window itself), `watching` decides.
struct Want
{
    bool rows { true };
    Ask  ask { Ask::Nothing };
};
Want want_of(const std::string& word, bool watching);

} // namespace U1AccountRows
} // namespace GUI
} // namespace Slic3r

#endif
