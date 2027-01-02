// Snapmaker U1 printers added by IP address (SnapmakerLan, "printers added by IP address"): the address, the identity
// check, the marks in snapmaker_lan.json beside the list older versions write, the picker's rows and the pick.
// Addresses here are 127.0.0.1 (the fake printer) or 192.0.2.x (documentation, never asked).

#include <catch2/catch.hpp>

#include "fake_u1_server.hpp"

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/SnapmakerLan.hpp"
#include "slic3r/Utils/PrintersMonitor.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace fs = boost::filesystem;
using SnapmakerLan::Device;
using SnapmakerLan::U1Check;

namespace {

// A data folder of its own for the test, with the printer list in it.
struct ScratchStore
{
    std::string old { Slic3r::data_dir() };
    fs::path    dir { fs::temp_directory_path() / fs::unique_path("u1_by_ip_%%%%-%%%%") };
    ScratchStore()
    {
        fs::create_directories(dir / "hub");
        Slic3r::set_data_dir(dir.string());
    }
    ~ScratchStore()
    {
        Slic3r::set_data_dir(old);
        boost::system::error_code ec;
        fs::remove_all(dir, ec);
    }
    fs::path       file() const { return dir / "hub" / "snapmaker_lan.json"; }
    nlohmann::json read() const
    {
        boost::nowide::ifstream in(file().string());
        nlohmann::json          j;
        in >> j;
        return j;
    }
    void write(const nlohmann::json& j) const
    {
        boost::nowide::ofstream out(file().string(), std::ios::trunc);
        out << j.dump(1);
    }
};

Device u1(const std::string& serial, const std::string& ip, const std::string& name = "U1")
{
    Device d;
    d.id       = serial;
    d.name     = name;
    d.model    = "Snapmaker U1";
    d.ip       = ip;
    d.added_by = "manual";
    return d;
}

size_t cards(const std::string& serial)
{
    size_t n = 0;
    for (const Device& d : SnapmakerLan::devices())
        n += d.id == serial ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("U1 by IP: the address a person types", "[SnapmakerLan][U1ByIp]")
{
    struct Case { const char* typed; U1Check check; const char* host; int port; };
    for (const Case& c : {
             Case{ "192.0.2.5", U1Check::Ok, "192.0.2.5", 80 },
             Case{ "  192.0.2.5  ", U1Check::Ok, "192.0.2.5", 80 },
             Case{ "192.0.2.5:7125", U1Check::Ok, "192.0.2.5", 7125 },
             Case{ "http://192.0.2.5/", U1Check::Ok, "192.0.2.5", 80 },
             Case{ "http://u1.local:8080/index.html", U1Check::Ok, "u1.local", 8080 },
             Case{ "", U1Check::BadAddress, "", 0 },
             Case{ "192.0.2.5:", U1Check::BadAddress, "", 0 },
             Case{ "192.0.2.5:99999", U1Check::BadAddress, "", 0 },
             Case{ "192.0.2.5:80a", U1Check::BadAddress, "", 0 },
             Case{ "my printer", U1Check::BadAddress, "", 0 },
             Case{ "someone@192.0.2.5", U1Check::BadAddress, "", 0 },
             Case{ "broker.iot.example-region.amazonaws.com", U1Check::Cloud, "", 0 },
             Case{ "https://api.snapmaker.com/", U1Check::Cloud, "", 0 },
         }) {
        CAPTURE(c.typed);
        std::string host;
        int         port = 0;
        const U1Check got = SnapmakerLan::parse_u1_address(c.typed, host, port);
        CHECK(got == c.check);
        if (c.check == U1Check::Ok) {
            CHECK(host == c.host);
            CHECK(port == c.port);
        }
    }
}

TEST_CASE("U1 by IP: what counts as a U1, and as the same one", "[SnapmakerLan][U1ByIp]")
{
    const Device good = u1("FAKE0001", "192.0.2.5");
    CHECK(SnapmakerLan::check_u1(good) == U1Check::Ok);
    CHECK(SnapmakerLan::check_u1(good, "FAKE0001") == U1Check::Ok);
    CHECK(SnapmakerLan::check_u1(good, "FAKE0002") == U1Check::OtherU1);

    Device other_model = good;
    other_model.model  = "Snapmaker J1";
    CHECK(SnapmakerLan::check_u1(other_model) == U1Check::NotU1);
    // Any Moonraker without product information: the address stands in for the serial number.
    Device no_serial = good;
    no_serial.id     = no_serial.ip;
    CHECK(SnapmakerLan::check_u1(no_serial) == U1Check::NotU1);
    CHECK(SnapmakerLan::check_u1(no_serial, no_serial.ip) == U1Check::NotU1);
    no_serial.id.clear();
    CHECK(SnapmakerLan::check_u1(no_serial) == U1Check::NotU1);
}

TEST_CASE("U1 by IP: the printer is asked who it is, and nothing is remembered", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    FakeU1Server printer;
    Device       found;
    std::string  detail;

    REQUIRE(SnapmakerLan::identify_u1(printer.address(), "", found, detail) == U1Check::Ok);
    CHECK(found.id == "FAKE0001");
    CHECK(found.name == "Fake U1");
    CHECK(SnapmakerLan::address_of(found) == printer.address());
    CHECK(SnapmakerLan::identify_u1("http://" + printer.address() + "/", "FAKE0001", found, detail) == U1Check::Ok);
    CHECK(SnapmakerLan::identify_u1(printer.address(), "FAKE0002", found, detail) == U1Check::OtherU1);
    CHECK(detail == "Fake U1");

    printer.change([](FakeU1Server::Setup& s) { s.product_info = false; });
    CHECK(SnapmakerLan::identify_u1(printer.address(), "", found, detail) == U1Check::NotU1);

    CHECK_FALSE(fs::exists(store.file()));
    CHECK(printer.actions().empty());
}

TEST_CASE("U1 by IP: one printer, one card, and the marks survive the list being written", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    CHECK(SnapmakerLan::by_ip_devices().empty()); // no file at all
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5", "Left"));
    SnapmakerLan::by_ip_add(u1("FAKE0002", "192.0.2.6", "Right"));
    REQUIRE(SnapmakerLan::by_ip_devices().size() == 2);
    CHECK(SnapmakerLan::by_ip_devices()[0].name == "Left");
    CHECK(cards("FAKE0001") == 1);

    // Found by the search as well: still one card, and the marks stay although only "devices" is rewritten.
    SnapmakerLan::remember(u1("FAKE0001", "192.0.2.5", "Left"), "discovery");
    SnapmakerLan::remember(u1("FAKE0003", "192.0.2.7", "Third"), "discovery");
    CHECK(cards("FAKE0001") == 1);
    CHECK(SnapmakerLan::devices().size() == 3);
    CHECK(SnapmakerLan::by_ip_devices().size() == 2);

    // Added twice: no second row.
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5", "Left"));
    CHECK(SnapmakerLan::by_ip_devices().size() == 2);
    CHECK(store.read()["by_ip"].size() == 2);
}

TEST_CASE("U1 by IP: what an older version writes back is still understood", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    // A list from before: no marks, and nothing added by address, however a card got there.
    nlohmann::json card = { { "id", "FAKE0001" }, { "name", "Left" }, { "model", "Snapmaker U1" }, { "ip", "192.0.2.5" }, { "port", 80 }, { "added_by", "manual" } };
    store.write({ { "devices", nlohmann::json::array({ card }) } });
    CHECK(SnapmakerLan::devices().size() == 1);
    CHECK(SnapmakerLan::by_ip_devices().empty());
    CHECK(SnapmakerLan::by_ip_pick().empty());

    // The older version removed the card: the mark still knows the printer.
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5", "Left"));
    nlohmann::json j = store.read();
    j["devices"]     = nlohmann::json::array();
    store.write(j);
    REQUIRE(SnapmakerLan::by_ip_devices().size() == 1);
    CHECK(SnapmakerLan::by_ip_devices()[0].ip == "192.0.2.5");

    // Damaged entries are passed over.
    j["by_ip"].push_back("nonsense");
    j["by_ip"].push_back({ { "id", "" }, { "ip", "192.0.2.9" } });
    j["by_ip"].push_back({ { "id", "FAKE0009" }, { "ip", "broker.iot.example-region.amazonaws.com" } });
    store.write(j);
    CHECK(SnapmakerLan::by_ip_devices().size() == 1);
}

TEST_CASE("U1 by IP: a printer that moves, and an address that changes hands", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5", "Left"));

    SECTION("the search finds it at a new address")
    {
        SnapmakerLan::remember(u1("FAKE0001", "192.0.2.50", "Left"), "discovery");
        Device d;
        REQUIRE(SnapmakerLan::by_ip_find("sm:FAKE0001", d));
        CHECK(d.ip == "192.0.2.50");
    }
    SECTION("another printer answers at its address")
    {
        SnapmakerLan::remember(u1("FAKE0002", "192.0.2.5", "Other"), "discovery");
        const std::vector<Device> list = SnapmakerLan::by_ip_devices();
        REQUIRE(list.size() == 1);
        CHECK(list[0].id == "FAKE0001"); // still the printer that was added, never the newcomer
        CHECK(list[0].name == "Left");
        // Removing the newcomer, also by its address, leaves the mark.
        CHECK(SnapmakerLan::remove("192.0.2.5"));
        CHECK(SnapmakerLan::by_ip_devices().size() == 1);
    }
}

TEST_CASE("U1 by IP: removing", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;

    SECTION("a card this window made goes with the mark")
    {
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        CHECK(SnapmakerLan::by_ip_remove("sm:FAKE0001"));
        CHECK(SnapmakerLan::by_ip_devices().empty());
        CHECK(cards("FAKE0001") == 0);
        CHECK_FALSE(SnapmakerLan::by_ip_remove("sm:FAKE0001"));
    }
    SECTION("a card that was there before stays")
    {
        SnapmakerLan::remember(u1("FAKE0001", "192.0.2.5"), "discovery");
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5")); // again: still not this window's card
        CHECK(SnapmakerLan::by_ip_remove("sm:FAKE0001"));
        CHECK(SnapmakerLan::by_ip_devices().empty());
        CHECK(cards("FAKE0001") == 1);
    }
    SECTION("Remove printer on the Printers tab takes the mark too")
    {
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        CHECK(SnapmakerLan::remove("FAKE0001"));
        CHECK(SnapmakerLan::by_ip_devices().empty());
        CHECK(store.read()["by_ip"].empty());
    }
    SECTION("an older version's Remove printer hides it until it is added again")
    {
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        nlohmann::json removed;
        PrintersMonitor::add_tombstone(removed, "sm:FAKE0001", "192.0.2.5", 1);
        REQUIRE(PrintersMonitor::save_tombstones(RemoteHub::removed_printers_path(), removed));
        CHECK(SnapmakerLan::by_ip_devices().empty());
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        CHECK(SnapmakerLan::by_ip_devices().size() == 1);
    }
}

TEST_CASE("U1 by IP: the picker lists the printers, then the account", "[SnapmakerLan][U1ByIp]")
{
    CHECK(SnapmakerLan::picker_rows({}, "My U1").empty()); // nothing added: no picker, as before

    Device on_port = u1("FAKE0002", "192.0.2.6", "Right");
    on_port.port   = 8080;
    const auto rows = SnapmakerLan::picker_rows({ u1("FAKE0001", "192.0.2.5", "Left"), on_port }, "Left");
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].id == "sm:FAKE0001");
    CHECK(rows[0].name == "Left");
    CHECK(rows[0].address == "192.0.2.5");
    CHECK(rows[1].address == "192.0.2.6:8080");
    // The same printer may be in both on purpose.
    CHECK(rows[2].id == SnapmakerLan::ACCOUNT_ROW);
    CHECK(rows[2].address == "Left");
}

TEST_CASE("U1 by IP: the pick", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
    SnapmakerLan::by_ip_add(u1("FAKE0002", "192.0.2.6"));
    CHECK(SnapmakerLan::by_ip_pick().empty()); // the account until somebody picks

    SnapmakerLan::set_by_ip_pick("sm:FAKE0002");
    CHECK(SnapmakerLan::by_ip_pick() == "sm:FAKE0002");
    CHECK(store.read()["by_ip_pick"] == "sm:FAKE0002");

    // Another window picks another row: this one stays where it is.
    nlohmann::json j = store.read();
    j["by_ip_pick"]  = "sm:FAKE0001";
    store.write(j);
    CHECK(SnapmakerLan::by_ip_pick() == "sm:FAKE0002");

    SnapmakerLan::by_ip_remove("sm:FAKE0002");
    CHECK(SnapmakerLan::by_ip_pick().empty());

    SnapmakerLan::set_by_ip_pick("sm:FAKE0001");
    SnapmakerLan::set_by_ip_pick(SnapmakerLan::ACCOUNT_ROW);
    CHECK(SnapmakerLan::by_ip_pick().empty());
    CHECK_FALSE(store.read().contains("by_ip_pick"));
}

TEST_CASE("U1 by IP: the pick of a data folder is read once, from its own file", "[SnapmakerLan][U1ByIp]")
{
    {
        ScratchStore first;
        SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5"));
        SnapmakerLan::set_by_ip_pick("sm:FAKE0001");
    }
    ScratchStore second;
    CHECK(SnapmakerLan::by_ip_pick().empty());
}

TEST_CASE("U1 by IP: a name of the person's own is the one shown", "[SnapmakerLan][U1ByIp]")
{
    ScratchStore store;
    SnapmakerLan::by_ip_add(u1("FAKE0001", "192.0.2.5", "Printer's name"));
    nlohmann::json names;
    REQUIRE(PrintersMonitor::set_alias(names, "sm:FAKE0001", "Workshop"));
    REQUIRE(PrintersMonitor::save_store_file(RemoteHub::printer_aliases_path(), names));
    Device d;
    REQUIRE(SnapmakerLan::by_ip_find("sm:FAKE0001", d));
    CHECK(d.name == "Workshop");
}
