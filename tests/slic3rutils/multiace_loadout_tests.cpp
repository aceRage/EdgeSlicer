// Read from multiACE (docs/wiki/U1-multiACE.md, step 3): reading the loaded spools from multiACE, laying them out as the
// 20 tools of the "Snapmaker U1 multiACE" profile, and what OK does to the project's filaments. No printer and no
// network: the replies below are written for these tests (shaped as multiACE's LOADOUT_API describes them) and played
// back by a fake transport that also checks that only GET requests are ever made.

#include <catch2/catch.hpp>

#include "slic3r/Utils/MultiAceLoadout.hpp"

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::MultiAce;
using Source = ToolSlot::Source;

namespace {

// One reply per URL; anything else answers 404. Keeps every request.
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
    void unreachable(const std::string& url, const std::string& error)
    {
        Reply r;
        r.error = error;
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

// Two changers: ACE 0 slots 0 and 2 known, ACE 1 slot 3 known; one hand-fed head.
const char* const LIVEDATA_MULTI = R"({
  "live_slots": [
    {"ace": 0, "slot": 0, "material": "pla",  "color": "#FF8800"},
    {"ace": 0, "slot": 2, "material": "PETG", "color": "1188ff"},
    {"ace": 1, "slot": 3, "material": "PLA",  "color": [10, 20, 30]}
  ],
  "head_ctx": {
    "mode": "multi",
    "manual_heads": [{"head": 2, "material": "TPU", "color": "#000000"}],
    "head_nozzles": {"0": 0.4, "1": 0.4, "2": 0.4, "3": 0.6},
    "connected_aces": [0, 1],
    "some_future_key": {"x": 1}
  },
  "cost_params": {}
})";

// The dashboard: how the known slots are known, a brand, a derived label (hint) and an empty slot.
const char* const STATE_MULTI = R"({
  "display_index_base": 1,
  "mode": "multi",
  "aces": [
    {"idx": 0, "connected": true, "slots": [
      {"idx": 0, "state": "ready", "source": "rfid", "material": "PLA", "color": "#ff8800", "brand": "Anycubic", "subtype": "Silk"},
      {"idx": 1, "state": "ready", "source": "derived", "material": "ABS", "color": "#ffffff"},
      {"idx": 2, "state": "ready", "source": "override", "material": "PETG", "color": "#1188ff"},
      {"idx": 3, "state": "empty", "material": "PLA", "color": "#123456"}
    ]},
    {"idx": 1, "connected": true, "slots": [
      {"idx": 0, "state": "ready", "material": "ASA"},
      {"idx": 3, "state": "ready", "source": "rfid", "material": "PLA"}
    ]},
    {"idx": 2, "connected": false, "slots": [
      {"idx": 0, "state": "ready", "source": "derived", "material": "PLA", "color": "#00ff00"}
    ]}
  ],
  "toolheads": [{"idx": 0, "feeder": false, "material": "PLA", "color": "#ff8800"}]
})";

std::vector<FilamentSyncMatch::Candidate> presets()
{
    auto c = [](std::string name, std::string vendor, std::string type, std::string colour, bool system = true) {
        FilamentSyncMatch::Candidate x;
        x.name      = std::move(name);
        x.vendor    = std::move(vendor);
        x.type      = std::move(type);
        x.colour    = std::move(colour);
        x.is_system = system;
        return x;
    };
    return {
        c("Generic PLA @U1 0.4 nozzle", "Generic", "PLA", "#FFFFFF"),          // 0
        c("Generic PETG @U1 0.4 nozzle", "Generic", "PETG", "#FFFFFF"),        // 1
        c("Anycubic PLA Silk @U1 0.4 nozzle", "Anycubic", "PLA", "#C0C0C0"),   // 2
        c("Generic TPU @U1 0.4 nozzle", "Generic", "TPU", "#000000"),          // 3
        c("Generic ABS @U1 0.4 nozzle", "Generic", "ABS", "#FFFFFF"),          // 4
    };
}

Loadout parsed(const char* live, const char* state)
{
    Loadout l;
    REQUIRE(parse_loadout(live, state ? state : "", l));
    return l;
}

} // namespace

TEST_CASE("multiACE tool numbering follows the profile", "[MultiAce][multiace_loadout]")
{
    CHECK(tool_for_slot(0, 0) == 4);
    CHECK(tool_for_slot(0, 3) == 7);
    CHECK(tool_for_slot(1, 0) == 8);
    CHECK(tool_for_slot(3, 3) == 19);
    CHECK(tool_for_slot(4, 0) == -1);
    CHECK(tool_for_slot(0, 4) == -1);
    CHECK(tool_for_slot(-1, 0) == -1);

    const std::vector<ToolSlot> tools = empty_tools();
    REQUIRE(tools.size() == size_t(TOOL_COUNT));
    CHECK(tools[0].kind == ToolSlot::Kind::Head);
    CHECK(tools[3].head == 3);
    CHECK(tools[4].kind == ToolSlot::Kind::ChangerSlot);
    CHECK(tools[9].ace == 1);
    CHECK(tools[9].slot == 1);
    for (const ToolSlot& t : tools)
        CHECK_FALSE(t.loaded);
}

TEST_CASE("multiACE colours in every documented form", "[MultiAce][multiace_loadout]")
{
    CHECK(colour_of("#26A69A") == "#26a69a");
    CHECK(colour_of("26a69a") == "#26a69a");
    CHECK(colour_of("#26a69aff") == "#26a69a");
    CHECK(colour_of("#fa0") == "#ffaa00");
    CHECK(colour_of("[255, 0, 16]") == "#ff0010");
    CHECK(colour_of("") == "");
    CHECK(colour_of("red") == "");
    CHECK(colour_of("#12345") == "");
    CHECK(colour_of("[300, 0, 0]") == "");
}

TEST_CASE("multiACE loadout from livedata and state", "[MultiAce][multiace_loadout]")
{
    const Loadout l = parsed(LIVEDATA_MULTI, STATE_MULTI);
    CHECK(l.mode == "multi");
    CHECK(l.state_read);
    CHECK(l.display_index_base == 1);
    CHECK(l.connected_known);
    CHECK(l.connected_aces == std::vector<int>{ 0, 1 });
    REQUIRE(l.head_nozzles.size() == 4);
    CHECK(l.head_nozzles[3] == Approx(0.6));

    SECTION("known slots, with what state adds")
    {
        const ToolSlot& t4 = l.tools[4];
        CHECK(t4.loaded);
        CHECK(t4.source == Source::Rfid);
        CHECK(t4.reliable());
        CHECK(t4.material == "PLA"); // upper case
        CHECK(t4.colour == "#ff8800");
        CHECK(t4.brand == "Anycubic");
        CHECK(t4.subtype == "Silk");

        CHECK(l.tools[6].source == Source::Override);
        CHECK(l.tools[6].colour == "#1188ff");
        CHECK(l.tools[11].source == Source::Rfid);
        CHECK(l.tools[11].colour == "#0a141e"); // the [r, g, b] form
    }
    SECTION("hints: derived labels, and a label with no source")
    {
        CHECK(l.tools[5].hint());
        CHECK_FALSE(l.tools[5].reliable());
        CHECK(l.tools[5].material == "ABS");
        CHECK(l.tools[8].hint()); // ASA with no source at all
        CHECK(l.hint_count() == 2);
    }
    SECTION("an empty slot keeps its old label out")
    {
        CHECK_FALSE(l.tools[7].loaded);
        CHECK(l.tools[7].empty_reported);
    }
    SECTION("a disconnected changer gives no hints")
    {
        CHECK_FALSE(l.tools[12].loaded);
    }
    SECTION("heads: hand-fed only")
    {
        CHECK(l.tools[2].loaded);
        CHECK(l.tools[2].source == Source::HandFed);
        CHECK(l.tools[2].material == "TPU");
        // Head 0 is loaded from MMU 1 slot 1: it is that tool, not a spool of its own.
        CHECK_FALSE(l.tools[0].loaded);
        CHECK_FALSE(l.tools[1].loaded);
    }
    CHECK(l.reliable_count() == 4);
    CHECK(l.highest_loaded(false) == 11);
    CHECK(l.highest_loaded(true) == 11);
}

TEST_CASE("multiACE loadout without state: known slots only", "[MultiAce][multiace_loadout]")
{
    const Loadout l = parsed(LIVEDATA_MULTI, nullptr);
    CHECK_FALSE(l.state_read);
    CHECK(l.tools[4].source == Source::Known);
    CHECK(l.tools[4].reliable());
    CHECK(l.tools[4].brand.empty());
    CHECK(l.hint_count() == 0);
    CHECK(l.reliable_count() == 4);
}

TEST_CASE("multiACE loadout tolerates missing and odd fields", "[MultiAce][multiace_loadout]")
{
    SECTION("not JSON, or not an object")
    {
        Loadout l;
        CHECK_FALSE(parse_loadout("", "", l));
        CHECK_FALSE(parse_loadout("<html>nope</html>", "", l));
        CHECK_FALSE(parse_loadout("[1,2,3]", "", l));
        CHECK(l.tools.size() == size_t(TOOL_COUNT));
    }
    SECTION("an object with nothing in it")
    {
        const Loadout l = parsed("{}", nullptr);
        CHECK(l.mode.empty());
        CHECK(l.reliable_count() == 0);
        CHECK(l.highest_loaded(true) == -1);
    }
    SECTION("bad entries are skipped, duplicates keep the first")
    {
        const Loadout l = parsed(R"({
          "live_slots": [
            {"ace": 0, "slot": 1, "material": "PLA", "color": "#111111"},
            {"ace": 0, "slot": 1, "material": "PETG", "color": "#222222"},
            {"ace": 7, "slot": 0, "material": "PLA"},
            {"ace": "1", "slot": "2", "material": "PLA", "color": 12},
            {"ace": 0, "material": "PLA"},
            "garbage",
            {"ace": 3, "slot": 3, "material": null, "color": "#abcdef"}
          ],
          "head_ctx": "not an object"
        })",
                                 R"({"aces": "nope", "toolheads": 5, "display_index_base": 7})");
        CHECK(l.tools[5].material == "PLA");
        CHECK(l.tools[5].colour == "#111111");
        CHECK(l.tools[10].loaded); // string indices are read
        CHECK(l.tools[10].colour.empty());
        CHECK(l.tools[19].loaded);
        CHECK(l.tools[19].material.empty());
        CHECK(l.reliable_count() == 3);
        CHECK(l.display_index_base == 1); // clamped
    }
    SECTION("state with string-keyed maps and \"index\" / \"status\"")
    {
        const Loadout l = parsed(R"({"live_slots": [], "head_ctx": {"mode": "HEAD", "connected_aces": null}})",
                                 R"({"display_index_base": 0,
                                     "aces": {"1": {"slots": {"2": {"status": "ready", "source": "derived", "material": "petg",
                                                                     "color": [0, 0, 255]}}}}})");
        CHECK(l.mode == "head");
        CHECK_FALSE(l.connected_known);
        CHECK(l.display_index_base == 0);
        CHECK(l.tools[10].hint());
        CHECK(l.tools[10].material == "PETG");
        CHECK(l.tools[10].colour == "#0000ff");
    }
    SECTION("head mode: side-feeder heads from head_ctx and from state")
    {
        const Loadout l = parsed(R"({"live_slots": [], "head_ctx": {"mode": "head", "head_ace": {"0": 0},
                                     "feeders": [3, {"head": 1, "material": "PA", "color": "#808080"}]}})",
                                 R"({"toolheads": [{"idx": 3, "feeder": true, "material": "PLA", "color": "#ff0000"}]})");
        CHECK(l.tools[1].source == Source::HandFed);
        CHECK(l.tools[1].material == "PA");
        CHECK(l.tools[3].source == Source::HandFed);
        CHECK(l.tools[3].colour == "#ff0000");
        CHECK_FALSE(l.tools[0].loaded);
    }
}

TEST_CASE("multiACE version text", "[MultiAce][multiace_loadout]")
{
    CHECK(version_of(R"({"version": "1.97b"})") == "1.97b");
    CHECK(version_of(R"("1.95")") == "1.95");
    CHECK(version_of("1.90") == "1.90");
    CHECK(version_of("<html>404</html>").empty());
    CHECK(version_of("").empty());
    CHECK(version_of("{}").empty());
}

TEST_CASE("multiACE read: GET requests only, in order", "[MultiAce][multiace_loadout]")
{
    FakePrinter printer;
    printer.route(version_url(ORIGIN), 200, R"({"version": "1.97b"})");
    printer.route(livedata_url(ORIGIN), 200, LIVEDATA_MULTI);
    printer.route(state_url(ORIGIN), 200, STATE_MULTI);

    const ReadResult r = read_loadout(ORIGIN, printer.transport());
    CHECK(r.outcome == ReadOutcome::Ok);
    CHECK(r.version_answered);
    CHECK(r.loadout.version == "1.97b");
    CHECK(r.loadout.reliable_count() == 4);
    REQUIRE(printer.seen.size() == 3);
    CHECK(printer.seen[0].url == "http://10.1.2.3/multiace/api/version");
    CHECK(printer.seen[1].url == "http://10.1.2.3/multiace/api/preflight/livedata");
    CHECK(printer.seen[2].url == "http://10.1.2.3/multiace/api/state");
    CHECK(printer.only_gets());
}

TEST_CASE("multiACE read: what goes wrong", "[MultiAce][multiace_loadout]")
{
    SECTION("no printer at the address: one request, no more")
    {
        FakePrinter printer;
        printer.unreachable(version_url(ORIGIN), "Couldn't connect to server");
        const ReadResult r = read_loadout(ORIGIN, printer.transport());
        CHECK(r.outcome == ReadOutcome::NetworkError);
        CHECK(r.error == "Couldn't connect to server");
        CHECK(printer.seen.size() == 1);
    }
    SECTION("multiACE too old for the loadout")
    {
        FakePrinter printer;
        printer.route(version_url(ORIGIN), 200, R"({"version": "1.10"})");
        const ReadResult r = read_loadout(ORIGIN, printer.transport());
        CHECK(r.outcome == ReadOutcome::NoLoadout);
        CHECK(r.version_answered);
        CHECK(printer.seen.size() == 2);
    }
    SECTION("no multiACE at all")
    {
        FakePrinter printer; // every URL 404
        const ReadResult r = read_loadout(ORIGIN, printer.transport());
        CHECK(r.outcome == ReadOutcome::NoLoadout);
        CHECK_FALSE(r.version_answered);
    }
    SECTION("a server error carries its detail")
    {
        FakePrinter printer;
        printer.route(version_url(ORIGIN), 200, "1.97");
        printer.route(livedata_url(ORIGIN), 503, R"({"detail": "klippy not ready"})");
        const ReadResult r = read_loadout(ORIGIN, printer.transport());
        CHECK(r.outcome == ReadOutcome::HttpError);
        CHECK(r.status == 503);
        CHECK(r.detail == "klippy not ready");
    }
    SECTION("livedata that is not JSON")
    {
        FakePrinter printer;
        printer.route(version_url(ORIGIN), 200, "1.97");
        printer.route(livedata_url(ORIGIN), 200, "<html>oops</html>");
        CHECK(read_loadout(ORIGIN, printer.transport()).outcome == ReadOutcome::BadReply);
    }
    SECTION("state failing drops the hints only")
    {
        FakePrinter printer;
        printer.route(version_url(ORIGIN), 200, "1.97");
        printer.route(livedata_url(ORIGIN), 200, LIVEDATA_MULTI);
        printer.route(state_url(ORIGIN), 500, "boom");
        const ReadResult r = read_loadout(ORIGIN, printer.transport());
        CHECK(r.outcome == ReadOutcome::Ok);
        CHECK_FALSE(r.loadout.state_read);
        CHECK(r.loadout.hint_count() == 0);
        CHECK(r.loadout.reliable_count() == 4);
    }
    SECTION("normal mode feeds no head")
    {
        FakePrinter printer;
        printer.route(version_url(ORIGIN), 200, "1.97");
        printer.route(livedata_url(ORIGIN), 200, R"({"live_slots": [], "head_ctx": {"mode": "normal"}})");
        CHECK(read_loadout(ORIGIN, printer.transport()).outcome == ReadOutcome::NormalMode);
    }
    SECTION("cancelled before the first request")
    {
        FakePrinter printer;
        const ReadResult r = read_loadout(ORIGIN, printer.transport(), []() { return true; });
        CHECK(r.outcome == ReadOutcome::Cancelled);
        CHECK(printer.seen.empty());
    }
}

TEST_CASE("multiACE slot to filament preset", "[MultiAce][multiace_loadout]")
{
    const std::vector<FilamentSyncMatch::Candidate> c = presets();
    ToolSlot s;
    s.loaded = true;

    SECTION("brand, material and subtype: the vendor's own preset")
    {
        s.brand    = "Anycubic";
        s.material = "PLA";
        s.subtype  = "Silk";
        s.colour   = "#ff8800";
        CHECK(preset_query_name(s) == "Anycubic PLA Silk");
        CHECK(match_slot_preset(c, s).index == 2);
    }
    SECTION("no brand: the generic of the material")
    {
        s.material = "PETG";
        CHECK(preset_query_name(s) == "Generic PETG");
        const FilamentSyncMatch::Match m = match_slot_preset(c, s);
        CHECK(m.index == 1);
        CHECK(m.kind == FilamentSyncMatch::MatchKind::ExactName);
    }
    SECTION("an unknown brand falls back to the generic")
    {
        s.brand    = "NoSuchBrand";
        s.material = "ABS";
        s.colour   = "#00ff00";
        const FilamentSyncMatch::Match m = match_slot_preset(c, s);
        CHECK(m.index == 4);
        CHECK(m.kind == FilamentSyncMatch::MatchKind::Generic);
    }
    SECTION("a material nothing has keeps the preset")
    {
        s.material = "PEEK";
        CHECK(match_slot_preset(c, s).index == -1);
    }
    SECTION("no material, no match")
    {
        CHECK(preset_query_name(s).empty());
        CHECK(match_slot_preset(c, s).index == -1);
    }
    SECTION("an incompatible preset is never picked")
    {
        std::vector<FilamentSyncMatch::Candidate> c2 = c;
        c2[1].is_compatible = false;
        s.material          = "PETG";
        CHECK(match_slot_preset(c2, s).index == -1);
    }
}

TEST_CASE("multiACE: what OK does to the project", "[MultiAce][multiace_loadout]")
{
    const Loadout l = parsed(LIVEDATA_MULTI, STATE_MULTI);
    const std::vector<FilamentSyncMatch::Candidate> c = presets();

    SECTION("default ticks: reliable rows only, hints left out")
    {
        const std::vector<bool> take = default_take(l);
        REQUIRE(take.size() == size_t(TOOL_COUNT));
        CHECK(take[2]);
        CHECK(take[4]);
        CHECK_FALSE(take[5]); // hint
        CHECK(take[6]);
        CHECK_FALSE(take[7]); // empty
        CHECK_FALSE(take[8]); // hint
        CHECK(take[11]);
        CHECK_FALSE(take[0]);
    }
    SECTION("a plate with objects grows to the highest tool, never shrinks")
    {
        const ApplyPlan p = plan_apply(l, default_take(l), 4, false, c);
        CHECK(p.filament_count == 12);
        REQUIRE(p.changes.size() == 4);
        CHECK(p.changes[0].index == 2);
        CHECK(p.changes[0].colour == "#000000");
        CHECK(p.changes[0].preset == 3); // Generic TPU
        CHECK(p.changes[1].index == 4);
        CHECK(p.changes[1].preset == 2); // Anycubic PLA Silk
        CHECK(p.changes[2].index == 6);
        CHECK(p.changes[2].preset == 1);
        CHECK(p.changes[3].index == 11);
        CHECK(p.changes[3].colour == "#0a141e");

        const ApplyPlan keep = plan_apply(l, default_take(l), 16, false, c);
        CHECK(keep.filament_count == 16);
    }
    SECTION("an empty plate takes the highest tool + 1 exactly")
    {
        CHECK(plan_apply(l, default_take(l), 16, true, c).filament_count == 12);
        CHECK(plan_apply(l, default_take(l), 2, true, c).filament_count == 12);
    }
    SECTION("a ticked hint is used, an unticked reliable row is not")
    {
        std::vector<bool> take = default_take(l);
        take[5]  = true;  // the ABS hint
        take[11] = false; // drop T11
        const ApplyPlan p = plan_apply(l, take, 4, true, c);
        CHECK(p.filament_count == 7);
        REQUIRE(p.changes.size() == 4);
        CHECK(p.changes[2].index == 5);
        CHECK(p.changes[2].preset == 4); // Generic ABS
    }
    SECTION("rows that are not loaded are never taken, even ticked")
    {
        std::vector<bool> take(size_t(TOOL_COUNT), true);
        const ApplyPlan p = plan_apply(l, take, 1, true, c);
        CHECK(p.changes.size() == 6); // 4 reliable + 2 hints
        for (const FilamentChange& ch : p.changes)
            CHECK(l.tools[ch.index].loaded);
    }
    SECTION("nothing ticked changes nothing")
    {
        const ApplyPlan p = plan_apply(l, {}, 5, true, c);
        CHECK(p.changes.empty());
        CHECK(p.filament_count == 5);
    }
    SECTION("never more than the profile's 20 tools, a larger project keeps its count")
    {
        Loadout full;
        REQUIRE(parse_loadout(R"({"live_slots": [{"ace": 3, "slot": 3, "material": "PLA"}]})", "", full));
        CHECK(plan_apply(full, default_take(full), 1, true, c).filament_count == 20);
        CHECK(plan_apply(full, default_take(full), 24, false, c).filament_count == 24);
    }
}
