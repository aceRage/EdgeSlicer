#include "U1Printers.hpp"

#include "I18N.hpp"
#include "GUI.hpp"
#include "SnapmakerAccount.hpp"
#include "../Utils/PrintHostDevices.hpp"
#include "FilamentColorUtils.hpp"
#include "libslic3r/NozzleSync.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include <algorithm>
#include <map>
#include <mutex>

namespace Slic3r {
namespace GUI {
namespace U1Printers {

std::vector<Row> from_lan(const std::vector<SnapmakerLan::Device>& devices)
{
    std::vector<Row> out;
    for (const SnapmakerLan::Device& d : devices) {
        if (d.id.empty() || std::any_of(out.begin(), out.end(), [&d](const Row& r) { return r.serial == d.id; }))
            continue;
        Row r;
        r.id     = "sm:" + d.id;
        r.serial = d.id;
        r.name   = d.name.empty() ? SnapmakerLan::address_of(d) : d.name;
        r.ways   = WAY_LAN;
        r.lan    = d;
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<Row> rows()
{
    std::vector<Row> out = from_lan(SnapmakerLan::by_ip_devices());
    for (Row& r : out) {
        SnapmakerLan::Status st;
        if (SnapmakerLan::cached_status(r.lan, st))
            set_lan_presence(r, st.online);
    }
    join_account(out, SnapmakerAccount::cached_printers());
    add_addresses(out);
    return out;
}

void set_lan_presence(Row& row, bool online)
{
    row.presence = online ? Presence::Online : (row.ways & WAY_ACCOUNT) && row.account_online ? Presence::Unknown : Presence::Offline;
}

void join_account(std::vector<Row>& rows, const std::vector<SnapmakerAccount::CloudPrinter>& printers)
{
    std::vector<Row> out, online, offline;
    const auto known = [&printers](const Row& r) {
        return std::find_if(printers.begin(), printers.end(), [&r](const auto& p) { return boost::iequals(p.serial, r.serial); });
    };
    for (Row r : rows) {
        if (!(r.ways & WAY_LAN))
            continue;
        const auto p     = known(r);
        const bool there = p != printers.end();
        r.ways           = there ? WAY_LAN | WAY_ACCOUNT : WAY_LAN;
        r.account_serial = there ? p->serial : std::string();
        r.account_online = there && p->online;
        if (r.presence == Presence::Offline)
            set_lan_presence(r, false);
        out.push_back(std::move(r));
    }
    for (const SnapmakerAccount::CloudPrinter& p : printers) {
        if (std::any_of(out.begin(), out.end(), [&p](const Row& r) { return boost::iequals(p.serial, r.serial); }))
            continue;
        Row r;
        r.id = "sm:" + p.serial;
        r.serial = r.account_serial = p.serial;
        r.name           = p.name;
        r.ways           = WAY_ACCOUNT;
        r.account_online = p.online;
        r.presence       = p.online ? Presence::Online : Presence::Offline;
        (p.online ? online : offline).push_back(std::move(r));
    }
    out.insert(out.end(), online.begin(), online.end());
    out.insert(out.end(), offline.begin(), offline.end());
    rows = std::move(out);
}

const Row* find(const std::vector<Row>& rows, const std::string& id)
{
    const auto it = std::find_if(rows.begin(), rows.end(), [&id](const Row& r) { return r.id == id; });
    return it == rows.end() ? nullptr : &*it;
}

std::vector<std::string> labels(const std::vector<Row>& rows)
{
    static const char* const DOT = " \xC2\xB7 ";
    std::vector<std::string> out;
    for (const Row& r : rows) {
        std::string l = r.name;
        if (std::count_if(rows.begin(), rows.end(), [&r](const Row& o) { return o.name == r.name; }) > 1)
            l += " (" + r.serial + ")";
        std::string ways;
        if (r.ways & WAY_LAN)
            ways = _u8L("LAN");
        if (r.ways & WAY_ACCOUNT)
            ways += (ways.empty() ? "" : " + ") + _u8L("Snapmaker account");
        if (!ways.empty())
            l += DOT + ways;
        if (r.presence == Presence::Offline)
            l += DOT + _u8L("Offline");
        out.push_back(std::move(l));
    }
    return out;
}

int preselect(const std::vector<Row>& rows, const std::string& pick, const std::string& last_sent, bool* by_presence)
{
    if (by_presence)
        *by_presence = false;
    for (const std::string& id : { pick, last_sent })
        if (const Row* r = id.empty() ? nullptr : find(rows, id))
            return int(r - rows.data());
    if (by_presence)
        *by_presence = !rows.empty();
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].presence == Presence::Online)
            return int(i);
    return rows.empty() ? -1 : 0;
}

Route route_for(const Row& row, bool lan_answers, AccountUse account)
{
    Route route;
    if ((row.ways & WAY_LAN) && lan_answers) {
        route.via = Route::Via::Lan;
        route.lan = row.lan;
    } else if ((row.ways & WAY_ACCOUNT) && (!(row.ways & WAY_LAN) || account == AccountUse::PersonChose))
        route.via = Route::Via::Account;
    return route;
}

bool at_address(const std::string& id, SnapmakerLan::Device& out)
{
    if (id.compare(0, 3, "sm:") != 0 || id.size() <= 3)
        return false;
    const std::string serial = id.substr(3);
    for (const std::vector<SnapmakerLan::Device>& list : { SnapmakerLan::by_ip_devices(), SnapmakerLan::devices() })
        for (const SnapmakerLan::Device& d : list)
            if (!d.ip.empty() && boost::iequals(d.id, serial)) { // the account spells a serial number its own way
                out = d;
                return true;
            }
    return false;
}

void add_addresses(std::vector<Row>& rows)
{
    for (Row& r : rows)
        if (!(r.ways & WAY_LAN) && at_address(r.id, r.lan)) {
            r.ways |= WAY_LAN;
            r.presence = Presence::Unknown;
            SnapmakerLan::Status st;
            if (SnapmakerLan::cached_status(r.lan, st))
                set_lan_presence(r, st.online);
        }
}

static std::mutex  s_pick_mutex;
static std::string s_pick;
static bool        s_pick_said { false };

std::string device_pick()
{
    {
        std::lock_guard<std::mutex> lock(s_pick_mutex);
        if (s_pick_said)
            return s_pick;
    }
    return SnapmakerLan::by_ip_pick();
}

void set_device_pick(const std::string& id)
{
    std::lock_guard<std::mutex> lock(s_pick_mutex);
    s_pick      = id;
    s_pick_said = true;
}

void forget_device_pick()
{
    std::lock_guard<std::mutex> lock(s_pick_mutex);
    s_pick.clear();
    s_pick_said = false;
}

bool picked_on_lan(const std::string& printer_model, SnapmakerLan::Device& out)
{
    return PrintHostDevices::is_snapmaker_u1_model(printer_model) && at_address(device_pick(), out);
}

bool picked_on_account(const std::string& printer_model, Row& out)
{
    if (!PrintHostDevices::is_snapmaker_u1_model(printer_model))
        return false;
    const std::vector<Row> all = rows();
    const Row*             row = find(all, device_pick());
    SnapmakerLan::Device   at;
    if (row == nullptr || row->ways != WAY_ACCOUNT || at_address(row->id, at))
        return false;
    out = *row;
    return true;
}

std::string multiace_host_key()
{
    SnapmakerLan::Device picked;
    return at_address(device_pick(), picked) ? "host_" + picked.id : std::string("host");
}

std::string multiace_typed(const std::function<std::string(const std::string& key)>& stored)
{
    const std::string    key   = multiace_host_key();
    const std::string    typed = stored(key);
    SnapmakerLan::Device picked, added;
    if (!typed.empty() || !at_address(device_pick(), picked) || SnapmakerLan::by_ip_find("sm:" + picked.id, added))
        return typed;
    const std::string before = stored("host");
    const std::string host   = SnapmakerLan::host_of(before);
    for (const std::vector<SnapmakerLan::Device>& list : { SnapmakerLan::by_ip_devices(), SnapmakerLan::devices() })
        for (const SnapmakerLan::Device& d : list)
            if (!d.ip.empty() && d.ip == host && !boost::iequals(d.id, picked.id))
                return {};
    return before;
}

std::vector<FilamentData> machine_filaments(const std::vector<SnapmakerLan::Toolhead>& heads)
{
    std::vector<FilamentData> out;
    for (const SnapmakerLan::Toolhead& h : heads) {
        FilamentData f;
        f.m_index = (unsigned) std::max(0, h.index);
        f.m_type  = h.loaded && !h.type.empty() ? h.type : std::string("NONE");
        if (!is_none_filament(f)) {
            f.m_vendor = h.vendor;
            f.m_name   = h.sub_type == "Support" ? h.vendor + " Support For " + h.type : h.vendor + " " + h.type;
            if (h.sub_type != "Support" && h.sub_type != "NONE" && !h.sub_type.empty())
                f.m_name += " " + h.sub_type;
            const std::string color = FilamentColorUtils::NormalizeHexColor(h.color, "#FFFFFF");
            f.m_color               = FilamentColor::FromColors({ color }, FilamentColorMode::Segment, color);
        }
        out.push_back(std::move(f));
    }
    return out;
}

std::vector<std::string> nozzle_diameters(const std::vector<SnapmakerLan::Toolhead>& heads)
{
    std::vector<std::string> out;
    bool                     any = false;
    for (const SnapmakerLan::Toolhead& h : heads) {
        out.push_back(h.nozzle > 0 ? NozzleSync::variant_name(h.nozzle) : std::string());
        any |= h.nozzle > 0;
    }
    return any ? out : std::vector<std::string>();
}

} // namespace U1Printers

namespace U1SendGate {

using Clock = std::chrono::steady_clock;

struct Slot
{
    bool              sending { false };
    Clock::time_point until {}; // closed until then, after a start nobody confirmed
};

static std::mutex                         s_mutex;
static std::map<std::string, Slot>        s_slots;
static std::function<Clock::time_point()> s_now;

static Clock::time_point now() { return s_now ? s_now() : Clock::now(); }

// One printer, however its serial number is spelled.
static std::string key_of(const std::string& serial) { return boost::to_upper_copy(serial); }

static bool closed(const std::string& serial)
{
    const auto it = s_slots.find(serial);
    return it != s_slots.end() && (it->second.sending || now() < it->second.until);
}

std::unique_ptr<Hold> take(const std::string& of)
{
    const std::string           serial = key_of(of);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!serial.empty()) {
        if (closed(serial))
            return nullptr;
        s_slots[serial] = { true, {} };
    }
    return std::make_unique<Hold>(serial);
}

bool held(const std::string& serial)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return closed(key_of(serial));
}

Hold::~Hold()
{
    if (m_serial.empty())
        return;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (m_linger)
        s_slots[m_serial] = { false, now() + std::chrono::seconds(IN_DOUBT_S) };
    else
        s_slots.erase(m_serial);
}

void set_clock(std::function<Clock::time_point()> clock)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_now = std::move(clock);
}

} // namespace U1SendGate
} // namespace GUI
} // namespace Slic3r
