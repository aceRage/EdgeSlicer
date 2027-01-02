#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkListCompat.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// The Work List's compatibility checks and "Any <model>" pools (tests/design_work_list_queue.md,
// section 5, PR 6). Printer rows are shaped as RemoteAccess::api_printers writes them; no printer,
// no network, no data dir.

namespace {

constexpr Time NOW = 1800000000;

json toolhead(const std::string& type, const std::string& colour, bool loaded = true, double nozzle = 0.4)
{
    return json{ { "type", type }, { "color", colour }, { "loaded", loaded }, { "nozzle", nozzle } };
}

json u1_row(const std::string& id = "sm:U1-0001", const std::string& status = "standby")
{
    return json{ { "id", id },
                 { "name", "U1 " + id.substr(id.size() - 4) },
                 { "kind", "snapmaker" },
                 { "model_key", "Snapmaker U1" },
                 { "model", "Snapmaker U1" },
                 { "online", true },
                 { "watched", true },
                 { "status", status },
                 { "status_at", NOW - 2 },
                 { "stale", false },
                 { "toolheads",
                   { toolhead("PLA", "#FF0000"), toolhead("PETG", "#00FF00"), toolhead("", "", false), toolhead("TPU", "#FFFFFF") } } };
}

json bambu_row()
{
    json ams  = json::array();
    json unit = { { "id", "0" }, { "nozzle", 0 }, { "type", 1 }, { "trays", json::array() } };
    unit["trays"].push_back({ { "id", "0" }, { "exists", true }, { "type", "PLA" }, { "color", "#1E7A3C" } });
    unit["trays"].push_back({ { "id", "1" }, { "exists", false }, { "type", "" }, { "color", "" } });
    unit["trays"].push_back({ { "id", "2" }, { "exists", true }, { "type", "PETG" }, { "color", "#000000" } });
    ams.push_back(unit);
    return json{ { "id", "01P00A000000001" },
                 { "kind", "bambu" },
                 { "model_key", "Bambu Lab P1S" },
                 { "online", true },
                 { "watched", true },
                 { "status", "IDLE" },
                 { "status_source", "report" },
                 { "status_at", NOW - 2 },
                 { "has_ams", true },
                 { "ams", ams },
                 { "ext_spools", { { { "ams_id", "254" }, { "exists", true }, { "type", "ABS" }, { "color", "#FFFFFF" } } } },
                 { "nozzle_diameters", { 0.4 } },
                 { "nozzle_order", "extruder" } };
}

Job u1_job(const std::vector<Filament>& fil = { Filament{ 0, "PLA", "#FF0000", 5 } })
{
    Job j;
    j.id             = "j1";
    j.title          = "Bracket";
    j.model          = "Snapmaker U1";
    j.nozzles        = { 0.4 };
    j.filaments      = fil;
    j.target_printer = "sm:U1-0001";
    return j;
}

Job pool_job()
{
    Job j            = u1_job();
    j.target_printer = "";
    j.target_model   = "Snapmaker U1";
    return j;
}

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-compat-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string store() const { return (path / "worklist").string(); }
    std::string write(const std::string& name, const std::string& data) const
    {
        const fs::path          p = path / name;
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << data;
        return p.string();
    }
};

json add_body(long long rev, const std::string& file, const json& target, const std::string& type, double nozzle = 0.4)
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job",
                   { { "title", "Bracket" },
                     { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { nozzle } } } },
                     { "filaments", { { { "index", 0 }, { "type", type }, { "colour", "#FF0000" }, { "grams", 4.5 } } } },
                     { "target", target },
                     { "start", "manual" } } } };
}

json start_body(long long rev) { return json{ { "rev", rev }, { "confirm", true }, { "plate_clear", true } }; }

} // namespace

TEST_CASE("work list compat: nozzle diameters", "[WorkList]")
{
    struct Row
    {
        std::vector<double> job, printer;
        bool                unordered;
        Check               want;
    };
    const std::vector<Row> rows = {
        { { 0.4 }, {}, false, Check::NotChecked },                       // the printer does not say
        { {}, { 0.4 }, false, Check::NotChecked },                       // the file does not say
        { { 0.4 }, { 0.4 }, false, Check::Ok },
        { { 0.4 }, { 0.6 }, false, Check::Mismatch },
        { { 0.4 }, { 0.4, 0.4, 0.4, 0.4 }, false, Check::Ok },           // one-nozzle file on a U1
        { { 0.6 }, { 0.4, 0.4, 0.4, 0.4 }, false, Check::Mismatch },
        { { 0.4 }, { 0.4, 0.6, 0.4, 0.4 }, false, Check::NotChecked },   // depends on the toolhead
        { { 0.4, 0.6 }, { 0.4, 0.6 }, false, Check::Ok },
        { { 0.4, 0.6 }, { 0.6, 0.4 }, false, Check::Mismatch },          // extruder order counts
        { { 0.4, 0.6 }, { 0.6, 0.4 }, true, Check::Ok },                 // Bambu: a set
        { { 0.4, 0.8 }, { 0.6, 0.4 }, true, Check::Mismatch },
        { { 0.4 }, { 0.4004 }, false, Check::Ok },                       // float noise
    };
    for (size_t i = 0; i < rows.size(); ++i) {
        DYNAMIC_SECTION("row " << i)
        {
            CHECK(nozzle_check(rows[i].job, rows[i].printer, rows[i].unordered) == rows[i].want);
        }
    }
}

TEST_CASE("work list compat: nozzles from a printer row", "[WorkList]")
{
    Printer p = printer_from_row(u1_row(), NOW);
    CHECK(p.nozzles == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
    CHECK_FALSE(p.nozzles_unordered);
    // One toolhead that does not say: no list at all (never compare the wrong extruders).
    json r                    = u1_row();
    r["toolheads"][2]["nozzle"] = 0;
    CHECK(printer_from_row(r, NOW).nozzles.empty());
    // A Bambu row: the set of diameters; "extruder" order only for a one-nozzle printer.
    json b = bambu_row();
    p      = printer_from_row(b, NOW);
    CHECK(p.nozzles == std::vector<double>{ 0.4 });
    CHECK_FALSE(p.nozzles_unordered);
    b["nozzle_diameters"] = { 0.4, 0.6 };
    b["nozzle_order"]     = "any";
    p                     = printer_from_row(b, NOW);
    CHECK(p.nozzles_unordered);
    // The temp-only nozzles list (no diameter) says nothing.
    json m        = json{ { "id", "mr:1" }, { "nozzles", { { { "temp", 210 }, { "target", 0 } } } } };
    CHECK(printer_from_row(m, NOW).nozzles.empty());
}

TEST_CASE("work list compat: loaded slots from a printer row", "[WorkList]")
{
    Loaded l = loaded_from_row(u1_row());
    REQUIRE(l.known);
    CHECK(l.kind == "toolheads");
    REQUIRE(l.slots.size() == 4);
    CHECK(l.slots[1].type == "PETG");
    CHECK(l.slots[1].colour == "#00FF00");
    CHECK(l.slots[1].wire == "1");
    CHECK_FALSE(l.slots[2].loaded);

    l = loaded_from_row(bambu_row());
    REQUIRE(l.known);
    CHECK(l.kind == "ams");
    REQUIRE(l.slots.size() == 4);
    CHECK(l.slots[2].wire == "0-2");
    CHECK(l.slots[3].wire == "254-0");
    CHECK(l.slots[3].type == "ABS");

    // An AMS that has not reported yet: not known.
    json b = bambu_row();
    b.erase("ams");
    b.erase("ext_spools");
    CHECK_FALSE(loaded_from_row(b).known);
    // A row with no slot data at all (Moonraker, PrusaLink): not known.
    CHECK_FALSE(loaded_from_row(json{ { "id", "mr:1" } }).known);

    // An Elegoo CANVAS: positions over all trays.
    json c = json{ { "id", "elegoo:1" },
                   { "ams", { { { "id", "0" }, { "type", "canvas" }, { "name", "CANVAS 1" },
                                { "trays", { { { "id", "0" }, { "exists", true }, { "type", "PLA" }, { "color", "#1E7A3C" } },
                                             { { "id", "1" }, { "exists", false }, { "type", "" }, { "color", "" } } } } } } } };
    l = loaded_from_row(c);
    REQUIRE(l.known);
    CHECK(l.kind == "canvas");
    REQUIRE(l.slots.size() == 2);
    CHECK(l.slots[1].wire == "1");
}

TEST_CASE("work list compat: keys and used filaments", "[WorkList]")
{
    CHECK(type_key(" pla ") == "PLA");
    CHECK(type_key("PLA-CF") == type_key("pla cf"));
    CHECK(colour_key("ff0000") == "#FF0000");
    CHECK(colour_key("#ff0000aa") == "#FF0000");
    CHECK(colour_key("red").empty());
    CHECK(type_key("Sup.PLA") == type_key("PLA-S"));
    bool known = false;
    Job  j     = u1_job({ Filament{ 0, "PLA", "#FF0000", 5 }, Filament{ 1, "PETG", "#00FF00", 0 } });
    CHECK(used_filaments(j, &known).size() == 1);
    CHECK(known);
    j.filaments[0].grams = 0;
    used_filaments(j, &known);
    CHECK_FALSE(known); // two filaments, no grams: which ones print is not known
    j.filaments = { Filament{ 0, "PLA", "#FF0000", 0 } };
    CHECK(used_filaments(j, &known).size() == 1);
    CHECK(known);
}

// A U1 with mixed nozzles, and a project that prints filament 1 (red) on tool 2 at 0.6 mm and filament 2
// (white) on tool 1 at 0.4 mm: the size counts on the toolhead that holds the filament, not by position.
TEST_CASE("work list compat: a U1's nozzles are checked toolhead by toolhead", "[WorkList]")
{
    auto heads = [](std::vector<json> t) {
        json r         = u1_row();
        r["toolheads"] = t;
        return r;
    };
    auto moved = []() {
        Filament red{ 0, "PLA", "#FF0000", 5, 1 }, white{ 1, "PLA", "#FFFFFF", 5, 0 };
        red.nozzle   = 0.6;
        white.nozzle = 0.4;
        red.flow = white.flow = "standard";
        Job j                 = u1_job({ red, white });
        j.nozzles             = { 0.4, 0.6, 0.4, 0.4 };
        return j;
    };
    SECTION("the colours sit on the nozzles they were sliced for, whatever the position")
    {
        const Report a = check_job_row(moved(), heads({ toolhead("PLA", "#FFFFFF"), toolhead("PLA", "#FF0000", true, 0.6), toolhead("PLA", "#FFFF00") }), NOW);
        CHECK(a.state == "ok");
        REQUIRE(a.needs.size() == 2);
        CHECK(a.needs[0].slot == "T2");
        CHECK(a.needs[1].slot == "T1");
        const Report b = check_job_row(moved(), heads({ toolhead("PLA", "#FF0000", true, 0.6), toolhead("PLA", "#00FF00"), toolhead("PLA", "#FFFFFF") }), NOW);
        CHECK(b.state == "ok"); // 0.6, 0.4, 0.4 against the file's 0.4, 0.6, 0.4, 0.4
        CHECK(b.needs[0].slot == "T1");
        CHECK(b.needs[1].slot == "T3");
    }
    SECTION("the right colour on the wrong nozzle does not count")
    {
        // Red is on a 0.4 toolhead; the only 0.6 one holds blue: another colour, never the red spool.
        Report r = check_job_row(moved(), heads({ toolhead("PLA", "#FF0000"), toolhead("PLA", "#FFFFFF"), toolhead("PLA", "#0000FF", true, 0.6) }), NOW);
        CHECK(r.state == "warning");
        CHECK(r.colour == Check::Mismatch);
        CHECK(r.needs[0].slot == "T3");
        // The same colour on both sizes: the one that fits.
        r = check_job_row(moved(), heads({ toolhead("PLA", "#FF0000"), toolhead("PLA", "#FFFFFF"), toolhead("PLA", "#FF0000", true, 0.6) }), NOW);
        CHECK(r.state == "ok");
        CHECK(r.needs[0].slot == "T3");
    }
    SECTION("no toolhead with the size: a nozzle block that names it")
    {
        const Report r = check_job_row(moved(), heads({ toolhead("PLA", "#FF0000"), toolhead("PLA", "#FFFFFF") }), NOW);
        CHECK(r.block == Block::NozzleMismatch);
        CHECK(r.text.find("0.6 mm nozzle") != std::string::npos);
        CHECK(r.text.find("filament 1") != std::string::npos);
        // The only 0.6 toolhead is empty: the same.
        CHECK(check_job_row(moved(), heads({ toolhead("PLA", "#FF0000"), toolhead("PLA", "#FFFFFF"), toolhead("", "", false, 0.6) }), NOW).block ==
              Block::NozzleMismatch);
    }
    SECTION("a fixed mapping is held against its toolhead's nozzle")
    {
        Job        j   = moved();
        const json row = heads({ toolhead("PLA", "#FF0000", true, 0.6), toolhead("PLA", "#FFFFFF"), toolhead("PLA", "#FF0000") });
        j.mapping      = json{ { "kind", "slots" }, { "wire", "0:2,1:1" } };
        const Report r = check_job_row(j, row, NOW);
        CHECK(r.needs[0].verdict == "slot_nozzle");
        CHECK(r.block == Block::FilamentMismatch);
        CHECK(r.text.find("T3") != std::string::npos);
        j.mapping["wire"] = "0:0,1:1";
        CHECK(check_job_row(j, row, NOW).state == "ok");
    }
    SECTION("the flow type")
    {
        auto high = [](json t, const char* flow) {
            t["flow"] = flow;
            return t;
        };
        Job j               = moved();
        j.filaments[0].flow = "high_flow";
        json row = heads({ high(toolhead("PLA", "#FFFFFF"), "standard"), high(toolhead("PLA", "#FF0000", true, 0.6), "standard") });
        Report r = check_job_row(j, row, NOW);
        CHECK(r.block == Block::NozzleMismatch);
        CHECK(r.text.find("High Flow") != std::string::npos);
        row["toolheads"][1]["flow"] = "high_flow";
        CHECK(check_job_row(j, row, NOW).state == "ok");
        // A Standard slice prints on either; a file that does not say never passes on a Standard nozzle.
        j.filaments[0].flow = "standard";
        CHECK(check_job_row(j, row, NOW).state == "ok");
        row["toolheads"][1]["flow"] = "standard";
        j.filaments[0].flow         = "";
        CHECK(check_job_row(j, row, NOW).nozzle == Check::NotChecked);
        // The printer does not report the flow type: a High Flow slice is not checked.
        j.filaments[0].flow = "high_flow";
        row["toolheads"][1].erase("flow");
        CHECK(check_job_row(j, row, NOW).nozzle == Check::NotChecked);
    }
    SECTION("a job that does not say which nozzle a filament needs is not checked, never passed")
    {
        Job j                 = moved();
        j.filaments[0].nozzle = j.filaments[1].nozzle = 0;
        const Report r = check_job_row(j, heads({ toolhead("PLA", "#FFFFFF"), toolhead("PLA", "#FF0000", true, 0.6) }), NOW);
        CHECK(r.nozzle == Check::NotChecked);
        CHECK(r.state == "not_checked");
        // decide() goes by the toolhead check: sizes in another order are no mismatch by themselves.
        Printer p     = printer_from_row(heads({ toolhead("PLA", "#FF0000", true, 0.6), toolhead("PLA", "#FFFFFF") }), NOW);
        CHECK(p.nozzles_by_toolhead);
        const PlateToken token = make_token(p, "desktop", NOW);
        Context          ctx;
        ctx.now = NOW;
        CHECK(decide(moved(), p, Rule(), &token, Compat{ Check::Ok, Check::Ok, Check::Ok }, ctx, Trigger::Manual).start);
        CHECK(decide(moved(), p, Rule(), &token, Compat{ Check::Mismatch, Check::Ok, Check::Ok }, ctx, Trigger::Manual).reason == Block::NozzleMismatch);
    }
}

TEST_CASE("work list compat: one job on one printer", "[WorkList]")
{
    const json row = u1_row();
    SECTION("everything fits")
    {
        const Report r = check_job_row(u1_job(), row, NOW);
        CHECK(r.state == "ok");
        CHECK(r.block == Block::None);
        CHECK(r.nozzle == Check::Ok);
        CHECK(r.filament == Check::Ok);
        CHECK(r.colour == Check::Ok);
    }
    SECTION("a type nobody has loaded is a mismatch, in words")
    {
        const Report r = check_job_row(u1_job({ Filament{ 0, "ABS", "#FF0000", 5 } }), row, NOW);
        CHECK(r.state == "mismatch");
        CHECK(r.block == Block::FilamentMismatch);
        CHECK(r.text.find("no ABS loaded") != std::string::npos);
        CHECK(r.text.find("T2 PETG") != std::string::npos);
    }
    SECTION("an unused filament is not checked")
    {
        const Report r = check_job_row(u1_job({ Filament{ 0, "PLA", "#FF0000", 5 }, Filament{ 1, "ABS", "#000000", 0 } }), row, NOW);
        CHECK(r.state == "ok");
    }
    SECTION("a colour that differs: a warning for a person, a block for an automatic start")
    {
        const Report r = check_job_row(u1_job({ Filament{ 0, "PLA", "#0000FF", 5 } }), row, NOW);
        CHECK(r.state == "warning");
        CHECK(r.filament == Check::Ok);
        CHECK(r.colour == Check::Mismatch);
        CHECK(r.block == Block::None);
        Job j = u1_job({ Filament{ 0, "PLA", "#0000FF", 5 } });
        j.options["colour_match"] = "ignore";
        CHECK(check_job_row(j, row, NOW).state == "ok");
        j.options["colour_match"] = "closest";
        CHECK(check_job_row(j, row, NOW).colour == Check::Mismatch); // blue is not close to red
        j.filaments[0].colour = "#F01010";
        CHECK(check_job_row(j, row, NOW).colour == Check::Ok);
    }
    SECTION("the nozzle")
    {
        Job j          = u1_job();
        j.nozzles      = { 0.6 };
        const Report r = check_job_row(j, row, NOW);
        CHECK(r.block == Block::NozzleMismatch);
        CHECK(r.text.find("0.4 mm") != std::string::npos);
        CHECK(r.text.find("0.6 mm") != std::string::npos);
        j.nozzles = {};
        const Report n = check_job_row(j, row, NOW);
        CHECK(n.nozzle == Check::NotChecked);
        CHECK(n.state == "not_checked");
    }
    SECTION("the model")
    {
        Job j          = u1_job();
        j.model        = "Bambu Lab P1S";
        const Report r = check_job_row(j, row, NOW);
        CHECK(r.block == Block::ModelMismatch);
        CHECK(r.state == "mismatch");
    }
    SECTION("can't check: a row that is not watched, stale, old or offline")
    {
        json r       = row;
        r["watched"] = false;
        CHECK(check_job_row(u1_job(), r, NOW).state == "unknown");
        r            = row;
        r["stale"]   = true;
        CHECK(check_job_row(u1_job(), r, NOW).state == "unknown");
        r              = row;
        r["status_at"] = NOW - 3600;
        CHECK(check_job_row(u1_job(), r, NOW).state == "unknown");
        r           = row;
        r["online"] = false;
        const Report o = check_job_row(u1_job(), r, NOW);
        CHECK(o.state == "unknown");
        CHECK(o.text.find("offline") != std::string::npos);
        CHECK(o.filament == Check::NotChecked);
    }
    SECTION("a printer that reports no slots: not checked, never a pass")
    {
        json r = row;
        r.erase("toolheads");
        const Report n = check_job_row(u1_job(), r, NOW);
        CHECK(n.state == "not_checked");
        CHECK(n.filament == Check::NotChecked);
        CHECK(n.nozzle == Check::NotChecked);
        CHECK_FALSE(n.notes.empty());
    }
    SECTION("a fixed mapping is checked slot by slot; the sheet's choice replaces it")
    {
        Job j     = u1_job();
        j.mapping = json{ { "kind", "slots" }, { "wire", "0:1" } }; // PLA onto T2, which holds PETG
        Report r  = check_job_row(j, row, NOW);
        CHECK(r.block == Block::FilamentMismatch);
        CHECK(r.text.find("T2") != std::string::npos);
        j.mapping = json{ { "kind", "slots" }, { "wire", "0:2" } }; // T3 is empty
        CHECK(check_job_row(j, row, NOW).needs.at(0).verdict == "slot_empty");
        // The sheet's choice: its own checks judge the slot, ours go back to "some slot has PLA".
        override_mapping(j, json{ { "mapping", "0:1" } });
        CHECK(j.mapping == json("auto"));
        CHECK(check_job_row(j, row, NOW).state == "ok");
        Job k     = u1_job();
        k.mapping = json{ { "kind", "slots" }, { "wire", "0:1" } };
        override_mapping(k, json{ { "dry_run", true } }); // no mapping in the body: the stored one stays
        CHECK(check_job_row(k, row, NOW).block == Block::FilamentMismatch);
    }
    SECTION("Bambu: AMS trays and the external spool")
    {
        Job j          = u1_job({ Filament{ 0, "ABS", "#FFFFFF", 5 } });
        j.model        = "Bambu Lab P1S";
        j.target_printer = "01P00A000000001";
        Report r       = check_job_row(j, bambu_row(), NOW);
        CHECK(r.state == "ok");
        CHECK(r.needs.at(0).slot.find("External spool") == 0);
        j.mapping = json{ { "kind", "ams" }, { "wire", "0:0-2" } }; // the PETG tray
        CHECK(check_job_row(j, bambu_row(), NOW).block == Block::FilamentMismatch);
    }
}

TEST_CASE("work list compat: the start decision uses the checks", "[WorkList]")
{
    Printer p     = printer_from_row(u1_row(), NOW);
    p.state       = "idle";
    Rule rule;
    rule.auto_start = true;
    Context ctx;
    ctx.now                = NOW;
    ctx.paused             = false;
    ctx.minute_of_day      = 12 * 60;
    const PlateToken token = make_token(p, "desktop", NOW - 10);
    Job              j     = u1_job();
    j.auto_start           = true;
    Compat c{ Check::Ok, Check::Ok, Check::Mismatch };
    CHECK(decide(j, p, rule, &token, c, ctx, Trigger::Auto).reason == Block::FilamentMismatch);
    CHECK(decide(j, p, rule, &token, c, ctx, Trigger::Manual).start); // D9: the person saw the sheet
    c.colour = Check::NotChecked;
    CHECK(decide(j, p, rule, &token, c, ctx, Trigger::Auto).reason == Block::FilamentNotChecked);
    c.colour  = Check::Ok;
    j.nozzles = {};
    CHECK(decide(j, p, rule, &token, c, ctx, Trigger::Auto).reason == Block::NozzleNotChecked);
    CHECK(decide(j, p, rule, &token, c, ctx, Trigger::Manual).start);
    CHECK(block_passable(Block::NozzleNotChecked));
    CHECK(block_from_name(block_name(Block::NozzleNotChecked)) == Block::NozzleNotChecked);
}

TEST_CASE("work list compat: an \"Any <model>\" pool resolves to a free, compatible printer", "[WorkList]")
{
    Document d;
    json     rows = json::array({ u1_row("sm:U1-0001", "printing"), u1_row("sm:U1-0002"), bambu_row() });
    Pool     pool = resolve_pool(pool_job(), rows, d, NOW);
    CHECK(pool.printer == "sm:U1-0002");
    CHECK(pool.state == "ok");
    REQUIRE(pool.candidates.size() == 2); // the P1S is not of the model
    CHECK_FALSE(pool.candidates[0].eligible);
    CHECK(pool.candidates[0].reason == Block::PrinterBusy);
    CHECK(pool.candidates[0].text == "busy");

    // One of our own jobs is being sent to the idle one: the row may still say idle.
    Job sending              = u1_job();
    sending.id               = "other";
    sending.state            = State::Sending;
    sending.attempt.printer  = "sm:U1-0002";
    d.jobs.push_back(sending);
    pool = resolve_pool(pool_job(), rows, d, NOW);
    CHECK(pool.printer.empty());
    CHECK(pool.state == "waiting");
    d.jobs.clear();

    // A fully checked printer before a "not checked" one.
    json nodata = u1_row("sm:U1-0003");
    nodata.erase("toolheads");
    pool = resolve_pool(pool_job(), json::array({ nodata, u1_row("sm:U1-0004") }), d, NOW);
    CHECK(pool.printer == "sm:U1-0004");
    pool = resolve_pool(pool_job(), json::array({ nodata }), d, NOW);
    CHECK(pool.printer == "sm:U1-0003"); // still startable by a person, with the badge

    // Nobody can print it: in words, per printer.
    Job abs          = pool_job();
    abs.filaments[0].type = "ABS";
    pool = resolve_pool(abs, json::array({ u1_row("sm:U1-0001"), u1_row("sm:U1-0002") }), d, NOW);
    CHECK(pool.printer.empty());
    CHECK(pool.state == "mismatch");
    CHECK(pool.block == Block::FilamentMismatch);
    CHECK(pool.text.find("no ABS loaded") != std::string::npos);

    // No printer of the model at all.
    pool = resolve_pool(pool_job(), json::array({ bambu_row() }), d, NOW);
    CHECK(pool.state == "none");
    CHECK(pool.block == Block::NoPrinterOfModel);
    const json pj = pool_json(pool);
    CHECK(pj["pool"] == true);
    CHECK(pj["block"] == "no_printer_of_model");
}

TEST_CASE("work list compat: a pool whose printer is known only through the account says so", "[WorkList]")
{
    Document d;
    // The Device tab's connection through the Snapmaker account, as RemoteSend::list_hosts writes it.
    const json account = { { "id", "connect" }, { "kind", "connect" }, { "name", "Workshop U1" }, { "model", "Snapmaker U1" },
                           { "model_key", "Snapmaker U1" }, { "via", "cloud" }, { "lan_id", "sm:U1-0001" }, { "online", true },
                           { "can_upload", true }, { "can_print", true } };
    const std::string nothing = "No Snapmaker U1 is set up on this PC.";

    SECTION("nothing known")
    {
        const Pool pool = resolve_pool(pool_job(), json::array(), d, NOW);
        CHECK(pool.state == "none");
        CHECK(pool.text == nothing);
        CHECK_FALSE(pool.needs_address);
        CHECK(pool_json(pool)["needs_address"] == false);
    }
    SECTION("only the account knows it")
    {
        const Pool pool = resolve_pool(pool_job(), json::array({ account }), d, NOW);
        CHECK(pool.state == "none");
        CHECK(pool.block == Block::NoPrinterOfModel);
        CHECK(pool.printer.empty());
        CHECK(pool.candidates.empty()); // "connect" is never a target
        CHECK(pool.text == "Workshop U1 cannot be reached through the Snapmaker cloud right now. Check that it is on, or enter its address on your network.");
        CHECK(pool.needs_address);
        CHECK(pool_json(pool)["needs_address"] == true);
    }
    SECTION("the account and a LAN card: the card is the printer")
    {
        const Pool pool = resolve_pool(pool_job(), json::array({ account, u1_row("sm:U1-0001") }), d, NOW);
        CHECK(pool.state == "ok");
        CHECK(pool.printer == "sm:U1-0001");
        CHECK(pool.candidates.size() == 1);
        CHECK_FALSE(pool.needs_address);
    }
    SECTION("a LAN card only")
    {
        const Pool pool = resolve_pool(pool_job(), json::array({ u1_row("sm:U1-0001") }), d, NOW);
        CHECK(pool.printer == "sm:U1-0001");
        CHECK_FALSE(pool.needs_address);
    }
    SECTION("another model is connected through the account")
    {
        json other         = account;
        other["model"]     = "Snapmaker J1";
        other["model_key"] = "Snapmaker J1";
        const Pool pool    = resolve_pool(pool_job(), json::array({ other }), d, NOW);
        CHECK(pool.text == nothing);
        CHECK_FALSE(pool.needs_address);
    }
    SECTION("connected on this network, without a card yet")
    {
        json lan   = account;
        lan["via"] = "lan";
        CHECK(resolve_pool(pool_job(), json::array({ lan }), d, NOW).text ==
              "Workshop U1 is connected on the Device tab. The Work List needs its address on your network.");
    }
}

TEST_CASE("work list compat: the store's list and Start", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const json rows = json::array({ u1_row("sm:U1-0001"), u1_row("sm:U1-0002") });

    // A job needing ABS on a U1 that has none.
    Reply a = s.add(add_body(0, file, json{ { "printer", "sm:U1-0001" } }, "ABS"), u1_row("sm:U1-0001"), "desktop", NOW);
    REQUIRE(a.status == 200);
    const std::string blocked = a.body["id"];
    const long long   rev0    = s.snapshot().rev;
    Reply             l       = s.list(NOW, rows);
    REQUIRE(l.status == 200);
    CHECK(l.body["jobs"][0]["compat"]["state"] == "mismatch");
    CHECK(l.body["jobs"][0]["compat"]["block"] == "filament_mismatch");
    CHECK(s.snapshot().rev == rev0); // read time only
    CHECK_FALSE(s.list(NOW).body["jobs"][0].contains("compat"));

    Reply st = s.start(blocked, start_body(rev0), u1_row("sm:U1-0001"), true, NOW, rows);
    CHECK(st.status == 409);
    CHECK(st.body["code"] == "filament_mismatch");
    CHECK(st.body["error"].get<std::string>().find("no ABS loaded") != std::string::npos);
    CHECK(st.body["compat"]["state"] == "mismatch");
    CHECK(s.snapshot().jobs[0].state != State::Sending); // nothing went out
    CHECK(s.snapshot().rev == rev0);

    // A pool job: the list names the printer, a Start without one gets it suggested.
    a = s.add(add_body(s.snapshot().rev, file, json{ { "model", "Snapmaker U1" } }, "PLA"), json(), "desktop", NOW);
    REQUIRE(a.status == 200);
    const std::string pooled = a.body["id"];
    json              busy   = json::array({ u1_row("sm:U1-0001", "printing"), u1_row("sm:U1-0002") });
    l                        = s.list(NOW, busy);
    const json& pc           = l.body["jobs"][1]["compat"];
    CHECK(pc["pool"] == true);
    CHECK(pc["printer"] == "sm:U1-0002");
    st = s.start(pooled, start_body(s.snapshot().rev), json(), true, NOW, busy);
    CHECK(st.body["code"] == "printer_required");
    CHECK(st.body["suggested"] == "sm:U1-0002");
    // Started on the busy one: refused, with the free one suggested.
    json body       = start_body(s.snapshot().rev);
    body["printer"] = "sm:U1-0001";
    st              = s.start(pooled, body, busy[0], true, NOW, busy);
    CHECK(st.body["code"] == "printer_busy");
    CHECK(st.body["suggested"] == "sm:U1-0002");
    body["printer"] = "sm:U1-0002";
    st              = s.start(pooled, body, busy[1], true, NOW, busy);
    REQUIRE(st.status == 200);
    CHECK(st.body["compat"]["state"] == "ok");
}

TEST_CASE("work list compat: tools past the toolheads can be mapped, a multiACE plate's cannot", "[WorkList]")
{
    const std::string nozzles = "; nozzle_diameter = 0.4,0.4,0.4,0.4\n";
    const auto        mapped  = [](const std::string& text, int tool) {
        return WorkListPage::tool_can_be_mapped(WorkListPage::read_gcode_meta(text), tool, 4);
    };
    CHECK(mapped(nozzles + "; physical_extruder_map = 0\n", 5));
    CHECK(mapped(nozzles + "; physical_extruder_map = 0,1,2,3\n", 31));
    CHECK_FALSE(mapped(nozzles + "; physical_extruder_map = 0,1,2,3,0\n", 4));
    CHECK(mapped(nozzles + "; physical_extruder_map = 0,1,2,3,0\n", 3));
    CHECK_FALSE(mapped(nozzles, 4)); // the file does not say
    CHECK_FALSE(mapped("; physical_extruder_map = 0\n", 4));
    CHECK(mapped("", 0));
}

TEST_CASE("work list compat: the grams a file uses", "[WorkList]")
{
    const WorkListPage::FileMeta g = WorkListPage::read_gcode_meta("; filament_type = PLA;PETG\n; filament used [g] = 3.21, 0.00\nG28\n");
    CHECK(g.filament_grams == std::vector<double>{ 3.21, 0.0 });
    CHECK(WorkListPage::read_gcode_meta("; filament used [g] = 3.2,x\n").filament_grams.empty());
    const std::string settings = R"({"printer_model":"Bambu Lab P1S","filament_type":["PLA","PETG","ABS"]})";
    const std::string info     = R"(<config><plate><metadata key="index" value="1"/><filament id="2" type="PETG" color="#00FF00" used_m="1.2" used_g="3.50"/></plate>
<plate><filament id="1" type="PLA" color="#FF0000" used_m="1" used_g="9"/></plate></config>)";
    const WorkListPage::FileMeta m = WorkListPage::read_3mf_meta(settings, info);
    CHECK(m.filament_grams == std::vector<double>{ 0.0, 3.5, 0.0 }); // the first plate only
    const json b = WorkListPage::add_body("C:/x/Bracket.gcode.3mf", m, "", 0);
    CHECK(b["job"]["filaments"][1]["grams"] == 3.5);
    CHECK(b["job"]["filaments"][0]["grams"] == 0.0);
}

TEST_CASE("work list compat: a file's nozzle, flow type and amounts per tool", "[WorkList]")
{
    // Filaments put on other tools: the header lists everything by the G-code's tools.
    const std::string head = "; printer_model = Snapmaker U1\n; nozzle_diameter = 0.4,0.6,0.4,0.4\n; filament_type = PLA;PLA\n"
                             "; filament_colour = #F5F5F5;#D93A2B\n; filament_volume_type = standard,high_flow\n";
    TempDir                t;
    const std::string      now = t.write("now.gcode", head + "; filament used [g] = 3.10, 2.50\nT0\nG1 X1\nT1\nG1 X2\n");
    WorkListPage::FileMeta m   = WorkListPage::read_file_meta(now);
    WorkListPage::check_amounts(m, now);
    CHECK(m.filament_grams.size() == 2);
    const json job = WorkListPage::add_body(now, m, "sm:U1-0001", 0)["job"];
    CHECK(job["filaments"][0]["nozzle"] == 0.4);
    CHECK(job["filaments"][0]["flow"] == "standard");
    CHECK(job["filaments"][1]["nozzle"] == 0.6);
    CHECK(job["filaments"][1]["flow"] == "high_flow");
    CHECK_FALSE(job["filaments"][1].contains("tool")); // listed by tool already
    // Kept by the store's job.
    json in  = job;
    in["id"] = "j1";
    Job back;
    REQUIRE(job_from_json(in, back));
    REQUIRE(back.filaments.size() == 2);
    CHECK(back.filaments[1].flow == "high_flow");
    CHECK(wanted_nozzle(back, back.filaments[1]) == back.filaments[1].nozzle);

    // An older file lists the amounts by filament: tool 2 prints and says 0 g. Which ones print is not known.
    const std::string old = t.write("old.gcode", head + "; filament used [g] = 3.10, 0.00\nT1\nG1 X2\n");
    m                     = WorkListPage::read_file_meta(old);
    CHECK(m.filament_grams.size() == 2);
    WorkListPage::check_amounts(m, old);
    CHECK(m.filament_grams.empty());
}
