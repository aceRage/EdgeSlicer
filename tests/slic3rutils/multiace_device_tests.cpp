// The Device tab's multiACE tab (docs/wiki/U1-multiACE.md, step 5): units, slots, heads and the inbox status as
// multiACE reports them, and the setting that opens the preflight after a send (step 4). No printer and no network:
// the replies below are written for these tests (shaped as multiACE's LOADOUT_API and SEND_TO_MULTIACE describe them)
// and played back by a fake transport that also checks that only GET requests are ever made.

#include <catch2/catch.hpp>

#include "slic3r/Utils/MultiAceDevice.hpp"

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::MultiAce;

namespace {

struct FakePrinter
{
    std::vector<std::pair<std::string, Reply>> routes;
    std::vector<Request>                       seen;

    void route(const std::string& url, unsigned status, const std::string& body = {})
    {
        Reply r;
        r.status = status;
        r.body   = body;
        routes.emplace_back(url, r);
    }
    void unreachable(const std::string& url)
    {
        Reply r;
        r.error = "Couldn't connect to server";
        routes.emplace_back(url, r);
    }
    Transport transport()
    {
        return [this](const Request& r, const UploadProgressFn&) -> Reply {
            seen.push_back(r);
            for (const auto& [url, reply] : routes)
                if (url == r.url)
                    return reply;
            Reply nf;
            nf.status = 404;
            nf.body   = R"({"detail": "Not Found"})";
            return nf;
        };
    }
    bool only_gets() const
    {
        for (const Request& r : seen)
            if (r.method != Request::Method::Get || !r.field.empty() || !r.file_path.empty())
                return false;
        return true;
    }
};

const std::string ORIGIN = "http://10.1.2.3";

// Multi mode, two units connected, a hand-fed head 2, a 0.6 nozzle on head 3.
const char* const LIVEDATA_MULTI = R"({
  "live_slots": [
    {"ace": 0, "slot": 0, "material": "PLA",  "color": "#ff8800"},
    {"ace": 1, "slot": 3, "material": "PETG", "color": "#000080"}
  ],
  "head_ctx": {
    "mode": "multi",
    "head_ace": {"0": 0, "1": 1, "2": 2, "3": 3},
    "manual_heads": [{"head": 2, "material": "TPU", "color": "#000000"}],
    "head_nozzles": {"0": 0.4, "1": 0.4, "2": 0.4, "3": 0.6},
    "connected_aces": [0, 1]
  }
})";

const char* const STATE_MULTI = R"({
  "display_index_base": 1,
  "aces": [
    {"idx": 0, "connected": true, "protocol": "ace2", "humidity": 31.6,
     "slots": [
        {"idx": 0, "state": "ready", "source": "rfid", "material": "PLA", "color": "#ff8800", "brand": "Anycubic"},
        {"idx": 1, "state": "empty"},
        {"idx": 2, "state": "ready", "source": "derived", "material": "ABS", "color": "#ffffff"},
        {"idx": 3, "state": "loading"}
     ]},
    {"idx": 1, "connected": true,
     "slots": [
        {"idx": 3, "state": "ready", "source": "override", "material": "PETG", "color": "#000080"}
     ]}
  ],
  "toolheads": [
    {"idx": 0, "ace": 0, "slot": 0},
    {"idx": 1},
    {"idx": 2, "manual": true, "material": "TPU", "color": "#000000"}
  ]
})";

// Head mode: heads 0 and 1 on units 1 and 0, head 3 on its side feeder; connected_aces not known (null).
const char* const LIVEDATA_HEAD = R"({
  "live_slots": [ {"ace": 1, "slot": 1, "material": "PLA", "color": "#00ff00"} ],
  "head_ctx": {
    "mode": "head",
    "head_ace": {"0": 1, "1": 0},
    "ace_heads": [0, 1],
    "feeders": [{"head": 3, "material": "PETG", "color": "#123456"}],
    "connected_aces": null
  }
})";

} // namespace

TEST_CASE("multiACE device: multi mode units, slots and heads", "[MultiAce]")
{
    FakePrinter p;
    p.route(version_url(ORIGIN), 200, R"({"version": "1.97"})");
    p.route(livedata_url(ORIGIN), 200, LIVEDATA_MULTI);
    p.route(state_url(ORIGIN), 200, STATE_MULTI);
    p.route(inbox_url(ORIGIN), 200, R"({"pending": true, "name": "benchy.gcode", "size": 1234, "ts": 1764590000})");

    const DeviceRead d = read_device(ORIGIN, p.transport());
    REQUIRE(d.read.outcome == ReadOutcome::Ok);
    CHECK(p.only_gets());
    REQUIRE(p.seen.size() == 4);
    CHECK(p.seen.back().url == inbox_url(ORIGIN));
    CHECK(d.inbox.kind == InboxStatus::Kind::Waiting);
    CHECK(d.inbox.name == "benchy.gcode");

    const DeviceView v = make_view(d.read.loadout);
    CHECK(v.mode == "multi");
    CHECK(v.version == "1.97");
    CHECK(v.display_index_base == 1);

    // Units 0 and 1 only: 2 and 3 are not connected and report nothing.
    REQUIRE(v.units.size() == 2);
    const UnitCard& u0 = v.units[0];
    CHECK(u0.ace == 0);
    CHECK(u0.connected == 1);
    CHECK(u0.protocol == "ace2");
    CHECK(u0.humidity == Approx(31.6));
    REQUIRE(u0.slots.size() == 4);
    CHECK(u0.slots[0].state == SlotCell::State::Loaded);
    CHECK(u0.slots[0].source == ToolSlot::Source::Rfid);
    CHECK(u0.slots[0].brand == "Anycubic");
    CHECK(u0.slots[0].colour == "#ff8800");
    CHECK(u0.slots[0].tool == 4);
    CHECK(u0.slots[1].state == SlotCell::State::Empty);
    CHECK(u0.slots[2].state == SlotCell::State::Hint);
    CHECK(u0.slots[2].material == "ABS");
    CHECK(u0.slots[3].state == SlotCell::State::Unknown);
    CHECK(u0.slots[3].status == "loading");
    const UnitCard& u1 = v.units[1];
    CHECK(u1.ace == 1);
    CHECK(u1.slots[3].state == SlotCell::State::Loaded);
    CHECK(u1.slots[3].source == ToolSlot::Source::Override);
    CHECK(u1.slots[3].tool == 11);
    CHECK(u1.humidity < 0);

    REQUIRE(v.heads.size() == 4);
    CHECK(v.heads[0].feed == HeadRow::Feed::AnyUnit);
    CHECK(v.heads[0].loaded_ace == 0);
    CHECK(v.heads[0].loaded_slot == 0);
    CHECK(v.heads[1].loaded_ace == -1);
    CHECK(v.heads[2].feed == HeadRow::Feed::HandFed);
    CHECK(v.heads[2].material == "TPU");
    CHECK(v.heads[3].nozzle == Approx(0.6));
}

TEST_CASE("multiACE device: head mode wiring is head -> unit", "[MultiAce]")
{
    FakePrinter p;
    p.route(version_url(ORIGIN), 200, "1.95");
    p.route(livedata_url(ORIGIN), 200, LIVEDATA_HEAD);
    p.route(inbox_url(ORIGIN), 200, R"({"pending": false})");

    const DeviceRead d = read_device(ORIGIN, p.transport());
    REQUIRE(d.read.outcome == ReadOutcome::Ok);
    CHECK(d.inbox.kind == InboxStatus::Kind::Empty);
    const DeviceView v = make_view(d.read.loadout);
    CHECK(v.mode == "head");
    REQUIRE(v.heads.size() == 4);
    CHECK(v.heads[0].feed == HeadRow::Feed::Unit);
    CHECK(v.heads[0].ace == 1); // head_ace maps head -> unit, not the reverse
    CHECK(v.heads[1].feed == HeadRow::Feed::Unit);
    CHECK(v.heads[1].ace == 0);
    CHECK(v.heads[2].feed == HeadRow::Feed::Unknown);
    CHECK(v.heads[3].feed == HeadRow::Feed::SideFeeder);
    CHECK(v.heads[3].colour == "#123456");

    // connected_aces null: unknown, not "disconnected". Only the unit with a reported slot gets a card.
    REQUIRE(v.units.size() == 1);
    CHECK(v.units[0].ace == 1);
    CHECK(v.units[0].connected == -1);
    CHECK(v.units[0].slots[1].state == SlotCell::State::Loaded);
    CHECK(v.units[0].slots[1].source == ToolSlot::Source::Known);
}

TEST_CASE("multiACE device: a unit the dashboard says is off", "[MultiAce]")
{
    FakePrinter p;
    p.route(livedata_url(ORIGIN), 200, R"({"live_slots": [], "head_ctx": {"mode": "multi", "connected_aces": [0]}})");
    p.route(state_url(ORIGIN), 200, R"({"display_index_base": 0, "aces": [
        {"idx": 0, "connected": true, "slots": []},
        {"idx": 1, "connected": false, "slots": [{"idx": 0, "state": "ready", "material": "PLA", "source": "derived"}]}]})");
    const DeviceRead d = read_device(ORIGIN, p.transport());
    REQUIRE(d.read.outcome == ReadOutcome::Ok);
    CHECK(d.inbox.kind == InboxStatus::Kind::NoInbox); // no route: the fake answers 404
    const DeviceView v = make_view(d.read.loadout);
    CHECK(v.display_index_base == 0);
    CHECK(display_index(2, v.display_index_base) == 2);
    REQUIRE(v.units.size() == 2);
    CHECK(v.units[0].connected == 1);
    CHECK(v.units[1].ace == 1);
    CHECK(v.units[1].connected == 0);
    // A unit that is off shows no spool from an old label.
    CHECK(v.units[1].slots[0].state == SlotCell::State::Unknown);
}

TEST_CASE("multiACE device: normal mode and failures", "[MultiAce]")
{
    SECTION("normal mode: heads on the stock feed")
    {
        FakePrinter p;
        p.route(livedata_url(ORIGIN), 200, R"({"live_slots": [], "head_ctx": {"mode": "normal", "connected_aces": []}})");
        p.route(inbox_url(ORIGIN), 200, R"({"pending": 0})");
        const DeviceRead d = read_device(ORIGIN, p.transport());
        CHECK(d.read.outcome == ReadOutcome::NormalMode);
        CHECK(d.inbox.kind == InboxStatus::Kind::Empty);
        const DeviceView v = make_view(d.read.loadout);
        CHECK(v.units.empty());
        for (const HeadRow& h : v.heads)
            CHECK(h.feed == HeadRow::Feed::Stock);
    }
    SECTION("no answer at all: the inbox is not asked")
    {
        FakePrinter p;
        p.unreachable(version_url(ORIGIN));
        const DeviceRead d = read_device(ORIGIN, p.transport());
        CHECK(d.read.outcome == ReadOutcome::NetworkError);
        CHECK(d.inbox.kind == InboxStatus::Kind::Unknown);
        CHECK(p.seen.size() == 1);
    }
    SECTION("cancelled before the first request")
    {
        FakePrinter p;
        const DeviceRead d = read_device(ORIGIN, p.transport(), []() { return true; });
        CHECK(d.read.outcome == ReadOutcome::Cancelled);
        CHECK(p.seen.empty());
    }
    SECTION("an old multiACE without the loadout")
    {
        FakePrinter p;
        p.route(version_url(ORIGIN), 200, R"({"version": "1.10"})");
        const DeviceRead d = read_device(ORIGIN, p.transport());
        CHECK(d.read.outcome == ReadOutcome::NoLoadout);
        CHECK(d.inbox.kind == InboxStatus::Kind::NoInbox);
        CHECK(p.only_gets());
    }
}

TEST_CASE("multiACE device: inbox status from the probe", "[MultiAce]")
{
    Verdict v;
    v.outcome = Outcome::Ok;
    v.status  = 405; // a web server that does not take GET: says nothing about the inbox
    CHECK(inbox_status_of(v).kind == InboxStatus::Kind::Unknown);
    v.status       = 200;
    v.pending      = true;
    v.pending_name = "cube.gcode";
    CHECK(inbox_status_of(v).kind == InboxStatus::Kind::Waiting);
    CHECK(inbox_status_of(v).name == "cube.gcode");
    v.outcome = Outcome::NetworkError;
    CHECK(inbox_status_of(v).kind == InboxStatus::Kind::Unknown);
}

TEST_CASE("multiACE: the preflight opens after a send unless switched off", "[MultiAce]")
{
    CHECK(open_preflight_after_send(""));
    CHECK(open_preflight_after_send("1"));
    CHECK_FALSE(open_preflight_after_send("0"));
    CHECK_FALSE(open_preflight_after_send("false"));
}

TEST_CASE("multiACE device: engine status names (head_source, dryer_status, unit_name)", "[MultiAce]")
{
    FakePrinter p;
    p.route(livedata_url(ORIGIN), 200, R"({"live_slots": [{"ace": 0, "slot": 2, "material": "PLA", "color": "#112233"}],
        "head_ctx": {"mode": "multi", "connected_aces": [0]}})");
    p.route(state_url(ORIGIN), 200, R"({
        "head_source": {"0": null, "1": {"ace_index": 0, "slot": 2, "type": "PLA"}, "2": {"ace_index": 7, "slot": 0}},
        "aces": [{"idx": 0, "connected": true, "unit_name": "Left shelf", "humidity": null, "temp": 41,
                  "dryer_status": {"status": "drying"}, "slots": [{"index": 2, "status": "ready", "material": "PLA"}]}]})");
    const DeviceRead d = read_device(ORIGIN, p.transport());
    REQUIRE(d.read.outcome == ReadOutcome::Ok);
    const DeviceView v = make_view(d.read.loadout);
    REQUIRE(v.units.size() == 1);
    CHECK(v.units[0].name == "Left shelf");
    CHECK(v.units[0].dryer == "drying");
    CHECK(v.units[0].humidity < 0); // null: not reported
    CHECK(v.units[0].temperature == Approx(41));
    CHECK(v.units[0].slots[2].status == "ready");
    CHECK(v.heads[0].loaded_ace == -1);
    CHECK(v.heads[1].loaded_ace == 0);
    CHECK(v.heads[1].loaded_slot == 2);
    CHECK(v.heads[2].loaded_ace == -1); // unit 7 does not exist: ignored

    SECTION("an idle dryer shows nothing")
    {
        FakePrinter q;
        q.route(livedata_url(ORIGIN), 200, R"({"live_slots": [], "head_ctx": {"mode": "multi"}})");
        q.route(state_url(ORIGIN), 200, R"({"aces": [{"idx": 0, "dryer": "off", "slots": []}]})");
        const DeviceView w = make_view(read_device(ORIGIN, q.transport()).read.loadout);
        REQUIRE(w.units.size() == 1);
        CHECK(w.units[0].dryer.empty());
    }
}

TEST_CASE("multiACE device: the tab redraws only when something it shows changed", "[MultiAce]")
{
    FakePrinter p;
    p.route(livedata_url(ORIGIN), 200, LIVEDATA_MULTI);
    p.route(state_url(ORIGIN), 200, STATE_MULTI);
    const DeviceRead a = read_device(ORIGIN, p.transport());
    const DeviceRead b = read_device(ORIGIN, p.transport());
    const DeviceView va = make_view(a.read.loadout);
    DeviceView       vb = make_view(b.read.loadout);
    CHECK(view_signature(va, a.inbox) == view_signature(vb, b.inbox));

    InboxStatus waiting;
    waiting.kind = InboxStatus::Kind::Waiting;
    waiting.name = "a.gcode";
    CHECK(view_signature(va, a.inbox) != view_signature(va, waiting));

    vb.units[0].slots[0].colour = "#000000";
    CHECK(view_signature(va, a.inbox) != view_signature(vb, b.inbox));
}
