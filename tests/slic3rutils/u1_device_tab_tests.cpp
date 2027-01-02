// Which U1 the Device tab shows and which way its page takes to it (U1DeviceTab, U1AccountLink): the network only for a
// printer with an address, the Snapmaker account for the others or after a person's click. With a printer on 127.0.0.1
// (fake_u1_server.hpp) and an account with a broker of its own (fake_snapmaker_account.hpp). Nothing here reaches Snapmaker.

#include <catch2/catch.hpp>

#include "fake_snapmaker_account.hpp"
#include "fake_u1_server.hpp"

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/U1AccountLink.hpp"
#include "slic3r/GUI/U1DeviceTab.hpp"
#include "slic3r/GUI/U1PageBridge.hpp"

#include <boost/filesystem.hpp>

#include <map>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::U1DeviceTab;
using Catch::Matchers::Contains;
namespace SA = Slic3r::GUI::SnapmakerAccount;
namespace fs = boost::filesystem;

namespace {

// The printer lists in a data folder of the test's own.
struct Lists
{
    std::string old { Slic3r::data_dir() };
    fs::path    dir { fs::temp_directory_path() / fs::unique_path("u1_tab_%%%%-%%%%") };
    Lists()
    {
        fs::create_directories(dir / "hub");
        Slic3r::set_data_dir(dir.string());
        U1Printers::forget_device_pick();
    }
    ~Lists()
    {
        U1Printers::forget_device_pick();
        SA::set_for_tests(nullptr);
        Slic3r::set_data_dir(old);
        boost::system::error_code ec;
        fs::remove_all(dir, ec);
    }
    static void add(const std::string& serial, int port, const std::string& name = "Workshop U1")
    {
        SnapmakerLan::Device d;
        d.id    = serial;
        d.name  = name;
        d.model = "Snapmaker U1";
        d.ip    = "127.0.0.1";
        d.port  = port;
        SnapmakerLan::remember(d, "manual");
    }
};

int port_of_nobody()
{
    FakeU1Server gone;
    return gone.port();
}

U1Printers::Row row(const std::string& serial, const std::string& name, int ways, U1Printers::Presence presence = U1Printers::Presence::Unknown)
{
    U1Printers::Row r;
    r.id       = "sm:" + serial;
    r.serial   = serial;
    r.name     = name;
    r.ways     = ways;
    r.presence = presence;
    return r;
}

U1Page::Ask ask(const std::string& id, const std::string& call, json args = json::object())
{
    U1Page::Ask a;
    a.n    = "1";
    a.id   = id;
    a.call = call;
    a.args = std::move(args);
    return a;
}

std::string refusal_of(const std::function<void()>& f)
{
    try {
        f();
    } catch (const U1Page::Refusal& e) {
        return e.what();
    }
    return {};
}

} // namespace

TEST_CASE("U1 Device tab: what the sign-in is", "[U1DeviceTab]")
{
    SA::Account::List list;
    CHECK(account_state(false, false, list) == AccountState::Out);
    CHECK(account_state(false, true, list) == AccountState::SigningIn);
    CHECK(account_state(true, false, list) == AccountState::Reading);
    list.asked = true;
    CHECK(account_state(true, false, list) == AccountState::Ready);
    list.trouble.kind = SA::Trouble::Ended;
    CHECK(account_state(true, false, list) == AccountState::Ended);
    for (const auto kind : { SA::Trouble::Unreachable, SA::Trouble::Untrusted, SA::Trouble::Said }) {
        list.trouble.kind = kind;
        CHECK(account_state(true, false, list) == AccountState::Unreachable);
    }
}

TEST_CASE("U1 Device tab: the picker", "[U1DeviceTab]")
{
    using U1Printers::WAY_ACCOUNT;
    using U1Printers::WAY_LAN;
    const std::vector<U1Printers::Row> rows = { row("FAKE0001", "Workshop", WAY_LAN, U1Printers::Presence::Offline),
                                                row("FAKE0002", "Garage", WAY_ACCOUNT, U1Printers::Presence::Online) };
    SECTION("one row per printer, on the one picked")
    {
        const Picker p = picker(rows, "sm:FAKE0002", "", AccountState::Ready);
        REQUIRE(p.rows.size() == 2);
        CHECK(p.id == "sm:FAKE0002");
        CHECK(p.rows[0].id == "sm:FAKE0001");
        CHECK_THAT(p.rows[0].label, Contains("LAN"));
        CHECK_THAT(p.rows[0].label, !Contains("Offline")); // the page reads it: its word is newer
        CHECK_THAT(p.rows[1].label, Contains("Snapmaker account"));
    }
    SECTION("nobody picked: the first, and then the one shown, whatever order they come in")
    {
        CHECK(picker(rows, "", "", AccountState::Ready).id == "sm:FAKE0001");
        CHECK(picker({ rows[1], rows[0] }, "", "sm:FAKE0001", AccountState::Ready).id == "sm:FAKE0001");
        CHECK(picker(rows, "", "sm:FAKE0009", AccountState::Ready).id == "sm:FAKE0001");
    }
    SECTION("one of the account is waited for, and no other printer takes its place meanwhile")
    {
        for (const auto state : { AccountState::SigningIn, AccountState::Reading, AccountState::Ended, AccountState::Unreachable }) {
            const Picker p = picker({ rows[0] }, "sm:FAKE0002", "sm:FAKE0001", state);
            CHECK(p.id == "sm:FAKE0002");
            REQUIRE(p.rows.size() == 2);
            CHECK(p.rows[1].id == "sm:FAKE0002");
            // With nothing else to choose there is no list, and it is still the one waited for.
            const Picker alone = picker({}, "sm:FAKE0002", "", state);
            CHECK(alone.rows.empty());
            CHECK(alone.id == "sm:FAKE0002");
        }
        // The version before had a row for the account itself, and no pick for it.
        for (const char* old : { "", "account" })
            CHECK(picker({ rows[0] }, old, "", AccountState::SigningIn).id == "sm:FAKE0001");
        // The account has answered, or nobody is signed in: it is not there.
        for (const auto state : { AccountState::Out, AccountState::Ready })
            CHECK(picker({ rows[0] }, "sm:FAKE0002", "", state).id == "sm:FAKE0001");
    }
    SECTION("the service did not answer: what it said last is marked")
    {
        const Picker p = picker(rows, "", "", AccountState::Unreachable);
        CHECK_THAT(p.rows[0].label, !Contains("not refreshed"));
        CHECK_THAT(p.rows[1].label, Contains("not refreshed"));
    }
    CHECK(picker({}, "", "", AccountState::Out).id.empty());
}

TEST_CASE("U1 Device tab: the page without a printer, the button and its menu", "[U1DeviceTab]")
{
    const auto buttons = [](AccountState state) { return start_page(NO_PRINTER, state, "")["buttons"].get<std::vector<std::string>>(); };
    CHECK(buttons(AccountState::Out) == std::vector<std::string> { "login", "add", "theirs" });
    CHECK(buttons(AccountState::SigningIn) == std::vector<std::string> { "add" });
    CHECK(buttons(AccountState::Ready) == std::vector<std::string> { "again", "add", "theirs" });
    CHECK(buttons(AccountState::Ended) == std::vector<std::string> { "login", "add" });
    CHECK(buttons(AccountState::Unreachable) == std::vector<std::string> { "again", "add" });
    CHECK(start_page(NO_PRINTER, AccountState::Unreachable, "why")["text"] == "why");
    // A printer that is gone is said as such, unless the account may still have it.
    CHECK(start_page("sm:FAKE0001", AccountState::Ready, "").is_null());
    CHECK(start_page("sm:FAKE0001", AccountState::Out, "").is_null());
    CHECK_THAT(start_page("sm:FAKE0001", AccountState::Ended, "")["text"].get<std::string>(), Contains("expired"));

    CHECK(account_menu(AccountState::Out, false) == std::vector<Entry> { Entry::LogIn, Entry::OpenTheirs });
    CHECK(account_menu(AccountState::Ready, false) == std::vector<Entry> { Entry::Refresh, Entry::OpenTheirs, Entry::LogOut });
    CHECK(account_menu(AccountState::Ready, true) == std::vector<Entry> { Entry::Refresh, Entry::OpenOurs, Entry::LogOut });
    CHECK(account_menu(AccountState::Ended, false)[0] == Entry::LogIn);
    CHECK_THAT(account_button(AccountState::Ready, "someone", "").tip, Contains("someone"));
    CHECK_THAT(account_button(AccountState::Ended, "someone", "").label, Contains("log in again"));
}

TEST_CASE("U1 Device tab: a printer that only the account leads to", "[U1DeviceTab]")
{
    Lists       lists;
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    U1Page::Session session;
    Ways            ways;
    const auto      call = [&](const std::string& what, json args = json::object()) { return serve(session, ways, account, ask("sm:FAKE0001", what, std::move(args)), nullptr); };

    const json read = call("read");
    REQUIRE(read["online"] == true);
    CHECK(read["name"] == "Garage");
    CHECK(read["way"] == "account");
    CHECK(read["caps"]["network"] == false);
    CHECK(read["reading"]["heaters"].size() == 4); // the fake one says nothing about its bed
    CHECK_THAT(refusal_of([&] { call("files"); }), Contains("on your network"));
    CHECK(fake.broker->count("FAKE0001 server.files.list") == 0);

    SECTION("a command is asked about first, and goes out once")
    {
        fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.state = "printing"; });
        call("command", { { "action", "pause" } });
        CHECK(fake.broker->count("FAKE0001 printer.print.pause") == 0);
        call("command", { { "action", "pause" }, { "confirmed", true } });
        CHECK(fake.broker->count("FAKE0001 printer.print.pause") == 1);
    }
    SECTION("no answer is not known, and never sent again")
    {
        fake.broker->break_on("printer.print.pause");
        fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.state = "printing"; });
        CHECK_THAT(refusal_of([&] { call("command", { { "action", "pause" }, { "confirmed", true } }); }), Contains("may still run"));
        call("read", { { "refresh", true } });
        CHECK(fake.broker->count("FAKE0001 printer.print.pause") == 1);
    }
    SECTION("what the printer does not know, and what is not for this way")
    {
        const Ways::Way way = ways.of("sm:FAKE0001", account);
        REQUIRE(way.link);
        CHECK_FALSE(way.link->on_network());
        CHECK(way.link->address().empty());
        CHECK(way.link->key() != way.link->id());
        CHECK(way.link->request("server.files.delete_file", json::object(), 1).kind == U1Page::Answer::Kind::NoMethod);
        CHECK(fake.broker->count("FAKE0001 server.files.delete_file") == 0);
        fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.unknown = { "printer.info" }; p.refuses = { "printer.print.resume" }; });
        CHECK(way.link->request("printer.info", json::object(), 1).kind == U1Page::Answer::Kind::NoMethod);
        const U1Page::Answer no = way.link->request("printer.print.resume", json::object(), 1);
        CHECK(no.kind == U1Page::Answer::Kind::Refused);
        CHECK(no.error == "refused");
        std::string error;
        CHECK(way.link->picture("server/files/gcodes/a.png", error).empty());
        CHECK_FALSE(error.empty());
    }
    SECTION("signed out: a way held since before sends nothing, and the page says why")
    {
        const auto link  = ways.of("sm:FAKE0001", account).link;
        const auto asked = fake.broker->asked().size();
        account->end();
        CHECK(link->request("printer.print.cancel", json::object(), 1).kind == U1Page::Answer::Kind::Unsent);
        CHECK(fake.broker->asked().size() == asked);
        CHECK_FALSE(ways.of("sm:FAKE0001", account).link);
        const json start = start_page("sm:FAKE0001", AccountState::Ended, "");
        const json now   = serve(session, ways, account, ask("sm:FAKE0001", "read"), start);
        CHECK(now["online"] == false);
        CHECK(now["start"] == start);
        CHECK_FALSE(refusal_of([&] { call("command", { { "action", "pause" }, { "confirmed", true } }); }).empty());
        CHECK(fake.broker->asked().size() == asked);
    }
    SECTION("nobody signed in, or another account")
    {
        CHECK_FALSE(ways.of("sm:FAKE0001", nullptr).link);
        CHECK_FALSE(ways.of("sm:FAKE0009", account).link);
        CHECK_FALSE(ways.of(NO_PRINTER, account).link);
    }
}

TEST_CASE("U1 Device tab: a printer with an address never goes through the account by itself", "[U1DeviceTab]")
{
    Lists       lists;
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    U1Page::Session session;
    Ways            ways { std::chrono::milliseconds(0) };
    const auto      read = [&] { return serve(session, ways, account, ask("sm:FAKE0001", "read"), nullptr); };

    SECTION("it answers there")
    {
        FakeU1Server server;
        Lists::add("FAKE0001", server.port());
        const json r = read();
        CHECK(r["online"] == true);
        CHECK(r["way"] == "lan");
        CHECK(r["caps"]["network"] == true);
        CHECK(fake.broker->asked().empty());
    }
    SECTION("it is silent there: said, and the account is only offered")
    {
        Lists::add("FAKE0001", port_of_nobody());
        const json silent = read();
        CHECK(silent["online"] == false);
        CHECK(silent["way"] == "lan");
        CHECK(silent["instead"] == true);
        CHECK(fake.broker->connections() == 0);
    }
    SECTION("back at its address: the network again")
    {
        ways.choose_account("sm:FAKE0001");
        FakeU1Server server;
        Lists::add("FAKE0001", server.port());
        CHECK(read()["way"] == "lan");
        CHECK_FALSE(ways.chosen("sm:FAKE0001"));
    }
    SECTION("another printer at its address does not count")
    {
        FakeU1Server::Setup other;
        other.serial = "FAKE0005";
        FakeU1Server server(other);
        Lists::add("FAKE0001", server.port());
        CHECK(read()["online"] == false);
        ways.choose_account("sm:FAKE0001");
        CHECK(read()["way"] == "account");
        CHECK(server.actions().empty());
    }
}

// Each look at a port with nobody behind it takes Windows 2 s.
TEST_CASE("U1 Device tab: a silent printer goes through the account once a person says so", "[U1DeviceTab][slow]")
{
    Lists       lists;
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    U1Page::Session session;
    Ways            ways { std::chrono::milliseconds(0) };
    const auto      read = [&] { return serve(session, ways, account, ask("sm:FAKE0001", "read"), nullptr); };

    SECTION("for this printer, until another is picked")
    {
        Lists::add("FAKE0001", port_of_nobody());
        CHECK_FALSE(refusal_of([&] { serve(session, ways, account, ask("sm:FAKE0001", "command", { { "action", "home" }, { "confirmed", true } }), nullptr); }).empty());
        CHECK(fake.broker->connections() == 0);
        ways.choose_account("sm:FAKE0001");
        const json r = read();
        CHECK(r["online"] == true);
        CHECK(r["way"] == "account");
        CHECK(r["name"] == "Workshop U1");
        // Another pick ends it, the same one does not.
        ways.picked("sm:FAKE0001");
        CHECK(ways.chosen("sm:FAKE0001"));
        ways.picked("sm:FAKE0002");
        ways.picked("sm:FAKE0001");
        REQUIRE(ways.of("sm:FAKE0001", account).link);
        CHECK(ways.of("sm:FAKE0001", account).link->on_network());
    }
    SECTION("the account does not have it: nothing is offered")
    {
        Lists::add("FAKE0007", port_of_nobody());
        ways.choose_account("sm:FAKE0007");
        const json r = serve(session, ways, account, ask("sm:FAKE0007", "read"), nullptr);
        CHECK(r["online"] == false);
        CHECK(r["instead"] == false);
        CHECK(r["way"] == "lan");
    }
}

TEST_CASE("U1 Device tab: what else follows the printer shown", "[U1DeviceTab]")
{
    Lists       lists;
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    SA::set_for_tests(account);
    Lists::add("FAKE0002", 80); // seen on the network, and in the account

    std::vector<U1Printers::Row> rows = U1Printers::rows();
    U1Printers::add_addresses(rows);
    REQUIRE(rows.size() == 2);
    const U1Printers::Row* const garage = U1Printers::find(rows, "sm:FAKE0001");
    const U1Printers::Row* const attic  = U1Printers::find(rows, "sm:FAKE0002");
    REQUIRE(garage);
    REQUIRE(attic);
    CHECK(garage->ways == U1Printers::WAY_ACCOUNT);
    CHECK(attic->ways == (U1Printers::WAY_LAN | U1Printers::WAY_ACCOUNT));

    // The multiACE address typed before, when the printer was not picked by its address.
    std::map<std::string, std::string> kept { { "host", "192.0.2.77:8088" } };
    const auto typed = [&] { return U1Printers::multiace_typed([&](const std::string& key) { return kept[key]; }); };
    U1Printers::set_device_pick("sm:FAKE0002");
    CHECK(typed() == "192.0.2.77:8088");
    kept["host_FAKE0002"] = "192.0.2.78";
    CHECK(typed() == "192.0.2.78");

    SnapmakerLan::Device device;
    U1Printers::Row      found;
    U1Printers::set_device_pick("sm:FAKE0001");
    CHECK_FALSE(U1Printers::picked_on_lan("Snapmaker U1", device));
    REQUIRE(U1Printers::picked_on_account("Snapmaker U1", found));
    CHECK(found.account_serial == "FAKE0001");
    CHECK_FALSE(U1Printers::picked_on_account("Other printer", found));

    U1Printers::set_device_pick("sm:FAKE0002");
    REQUIRE(U1Printers::picked_on_lan("Snapmaker U1", device));
    CHECK(device.id == "FAKE0002");
    CHECK_FALSE(U1Printers::picked_on_account("Snapmaker U1", found));

    U1Printers::set_device_pick(""); // Snapmaker's page
    CHECK_FALSE(U1Printers::picked_on_lan("Snapmaker U1", device));
    CHECK_FALSE(U1Printers::picked_on_account("Snapmaker U1", found));
}
