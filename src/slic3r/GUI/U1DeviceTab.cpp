#include "U1DeviceTab.hpp"

#include "I18N.hpp"
#include "SnapmakerLan.hpp"
#include "U1AccountLink.hpp"
#include "U1LanLink.hpp"
#include "libslic3r/format.hpp"

#include <algorithm>

namespace Slic3r {
namespace GUI {
namespace U1DeviceTab {

const char* const NO_PRINTER = "sm:";

AccountState account_state(bool signed_in, bool signing_in, const SnapmakerAccount::Account::List& list)
{
    if (!signed_in)
        return signing_in ? AccountState::SigningIn : AccountState::Out;
    if (!list.asked)
        return AccountState::Reading;
    if (list.trouble.kind == SnapmakerAccount::Trouble::Ended)
        return AccountState::Ended;
    return list.trouble ? AccountState::Unreachable : AccountState::Ready;
}

// Why a printer of the account cannot be shown yet; "" when that is not the account's doing.
static std::string waiting_for(AccountState account)
{
    switch (account) {
    case AccountState::SigningIn: return _u8L("Signing in to the Snapmaker account...");
    case AccountState::Reading: return _u8L("Reading the printers of the Snapmaker account...");
    case AccountState::Ended: return _u8L("Login information expired. Please log in again.");
    case AccountState::Unreachable: return _u8L("Snapmaker's service could not be reached.");
    default: return {};
    }
}

Picker picker(const std::vector<U1Printers::Row>& rows, const std::string& stored, const std::string& shown, AccountState account)
{
    Picker                         out;
    std::vector<U1Printers::Row> named = rows;
    for (U1Printers::Row& r : named)
        if (r.ways & U1Printers::WAY_LAN)
            r.presence = U1Printers::Presence::Unknown; // the page itself says how it is now
    const std::vector<std::string> labels = U1Printers::labels(named);
    for (size_t i = 0; i < rows.size(); ++i) {
        const bool stale = account == AccountState::Unreachable && !(rows[i].ways & U1Printers::WAY_LAN);
        out.rows.push_back({ rows[i].id, labels[i] + (stale ? " \xC2\xB7 " + _u8L("not refreshed") : std::string()) });
    }
    const std::string waiting = waiting_for(account);
    const bool        held    = stored.size() > 3 && stored.compare(0, 3, "sm:") == 0 && U1Printers::find(rows, stored) == nullptr && !waiting.empty();
    if (held) {
        if (!rows.empty()) // alone there is nothing to choose, and the page says it
            out.rows.push_back({ stored, waiting });
        out.id = stored;
        return out;
    }
    for (const std::string& id : { stored, shown })
        if (out.id.empty() && !id.empty() && U1Printers::find(rows, id) != nullptr)
            out.id = id;
    if (out.id.empty() && !rows.empty())
        out.id = rows.front().id;
    return out;
}

json start_page(const std::string& id, AccountState account, const std::string& trouble)
{
    std::string text = waiting_for(account);
    if (id != NO_PRINTER && text.empty())
        return nullptr;
    json buttons = json::array();
    switch (account) {
    case AccountState::Out:
        text    = _u8L("There is no Snapmaker U1 here yet. Log in to the Snapmaker account it is bound to, or add it by its IP address.");
        buttons = json::array({ "login", "add", "theirs" });
        break;
    case AccountState::SigningIn:
    case AccountState::Reading: buttons = json::array({ "add" }); break;
    case AccountState::Ready:
        text    = _u8L("The Snapmaker account has no U1. Bind the printer to it, or add it by its IP address.");
        buttons = json::array({ "again", "add", "theirs" });
        break;
    case AccountState::Ended: buttons = json::array({ "login", "add" }); break;
    case AccountState::Unreachable:
        text    = trouble.empty() ? text : trouble;
        buttons = json::array({ "again", "add" });
        break;
    }
    return { { "text", text }, { "buttons", buttons } };
}

Button account_button(AccountState account, const std::string& user, const std::string& trouble)
{
    switch (account) {
    case AccountState::Out: return { _u8L("Snapmaker account"), _u8L("Nobody is logged in. Printers added by their IP address work without it.") };
    case AccountState::Ended: return { _u8L("Snapmaker account: log in again"), waiting_for(account) };
    case AccountState::Unreachable: return { _u8L("Snapmaker account"), trouble.empty() ? waiting_for(account) : trouble };
    case AccountState::SigningIn: return { _u8L("Snapmaker account"), waiting_for(account) };
    default: break;
    }
    const std::string tip = account == AccountState::Reading ? waiting_for(account) : _u8L("Logged in");
    return { _u8L("Snapmaker account"), user.empty() ? tip : tip + "\n" + user };
}

std::vector<Entry> account_menu(AccountState account, bool snapmakers_page)
{
    std::vector<Entry> out;
    const bool         in = account == AccountState::Reading || account == AccountState::Ready || account == AccountState::Unreachable;
    out.push_back(in ? Entry::Refresh : Entry::LogIn);
    out.push_back(snapmakers_page ? Entry::OpenOurs : Entry::OpenTheirs);
    if (in)
        out.push_back(Entry::LogOut);
    return out;
}

// ---- the way ------------------------------------------------------------------------------------------------------

void Ways::picked(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_chosen != id)
        m_chosen.clear();
}

void Ways::choose_account(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_chosen = id;
    m_looked = Clock::now();
}

bool Ways::chosen(const std::string& id) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return !id.empty() && m_chosen == id;
}

void Ways::look(const std::string& id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (id.empty() || m_chosen != id || Clock::now() - m_looked < m_look_again)
            return;
        m_looked = Clock::now();
    }
    SnapmakerLan::Device device;
    std::string          why;
    if (U1Printers::at_address(id, device)) {
        U1LanLink link(device);
        if (U1Page::identity(link, why, 2) != U1Page::Identity::Same)
            return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_chosen == id)
        m_chosen.clear();
}

Ways::Way Ways::of(const std::string& id, const std::shared_ptr<SnapmakerAccount::Account>& account) const
{
    Way                            way;
    SnapmakerLan::Device           device;
    SnapmakerAccount::CloudPrinter printer;
    const bool                     lan   = U1Printers::at_address(id, device);
    const bool                     there = id.size() > 3 && account && !account->ended() && account->find(id.substr(3), printer);
    if (lan && !(there && chosen(id))) {
        way.link    = std::make_shared<U1LanLink>(device);
        way.instead = there;
    } else if (there)
        if (const auto session = account->session_for(printer.serial))
            way.link = std::make_shared<U1AccountLink>(id, lan && !device.name.empty() ? device.name : printer.name, session);
    return way;
}

json serve(U1Page::Session& session, Ways& ways, const std::shared_ptr<SnapmakerAccount::Account>& account, const U1Page::Ask& ask, const json& start)
{
    const bool read = ask.call == "read";
    if (read)
        ways.look(ask.id);
    const Ways::Way way = ways.of(ask.id, account);
    if (read && !way.link && start.is_object())
        return { { "online", false }, { "name", "" }, { "way", "" }, { "said", "" }, { "error", "" }, { "caps", nullptr }, { "reading", nullptr }, { "start", start } };
    json result = session.call(way.link, ask.call, ask.args);
    if (read && !result.value("online", false))
        result["instead"] = way.instead;
    return result;
}

} // namespace U1DeviceTab
} // namespace GUI
} // namespace Slic3r
