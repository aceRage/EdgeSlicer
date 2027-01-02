// The Snapmaker U1s that only the signed-in account leads to, for the phone hub and the Work List (U1AccountRows): which
// rows there are, when a printer is asked, and what becomes of a command and a Work List start. The account, its broker and
// its printers are in this process (fake_snapmaker_account.hpp), on 127.0.0.1. Nothing here reaches Snapmaker.

#include <catch2/catch.hpp>

#include "fake_snapmaker_account.hpp"
#include "fake_u1_server.hpp"
#include "logged_text.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/RemoteControl.hpp"
#include "slic3r/GUI/RemoteEvents.hpp"
#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/RemoteSend.hpp"
#include "slic3r/GUI/RemoteTimelapse.hpp"
#include "slic3r/GUI/U1AccountRows.hpp"
#include "slic3r/GUI/U1Printers.hpp"
#include "slic3r/Utils/WorkList.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::U1AccountRows;
using Catch::Matchers::Contains;
using nlohmann::json;
namespace SA = Slic3r::GUI::SnapmakerAccount;
namespace fs = boost::filesystem;

namespace {

const std::string QUERY = "printer.objects.query";

// Somebody signed in to the fake account, a data folder of the test's own, and a clock that goes as the test says.
struct Signed
{
    std::string                  old { Slic3r::data_dir() };
    fs::path                     dir { fs::temp_directory_path() / fs::unique_path("u1_rows_%%%%-%%%%") };
    FakeAccount                  fake;
    std::atomic<long long>       clock { 1000 };
    std::shared_ptr<SA::Account> account;
    std::unique_ptr<Board>       board;

    Signed()
    {
        fs::create_directories(dir / "hub");
        Slic3r::set_data_dir(dir.string());
        account = fake.sign_in();
        SA::set_for_tests(account);
        board = another_window();
    }
    ~Signed()
    {
        board.reset();
        SA::set_for_tests(nullptr);
        account.reset();
        Slic3r::set_data_dir(old);
        boost::system::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::unique_ptr<Board> another_window()
    {
        return std::make_unique<Board>([this] { return Board::Clock::time_point(std::chrono::seconds(clock.load())); });
    }
    // One poll of the hub, `later` seconds after the last one, with the answers waited for.
    std::vector<Printer> poll(Ask what, int later = 0)
    {
        clock += later;
        board->ask(account, what);
        board->wait(8000);
        return board->printers();
    }
    int asked(const std::string& serial) const { return fake.broker->count(serial + " " + QUERY); }
    void state(const std::string& serial, const std::string& state)
    {
        fake.broker->change(serial, [&](AccountPrinter& p) { p.state = state; p.file = "part.gcode"; });
    }
    static void seen_here(const std::string& serial, int port = 80, const std::string& name = "Workshop U1")
    {
        SnapmakerLan::Device d;
        d.id    = serial;
        d.name  = name;
        d.model = "Snapmaker U1";
        d.ip    = "127.0.0.1";
        d.port  = port;
        SnapmakerLan::remember(d, "discovered");
    }
};

const json* row_of(const json& rows, const std::string& id)
{
    for (const json& r : rows)
        if (r["id"] == id)
            return &r;
    return nullptr;
}

struct Done
{
    bool        called { false }, ok { false };
    std::string error;
    json        result;
};
Done run(const std::shared_ptr<RemoteControl::Prepared>& p)
{
    Done                done;
    RemoteControl::Sink sink;
    sink.progress = [](int, const std::string&) {};
    sink.done     = [&done](bool ok, const std::string& error, const json& result) { done = { true, ok, error, result }; };
    RemoteControl::run(p, sink);
    return done;
}

RemoteControl::Request request(const std::string& printer, const std::string& action)
{
    RemoteControl::Request r;
    r.printer = printer;
    r.action  = action;
    r.confirm = true;
    return r;
}

} // namespace

TEST_CASE("U1 account rows: one row per printer, and none for one with an address", "[U1AccountRows]")
{
    Signed s;
    s.state("FAKE0001", "printing");
    std::vector<Printer> printers = s.poll(Ask::Look);
    REQUIRE(printers.size() == 2);
    json list = rows(printers);
    const json* garage = row_of(list, "sm:FAKE0001");
    REQUIRE(garage);
    CHECK((*garage)["kind"] == "snapmaker");
    CHECK((*garage)["via"] == "cloud");
    CHECK((*garage)["route"] == "cloud");
    CHECK((*garage)["name"] == "Garage");
    CHECK((*garage)["online"] == true);
    CHECK((*garage)["watched"] == true);
    CHECK((*garage)["printing"] == true);
    CHECK((*garage)["print_status"] == "printing");
    CHECK((*garage)["task"] == "part.gcode");
    CHECK((*garage)["can_pause"] == true);
    CHECK((*garage)["can_resume"] == false);
    CHECK((*garage)["can_stop"] == true);
    CHECK((*garage)["can_print"] == false);
    CHECK((*garage)["can_upload"] == false);
    CHECK((*garage)["report_age_s"] == 0);
    CHECK((*garage)["nozzles"].size() == 4);
    CHECK((*garage)["toolheads"].size() == 4);
    CHECK_FALSE(garage->contains("url"));
    CHECK_FALSE(garage->contains("ip"));
    CHECK_FALSE(garage->contains("controls"));
    // The Work List takes it, by hand only.
    const WorkList::Printer p = WorkList::printer_from_row(*garage, (WorkList::Time) std::time(nullptr));
    CHECK(p.cloud_route);
    CHECK(WorkList::capability(p).can_send);
    CHECK_FALSE(WorkList::capability(p).can_auto);

    // Seen on the network, however the account spells its serial number: the LAN's from now on, and not asked any more.
    Signed::seen_here("fake0001");
    const int before = s.asked("FAKE0001");
    printers         = s.poll(Ask::Look, 100);
    REQUIRE(printers.size() == 1);
    CHECK(printers[0].id == "sm:FAKE0002");
    CHECK(s.asked("FAKE0001") == before);
    CHECK_FALSE(only_account("sm:FAKE0001"));
    CHECK(only_account("sm:fake0002"));
    CHECK_THAT(needs_lan("sm:FAKE0002"), Contains("Attic"));
    CHECK(needs_lan("sm:FAKE0001").empty());
    CHECK(needs_lan("sm:FAKE0009").empty());
}

TEST_CASE("U1 account rows: when a printer is asked", "[U1AccountRows]")
{
    Signed s;
    SECTION("somebody looks: every poll, the list now and then")
    {
        s.poll(Ask::Look);
        CHECK(s.fake.count("POST list") == 1);
        CHECK(s.asked("FAKE0001") == 1);
        s.poll(Ask::Look, 3); // two phones
        CHECK(s.asked("FAKE0001") == 1);
        s.poll(Ask::Look, 7);
        CHECK(s.asked("FAKE0001") == 2);
        CHECK(s.fake.count("POST list") == 1);
        CHECK(s.fake.broker->connections() == 1); // one for all of it
    }
    SECTION("nobody looks: nothing is asked, and the rows stay")
    {
        CHECK(s.poll(Ask::Nothing).empty()); // not even the list
        CHECK(s.poll(Ask::Follow).empty());
        CHECK(s.fake.asked() == 0);
        s.poll(Ask::Look);
        const size_t service = s.fake.asked(), broker = s.fake.broker->asked().size();
        CHECK(s.poll(Ask::Nothing, 1000).size() == 2);
        CHECK(s.poll(Ask::Follow, 1000).size() == 2); // none is known to print
        CHECK(s.fake.asked() == service);
        CHECK(s.fake.broker->asked().size() == broker);
        const json old = rows(s.board->printers());
        CHECK(old[0]["watched"] == false); // no longer what the printer does now
        CHECK(old[0]["report_age_s"] == -1);
    }
    SECTION("a running print is followed about once a minute, and no other printer")
    {
        s.state("FAKE0001", "printing");
        s.poll(Ask::Look);
        for (int i = 0; i < 12; ++i) // two minutes of the hub's polls
            s.poll(Ask::Follow, 10);
        CHECK(s.asked("FAKE0001") == 3);
        CHECK(s.asked("FAKE0002") == 1);
        s.state("FAKE0001", "complete");
        s.poll(Ask::Follow, 60);
        CHECK(s.asked("FAKE0001") == 4);
        s.poll(Ask::Follow, 600); // over
        CHECK(s.asked("FAKE0001") == 4);
    }
    SECTION("a start that was sent counts as a print, for any window")
    {
        s.poll(Ask::Look);
        s.another_window()->started("fake0001");
        s.poll(Ask::Follow, 1);
        CHECK(s.asked("FAKE0001") == 2);
        s.state("FAKE0001", "printing");
        s.poll(Ask::Follow, 60);
        s.state("FAKE0001", "complete");
        s.poll(Ask::Follow, 60);
        CHECK(s.asked("FAKE0001") == 4);
        s.poll(Ask::Follow, 60); // seen printing and done: it is not waited for again
        CHECK(s.asked("FAKE0001") == 4);
    }
    SECTION("a print nobody was seen starting is waited for only so long")
    {
        s.poll(Ask::Look);
        s.board->started("FAKE0001");
        s.poll(Ask::Follow, 60);
        CHECK(s.asked("FAKE0001") == 2);
        s.poll(Ask::Follow, START_S);
        CHECK(s.asked("FAKE0001") == 2);
    }
    SECTION("a printer that is off is asked once a minute")
    {
        s.fake.rows[1]["online"] = false;
        s.fake.broker->change("FAKE0002", [](AccountPrinter& p) { p.silent = { QUERY }; });
        s.poll(Ask::Look);
        s.poll(Ask::Look, 10);
        CHECK(s.asked("FAKE0001") == 2);
        CHECK(s.asked("FAKE0002") == 1);
        s.poll(Ask::Look, 50);
        CHECK(s.asked("FAKE0002") == 2);
    }
    SECTION("a command is followed by a look at once")
    {
        s.poll(Ask::Look);
        s.board->told("FAKE0001");
        s.poll(Ask::Look, 1);
        CHECK(s.asked("FAKE0001") == 2);
        CHECK(s.asked("FAKE0002") == 1);
    }
    SECTION("signed out: nothing any more")
    {
        s.poll(Ask::Look);
        const size_t service = s.fake.asked(), broker = s.fake.broker->asked().size();
        SECTION("the account is over") { s.account->end(); }
        SECTION("nobody") { s.account = nullptr; }
        CHECK(s.poll(Ask::Look, 1000).empty());
        CHECK(s.fake.asked() == service);
        CHECK(s.fake.broker->asked().size() == broker);
    }
}

TEST_CASE("U1 account rows: a printer that stops answering", "[U1AccountRows]")
{
    Signed s;
    s.state("FAKE0001", "printing");
    s.poll(Ask::Look);
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { QUERY }; });
    Printer p;
    s.poll(Ask::Look, 10);
    REQUIRE(s.board->find("sm:fake0001", p));
    CHECK(p.online); // one miss
    CHECK(p.age_s == 10);
    s.poll(Ask::Look, 10);
    REQUIRE(s.board->find("sm:FAKE0001", p));
    CHECK_FALSE(p.online);
    const json row = rows({ p })[0];
    CHECK(row["online"] == false);
    CHECK(row["watched"] == false);
    CHECK(row["can_stop"] == false);
    s.fake.broker->change("FAKE0001", [](AccountPrinter& printer) { printer.silent.clear(); });
    s.poll(Ask::Look, 60);
    REQUIRE(s.board->find("sm:FAKE0001", p));
    CHECK(p.online);
}

TEST_CASE("U1 account rows: the Device tab's own connection is no second printer", "[U1AccountRows]")
{
    const json account = { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "via", "cloud" }, { "route", "cloud" } };
    const json connect = { { "id", "connect" }, { "kind", "connect" }, { "via", "cloud" }, { "lan_id", "sm:fake0001" }, { "online", true } };
    json       list    = json::array({ connect, { { "id", "other" }, { "kind", "bambu" } } });
    add_rows(list, { account });
    REQUIRE(list.size() == 2);
    CHECK(row_of(list, "sm:FAKE0001"));
    CHECK_FALSE(row_of(list, "connect"));

    // Another printer's, and one that is not known: they stay.
    json other      = connect;
    other["lan_id"] = "sm:FAKE0009";
    json unknown    = connect;
    unknown.erase("lan_id");
    for (const json& c : { other, unknown }) {
        list = json::array({ c });
        add_rows(list, { account });
        CHECK(list.size() == 2);
    }
    // The account's printers are not known yet.
    list = json::array({ connect });
    add_rows(list, {});
    CHECK(list.size() == 1);
    // Connected over the LAN, or a card of its own: never twice, and never through the account.
    json lan   = connect;
    lan["via"] = "lan";
    for (const json& here : { lan, json{ { "id", "sm:fake0001" }, { "kind", "snapmaker" }, { "via", "lan" } } }) {
        list = json::array({ here });
        add_rows(list, { account });
        REQUIRE(list.size() == 1);
        CHECK(list[0]["via"] == "lan");
    }

    // A card that does not answer takes the connection in, for the Work List.
    const json card = { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "via", "lan" }, { "online", false } };
    list            = json::array({ connect, card });
    fold_connect(list);
    REQUIRE(list.size() == 1);
    CHECK(list[0]["id"] == "sm:FAKE0001");
    CHECK(list[0]["cloud_connect"]["id"] == "connect");
    list = json::array({ other, card });
    fold_connect(list);
    CHECK(list.size() == 2);
}

TEST_CASE("U1 account rows: one window reads them for the hub", "[U1AccountRows]")
{
    const auto word = [](const Reader& r, long pid, bool dispatcher = false, bool look = true, bool follow = false) {
        return std::string(r.word(pid, dispatcher, look, follow));
    };
    Reader reader;
    reader.begin({ 11, 12 });
    CHECK(word(reader, 11) == "look");
    reader.said(11, false); // nobody signed in there
    CHECK(word(reader, 12) == "look");
    reader.said(12, true);
    reader.begin({ 11, 12 });
    CHECK(word(reader, 11) == "off");
    CHECK(word(reader, 12, false, false, true) == "follow");
    CHECK(word(reader, 12, false, false, false) == "known");
    reader.begin({ 11, 12, 13 });
    CHECK(reader.pid() == 12); // for as long as it is there
    reader.said(12, false);
    CHECK(word(reader, 11) == "look");
    reader.said(11, true);
    reader.begin({ 12 });
    CHECK(word(reader, 12) == "look");
    CHECK(word(reader, 13, true) == "off"); // the hidden dispatcher never

    CHECK(want_of("off", true).rows == false);
    CHECK(want_of("look", false).ask == Ask::Look);
    CHECK(want_of("follow", true).ask == Ask::Follow);
    CHECK(want_of("known", true).ask == Ask::Nothing); // watching for an armed automatic job
    CHECK(want_of("known", true).rows);
    CHECK(want_of("", true).ask == Ask::Look);
    CHECK(want_of("", false).ask == Ask::Nothing);

    // A window that has not seen the printer on the network yet does not take the card of one that has.
    const json lan     = { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "via", "lan" }, { "online", false } };
    const json account = { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "via", "cloud" }, { "route", "cloud" }, { "online", true } };
    using RemoteHub::Testing::merge_printer_row;
    CHECK(merge_printer_row(lan.dump(), 1, true, account.dump(), 2).keep_cached);
    CHECK_FALSE(merge_printer_row(lan.dump(), 1, false, account.dump(), 2).keep_cached);
    CHECK_FALSE(merge_printer_row(lan.dump(), 1, true, account.dump(), 1).keep_cached);
    CHECK_FALSE(merge_printer_row(account.dump(), 1, true, lan.dump(), 2).keep_cached);
    json with = lan;
    with["cloud_connect"] = { { "id", "connect" } };
    CHECK(merge_printer_row(with.dump(), 1, true, lan.dump(), 2).keep_cached);
    json answers      = lan;
    answers["online"] = true;
    CHECK_FALSE(merge_printer_row(with.dump(), 1, true, answers.dump(), 2).keep_cached);
}

TEST_CASE("U1 account rows: pause, resume and stop from the phone", "[U1AccountRows][RemoteControl]")
{
    Signed s;
    s.account->refresh();
    s.state("FAKE0001", "printing");
    std::shared_ptr<RemoteControl::Prepared> p;
    REQUIRE(RemoteControl::prepare(request("sm:fake0001", "pause"), p).first == 200); // whatever the case
    REQUIRE(p->account_link);
    CHECK(p->url.empty());
    CHECK(s.fake.broker->asked().empty()); // composing it asks nothing

    SECTION("once, to this printer")
    {
        const Done done = run(p);
        CHECK(done.ok);
        CHECK(done.result["transport"] == "account");
        CHECK(s.fake.broker->count("FAKE0001 printer.print.pause") == 1);
        CHECK(s.fake.broker->count("FAKE0002 printer.print.pause") == 0);
        REQUIRE(RemoteControl::prepare(request("sm:FAKE0001", "stop"), p).first == 200);
        CHECK(run(p).ok);
        CHECK(s.fake.broker->count("FAKE0001 printer.print.cancel") == 1);
    }
    SECTION("no answer is not known, and it is not sent again")
    {
        s.fake.broker->break_on("printer.print.pause");
        const Done done = run(p);
        CHECK_FALSE(done.ok);
        CHECK_THAT(done.error, Contains("did not confirm") && Contains("Look at the printer"));
        s.poll(Ask::Look); // the connection is made again
        CHECK(s.fake.broker->count("FAKE0001 printer.print.pause") == 1);
    }
    SECTION("refused by the printer")
    {
        s.fake.broker->change("FAKE0001", [](AccountPrinter& printer) { printer.refuses = { "printer.print.pause" }; });
        CHECK_THAT(run(p).error, Contains("Garage refused"));
    }
    SECTION("signed out since: nothing goes out")
    {
        s.account->end();
        const Done done = run(p);
        CHECK_FALSE(done.ok);
        CHECK_THAT(done.error, Contains("nothing was sent"));
        CHECK(s.fake.broker->asked().empty());
        CHECK(RemoteControl::prepare(request("sm:FAKE0001", "pause"), p).first == 404);
    }
    SECTION("seen on the network since: the LAN's, and not through the account")
    {
        Signed::seen_here("FAKE0001");
        CHECK_THAT(run(p).error, Contains("on your network now"));
        CHECK(s.fake.broker->asked().empty());
        REQUIRE(RemoteControl::prepare(request("sm:fake0001", "pause"), p).first == 200);
        CHECK_FALSE(p->account_link);
        CHECK_FALSE(p->url.empty());
    }
    SECTION("the agents' test mode")
    {
        AgentTestMode::ScopedForTests on;
        CHECK_FALSE(run(p).ok);
        CHECK(s.fake.broker->asked().empty());
    }
    SECTION("what is not carried is refused in words")
    {
        for (const char* action : { "set_temp", "set_light", "set_fan", "load_filament" }) {
            RemoteControl::Request r = request("sm:FAKE0001", action);
            r.slot                   = "0";
            const auto rc            = RemoteControl::prepare(r, p);
            CHECK(rc.first == 409);
            CHECK_THAT(rc.second, Contains("address on your network"));
        }
        CHECK(s.fake.broker->asked().empty());
    }
}

TEST_CASE("U1 account rows: the end of a print nobody looks at is told", "[U1AccountRows][RemoteEvents]")
{
    Signed               s;
    RemoteEvents::Memory memory;
    const auto           events = [&](Ask what, int later) {
        RemoteEvents::Snapshot now;
        for (const Printer& p : s.poll(what, later))
            if (p.answered)
                now.printers[p.id] = RemoteEvents::state_of(p);
        now.at = s.clock * 1000;
        std::vector<std::string> kinds;
        for (const RemoteEvents::Event& e : RemoteEvents::step(memory, now, 180000))
            kinds.push_back(e.kind);
        return kinds;
    };
    s.state("FAKE0001", "printing");
    events(Ask::Look, 0);
    for (int i = 0; i < 20; ++i)
        CHECK(events(Ask::Follow, 10).empty());
    // Two answers are missed on the way.
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { QUERY }; });
    for (int i = 0; i < 11; ++i)
        CHECK(events(Ask::Follow, 10).empty());
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent.clear(); p.state = "complete"; });
    std::vector<std::string> all;
    for (int i = 0; i < 7; ++i)
        for (const std::string& kind : events(Ask::Follow, 10))
            all.push_back(kind);
    CHECK(all == std::vector<std::string> { "finished" });
}

TEST_CASE("U1 account rows: a Work List start by hand goes through the account", "[U1AccountRows][WorkList][RemoteSend]")
{
    Signed s;
    s.account->refresh();
    // No window here: what only the GUI thread has is refused at once.
    struct NoWindow
    {
        NoWindow() { RemoteAccess::close_gui_gate(false); }
        ~NoWindow() { RemoteAccess::reopen_gui_gate(); }
    } none;
    const fs::path file = s.dir / "part.gcode";
    {
        boost::nowide::ofstream out(file.string(), std::ios::binary);
        out << "G28\nT0\nG1 X1 E1\n";
    }
    s.fake.broker->change("FAKE0001", [&](AccountPrinter& p) { p.size = (long long) fs::file_size(file); });
    GcodeArchive::Record payload;
    payload.path = file.string();
    payload.file = "part.gcode";
    payload.size = (long long) fs::file_size(file);
    payload.json = { { "printer", { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "model", "Snapmaker U1" } } },
                     { "filaments", json::array({ { { "index", 0 }, { "type", "PLA" }, { "colour", "#FF0000" }, { "grams", 5.0 }, { "tool", 0 } } }) } };
    RemoteSend::Request req;
    req.printer      = "sm:FAKE0001";
    req.worklist_job = "job1";
    req.mapping      = "0:0";
    std::shared_ptr<RemoteSend::Prepared> p;

    SECTION("not without the person's word")
    {
        const auto rc = RemoteSend::prepare_from_payload(req, payload, p);
        CHECK(rc.first == 409);
        CHECK_THAT(rc.second, Contains("address on your network"));
        CHECK(s.fake.broker->asked().empty());
    }
    SECTION("with it: one upload and one start, and the print is followed")
    {
        req.allow_cloud = true;
        const auto rc   = RemoteSend::prepare_from_payload(req, payload, p);
        INFO(rc.second);
        REQUIRE(rc.first == 200);
        CHECK(p->cloud);
        CHECK(p->cloud_serial == "FAKE0001");
        CHECK(p->printer_name == "Garage");
        p->records = false;
        Done             done;
        RemoteSend::Sink sink;
        sink.progress = [](int, const std::string&) {};
        sink.done     = [&done](bool ok, const std::string& error, const json& result) { done = { true, ok, error, result }; };
        RemoteSend::run_on_lan(p, sink);
        INFO(done.error);
        CHECK(done.ok);
        CHECK(s.fake.count("PUT") == 1);
        CHECK(s.fake.broker->count("FAKE0001 printer.print.start") == 1);
        CHECK(s.fake.broker->count("FAKE0002 printer.print.start") == 0);
        const int before = s.asked("FAKE0001");
        s.poll(Ask::Follow, 1); // another window's board
        CHECK(s.asked("FAKE0001") == before + 1);
    }
    SECTION("signed out meanwhile: the job goes back")
    {
        SnapmakerCloudRoute::set_session_source([]() { return std::shared_ptr<SnapmakerCloudRoute::Session>(); }); // nor the Device tab
        req.allow_cloud = true;
        s.account->end();
        CHECK(RemoteSend::prepare_from_payload(req, payload, p).first == RemoteSend::PREPARE_ROUTE_GONE);
        CHECK(s.fake.broker->asked().empty());
        SnapmakerCloudRoute::set_session_source({});
    }
}

TEST_CASE("U1 account rows: a printer only seen on the network is sent to there", "[U1AccountRows][U1Printers]")
{
    Signed s;
    s.account->refresh();
    Signed::seen_here("fake0001");
    std::vector<U1Printers::Row> list = U1Printers::rows(); // nobody added it
    const auto                   check = [&] {
        const U1Printers::Row* row = U1Printers::find(list, "sm:FAKE0001");
        REQUIRE(row);
        CHECK(row->ways == (U1Printers::WAY_LAN | U1Printers::WAY_ACCOUNT));
        CHECK(U1Printers::route_for(*row, true).via == U1Printers::Route::Via::Lan);
        CHECK(U1Printers::route_for(*row, false).via == U1Printers::Route::Via::NotReachable);
        CHECK(U1Printers::route_for(*row, false, U1Printers::AccountUse::PersonChose).via == U1Printers::Route::Via::Account);
    };
    check();
    // As the send dialog does once the account has answered.
    U1Printers::join_account(list, s.account->list().printers);
    U1Printers::add_addresses(list);
    check();
}

TEST_CASE("U1 account rows: reprints and the log", "[U1AccountRows]")
{
    const std::vector<json> records { { { "model_key", "snapmaker u1" }, { "model_name", "Snapmaker U1" } } };
    const json              printers = json::array({ { { "id", "sm:FAKE0001" }, { "kind", "snapmaker" }, { "model", "Snapmaker U1" }, { "route", "cloud" } } });
    for (const json& m : GcodeArchive::archive_models(records, printers, {}))
        CHECK(m["printers"].empty());

    Signed            s;
    Logged            log;
    s.state("FAKE0001", "printing");
    s.poll(Ask::Look);
    s.poll(Ask::Look, 10);
    std::shared_ptr<RemoteControl::Prepared> p;
    REQUIRE(RemoteControl::prepare(request("sm:FAKE0001", "pause"), p).first == 200);
    run(p);
    const std::string text = log.text();
    CHECK_THAT(text, Contains("first reading for the hub through the Snapmaker account"));
    CHECK(text.find("first reading") == text.rfind("first reading")); // once
    CHECK_THAT(text, Contains("pause through the Snapmaker account: confirmed"));
    for (const char* secret : { "FAKE0001", "FAKE0002", "Garage", "Attic", FakeAccount::TOKEN })
        CHECK(text.find(secret) == std::string::npos);
}
