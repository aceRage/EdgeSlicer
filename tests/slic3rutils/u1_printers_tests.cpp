// The U1 printers a plate can go to (U1Printers): one row per printer, what it is called in the list, the row a send
// starts on, and the way to it, which is never the account by itself. Addresses are 192.0.2.x (never asked).

#include <catch2/catch.hpp>

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/SnapmakerAccount.hpp"
#include "slic3r/GUI/U1Printers.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::U1Printers;
namespace fs = boost::filesystem;

namespace {

SnapmakerLan::Device device(const std::string& serial, const std::string& name, const std::string& ip)
{
    SnapmakerLan::Device d;
    d.id       = serial;
    d.name     = name;
    d.model    = "Snapmaker U1";
    d.ip       = ip;
    d.added_by = "manual";
    return d;
}

std::vector<Row> three()
{
    return from_lan({ device("FAKE0001", "Workshop", "192.0.2.1"), device("FAKE0002", "Garage", "192.0.2.2"), device("FAKE0003", "Office", "192.0.2.3") });
}

Row account_only()
{
    Row r;
    r.id     = "sm:FAKE0009";
    r.serial = "FAKE0009";
    r.name   = "Garage";
    r.ways   = WAY_ACCOUNT;
    return r;
}

SnapmakerLan::Toolhead head(int index, const std::string& vendor, const std::string& type, const std::string& sub_type, double nozzle, bool loaded = true)
{
    SnapmakerLan::Toolhead t;
    t.index    = index;
    t.vendor   = vendor;
    t.type     = type;
    t.sub_type = sub_type;
    t.color    = "#FF0000";
    t.loaded   = loaded;
    t.nozzle   = nozzle;
    return t;
}

} // namespace

TEST_CASE("U1 printers: one row per serial number", "[U1Printers]")
{
    const std::vector<Row> rows = from_lan({ device("FAKE0001", "Workshop", "192.0.2.1"), device("FAKE0001", "Again", "192.0.2.9"),
                                             device("", "No serial", "192.0.2.8"), device("FAKE0002", "", "192.0.2.2") });
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].id == "sm:FAKE0001");
    CHECK(rows[0].name == "Workshop");
    CHECK(rows[0].lan.ip == "192.0.2.1");
    CHECK(rows[0].ways == WAY_LAN);
    CHECK(rows[1].name.find("192.0.2.2") == 0); // a printer without a name is its address
    CHECK(find(rows, "sm:FAKE0002") == &rows[1]);
    CHECK(find(rows, "sm:FAKE0003") == nullptr);
}

TEST_CASE("U1 printers: name, ways and state", "[U1Printers]")
{
    std::vector<Row> rows = three();
    rows[1].ways |= WAY_ACCOUNT;
    rows[2].presence = Presence::Offline;
    rows.push_back(account_only());
    const std::vector<std::string> l = labels(rows);
    REQUIRE(l.size() == 4);
    CHECK(l[0] == "Workshop \xC2\xB7 LAN");
    CHECK(l[1] == "Garage (FAKE0002) \xC2\xB7 LAN + Snapmaker account"); // the serial only where two share a name
    CHECK(l[2] == "Office \xC2\xB7 LAN \xC2\xB7 Offline");
    CHECK(l[3] == "Garage (FAKE0009) \xC2\xB7 Snapmaker account");
}

TEST_CASE("U1 printers: the row a send starts on", "[U1Printers]")
{
    std::vector<Row> rows = three();
    bool             by_presence = true;
    CHECK(preselect(rows, "sm:FAKE0002", "sm:FAKE0003", &by_presence) == 1); // the Device tab's, online or not
    CHECK_FALSE(by_presence);
    CHECK(preselect(rows, "", "sm:FAKE0003", &by_presence) == 2);
    CHECK_FALSE(by_presence);
    CHECK(preselect(rows, "sm:GONE", "sm:GONE", &by_presence) == 0);
    CHECK(by_presence);
    rows[0].presence = Presence::Offline;
    rows[2].presence = Presence::Online;
    CHECK(preselect(rows, "", "") == 2);
    CHECK(preselect({}, "sm:FAKE0002", "", &by_presence) == -1);
    CHECK_FALSE(by_presence);
}

TEST_CASE("U1 printers: the account is never used by itself for a printer with an address", "[U1Printers]")
{
    using Via = Route::Via;
    Row both  = three()[0];
    both.ways |= WAY_ACCOUNT;

    const Route lan = route_for(both, true);
    CHECK(lan.via == Via::Lan);
    CHECK(lan.lan.ip == "192.0.2.1");
    CHECK(route_for(both, true, AccountUse::PersonChose).via == Via::Lan); // it answers: no reason to leave the network
    CHECK(route_for(both, false).via == Via::NotReachable);
    CHECK(route_for(both, false, AccountUse::PersonChose).via == Via::Account);

    const Row lan_only = three()[1];
    CHECK(route_for(lan_only, false).via == Via::NotReachable);
    CHECK(route_for(lan_only, false, AccountUse::PersonChose).via == Via::NotReachable);

    CHECK(route_for(account_only(), false).via == Via::Account);
    CHECK(route_for(account_only(), true).via == Via::Account);
}

TEST_CASE("U1 printers: only the answer of the printer picked last counts", "[U1Printers]")
{
    Reading   reading;
    const int first  = reading.begin();
    const int second = reading.begin(); // another printer was picked before the first one answered
    CHECK_FALSE(reading.accept(first));
    CHECK(reading.pending());
    CHECK(reading.accept(second));
    CHECK_FALSE(reading.pending());
    CHECK_FALSE(reading.accept(second)); // once

    const int third = reading.begin();
    reading.cancel(); // the Snapmaker account was picked
    CHECK_FALSE(reading.pending());
    CHECK_FALSE(reading.accept(third));
}

TEST_CASE("U1 printers: the pick is what Sync, the Work List and multiACE follow", "[U1Printers]")
{
    const std::string old = Slic3r::data_dir();
    const fs::path    dir = fs::temp_directory_path() / fs::unique_path("u1_printers_%%%%-%%%%");
    fs::create_directories(dir / "hub");
    Slic3r::set_data_dir(dir.string());
    const std::string file = (dir / "hub" / "snapmaker_lan.json").string();
    {
        boost::nowide::ofstream out(file);
        out << "{}";
    }
    SnapmakerLan::Device got;
    CHECK_FALSE(picked_on_lan("Snapmaker U1", got));
    CHECK(multiace_host_key() == "host");

    SnapmakerLan::by_ip_add(device("FAKE0001", "Workshop", "192.0.2.1"));
    SnapmakerLan::by_ip_add(device("FAKE0002", "Garage", "192.0.2.2"));
    CHECK(rows().size() == 2);
    SnapmakerLan::set_by_ip_pick("sm:FAKE0002");
    CHECK(picked_on_lan("Snapmaker U1", got));
    CHECK(got.id == "FAKE0002");
    CHECK_FALSE(picked_on_lan("Snapmaker J1", got));
    CHECK(multiace_host_key() == "host_FAKE0002");

    CHECK(SnapmakerLan::last_sent_to() == "");
    SnapmakerLan::set_last_sent_to("sm:FAKE0001");
    SnapmakerLan::set_last_sent_to("connect"); // not a printer with a serial number: kept out
    CHECK(SnapmakerLan::last_sent_to() == "sm:FAKE0001");

    SnapmakerLan::set_by_ip_pick("");
    CHECK_FALSE(picked_on_lan("Snapmaker U1", got));
    CHECK(multiace_host_key() == "host");

    Slic3r::set_data_dir(old);
    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("U1 printers: toolheads for the filament and the nozzle sync", "[U1Printers]")
{
    const std::vector<SnapmakerLan::Toolhead> heads = { head(0, "Snapmaker", "PLA", "SnapSpeed", 0.4), head(1, "Generic", "PETG", "NONE", 0.6),
                                                        head(2, "Snapmaker", "PLA", "Support", 0), head(3, "Generic", "PLA", "", 0.4, false) };
    const std::vector<FilamentData> f = machine_filaments(heads);
    REQUIRE(f.size() == 4);
    CHECK(f[0].m_name == "Snapmaker PLA SnapSpeed");
    CHECK(f[1].m_name == "Generic PETG");
    CHECK(f[1].m_index == 1);
    CHECK(f[2].m_name == "Snapmaker Support For PLA");
    CHECK_FALSE(is_none_filament(f[0]));
    CHECK(is_none_filament(f[3]));

    // The colours as the printer reports them, not the fallback.
    const auto reported = nlohmann::json::parse(R"({"print_task_config": {"filament_type": ["PLA", "PETG"],
        "filament_color_rgba": ["E03030FF", "3060D0FF"], "filament_exist": [true, true]}, "extruder": {}, "extruder1": {}})");
    const std::vector<FilamentData> coloured = machine_filaments(SnapmakerLan::toolheads_of(reported));
    REQUIRE(coloured.size() >= 2);
    CHECK(coloured[0].m_color.PrimaryColor() == "#E03030");
    CHECK(coloured[1].m_color.PrimaryColor() == "#3060D0");

    CHECK(nozzle_diameters(heads) == std::vector<std::string>{ "0.4", "0.6", "", "0.4" });
    CHECK(nozzle_diameters({ head(0, "", "PLA", "", 0) }).empty());
}

TEST_CASE("U1 send gate: one holder, and a minute after a start in doubt", "[U1Printers][U1SendGate]")
{
    const auto                              zero = std::chrono::steady_clock::now();
    std::atomic<int>                        s { 0 };
    U1SendGate::set_clock([&] { return zero + std::chrono::seconds(s.load()); });

    auto hold = U1SendGate::take("FAKE0201");
    REQUIRE(hold);
    CHECK(U1SendGate::held("FAKE0201"));
    CHECK_FALSE(U1SendGate::take("FAKE0201"));
    CHECK(U1SendGate::take("FAKE0202"));
    hold.reset();
    CHECK_FALSE(U1SendGate::held("FAKE0201"));

    hold = U1SendGate::take("FAKE0201");
    REQUIRE(hold);
    hold->linger();
    hold.reset();
    s = U1SendGate::IN_DOUBT_S - 1;
    CHECK_FALSE(U1SendGate::take("FAKE0201"));
    s = U1SendGate::IN_DOUBT_S;
    CHECK(U1SendGate::take("FAKE0201"));

    CHECK(U1SendGate::take("")); // nothing to guard
    CHECK_FALSE(U1SendGate::held(""));
    U1SendGate::set_clock({});

    std::atomic<int>                                       winners { 0 };
    std::vector<std::thread>                               threads;
    std::vector<std::unique_ptr<U1SendGate::Hold>>         holds(8);
    for (size_t i = 0; i < holds.size(); ++i)
        threads.emplace_back([&, i] {
            holds[i] = U1SendGate::take("FAKE0203");
            winners += holds[i] ? 1 : 0;
        });
    for (std::thread& t : threads)
        t.join();
    CHECK(winners.load() == 1);
}

TEST_CASE("U1 printers: the account's printers join the rows", "[U1Printers]")
{
    const auto cloud = [](const std::string& serial, const std::string& name, bool online) {
        SnapmakerAccount::CloudPrinter p;
        p.id     = "1" + serial;
        p.serial = serial;
        p.name   = name;
        p.online = online;
        return p;
    };
    std::vector<Row> rows = three();
    join_account(rows, { cloud("FAKE0009", "Cellar", false), cloud("fake0002", "Its other name", true), cloud("FAKE0008", "Barn", true) });
    REQUIRE(rows.size() == 5);
    CHECK(rows[0].ways == WAY_LAN);
    CHECK(rows[1].ways == (WAY_LAN | WAY_ACCOUNT));
    CHECK(rows[1].id == "sm:FAKE0002");          // one printer, one row, under the name and the id it had
    CHECK(rows[1].name == "Garage");
    CHECK(rows[1].account_serial == "fake0002"); // the account's own spelling for its session
    CHECK(rows[3].name == "Barn");               // online ones first
    CHECK(rows[3].ways == WAY_ACCOUNT);
    CHECK(rows[3].presence == Presence::Online);
    CHECK(rows[4].name == "Cellar");
    CHECK(rows[4].presence == Presence::Offline);

    // Silent at its address, but the account sees it.
    set_lan_presence(rows[1], false);
    CHECK(rows[1].presence == Presence::Unknown);
    set_lan_presence(rows[0], false);
    CHECK(rows[0].presence == Presence::Offline);
    CHECK(route_for(rows[1], false).via == Route::Via::NotReachable); // still never by itself
    CHECK(route_for(rows[1], false, AccountUse::PersonChose).via == Route::Via::Account);
    CHECK(route_for(rows[1], true, AccountUse::PersonChose).via == Route::Via::Lan);
    CHECK(route_for(rows[3], false).via == Route::Via::Account);

    // Signed out: the account's own rows go, and its way to the others.
    join_account(rows, {});
    REQUIRE(rows.size() == 3);
    CHECK(rows[1].ways == WAY_LAN);
    CHECK(rows[1].account_serial.empty());
}

TEST_CASE("U1 send gate: a serial number is one printer however it is spelled", "[U1Printers][U1SendGate]")
{
    const auto hold = U1SendGate::take("FAKE0abc");
    REQUIRE(hold);
    CHECK(U1SendGate::held("fake0ABC"));
    CHECK(U1SendGate::take("FAKE0ABC") == nullptr);
}
