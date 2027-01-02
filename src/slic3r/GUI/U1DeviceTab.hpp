#pragma once

// Which Snapmaker U1 the Device tab shows, and which way its page takes to it. No window here: PrinterWebView draws the
// picker and the account button, U1PageBridge passes the page's calls on.
//
// The way: a printer with an address is read and told over the local network and no other way. When it is silent there the
// page says so; the Snapmaker account takes its place only after a person's click, for that printer, until another one is
// picked or it answers at its address again. A printer without an address goes through the account.

#include "SnapmakerAccount.hpp"
#include "U1Page.hpp"
#include "U1Printers.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {
namespace GUI {
namespace U1DeviceTab {

using json = nlohmann::json;

enum class AccountState {
    Out,         // nobody is signed in
    SigningIn,   // the sign-in of the start is still on its way
    Reading,     // signed in, and its printers are not known yet
    Ready,
    Ended,       // the service does not take the sign-in any more
    Unreachable, // the service did not answer: what it said last still stands
};
AccountState account_state(bool signed_in, bool signing_in, const SnapmakerAccount::Account::List& list);

// The page's id while there is no printer to show.
extern const char* const NO_PRINTER;

struct Choice { std::string id, label; };
struct Picker
{
    std::vector<Choice> rows;
    std::string         id; // the row it is on; "" = there is none
};
// `stored`: what a person picked last. It is waited for while the account may still have it, rather than that the page goes
// to another printer by itself. `shown`: what the page is on; without a pick it stays there, whatever order the rows come in.
Picker picker(const std::vector<U1Printers::Row>& rows, const std::string& stored, const std::string& shown, AccountState account);

// What the page says instead of a printer: { text, buttons: ["login", "add", "again", "theirs"] }; null when `id` is a
// printer that is neither there nor waited for. `trouble`: what went wrong with the service.
json start_page(const std::string& id, AccountState account, const std::string& trouble);

// The account button, and the entries of its menu.
struct Button { std::string label, tip; };
Button account_button(AccountState account, const std::string& user, const std::string& trouble);
enum class Entry { LogIn, Refresh, OpenTheirs, OpenOurs, LogOut };
std::vector<Entry> account_menu(AccountState account, bool snapmakers_page);

// Whether the account's printers are asked for again when the tab is looked at, `age_s` seconds after the last time.
constexpr int LIST_KEEPS_S = 300;

class Ways
{
public:
    using Clock = std::chrono::steady_clock;
    explicit Ways(std::chrono::milliseconds look_again = std::chrono::seconds(15)) : m_look_again(look_again) {}

    // The Device tab is on this printer: a choice made for another one is over. Any thread, as all of these.
    void picked(const std::string& id);
    // A person wants this printer through the account although it has an address.
    void choose_account(const std::string& id);
    bool chosen(const std::string& id) const;
    // With such a choice, now and then: whether the printer is back at its address, which ends it. At most about 2 seconds.
    void look(const std::string& id);

    struct Way
    {
        std::shared_ptr<U1Page::Link> link;             // null: none
        bool                          instead { false }; // by its address, and the account has it too
    };
    Way of(const std::string& id, const std::shared_ptr<SnapmakerAccount::Account>& account) const;

private:
    const std::chrono::milliseconds m_look_again;
    mutable std::mutex              m_mutex;
    std::string                     m_chosen;
    Clock::time_point               m_looked {};
};

// A call of the page, over the one way the printer has now: looked up once, so that the question who the printer is and the
// command after it cannot part. `start`: start_page()'s. Throws U1Page::Refusal.
json serve(U1Page::Session& session, Ways& ways, const std::shared_ptr<SnapmakerAccount::Account>& account, const U1Page::Ask& ask, const json& start);

} // namespace U1DeviceTab
} // namespace GUI
} // namespace Slic3r
