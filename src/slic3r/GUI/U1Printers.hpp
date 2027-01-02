#ifndef slic3r_GUI_U1Printers_hpp_
#define slic3r_GUI_U1Printers_hpp_

#include "SnapmakerLan.hpp"
#include "filamentsync/FilamentData.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The Snapmaker U1 printers a plate can go to, one row per printer (its serial number), however many ways lead to it.
// A printer added by IP address and the same one in the signed-in Snapmaker account are one row.

namespace Slic3r {
namespace GUI {
namespace SnapmakerAccount { struct CloudPrinter; }
namespace U1Printers {

enum Way : unsigned {
    WAY_LAN     = 1, // added by its address: Row::lan
    WAY_ACCOUNT = 2, // bound to the signed-in Snapmaker account
};

enum class Presence { Unknown, Online, Offline };

struct Row
{
    std::string          id; // "sm:<serial>", as the picker and the Work List name it
    std::string          serial;
    std::string          name;
    unsigned             ways { 0 }; // of Way
    SnapmakerLan::Device lan;        // with WAY_LAN only
    Presence             presence { Presence::Unknown };
    std::string          account_serial; // with WAY_ACCOUNT: the serial as the account spells it, which its session wants
    bool                 account_online { false };
};

// One row per serial number, in the order given; the first one's name and address stay.
std::vector<Row> from_lan(const std::vector<SnapmakerLan::Device>& devices);
// The account's printers joined to the rows, a printer with an address keeping its name; the others follow as rows of their
// own, those that are online first. Again with a newer list: ways and rows the account no longer has go.
void             join_account(std::vector<Row>& rows, const std::vector<SnapmakerAccount::CloudPrinter>& printers);
// What its address said. A printer that is silent there but online in the account is not "offline".
void             set_lan_presence(Row& row, bool online);
// The printers added by address and those the signed-in account is known to have, with what was last heard of each; one of
// the account that was seen on this network has its address too. Asks neither a printer nor the account; any thread.
std::vector<Row> rows();
const Row*       find(const std::vector<Row>& rows, const std::string& id);

// "Workshop · LAN", "Workshop · LAN + Snapmaker account", "Garage · LAN · Offline". The serial number is named only for rows
// that share a name.
std::vector<std::string> labels(const std::vector<Row>& rows);

// The row a send starts on: the Device tab's pick, else the printer last sent to, else the first one online, else the first.
// -1 without rows. `by_presence` (optional): nobody chose it, so a later answer about who is online may move it.
int preselect(const std::vector<Row>& rows, const std::string& pick, const std::string& last_sent, bool* by_presence = nullptr);

// How a send reaches a printer. A printer with an address is sent to over the LAN and no other way while it answers
// there; when it does not, the answer is NotReachable, never the account by itself: that takes AccountUse::PersonChose, a
// person's click for this one send. Only a printer without an address goes through the account without being asked.
enum class AccountUse { No, PersonChose };
struct Route
{
    enum class Via { NotReachable, Lan, Account };
    Via                  via { Via::NotReachable };
    SnapmakerLan::Device lan; // Via::Lan only
};
// `lan_answers`: the printer with this very serial number just answered at its address.
Route route_for(const Row& row, bool lan_answers, AccountUse account = AccountUse::No);

// The printer's address on this network, whoever found it: added by hand, or seen there. A printer that has one is read and
// told there, whatever the account says of it.
bool at_address(const std::string& id, SnapmakerLan::Device& out);
// Rows of the account whose printer has such an address, turned into rows of the LAN. After every join_account(), or such
// a printer would be sent to through the account unasked.
void add_addresses(std::vector<Row>& rows);

// The printer the Device tab shows ("sm:<serial>"), whichever way leads to it; "" while it shows Snapmaker's page, whose
// own connection counts then. Said by the tab; before that, the printer added by address that was picked last. Any thread.
std::string device_pick();
void        set_device_pick(const std::string& id);
void        forget_device_pick(); // tests

// The printer picked on the Device tab, for a printer preset of `printer_model`: false for another model than a U1, and
// while the pick has no address here. What Sync, the nozzle sync and the Work List's "selected printer" follow.
bool picked_on_lan(const std::string& printer_model, SnapmakerLan::Device& out);
// The same for a printer the Snapmaker account alone leads to.
bool picked_on_account(const std::string& printer_model, Row& out);

// The [multiace] setting that holds the multiACE address a person typed: one per printer picked on the Device tab by its
// address ("host_<serial>"), and "host" for everything else.
std::string multiace_host_key();
// That address: `stored` reads the setting of a key. A printer only seen on the network had none of its own before, so
// what stands under "host" still counts for it, unless that is another U1's.
std::string multiace_typed(const std::function<std::string(const std::string& key)>& stored);

// Its toolheads as the filament sync dialog takes them (named as the Device page's own report is, SSWCP.cpp), an empty one
// as "NONE", and as the nozzle sync takes them: one size per toolhead, "" = not reported; empty when none is.
std::vector<FilamentData> machine_filaments(const std::vector<SnapmakerLan::Toolhead>& heads);
std::vector<std::string>  nozzle_diameters(const std::vector<SnapmakerLan::Toolhead>& heads);

// Which answer counts when a person goes from printer to printer faster than they answer: the last one asked for.
class Reading
{
public:
    int  begin() { m_pending = true; return ++m_ticket; }
    void cancel() { m_pending = false; ++m_ticket; }
    bool pending() const { return m_pending; }
    // True once, for the answer to the last begin().
    bool accept(int ticket)
    {
        if (!m_pending || ticket != m_ticket)
            return false;
        m_pending = false;
        return true;
    }

private:
    int  m_ticket { 0 };
    bool m_pending { false };
};

} // namespace U1Printers

// One send per printer at a time in this process: the send dialog, the Work List and the phone hub share it. Held from
// before the first byte until the printer prints or the send failed. A start nobody confirmed keeps it for another
// IN_DOUBT_S seconds: the printer may be about to print.
namespace U1SendGate {

constexpr int IN_DOUBT_S = 60;

class Hold
{
public:
    explicit Hold(std::string serial) : m_serial(std::move(serial)) {}
    ~Hold();
    Hold(const Hold&)            = delete;
    Hold& operator=(const Hold&) = delete;
    // Stay closed for IN_DOUBT_S seconds after this send has ended.
    void  linger() { m_linger = true; }

private:
    std::string m_serial;
    bool        m_linger { false };
};

// The printer's gate, or nothing while another send has it. Any thread. No serial number: nothing to guard.
std::unique_ptr<Hold> take(const std::string& serial);
bool                  held(const std::string& serial);

// For the tests: another clock ({} = the real one).
void set_clock(std::function<std::chrono::steady_clock::time_point()> now);

} // namespace U1SendGate
} // namespace GUI
} // namespace Slic3r

#endif
