#ifndef slic3r_SnapmakerAccount_hpp_
#define slic3r_SnapmakerAccount_hpp_

// The printers of the signed-in Snapmaker account, and a way to each of them that does not depend on which one the
// Device tab shows (tests/design_u1_any_printer.md, section 3).
//
// Snapmaker's service lists the printers and hands out a client certificate for the account's MQTT broker; before a
// printer is asked anything on a connection, the service is asked to let that certificate reach it. All printers share
// one connection, made when something is asked and ended when nobody has asked for a while.
//
// Nothing here starts by itself: no request goes out before refresh() or a session is used, and a broken connection is
// made again only because somebody waits for an answer. Token, certificate and key stay in memory and are wiped when they
// are dropped; log lines say "printer #n" and which step failed, never what the service said.
//
// The behaviour follows EdgeSlicerRS (crates/edge-devices/src/snapmaker/{account,service,broker}.rs, the same owner's,
// AGPL-3.0).

#include "SnapmakerCloudRoute.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace GUI {
namespace SnapmakerAccount {

// Text that is wiped when it is dropped.
class Secret
{
public:
    Secret() = default;
    explicit Secret(std::string text) : m_text(std::move(text)) {}
    ~Secret() { wipe(m_text); }
    Secret(Secret&& o) noexcept { m_text.swap(o.m_text); }
    Secret& operator=(Secret&& o) noexcept { m_text.swap(o.m_text); return *this; }
    Secret(const Secret&)            = delete;
    Secret& operator=(const Secret&) = delete;
    const std::string& text() const { return m_text; }
    static void        wipe(std::string& text);

private:
    std::string m_text;
};

// Why the service gave nothing.
struct Trouble
{
    enum Kind {
        None,
        Ended,       // it does not take the account's sign-in any more
        Unreachable, // no answer
        Untrusted,   // its own certificate could not be verified
        Certificate, // the client certificate for the broker is over
        Said,        // anything else, in its words
    } kind { None };
    long long   code { 0 }; // the service's own, for the log
    std::string said;
    explicit operator bool() const { return kind != None; }
};
std::string words(const Trouble& trouble); // for the person; "" for None

struct CloudPrinter
{
    std::string id;     // the account's own id of it
    std::string serial; // as the account spells it: its topics are named so
    std::string name, model;
    bool        online { false };
};
// The U1s of a /user/device/list answer. Entries without an id, or with a serial that could not be part of a topic, are left out.
std::vector<CloudPrinter> read_printers(const nlohmann::json& list);

// What the account signs in to its broker with.
struct Pass
{
    std::string host;
    uint16_t    port { 8883 };
    std::string client_id;
    Secret      cert, key;
    std::string ca; // a root the service names for its broker, "" = none
    std::string request, response, notification; // what follows a serial in the topics
};
bool read_pass(const nlohmann::json& data, Pass& out);

// The `data` of a {code, msg, data} answer. `token` is taken out of the service's words.
Trouble read_answer(const SnapmakerCloudRoute::HttpAnswer& answer, const std::string& token, nlohmann::json& data);

class Service
{
public:
    Service(std::string api, std::string token, SnapmakerCloudRoute::HttpCall call) : m_api(std::move(api)), m_token(std::move(token)), m_call(std::move(call)) {}
    Trouble printers(std::vector<CloudPrinter>& out) const;
    Trouble pass(Pass& out) const;
    Trouble allow(const Pass& pass, const CloudPrinter& printer) const;

    const std::string& api() const { return m_api; }
    const std::string& token() const { return m_token.text(); }

private:
    Trouble ask(const std::string& method, const std::string& path, const std::string& body, nlohmann::json& data) const;
    std::string                   m_api;
    Secret                        m_token;
    SnapmakerCloudRoute::HttpCall m_call;
};

struct Times
{
    int connect_ms { 12000 };
    int unused_ms { 120000 }; // a connection nobody has asked anything over for this long is ended
    int again_ms { 4000 };    // after a failure: half of it twice, then doubled each time, up to eight times
    int first_ms { 6000 };    // a printer that has not answered yet is waited for this long when it is only asked what it does
    int steady_ms { 60000 };  // a connection that held this long was not taken away at once
    int silence_ms { 45000 }; // MqttTls::Config::silence_ms
};

struct Options
{
    Times                 times;
    std::string           test_roots; // MqttTls::Config::test_roots_pem
    std::function<void()> before_connect; // u1_account_one_holder: lets go of the Device page's connection first
};

class Account : public std::enable_shared_from_this<Account>
{
public:
    Account(Service service, Options options = {});
    ~Account();

    struct List
    {
        bool                      asked { false }; // an answer came, good or not
        Trouble                   trouble;         // why the last question failed; `printers` are then the ones before
        std::vector<CloudPrinter> printers;
    };
    // Asks the service for the printers and waits. Never on the GUI thread.
    List refresh();
    // True when the list is older than `older_than`, whoever asked for it, and then it is the caller who asks now.
    bool claim_refresh(std::chrono::seconds older_than);
    // What is known, without asking. Any thread.
    List list() const;
    bool find(const std::string& serial, CloudPrinter& out) const; // whatever its case

    // A session with one of its printers; nullptr when the list has no such printer. Asks nothing yet.
    std::shared_ptr<SnapmakerCloudRoute::Session> session_for(const std::string& serial);
    // Where its files go. `stop` is asked between parts, and during each.
    std::shared_ptr<SnapmakerCloudRoute::Storage> storage(std::function<bool()> stop = {});
    // The caller that stores files, for tests. (method, url, headers, body, stop)
    using Upload = std::function<SnapmakerCloudRoute::HttpAnswer(const std::string&, const std::string&, const std::map<std::string, std::string>&,
                                                                 const std::string&, const std::function<bool()>&)>;
    void set_upload(Upload upload) { m_upload = std::move(upload); }

    // Signed out: nothing is asked any more, whoever still holds a session. Does not wait.
    void end();
    bool ended() const;
    bool connected() const;
    // A connection of its own ends the Device page's (Options::before_connect).
    bool one_holder() const { return bool(m_options.before_connect); }
    bool same_sign_in(const std::string& api, const std::string& token) const { return m_service.api() == api && m_service.token() == token; }

private:
    friend class AccountSession;
    struct Link;
    using LinkPtr   = std::shared_ptr<Link>;
    using Clock     = std::chrono::steady_clock;
    using Listener  = std::function<void(const std::string&, const nlohmann::json&)>;
    struct Closed // a printer the broker is not open to: until when it is not asked again, and why
    {
        Clock::time_point until;
        std::string       why;
    };

    SnapmakerCloudRoute::Sent request(const CloudPrinter& printer, const std::string& method, const nlohmann::json& params, int timeout_ms,
                                      nlohmann::json& reply, std::string& why);
    // The connection, open to the printer and with its answers listened to, its notifications too if `news`.
    LinkPtr  reach(const CloudPrinter& printer, bool news, std::string& why);
    LinkPtr  link_for(const CloudPrinter& printer, std::string& why);
    LinkPtr  standing(const CloudPrinter& printer, std::string& why, bool& settled); // with the mutex
    LinkPtr  open(const std::shared_ptr<const Pass>& pass, std::string& why);
    bool     listen(const LinkPtr& link, const std::string& serial, bool news, std::string& why);
    void     came(Link& link, const std::string& topic, const std::string& payload);
    void     silent(const LinkPtr& link, const CloudPrinter& printer, const std::string& why);
    LinkPtr  reopen(const std::string& serial); // with the mutex; the link that is not used any more
    void     fail();                            // with the mutex
    std::string note(const Trouble& trouble);   // remembers a sign-in that is over
    int      number(const std::string& serial); // with the mutex; "printer #n"
    void     watch(int token, const std::string& serial, Listener listener);
    void     unwatch(int token);

    const Service m_service;
    const Options m_options;
    Upload        m_upload;

    std::timed_mutex m_making; // held while a connection is made or opened to a printer: one at a time

    mutable std::mutex                                 m_mutex; // what follows; never held during a question
    List                                               m_list;
    bool                                               m_listed { false }; // asked for, at:
    Clock::time_point                                  m_listed_at {};
    LinkPtr                                            m_link;
    std::shared_ptr<const Pass>                        m_pass;
    std::set<std::string>                              m_open;   // the serials the service has opened this connection to
    std::map<std::string, Closed>                      m_closed;
    std::map<std::string, int>                         m_tries;  // by serial, failures in a row
    std::map<std::string, int>                         m_numbers;
    std::map<int, std::pair<std::string, Listener>>    m_watchers;
    int                                                m_tokens { 0 };
    int                                                m_failed { 0 };
    Clock::time_point                                  m_not_before {};
    std::string                                        m_why;
    bool                                               m_ended { false }, m_refused { false };
};

// ---- the app's account -------------------------------------------------------------------------------

// The account of the person signed in now; nullptr when nobody is. Asks nothing. GUI thread.
std::shared_ptr<Account> current();
// The same as it was when somebody last asked for it; nullptr when nobody has. Any thread.
std::shared_ptr<Account> existing();
// The printers it is known to have. Asks nothing; any thread.
std::vector<CloudPrinter> cached_printers();
// The sign-in may have changed: an account that is not the current one any more is ended. GUI thread.
void follow_sign_in();
// The app closes.
void forget();
// Tests: this account from now on; nullptr puts the real one back.
void set_for_tests(std::shared_ptr<Account> account);

} // namespace SnapmakerAccount
} // namespace GUI
} // namespace Slic3r

#endif
