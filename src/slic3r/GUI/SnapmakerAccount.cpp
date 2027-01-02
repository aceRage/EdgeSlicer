#include "SnapmakerAccount.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/MqttTls.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <future>
#include <iterator>
#include <random>
#include <utility>

#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>

#include <openssl/crypto.h>

namespace Slic3r {
namespace GUI {
namespace SnapmakerAccount {

using json  = nlohmann::json;
namespace Route = SnapmakerCloudRoute;
using Route::HttpAnswer;
using Route::Sent;

// HttpAnswer::error of a server whose certificate could not be verified; every other failure has its own words or none.
static const char* const UNVERIFIED = "the server's certificate could not be verified";

constexpr size_t MOST_PRINTERS  = 500;
constexpr size_t LARGEST_ANSWER = 4u * 1024 * 1024;

void Secret::wipe(std::string& text)
{
    if (!text.empty())
        OPENSSL_cleanse(&text[0], text.size());
    text.clear();
}

static std::string over() { return _u8L("Login information expired. Please log in again."); }

std::string words(const Trouble& t)
{
    switch (t.kind) {
    case Trouble::None: return {};
    case Trouble::Ended: return over();
    case Trouble::Unreachable: return _u8L("Snapmaker's service could not be reached.");
    case Trouble::Untrusted: return _u8L("The certificate of Snapmaker's service is not trusted.");
    case Trouble::Certificate: return _u8L("Snapmaker's service no longer takes the account's certificate for its broker.");
    case Trouble::Said: break;
    }
    return t.said;
}

// ---- what the service says ---------------------------------------------------------------------------

static std::string text_of(const json& j, std::initializer_list<const char*> names)
{
    if (j.is_object())
        for (const char* name : names)
            if (const auto it = j.find(name); it != j.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
                return it->get<std::string>();
    return {};
}

// A number, or a text that is one.
static bool number_of(const json& j, const char* name, long long& out)
{
    if (!j.is_object())
        return false;
    const auto it = j.find(name);
    if (it == j.end())
        return false;
    if (it->is_number_integer()) {
        if (it->is_number_unsigned() && it->get<unsigned long long>() > 0x7fffffffffffffffULL)
            return false;
        out = it->get<long long>();
        return true;
    }
    if (!it->is_string())
        return false;
    const std::string& s = it->get_ref<const std::string&>();
    if (s.empty() || s.size() > 18 || !std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    out = std::stoll(s);
    return true;
}

static bool topic_part(const std::string& s)
{
    return !s.empty() && s.size() <= 128 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.';
    });
}

// Without control characters and cut to `most` bytes, at the start of a UTF-8 character.
static std::string tidy(const std::string& s, size_t most)
{
    std::string out;
    for (char c : s)
        if ((unsigned char) c >= 0x20 && c != 0x7f)
            out += c;
    if (out.size() > most) {
        while (most > 0 && ((unsigned char) out[most] & 0xc0) == 0x80)
            --most;
        out.resize(most);
    }
    return boost::trim_copy(out);
}

std::vector<CloudPrinter> read_printers(const json& list)
{
    std::vector<CloudPrinter> out;
    if (!list.is_array())
        return out;
    for (const json& row : list) {
        if (out.size() >= MOST_PRINTERS)
            break;
        if (!row.is_object())
            continue;
        CloudPrinter p;
        long long    n = 0;
        p.id           = text_of(row, { "deviceId" });
        if (p.id.empty() && number_of(row, "deviceId", n))
            p.id = std::to_string(n);
        p.serial = text_of(row, { "sn" });
        p.model  = tidy(text_of(row, { "productName", "model_name", "machine_type" }), 80);
        p.name   = tidy(text_of(row, { "name", "dev_name", "device_name" }), 120);
        if (p.id.empty() || p.id.size() > 128 || !topic_part(p.serial))
            continue;
        if (!p.model.empty() && !boost::icontains(p.model, "U1"))
            continue;
        if (std::any_of(out.begin(), out.end(), [&p](const CloudPrinter& o) { return boost::iequals(o.serial, p.serial); }))
            continue;
        if (p.name.empty())
            p.name = "Snapmaker U1";
        if (const auto online = row.find("online"); online != row.end())
            p.online = (online->is_boolean() && online->get<bool>()) || (online->is_number() && online->get<double>() != 0.);
        out.push_back(std::move(p));
    }
    return out;
}

bool read_pass(const json& data, Pass& out)
{
    out = Pass();
    if (!data.is_object())
        return false;
    out.host      = text_of(data, { "endpoint", "ip" });
    out.client_id = text_of(data, { "clientId", "clientid" });
    out.cert      = Secret(text_of(data, { "cert", "secretId" }));
    out.key       = Secret(text_of(data, { "key", "secretKey" }));
    out.ca        = text_of(data, { "ca", "trustCert" });
    long long port = 8883;
    if (data.contains("port") && !data["port"].is_null() && data["port"] != "" && !number_of(data, "port", port))
        return false;
    if (port < 1 || port > 65535 || out.host.empty() || out.host.size() > 253 || out.client_id.empty() || out.client_id.size() > 1024 ||
        out.cert.text().empty() || out.key.text().empty())
        return false;
    out.port = uint16_t(port);
    // "/request": its second part is the topic's name, and all of it what follows the serial.
    const auto topic = [&data](const char* list, const char* old_list, const std::string& name) {
        std::vector<const json*> lists;
        if (data.contains("topics") && data["topics"].is_object() && data["topics"].contains(list))
            lists.push_back(&data["topics"][list]);
        if (data.contains(old_list))
            lists.push_back(&data[old_list]);
        for (const json* l : lists) {
            if (!l->is_array())
                continue;
            for (const json& t : *l) {
                if (!t.is_string() || t.get_ref<const std::string&>().size() > 128)
                    continue;
                const std::string        text = t.get<std::string>();
                std::vector<std::string> parts;
                boost::split(parts, text, boost::is_any_of("/"));
                // No wildcard: this is where a command goes.
                if (parts.size() > 1 && parts.front().empty() && parts[1] == name && text.find_first_of("+#") == std::string::npos)
                    return text;
            }
        }
        return "/" + name;
    };
    out.request      = topic("publish", "publishTopics", "request");
    out.response     = topic("subscribe", "subscribeTopics", "response");
    out.notification = topic("subscribe", "subscribeTopics", "notification");
    return true;
}

Trouble read_answer(const HttpAnswer& a, const std::string& token, json& data)
{
    Trouble t;
    data = json();
    if (a.status == 0) {
        t.kind = a.error == UNVERIFIED ? Trouble::Untrusted : Trouble::Unreachable;
        return t;
    }
    json       answer = a.body.size() > LARGEST_ANSWER ? json() : json::parse(a.body, nullptr, false);
    long long  code   = 0;
    const bool coded  = number_of(answer, "code", code);
    t.code            = coded ? code : (long long) a.status;
    if ((coded && (code == 401 || (code >= 100000 && code <= 199999))) || a.status == 401 || a.status == 403)
        t.kind = Trouble::Ended;
    else if (coded && code == 601005)
        t.kind = Trouble::Certificate;
    else if (coded ? code == 0 || code == 200 : a.status >= 200 && a.status < 300 && answer.is_object()) {
        if (answer.contains("data"))
            data = std::move(answer["data"]);
        t.code = 0;
    } else {
        t.kind          = Trouble::Said;
        std::string why = text_of(answer, { "msg" });
        if (!token.empty())
            boost::replace_all(why, token, "***");
        why    = tidy(why, 200);
        t.said = why.empty() ? GUI::format(_L("Snapmaker's service refused (%1%)."), t.code) :
                               GUI::format(_L("Snapmaker's service refused (%1%): %2%"), t.code, why);
    }
    return t;
}

Trouble Service::ask(const std::string& method, const std::string& path, const std::string& body, json& data) const
{
    std::map<std::string, std::string> headers = { { "Accept", "application/json" }, { "Authorization", "Bearer " + m_token.text() } };
    if (method == "POST")
        headers["Content-Type"] = "application/json";
    HttpAnswer    a = m_call(method, m_api + "/user/device/" + path, headers, body);
    const Trouble t = read_answer(a, m_token.text(), data);
    Secret::wipe(headers["Authorization"]);
    Secret::wipe(a.body); // it can hold the key
    return t;
}

Trouble Service::printers(std::vector<CloudPrinter>& out) const
{
    // Every filter named and empty, as Snapmaker's own page asks.
    json all;
    for (const char* k : { "name", "mac", "sn", "productName", "productCode", "pageIndex", "pageRows" })
        all[k] = nullptr;
    json    data;
    Trouble t = ask("POST", "list", all.dump(), data);
    if (!t && !data.is_array()) {
        t.kind = Trouble::Said;
        t.said = _u8L("Snapmaker's service answered without a list of printers.");
    }
    if (!t)
        out = read_printers(data);
    return t;
}

// The service's answer holds the key as plain text: wiped with it.
static void wipe(json& j)
{
    if (j.is_string())
        Secret::wipe(j.get_ref<std::string&>());
    else if (j.is_object())
        for (auto& item : j.items())
            if (item.value().is_string())
                Secret::wipe(item.value().get_ref<std::string&>());
}

Trouble Service::pass(Pass& out) const
{
    json    data;
    Trouble t = ask("GET", "getMqttCert", {}, data);
    if (!t && !read_pass(data, out)) {
        t.kind = Trouble::Said;
        t.said = _u8L("Snapmaker's service answered without a way to its broker.");
    }
    wipe(data);
    return t;
}

Trouble Service::allow(const Pass& pass, const CloudPrinter& p) const
{
    json data;
    return ask("GET", "checkAuth?deviceId=" + Http::url_encode(p.id) + "&certId=" + Http::url_encode(pass.client_id) + "&sn=" + Http::url_encode(p.serial), {},
               data);
}

// ---- a connection ---------------------------------------------------------------------------------------

struct Account::Link
{
    struct Wait
    {
        std::string serial;
        bool        done { false };
        json        reply;
    };
    enum Step { Idle, Hearing, Asking };

    std::shared_ptr<const Pass> pass;
    std::unique_ptr<MqttTls>    wire; // set once, before anybody but its maker has the link
    const Clock::time_point     since { Clock::now() };
    std::atomic<bool>           unused { false }; // ended by us, because nobody asked anything

    std::mutex                                mutex; // what follows
    std::condition_variable                   cv;
    bool                                      broken { false };
    Step                                      step { Idle }; // what was done last: the broker gives no reason when it hangs up
    Clock::time_point                         used { Clock::now() };
    std::map<uint64_t, std::shared_ptr<Wait>> waiting;
    std::set<std::string>                     heard;    // topics
    std::set<std::string>                     answered; // serials
    std::map<std::string, long long>          ahead;    // how far a printer's clock is ahead of ours

    bool alive() const { return wire && wire->alive(); }
    bool answers(const std::string& serial)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return answered.count(serial) != 0;
    }
    std::string broke()
    {
        std::lock_guard<std::mutex> lock(mutex);
        switch (step) {
        case Hearing: return _u8L("Snapmaker's broker broke the connection off when the printer was to be listened to.");
        case Asking: return _u8L("Snapmaker's broker broke the connection off when the printer was asked.");
        default: return _u8L("The connection to Snapmaker's broker broke off.");
        }
    }
};

static std::string words(MqttTls::Fault fault)
{
    using Fault = MqttTls::Fault;
    switch (fault) {
    case Fault::Address: return _u8L("Snapmaker's service named a broker that EdgeSlicer does not connect to.");
    case Fault::Unreachable: return _u8L("Snapmaker's broker could not be reached.");
    case Fault::TimedOut: return _u8L("Snapmaker's broker did not answer in time.");
    case Fault::Untrusted: return _u8L("The certificate of Snapmaker's broker is not trusted.");
    case Fault::OtherName: return _u8L("The certificate of Snapmaker's broker belongs to another server.");
    case Fault::Unreadable: return _u8L("The account's certificate for Snapmaker's broker could not be read.");
    case Fault::Certificate: return _u8L("Snapmaker's broker did not accept the account's certificate.");
    case Fault::Refused: return _u8L("Snapmaker's broker did not let the account in.");
    default: return _u8L("The connection to Snapmaker's broker broke off.");
    }
}

// The step that failed, for the log.
static const char* name_of(MqttTls::Fault fault)
{
    using Fault = MqttTls::Fault;
    switch (fault) {
    case Fault::None: return "none";
    case Fault::Address: return "address";
    case Fault::Unreachable: return "unreachable";
    case Fault::TimedOut: return "timed out";
    case Fault::Untrusted: return "untrusted certificate";
    case Fault::OtherName: return "certificate of another host";
    case Fault::Unreadable: return "own certificate unreadable";
    case Fault::Certificate: return "own certificate not accepted";
    case Fault::Refused: return "sign-in refused";
    case Fault::Broken: return "broken";
    case Fault::Stopped: return "stopped";
    }
    return "?";
}

static const char* name_of(Trouble::Kind kind)
{
    switch (kind) {
    case Trouble::None: return "ok";
    case Trouble::Ended: return "sign-in over";
    case Trouble::Unreachable: return "no answer";
    case Trouble::Untrusted: return "untrusted certificate";
    case Trouble::Certificate: return "certificate over";
    case Trouble::Said: return "refused";
    }
    return "?";
}

static void log_service(const char* step, int printer, const Trouble& t)
{
    const std::string what = std::string("[SnapmakerAccount] ") + step + (printer > 0 ? " for printer #" + std::to_string(printer) : std::string()) + ": " +
                             name_of(t.kind) + (t.code != 0 ? " (" + std::to_string(t.code) + ")" : std::string());
    if (t)
        BOOST_LOG_TRIVIAL(warning) << what;
    else
        BOOST_LOG_TRIVIAL(info) << what;
}

// An id no other program of the account is likely to use at the same time: they hear one another's answers. Fits a JSON
// number (53 bits).
static uint64_t next_id()
{
    static std::atomic<uint64_t> next { ((uint64_t(std::random_device {}()) << 16) ^ uint64_t(std::random_device {}())) | 1 };
    return next++;
}

Account::Account(Service service, Options options) : m_service(std::move(service)), m_options(std::move(options)) {}
Account::~Account() { end(); }

bool Account::ended() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_ended || m_refused;
}

bool Account::connected() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_link && m_link->alive();
}

void Account::end()
{
    LinkPtr                     link;
    std::shared_ptr<const Pass> pass;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_ended = true;
        m_list  = List();
        link    = std::move(m_link);
        pass    = std::move(m_pass);
        m_open.clear();
        m_watchers.clear();
    }
    if (link)
        link->wire->close();
}

Account::List Account::list() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_list;
}

bool Account::find(const std::string& serial, CloudPrinter& out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const CloudPrinter& p : m_list.printers)
        if (!serial.empty() && boost::iequals(p.serial, serial)) {
            out = p;
            return true;
        }
    return false;
}

std::string Account::note(const Trouble& t)
{
    LinkPtr link;
    if (t.kind == Trouble::Ended) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_refused      = true;
        m_list.asked   = true;
        m_list.trouble = t;
        m_list.printers.clear();
        m_pass.reset();
        link = std::move(m_link);
    }
    if (link)
        link->wire->close();
    return words(t);
}

bool Account::claim_refresh(std::chrono::seconds older_than)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const Clock::time_point     now = Clock::now();
    if (m_ended || m_refused || (m_listed && now - m_listed_at < older_than))
        return false;
    m_listed    = true;
    m_listed_at = now;
    return true;
}

Account::List Account::refresh()
{
    if (ended())
        return list();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_listed    = true;
        m_listed_at = Clock::now();
    }
    std::vector<CloudPrinter> printers;
    const Trouble             t = m_service.printers(printers);
    log_service("list of printers", 0, t);
    if (t.kind == Trouble::Ended)
        note(t);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ended || m_refused)
        return m_list;
    m_list.asked   = true;
    m_list.trouble = t;
    if (!t)
        m_list.printers = std::move(printers);
    return m_list;
}

int Account::number(const std::string& serial)
{
    const auto it = m_numbers.find(serial);
    if (it != m_numbers.end())
        return it->second;
    const int n = int(m_numbers.size()) + 1;
    m_numbers.emplace(serial, n);
    return n;
}

void Account::fail()
{
    const int wait = m_failed < 2 ? m_options.times.again_ms / 2 : m_options.times.again_ms * (1 << std::min(m_failed - 2, 3));
    ++m_failed;
    m_not_before = Clock::now() + std::chrono::milliseconds(wait);
}

// The link the printer can be asked over at once; else, with `settled`, `why` it cannot be for now.
Account::LinkPtr Account::standing(const CloudPrinter& p, std::string& why, bool& settled)
{
    settled = true;
    if (m_ended || m_refused) {
        why = over();
        return nullptr;
    }
    if (m_link && !m_link->alive()) {
        m_open.clear(); // the service opens each connection to its printers anew
        if (!m_link->unused) {
            // Another program of the account may have taken its place at the broker, and would again: tried at once the first
            // time only.
            m_why = m_link->broke();
            BOOST_LOG_TRIVIAL(warning) << "[SnapmakerAccount] the broker connection ended: " << name_of(m_link->wire->fault());
            if (m_failed == 0)
                m_failed = 1;
            else
                fail();
        }
        m_link.reset();
    }
    if (m_link && m_open.count(p.serial))
        return m_link;
    if (const auto it = m_closed.find(p.serial); it != m_closed.end()) {
        if (Clock::now() < it->second.until) {
            why = it->second.why;
            return nullptr;
        }
        m_closed.erase(it);
    }
    if (!m_link && Clock::now() < m_not_before) {
        why = m_why;
        return nullptr;
    }
    settled = false;
    return nullptr;
}

Account::LinkPtr Account::link_for(const CloudPrinter& p, std::string& why)
{
    bool settled = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (LinkPtr link = standing(p, why, settled); link || settled)
            return link;
    }
    std::unique_lock<std::timed_mutex> making(m_making, std::chrono::seconds(60));
    if (!making.owns_lock()) {
        why = words(MqttTls::Fault::TimedOut);
        return nullptr;
    }
    LinkPtr                     link;
    std::shared_ptr<const Pass> pass;
    int                         n = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (LinkPtr now = standing(p, why, settled); now || settled) // somebody else made it meanwhile
            return now;
        link = m_link;
        pass = m_pass;
        n    = number(p.serial);
    }
    // Another certificate from the service.
    const auto ask_pass = [&]() {
        auto          fresh = std::make_shared<Pass>();
        const Trouble t     = m_service.pass(*fresh);
        log_service("certificate for the broker", 0, t);
        if (t)
            why = note(t);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (t) {
            m_why = why;
            fail();
            return false;
        }
        pass = fresh;
        if (!m_ended)
            m_pass = pass;
        return true;
    };
    const bool kept = pass != nullptr;
    if (!kept && !ask_pass())
        return nullptr;
    Trouble allowed = m_service.allow(*pass, p);
    log_service("way to the broker", n, allowed);
    if (kept && allowed.kind == Trouble::Certificate) {
        // It is over: once more with another, and on another connection.
        LinkPtr old;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            old = std::move(m_link);
            m_open.clear();
        }
        if (old)
            old->wire->close();
        link.reset();
        if (!ask_pass())
            return nullptr;
        allowed = m_service.allow(*pass, p);
        log_service("way to the broker, second certificate", n, allowed);
    }
    if (allowed) {
        why = note(allowed);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (allowed.kind == Trouble::Certificate)
            m_pass.reset();
        // This printer only: the others may well be open.
        const int wait     = ++m_tries[p.serial] > 2 ? m_options.times.again_ms * 4 : m_options.times.again_ms / 2;
        m_closed[p.serial] = { Clock::now() + std::chrono::milliseconds(wait), why };
        return nullptr;
    }
    if (!link || !link->alive())
        link = open(pass, why);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ended || m_refused) {
        why = over();
        return nullptr; // and the connection goes with its last holder
    }
    if (!link) {
        m_pass.reset(); // it may be the reason
        m_why = why;
        fail();
        return nullptr;
    }
    if (m_link != link) {
        m_link = link;
        m_open.clear();
    }
    m_open.insert(p.serial);
    return link;
}

Account::LinkPtr Account::open(const std::shared_ptr<const Pass>& pass, std::string& why)
{
    if (m_options.before_connect)
        m_options.before_connect();
    auto                   made = std::make_shared<Link>();
    std::weak_ptr<Link>    weak = made;
    std::weak_ptr<Account> self = weak_from_this();
    made->pass                  = pass;

    MqttTls::Config c;
    c.host           = pass->host;
    c.port           = pass->port;
    c.client_id      = pass->client_id;
    c.cert_pem       = pass->cert.text();
    c.key_pem        = pass->key.text();
    c.ca_pem         = pass->ca;
    c.test_roots_pem = m_options.test_roots;
    c.connect_ms     = m_options.times.connect_ms;
    c.silence_ms     = m_options.times.silence_ms;
    c.wanted         = [weak, self, unused = m_options.times.unused_ms]() {
        const auto link    = weak.lock();
        const auto account = self.lock();
        if (!link || !account)
            return false;
        {
            std::lock_guard<std::mutex> lock(account->m_mutex);
            if (!account->m_watchers.empty())
                return true;
        }
        std::lock_guard<std::mutex> lock(link->mutex);
        if (!link->waiting.empty() || Clock::now() - link->used < std::chrono::milliseconds(unused))
            return true;
        link->unused = true;
        return false;
    };
    MqttTls::Fault fault = MqttTls::Fault::None;
    made->wire           = MqttTls::open(
        c,
        [weak, self](const std::string& topic, const std::string& payload) {
            const auto link    = weak.lock();
            const auto account = self.lock();
            if (link && account)
                account->came(*link, topic, payload);
        },
        [weak]() {
            if (const auto link = weak.lock()) {
                std::lock_guard<std::mutex> lock(link->mutex);
                link->broken = true;
                link->cv.notify_all();
            }
        },
        [self]() {
            const auto account = self.lock();
            return !account || account->ended();
        },
        fault);
    Secret::wipe(c.key_pem);
    if (!made->wire) {
        why = words(fault);
        BOOST_LOG_TRIVIAL(warning) << "[SnapmakerAccount] connecting to the broker failed: " << name_of(fault);
        return nullptr;
    }
    BOOST_LOG_TRIVIAL(info) << "[SnapmakerAccount] connected to the broker";
    return made;
}

void Account::came(Link& link, const std::string& topic, const std::string& payload)
{
    const auto serial_of = [&topic](const std::string& suffix) {
        return topic.size() > suffix.size() && boost::ends_with(topic, suffix) ? topic.substr(0, topic.size() - suffix.size()) : std::string();
    };
    std::string serial = serial_of(link.pass->notification);
    if (!serial.empty()) {
        std::vector<Listener> told;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& w : m_watchers)
                if (w.second.second && w.second.first == serial)
                    told.push_back(w.second.second);
        }
        if (told.empty())
            return;
        const json news = json::parse(payload, nullptr, false);
        if (text_of(news, { "method" }) == "notify_file_pull_progress" && news.contains("params"))
            for (const Listener& l : told)
                l(serial, news["params"]);
        return;
    }
    serial = serial_of(link.pass->response);
    if (serial.empty())
        return;
    json answer = json::parse(payload, nullptr, false);
    if (!answer.is_object())
        return;
    std::lock_guard<std::mutex> lock(link.mutex);
    long long                   theirs = 0;
    if (number_of(answer, "dev_time", theirs) && answer.contains("cli_time") && theirs > 0 && theirs < (1LL << 40))
        link.ahead[serial] = theirs - (long long) std::time(nullptr);
    // Other programs of the account ask the printer too, and their answers come here as well.
    if (!answer.contains("id") || !answer["id"].is_number_unsigned())
        return;
    const auto it = link.waiting.find(answer["id"].get<uint64_t>());
    if (it == link.waiting.end() || it->second->serial != serial)
        return;
    it->second->reply = std::move(answer);
    it->second->done  = true;
    link.answered.insert(serial);
    link.step = Link::Idle;
    link.cv.notify_all();
}

bool Account::listen(const LinkPtr& link, const std::string& serial, bool news, std::string& why)
{
    std::vector<std::string> topics = { serial + link->pass->response };
    if (news)
        topics.push_back(serial + link->pass->notification);
    for (const std::string& topic : topics) {
        {
            std::lock_guard<std::mutex> lock(link->mutex);
            link->used = Clock::now();
            if (link->heard.count(topic))
                continue;
            link->step = Link::Hearing;
        }
        const MqttTls::Heard heard = link->wire->subscribe(topic, m_options.times.first_ms);
        if (heard != MqttTls::Heard::Yes) {
            std::lock_guard<std::mutex> lock(m_mutex);
            BOOST_LOG_TRIVIAL(warning) << "[SnapmakerAccount] printer #" << number(serial) << ": its answers cannot be listened to ("
                                       << (heard == MqttTls::Heard::No       ? "the broker says no" :
                                           heard == MqttTls::Heard::NoAnswer ? "no answer" :
                                                                               "the connection broke")
                                       << ")";
        }
        switch (heard) {
        case MqttTls::Heard::Yes: break;
        case MqttTls::Heard::No: why = _u8L("Snapmaker's broker does not let this account hear the printer."); return false;
        case MqttTls::Heard::NoAnswer: why = words(MqttTls::Fault::TimedOut); return false;
        case MqttTls::Heard::Broken: why = link->broke(); return false;
        }
        std::lock_guard<std::mutex> lock(link->mutex);
        link->heard.insert(topic);
        link->step = Link::Idle;
    }
    return true;
}

Account::LinkPtr Account::reach(const CloudPrinter& p, bool news, std::string& why)
{
    // Nothing has been asked yet when listening fails on a connection that broke: once more on another one, as often as
    // standing() lets it be tried at once.
    for (int round = 0; round < 3; ++round) {
        const LinkPtr link = link_for(p, why);
        if (!link || listen(link, p.serial, news, why))
            return link;
        if (link->alive()) {
            silent(link, p, why);
            return nullptr;
        }
    }
    return nullptr;
}

Sent Account::request(const CloudPrinter& p, const std::string& method, const json& params, int timeout_ms, json& reply, std::string& why)
{
    for (int round = 0; round < 2; ++round) {
        bool news = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            news = std::any_of(m_watchers.begin(), m_watchers.end(), [&p](const auto& w) { return w.second.first == p.serial; });
        }
        const LinkPtr link = reach(p, news, why);
        if (!link)
            return Sent::Refused;

        const bool      looks  = boost::starts_with(method, "printer.objects.") && !link->answers(p.serial);
        const int       within = looks ? std::min(timeout_ms, m_options.times.first_ms) : timeout_ms;
        const uint64_t  id     = next_id();
        auto            wait   = std::make_shared<Link::Wait>();
        wait->serial           = p.serial;
        const long long now    = (long long) std::time(nullptr);
        json            body   = { { "jsonrpc", "2.0" }, { "method", method }, { "id", id }, { "cli_time", now }, { "dev_time", -1 } };
        if (params.is_object() && !params.empty())
            body["params"] = params;
        {
            std::lock_guard<std::mutex> lock(link->mutex);
            if (const auto it = link->ahead.find(p.serial); it != link->ahead.end())
                body["dev_time"] = now + it->second;
            link->waiting[id] = wait;
            link->used        = Clock::now();
            link->step        = Link::Asking;
        }
        const uint64_t ticket = link->wire->publish(p.serial + link->pass->request, body.dump(-1, ' ', false, json::error_handler_t::replace));
        bool           done = false, broken = false;
        {
            std::unique_lock<std::mutex> lock(link->mutex);
            if (ticket != 0)
                link->cv.wait_for(lock, std::chrono::milliseconds(within), [&]() { return wait->done || link->broken; });
            done   = wait->done;
            broken = link->broken;
            link->waiting.erase(id); // a late answer is nobody's any more
            link->used = Clock::now();
        }
        if (ticket == 0) { // the connection had ended: nothing was asked
            why = link->broke();
            continue;
        }
        if (done) {
            link->wire->answered(ticket);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_tries.erase(p.serial);
                if (Clock::now() - link->since > std::chrono::milliseconds(m_options.times.steady_ms))
                    m_failed = 0; // it holds: the next break is the first in a row
            }
            reply = json::object();
            if (wait->reply.contains("error") && !wait->reply["error"].is_null())
                reply["error"] = std::move(wait->reply["error"]);
            else
                reply["data"] = wait->reply.contains("result") ? std::move(wait->reply["result"]) : json();
            return Sent::Answered;
        }
        const MqttTls::Left left = link->wire->settle(ticket);
        why                      = broken ? link->broke() : _u8L("The printer did not answer through Snapmaker's broker.");
        int n                    = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            n = number(p.serial);
            if (m_ended || m_refused)
                why = over();
        }
        BOOST_LOG_TRIVIAL(warning) << "[SnapmakerAccount] printer #" << n << ": no answer to " << method << " ("
                                   << (broken ? "the connection broke" : "silence") << ", "
                                   << (left == MqttTls::Left::Nothing ? "never sent" :
                                       left == MqttTls::Left::Maybe   ? "not confirmed by the broker" :
                                                                        "the broker has it")
                                   << ")";
        if (!broken)
            silent(link, p, why);
        return left == MqttTls::Left::Nothing ? Sent::Refused : Sent::NoAnswer;
    }
    return Sent::Refused;
}

// The broker says nothing when it does not pass a question on, so the way to a silent printer is opened anew: at once
// where it has never answered, else the second time in a row. One that stays silent is probably off: asked less often.
void Account::silent(const LinkPtr& link, const CloudPrinter& p, const std::string& why)
{
    LinkPtr dropped;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_link != link)
            return;
        const int tries = ++m_tries[p.serial];
        if (link->answers(p.serial) && tries < 2)
            return;
        dropped = reopen(p.serial);
        if (tries > 3)
            m_closed[p.serial] = { Clock::now() + std::chrono::milliseconds(m_options.times.again_ms * 4), why };
    }
    if (dropped) {
        dropped->unused = true; // ours to end: no failure
        dropped->wire->close();
    }
}

Account::LinkPtr Account::reopen(const std::string& serial)
{
    m_open.erase(serial);
    if (!m_link)
        return nullptr;
    {
        std::lock_guard<std::mutex> lock(m_link->mutex);
        m_link->heard.erase(serial + m_link->pass->response);
        m_link->heard.erase(serial + m_link->pass->notification);
        const bool others = std::any_of(m_link->answered.begin(), m_link->answered.end(), [&serial](const std::string& s) { return s != serial; });
        if (others || !m_link->waiting.empty())
            return nullptr;
    }
    m_open.clear();
    return std::move(m_link);
}

void Account::watch(int token, const std::string& serial, Listener listener)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_ended)
        m_watchers[token] = { serial, std::move(listener) };
}

void Account::unwatch(int token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_watchers.erase(token);
}

// ---- one printer -----------------------------------------------------------------------------------------

class AccountSession : public Route::Session
{
public:
    AccountSession(std::shared_ptr<Account> account, CloudPrinter printer, int token)
        : m_account(std::move(account)), m_printer(std::move(printer)), m_token(token)
    {}
    ~AccountSession() override { m_account->unwatch(m_token); }

    std::string serial() override { return m_account->ended() ? std::string() : m_printer.serial; }

    Sent request(const std::string& serial, const std::string& method, const json& params, int timeout_ms, json& reply) override
    {
        if (serial != m_printer.serial)
            return Sent::Refused;
        std::string why;
        const Sent  sent = m_account->request(m_printer, method, params, timeout_ms, reply, why);
        set_why(sent == Sent::Answered ? std::string() : why);
        return sent;
    }

    void watch_pull(std::function<void(const std::string&, const json&)> on_progress) override
    {
        if (on_progress)
            m_account->watch(m_token, m_printer.serial, std::move(on_progress));
        else
            m_account->unwatch(m_token);
    }

    bool keep_watch() override
    {
        std::string why;
        const bool  heard = m_account->reach(m_printer, true, why) != nullptr;
        set_why(heard ? std::string() : why);
        return heard;
    }

    std::string why() override
    {
        if (m_account->ended())
            return over();
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_why;
    }

private:
    void set_why(std::string why)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_why = std::move(why);
    }
    const std::shared_ptr<Account> m_account;
    const CloudPrinter             m_printer;
    const int                      m_token;
    std::mutex                     m_mutex;
    std::string                    m_why;
};

std::shared_ptr<Route::Session> Account::session_for(const std::string& serial)
{
    CloudPrinter p;
    if (!find(serial, p))
        return nullptr;
    int token = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        token = ++m_tokens;
    }
    return std::make_shared<AccountSession>(shared_from_this(), p, token);
}

// ---- the app's account -------------------------------------------------------------------------------------

// One HTTPS request with the certificate checked, no redirect followed and nothing of this computer's own headers.
static HttpAnswer call_service(const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                               int connect_s, int whole_s, const std::function<bool()>& stop)
{
    HttpAnswer a;
    Http       http = method == "PUT" ? Http::put2(url) : method == "GET" ? Http::get(url) : Http::post(url);
    http.clear_headers();
    for (const auto& h : headers)
        http.header(h.first, h.second);
    http.tls_policy(Http::TlsPolicy::Verify).timeout_connect(connect_s).timeout_max(whole_s).follow_redirects(false).size_limit(LARGEST_ANSWER);
    if (method != "GET")
        http.set_post_body(body);
    if (stop)
        http.on_progress([&stop](Http::Progress, bool& cancel) { cancel = cancel || stop(); });
    http.on_header_callback([&a](std::string h) { a.headers = std::move(h); })
        .on_complete([&a](std::string b, unsigned s) {
            a.body   = std::move(b);
            a.status = s;
        })
        .on_error([&a](std::string b, std::string e, unsigned s) {
            a.body   = std::move(b);
            a.status = s;
            // curl's words name the host, so only its codes for a certificate that does not hold are looked at.
            const auto coded = [&e](const char* code) { return e.find(code) != std::string::npos; };
            a.error          = coded("[Error 60]") || coded("[Error 51]") || coded("[Error 83]") ? UNVERIFIED : "no answer";
        })
        .perform_sync();
    return a;
}

std::shared_ptr<Route::Storage> Account::storage(std::function<bool()> stop)
{
    if (ended())
        return nullptr;
    Upload upload = m_upload;
    if (!upload)
        upload = [](const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                    const std::function<bool()>& stop) { return call_service(method, url, headers, body, 15, method == "PUT" ? 900 : 60, stop); };
    return std::make_shared<Route::AccountStorage>(
        m_service.api(), m_service.token(),
        [upload, stop](const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body) {
            // The service is still told that an upload was given up: only the files themselves stop.
            const std::function<bool()> now = method == "PUT" ? stop : std::function<bool()>();
            return now && now() ? HttpAnswer() : upload(method, url, headers, body, now);
        });
}

static std::mutex               s_mutex;
static std::shared_ptr<Account> s_account;
static bool                     s_for_tests { false };

// A fake service for a hidden test copy (--mcp): a loopback address and the roots of its broker, with a token that is
// no one's. Everything else about such a copy refuses to leave this computer (AgentTestMode).
static bool test_service(std::string& api, std::string& roots)
{
    const char* url = boost::nowide::getenv("EDGE_SNAPMAKER_ACCOUNT_TEST");
    if (!AgentTestMode::enabled() || url == nullptr || !boost::starts_with(url, "http://127.0.0.1:") || !AgentTestMode::loopback_url(url))
        return false;
    api = url;
    if (const char* path = boost::nowide::getenv("EDGE_SNAPMAKER_ACCOUNT_TEST_CA")) {
        boost::nowide::ifstream in(path, std::ios::binary);
        roots.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return true;
}

// Lets go of the Device page's own connection, should Snapmaker's broker turn out to take only one per account.
static void release_device_page()
{
    auto       done = std::make_shared<std::promise<void>>();
    const auto told = done->get_future().share();
    wxGetApp().CallAfter([done]() {
        wxGetApp().sm_disconnect_current_machine(false);
        done->set_value();
    });
    told.wait_for(std::chrono::seconds(5));
}

// The service's address and the token of who is signed in; false when nobody is.
static bool sign_in_now(std::string& api, std::string& token, Options& options)
{
    if (AgentTestMode::enabled()) {
        token = "test-token";
        return test_service(api, options.test_roots);
    }
    auto* user = wxGetApp().sm_get_userinfo();
    if (user == nullptr || !user->is_user_login() || wxGetApp().app_config == nullptr)
        return false;
    token = user->get_user_token();
    api   = wxGetApp().app_config->get_country_code() == "CN" ? "https://api.snapmaker.cn/api" : "https://id.snapmaker.com/api";
    if (wxGetApp().app_config->get("u1_account_one_holder") == "1") {
        options.before_connect  = release_device_page;
        options.times.unused_ms = 5000;
    }
    return !token.empty();
}

std::shared_ptr<Account> current()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_for_tests)
            return s_account;
    }
    std::string              api, token;
    Options                  options;
    const bool               in = sign_in_now(api, token, options);
    std::shared_ptr<Account> old, now;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!in || !s_account || !s_account->same_sign_in(api, token)) {
            old = std::move(s_account);
            s_account.reset();
            if (in)
                s_account = std::make_shared<Account>(
                    Service(api, token, [](const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers,
                                           const std::string& body) { return call_service(method, url, headers, body, 8, 15, {}); }),
                    options);
        }
        now = s_account;
    }
    Secret::wipe(token);
    if (old)
        old->end();
    return now;
}

std::shared_ptr<Account> existing()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_account && !s_account->ended() ? s_account : nullptr;
}

std::vector<CloudPrinter> cached_printers()
{
    const std::shared_ptr<Account> account = existing();
    return account ? account->list().printers : std::vector<CloudPrinter>();
}

void follow_sign_in()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_account)
            return; // made when somebody wants it
    }
    current();
}

void forget()
{
    std::shared_ptr<Account> old;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        old = std::move(s_account);
        s_account.reset();
    }
    if (old)
        old->end();
}

void set_for_tests(std::shared_ptr<Account> account)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_for_tests = account != nullptr;
    s_account   = std::move(account);
}

} // namespace SnapmakerAccount
} // namespace GUI
} // namespace Slic3r
