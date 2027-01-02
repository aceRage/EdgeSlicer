#include "U1AccountRows.hpp"

#include "RemoteHub.hpp" // hub_dir
#include "SkipObjects.hpp"
#include "U1Printers.hpp"
#include "../Utils/PrintersMonitor.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <ctime>

namespace Slic3r {
namespace GUI {
namespace U1AccountRows {

using json = nlohmann::json;
using SnapmakerAccount::Account;
using SnapmakerAccount::CloudPrinter;

static bool has_address(const std::string& serial)
{
    SnapmakerLan::Device device;
    return U1Printers::at_address("sm:" + serial, device);
}

// ---- reading -------------------------------------------------------------------------------------------------------

Board::Board(std::function<Clock::time_point()> now) : m_now(now ? std::move(now) : []() { return Clock::now(); }) {}

Board::~Board()
{
    if (m_thread.joinable())
        m_thread.join();
}

std::string Board::key_of(const std::string& serial) { return boost::to_upper_copy(serial); }

bool Board::due(const Seen& seen, bool online, Ask what) const
{
    const Clock::time_point now   = m_now();
    const auto              since = [&now](Clock::time_point then) { return std::chrono::duration_cast<std::chrono::seconds>(now - then).count(); };
    if (what == Ask::Look)
        return !seen.was_asked || since(seen.asked) >= (seen.silent > 1 || (!online && !seen.state.answered) ? QUIET_S : LOOK_S);
    if (what == Ask::Follow) {
        // A printer that has been silent for long is not followed for ever.
        const bool runs = now < seen.expected || (seen.state.answered && seen.state.st.printing() && since(seen.read) < 30 * 60);
        return runs && (!seen.was_asked || since(seen.asked) >= FOLLOW_S);
    }
    return false;
}

void Board::ask(const std::shared_ptr<Account>& account, Ask what)
{
    const bool over = !account || account->ended();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (over || (m_account && m_account != account)) {
            m_seen.clear();
            m_said = false;
        }
        m_account = over ? nullptr : account;
    }
    if (over || what == Ask::Nothing)
        return;
    read_starts();
    std::vector<CloudPrinter> listed;
    for (const CloudPrinter& p : account->list().printers)
        if (!has_address(p.serial))
            listed.push_back(p);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_reading)
        return;
    const bool list = what == Ask::Look && account->claim_refresh(std::chrono::seconds(LIST_S));
    if (!list && std::none_of(listed.begin(), listed.end(), [&](const CloudPrinter& p) { return due(m_seen[key_of(p.serial)], p.online, what); }))
        return;
    if (m_thread.joinable())
        m_thread.join(); // it has let go of the mutex for the last time
    m_reading = true;
    m_thread  = std::thread([this, account, what, list]() {
        try {
            read(account, what, list);
        } catch (const std::exception&) {
            BOOST_LOG_TRIVIAL(error) << "U1AccountRows: reading the account's printers failed";
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_reading = false;
        m_done.notify_all();
    });
}

void Board::wait(int ms)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_done.wait_for(lock, std::chrono::milliseconds(std::max(0, ms)), [this]() { return !m_reading; });
}

void Board::read(const std::shared_ptr<Account>& account, Ask what, bool list)
{
    if (list)
        account->refresh();
    // The Device page's own connection would be let go for this: then only what is asked for by hand goes through the account.
    if (account->one_holder() && !account->connected())
        return;
    for (const CloudPrinter& p : account->list().printers) {
        if (account->ended())
            return;
        if (has_address(p.serial))
            continue;
        const std::string key = key_of(p.serial);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            Seen&                       seen = m_seen[key];
            if (m_account != account || !due(seen, p.online, what))
                continue;
            seen.was_asked = true;
            seen.asked     = m_now();
        }
        const auto session = account->session_for(p.serial);
        if (!session)
            continue;
        const SnapmakerCloudRoute::State got = SnapmakerCloudRoute::read_state(*session, session->serial(), 6000);
        std::lock_guard<std::mutex>      lock(m_mutex);
        if (m_account != account)
            return;
        Seen& seen = m_seen[key];
        if (!got.answered) {
            ++seen.silent;
            continue;
        }
        seen.silent = 0;
        seen.state  = got;
        seen.read   = m_now();
        if (got.st.printing())
            seen.expected = {};
        if (!m_said)
            BOOST_LOG_TRIVIAL(info) << "U1AccountRows: first reading for the hub through the Snapmaker account";
        m_said = true;
    }
}

Printer Board::describe(const CloudPrinter& p) const
{
    Printer out;
    out.id     = "sm:" + p.serial;
    out.serial = p.serial;
    out.name   = p.name.empty() ? "Snapmaker U1" : p.name;
    out.model  = p.model.empty() ? "Snapmaker U1" : p.model;
    out.online = p.online;
    const auto it = m_seen.find(key_of(p.serial));
    if (it == m_seen.end())
        return out;
    const Seen& seen = it->second;
    out.answered     = seen.state.answered;
    if (out.answered) {
        out.at    = seen.state.at;
        out.age_s = std::max<long long>(0, std::chrono::duration_cast<std::chrono::seconds>(m_now() - seen.read).count());
        out.st    = seen.state.st;
        out.heads = seen.state.heads;
        // It answered last: whatever the account's list said minutes before that.
        out.online = true;
    }
    if (seen.silent > 1)
        out.online = false;
    out.st.online = out.online;
    return out;
}

std::vector<Printer> Board::printers() const
{
    std::shared_ptr<Account> account;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        account = m_account;
    }
    std::vector<Printer> out;
    if (!account || account->ended())
        return out;
    for (const CloudPrinter& p : account->list().printers)
        if (!has_address(p.serial)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            out.push_back(describe(p));
        }
    return out;
}

bool Board::find(const std::string& id, Printer& out) const
{
    for (Printer& p : printers())
        if (boost::iequals(p.id, id)) {
            out = std::move(p);
            return true;
        }
    return false;
}

static std::string starts_path() { return RemoteHub::hub_dir() + "/u1_account_started.json"; }

void Board::expect(const std::string& serial, long long at)
{
    Seen& seen = m_seen[key_of(serial)];
    if (at <= seen.start)
        return;
    seen.start     = at;
    seen.expected  = m_now() + std::chrono::seconds(START_S - std::max<long long>(0, (long long) std::time(nullptr) - at));
    seen.was_asked = false;
}

void Board::started(const std::string& serial)
{
    const long long now = (long long) std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        expect(serial, now);
    }
    json kept = json::object();
    const json before = PrintersMonitor::load_store_file(starts_path());
    if (before.is_object())
        for (const auto& e : before.items())
            if (e.value().is_number_integer() && now - e.value().get<long long>() < START_S)
                kept[e.key()] = e.value();
    kept[key_of(serial)] = now;
    PrintersMonitor::save_store_file(starts_path(), kept);
}

void Board::read_starts()
{
    const json      starts = PrintersMonitor::load_store_file(starts_path());
    const long long now    = (long long) std::time(nullptr);
    if (!starts.is_object())
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& e : starts.items())
        if (e.value().is_number_integer() && now - e.value().get<long long>() < START_S)
            expect(e.key(), e.value().get<long long>());
}

void Board::told(const std::string& serial)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto                  it = m_seen.find(key_of(serial));
    if (it != m_seen.end())
        it->second.was_asked = false;
}

Board& board()
{
    static Board* const one = new Board; // never destroyed: a question may still be on its way when the app ends
    return *one;
}

// ---- the rows ------------------------------------------------------------------------------------------------------

std::vector<json> rows(const std::vector<Printer>& printers)
{
    std::vector<json> out;
    for (const Printer& p : printers) {
        json row;
        row["id"]         = p.id;
        row["kind"]       = "snapmaker";
        row["name"]       = p.name;
        row["model"]      = p.model;
        row["via"]        = "cloud";
        row["route"]      = "cloud"; // the Work List: a person's start only, and the sheet says where the file goes
        row["online"]     = p.online;
        row["can_upload"] = false; // the phone sends over the LAN only
        row["can_print"]  = false;
        row["watched"]    = p.online && p.fresh(FRESH_S);
        row["status_at"]  = p.answered ? p.at : 0LL;
        // What the hub makes age_s and `stale` of; -1 = not known.
        row["report_age_s"] = p.fresh(FRESH_S) ? p.age_s : -1LL;
        if (p.answered) {
            SnapmakerLan::status_fields(row, p.st);
            row["toolheads"] = SnapmakerLan::toolheads_json(p.heads);
        } else {
            row["status"] = row["print_status"] = "";
            row["printing"] = row["can_pause"] = row["can_resume"] = row["can_stop"] = false;
            row["print_error"] = nullptr;
        }
        row["skip_objects"] = p.online ? SkipObjects::unavailable_json("unsupported", SkipObjects::Msg::NOT_ON_LAN) :
                                         SkipObjects::unavailable_json("offline", SkipObjects::Msg::OFFLINE);
        out.push_back(std::move(row));
    }
    return out;
}

static std::string text_of(const json& row, const char* key)
{
    return row.is_object() && row.contains(key) && row[key].is_string() ? row[key].get<std::string>() : std::string();
}

void add_rows(json& printers, const std::vector<json>& rows)
{
    if (!printers.is_array() || rows.empty())
        return;
    const auto same = [](const json& connect, const json& row) {
        const std::string lan_id = text_of(connect, "lan_id");
        return text_of(connect, "id") == "connect" && !lan_id.empty() && boost::iequals(lan_id, text_of(row, "id"));
    };
    json kept = json::array();
    for (json& p : printers)
        if (text_of(p, "via") != "cloud" || std::none_of(rows.begin(), rows.end(), [&](const json& r) { return same(p, r); }))
            kept.push_back(std::move(p));
    for (const json& r : rows)
        // The Device tab may be connected to one of them over the LAN before its address is in the list.
        if (std::none_of(kept.begin(), kept.end(), [&](const json& p) { return same(p, r) || boost::iequals(text_of(p, "id"), text_of(r, "id")); }))
            kept.push_back(r);
    printers = std::move(kept);
}

void fold_connect(json& printers)
{
    if (!printers.is_array())
        return;
    json kept = json::array();
    json connect;
    for (json& p : printers)
        if (connect.is_null() && text_of(p, "id") == "connect" && text_of(p, "via") == "cloud" && !text_of(p, "lan_id").empty())
            connect = std::move(p);
        else
            kept.push_back(std::move(p));
    if (!connect.is_null()) {
        const auto card = std::find_if(kept.begin(), kept.end(), [&connect](const json& p) {
            return text_of(p, "kind") == "snapmaker" && boost::iequals(text_of(p, "id"), text_of(connect, "lan_id"));
        });
        if (card != kept.end())
            (*card)["cloud_connect"] = std::move(connect);
        else
            kept.push_back(std::move(connect));
    }
    printers = std::move(kept);
}

std::string tell(U1Page::Link& link, const std::string& name, const std::string& method)
{
    using Kind             = U1Page::Answer::Kind;
    const U1Page::Answer a = link.request(method, json::object(), 30);
    switch (a.kind) {
    case Kind::Ok: return {};
    case Kind::Silent: return name + " did not confirm the command: " + a.error + " Look at the printer before you try again.";
    case Kind::Unsent: return "nothing was sent to " + name + ": " + a.error;
    default: return name + " refused the command: " + a.error;
    }
}

bool only_account(const std::string& id, CloudPrinter* out)
{
    if (id.compare(0, 3, "sm:") != 0 || id.size() <= 3)
        return false;
    for (const CloudPrinter& p : SnapmakerAccount::cached_printers())
        if (boost::iequals(p.serial, id.substr(3)) && !has_address(p.serial)) {
            if (out != nullptr)
                *out = p;
            return true;
        }
    return false;
}

std::string needs_lan(const std::string& id)
{
    CloudPrinter p;
    if (!only_account(id, &p))
        return {};
    return (p.name.empty() ? std::string("This printer") : p.name) + " is reached through the Snapmaker account; this needs the printer's address on your network";
}

// ---- one window of several -----------------------------------------------------------------------------------------

void Reader::begin(const std::vector<long>& open)
{
    if (std::find(open.begin(), open.end(), m_pid) == open.end())
        m_pid = 0;
}

const char* Reader::word(long pid, bool dispatcher, bool look, bool follow) const
{
    if (dispatcher || (m_pid != 0 && m_pid != pid))
        return "off";
    return look ? "look" : follow ? "follow" : "known";
}

void Reader::said(long pid, bool signed_in)
{
    if (signed_in)
        m_pid = pid;
    else if (m_pid == pid)
        m_pid = 0;
}

Want want_of(const std::string& word, bool watching)
{
    if (word == "off")
        return { false, Ask::Nothing };
    if (word == "look")
        return { true, Ask::Look };
    if (word == "follow")
        return { true, Ask::Follow };
    return { true, word.empty() && watching ? Ask::Look : Ask::Nothing };
}

} // namespace U1AccountRows
} // namespace GUI
} // namespace Slic3r
