#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkList.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <string>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

using namespace Slic3r;
using namespace Slic3r::WorkListPage;
using json = nlohmann::json;
using Kind = Message::Kind;

// The Work List tab's messages and file reading (tests/design_work_list_queue.md, PR 3).

TEST_CASE("Work List page: plain messages", "[WorkList]")
{
    CHECK(parse_message("worklist_get").kind == Kind::Get);
    CHECK(parse_message("worklist_history").kind == Kind::History);
    Message p = parse_message("worklist_pause:1");
    CHECK(p.kind == Kind::Pause);
    CHECK(p.paused);
    p = parse_message("worklist_pause:0");
    CHECK(p.kind == Kind::Pause);
    CHECK_FALSE(p.paused);
    CHECK(parse_message("worklist_pause:2").kind == Kind::Invalid);
    CHECK(parse_message("worklist_pause").kind == Kind::Invalid);
}

TEST_CASE("Work List page: no message starts or sends a job without the confirm sheet", "[WorkList]")
{
    for (const char* raw : { "worklist_start", "worklist_start:j1", "worklist_start:0:j1", "worklist_send:j1", "worklist_run:j1",
                             // PR 5: a Start names the job and its rev and carries the person's tick.
                             "worklist_start:{\"id\":\"j1\",\"rev\":1}",
                             "worklist_start:{\"id\":\"j1\",\"rev\":1,\"plate_clear\":false}",
                             "worklist_start:{\"id\":\"j1\",\"rev\":1,\"plate_clear\":\"yes\"}",
                             "worklist_start:{\"id\":\"j1\",\"plate_clear\":true}",
                             "worklist_start:{\"id\":\"../x\",\"rev\":1,\"plate_clear\":true}",
                             "worklist_start:{\"id\":\"j1\",\"rev\":1,\"plate_clear\":true,\"printer\":\"host\"}",
                             "worklist_start:{\"id\":\"j1\",\"rev\":1,\"plate_clear\":true,\"mapping\":\"0:1;x\"}",
                             "worklist_dispatch:j1", "worklist_print:j1", "worklist_plate_clear_and_start:sm:U1",
                             // PR 7: start may be manual or auto, nothing else.
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"start\":\"always\"}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"state\":\"ready\"}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"mapping\":[0]}" })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    // An edit may carry other fields, but only the editable ones reach the hub.
    const Message m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":3,\"hold\":true,\"start\":\"auto\",\"state\":\"ready\"}");
    REQUIRE(m.kind == Kind::Edit);
    CHECK(m.body == json({ { "rev", 3 }, { "hold", true }, { "start", "auto" } })); // PR 7: the start rule is editable
}

TEST_CASE("Work List page: plate and add files take ids with colons", "[WorkList]")
{
    Message m = parse_message("worklist_plate:sm:U1-0001");
    CHECK(m.kind == Kind::Plate);
    CHECK(m.id == "sm:U1-0001");
    m = parse_message("worklist_plate:01P00A123456789");
    CHECK(m.kind == Kind::Plate);
    CHECK(parse_message("worklist_plate:").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:host").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:connect").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:sm:../x").kind == Kind::Invalid);

    m = parse_message("worklist_add_files");
    CHECK(m.kind == Kind::AddFiles);
    CHECK(m.id.empty());
    m = parse_message("worklist_add_files:ph:moon-1");
    CHECK(m.kind == Kind::AddFiles);
    CHECK(m.id == "ph:moon-1");
    CHECK(parse_message("worklist_add_files:a b").kind == Kind::Invalid);
}

TEST_CASE("Work List page: move and remove carry the revision", "[WorkList]")
{
    Message m = parse_message("worklist_move:7:j2:j1");
    REQUIRE(m.kind == Kind::Move);
    CHECK(m.rev == 7);
    CHECK(m.id == "j2");
    CHECK(m.before == "j1");
    m = parse_message("worklist_move:7:j2:");
    REQUIRE(m.kind == Kind::Move);
    CHECK(m.before.empty());
    CHECK(parse_message("worklist_move:7:j2:j2").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move::j2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:-1:j2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:7:j/2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:7:j2").kind == Kind::Invalid);

    m = parse_message("worklist_remove:4:j9");
    REQUIRE(m.kind == Kind::Remove);
    CHECK(m.rev == 4);
    CHECK(m.id == "j9");
    CHECK(parse_message("worklist_remove:4:").kind == Kind::Invalid);
    CHECK(parse_message("worklist_remove:x:j9").kind == Kind::Invalid);
    CHECK(parse_message("worklist_remove:4:../j9").kind == Kind::Invalid);
}

TEST_CASE("Work List page: edits", "[WorkList]")
{
    Message m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"note\":\"blue first\",\"target\":{\"printer\":\"sm:U1-2\"}}");
    REQUIRE(m.kind == Kind::Edit);
    CHECK(m.id == "j1");
    CHECK(m.rev == 2);
    CHECK(m.body == json({ { "rev", 2 }, { "note", "blue first" }, { "target", { { "printer", "sm:U1-2" } } } }));
    m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"model\":\"Snapmaker U1\"}}");
    CHECK(m.kind == Kind::Edit);
    m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"not_before\":1800000000}");
    CHECK(m.kind == Kind::Edit);

    // Refused: no id, no rev, wrong types, nothing to change, a target that is not one thing.
    for (const char* raw : { "worklist_edit:{\"rev\":2,\"hold\":true}", "worklist_edit:{\"id\":\"j1\",\"hold\":true}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":\"2\",\"hold\":true}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"hold\":\"yes\"}", "worklist_edit:{\"id\":\"j1\",\"rev\":2}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"printer\":\"host\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"printer\":\"sm:a\",\"model\":\"U1\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"model\":\"\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"not_before\":-5}", "worklist_edit:[1,2]", "worklist_edit:{bad" })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    CHECK(parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"note\":\"" + std::string(1001, 'x') + "\"}").kind == Kind::Invalid);
}

TEST_CASE("Work List page: garbage is refused", "[WorkList]")
{
    for (const char* raw : { "", "worklist_", "worklist_getx", "printers_get", "WORKLIST_GET", "worklist_get " })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    CHECK(parse_message("worklist_get" + std::string(70000, ' ')).kind == Kind::Invalid);
}

TEST_CASE("Work List page: a printer's address", "[WorkList]")
{
    const Message m = parse_message(R"(worklist_add_address:{"address":"192.0.2.10:7125"})");
    CHECK(m.kind == Kind::AddAddress);
    CHECK(m.address == "192.0.2.10:7125");
    CHECK(parse_message(R"(worklist_add_address:{"address":"u1.local"})").kind == Kind::AddAddress);
    for (const char* bad : { "worklist_add_address:", "worklist_add_address:192.0.2.10", R"(worklist_add_address:{"address":""})",
                             R"(worklist_add_address:{"address":7})", R"(worklist_add_address:{"address":"http://192.0.2.10/x"})",
                             R"(worklist_add_address:{"address":"192.0.2.10 x"})" })
        CHECK(parse_message(bad).kind == Kind::Invalid);
}

TEST_CASE("Work List page: durations", "[WorkList]")
{
    CHECK(parse_duration("1h 2m 3s") == 3723);
    CHECK(parse_duration("1d 0h 5m 0s") == 86700);
    CHECK(parse_duration("45s") == 45);
    CHECK(parse_duration("") == 0);
    CHECK(parse_duration("12") == 0);
    CHECK(parse_duration("1x") == 0);
}

TEST_CASE("Work List page: what a .gcode says about itself", "[WorkList]")
{
    const std::string text = "; generated by EdgeSlicer\n"
                             "; estimated printing time (normal mode) = 1h 2m 3s\n"
                             "G1 X0\n"
                             "; printer_model = Snapmaker U1\n"
                             "; nozzle_diameter = 0.4,0.4,0.4,0.4\n"
                             "; filament_type = PLA;PETG\n"
                             "; filament_colour = #FF0000;#00FF00\n";
    const FileMeta m = read_gcode_meta(text);
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.nozzles == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
    CHECK(m.filament_types == std::vector<std::string>{ "PLA", "PETG" });
    CHECK(m.filament_colours == std::vector<std::string>{ "#FF0000", "#00FF00" });
    CHECK(m.estimated_time_s == 3723);

    // A broken nozzle list is no list; missing lines leave fields empty.
    const FileMeta b = read_gcode_meta("; nozzle_diameter = 0.4,abc\nG28\n");
    CHECK(b.nozzles.empty());
    CHECK(b.printer_model.empty());
    CHECK(b.estimated_time_s == 0);
}

TEST_CASE("Work List page: add body", "[WorkList]")
{
    FileMeta m;
    m.printer_model    = "Snapmaker U1";
    m.nozzles          = { 0.4 };
    m.filament_types   = { "PLA", "PETG" };
    m.filament_colours = { "#FF0000" };
    m.estimated_time_s = 60;
    json b = add_body("C:/x/y/Cube.gcode", m, "", 5);
    CHECK(b["rev"] == 5);
    CHECK(b["file"] == "C:/x/y/Cube.gcode");
    CHECK(b["job"]["title"] == "Cube.gcode");
    CHECK(b["job"]["start"] == "manual");
    CHECK(b["job"]["target"] == json({ { "model", "Snapmaker U1" } }));
    CHECK(b["job"]["sliced_for"]["printer_model"] == "Snapmaker U1");
    REQUIRE(b["job"]["filaments"].size() == 2);
    CHECK(b["job"]["filaments"][1]["type"] == "PETG");
    CHECK(b["job"]["filaments"][1]["colour"] == "");

    b = add_body("C:\\x\\Plate 1.gcode", m, "sm:U1-1", 0);
    CHECK(b["job"]["title"] == "Plate 1.gcode");
    CHECK(b["job"]["target"] == json({ { "printer", "sm:U1-1" } }));
}

TEST_CASE("Work List page: reading a file's head and tail", "[WorkList]")
{
    namespace fs        = boost::filesystem;
    const fs::path dir  = fs::temp_directory_path() / fs::unique_path("worklist_page_%%%%-%%%%");
    fs::create_directories(dir);
    const fs::path file = dir / "big.gcode";
    {
        boost::nowide::ofstream f(file.string(), std::ios::binary);
        f << "; printer_model = Snapmaker U1\n";
        const std::string filler(1000, 'G');
        for (int i = 0; i < 600; ++i) f << filler << "\n"; // ~600 KB: the middle is not read
        f << "; filament_type = PLA\n; estimated printing time (normal mode) = 2m 0s\n";
    }
    const FileMeta m = read_file_meta(file.string());
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.filament_types == std::vector<std::string>{ "PLA" });
    CHECK(m.estimated_time_s == 120);
    CHECK(read_file_meta((dir / "missing.gcode").string()).printer_model.empty());
    CHECK(read_file_meta((dir / "x.gcode.3mf").string()).printer_model.empty());
    fs::remove_all(dir);
}

TEST_CASE("Work List page: what a .gcode.3mf says about itself", "[WorkList]")
{
    const std::string settings = R"({"printer_model": "Bambu Lab H2C", "nozzle_diameter": ["0.4", "0.6"],
        "filament_type": ["PLA", "PETG"], "filament_colour": ["#FFFFFF", "#000000"], "layer_height": "0.2"})";
    const std::string info = R"(<config><plate><metadata key="index" value="1"/><metadata key="prediction" value="3725"/>
        <metadata key="weight" value="12.3"/></plate></config>)";
    FileMeta m = read_3mf_meta(settings, info);
    CHECK(m.printer_model == "Bambu Lab H2C");
    CHECK(m.nozzles == std::vector<double>{ 0.4, 0.6 });
    CHECK(m.filament_types == std::vector<std::string>{ "PLA", "PETG" });
    CHECK(m.filament_colours == std::vector<std::string>{ "#FFFFFF", "#000000" });
    CHECK(m.estimated_time_s == 3725);
    // Nothing readable: empty, never a guess.
    m = read_3mf_meta("", "");
    CHECK(m.printer_model.empty());
    CHECK(m.estimated_time_s == 0);
    m = read_3mf_meta("not json", R"(<metadata key="prediction" value="12x"/>)");
    CHECK(m.printer_model.empty());
    CHECK(m.estimated_time_s == 0);
    m = read_3mf_meta(R"({"printer_model": ["Snapmaker U1"], "nozzle_diameter": ["0.4", "zero"]})", "");
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.nozzles.empty());

    // A real archive, as the picker hands it over.
    namespace fs        = boost::filesystem;
    const fs::path dir  = fs::temp_directory_path() / fs::unique_path("worklist_3mf_%%%%-%%%%");
    fs::create_directories(dir);
    const fs::path file = dir / "Plate 1.gcode.3mf";
    {
        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        REQUIRE(open_zip_writer(&zip, file.string()));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/project_settings.config", settings.data(), settings.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/slice_info.config", info.data(), info.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        close_zip_writer(&zip);
    }
    m = read_file_meta(file.string());
    CHECK(m.printer_model == "Bambu Lab H2C");
    CHECK(m.estimated_time_s == 3725);
    // Upper-case extension, as Windows Explorer may show it.
    const fs::path upper = dir / "PLATE.GCODE.3MF";
    fs::copy_file(file, upper);
    CHECK(read_file_meta(upper.string()).printer_model == "Bambu Lab H2C");
    // No project settings: the model comes from the plate's G-code head.
    const fs::path bare = dir / "bare.gcode.3mf";
    {
        const std::string gcode = "; HEADER_BLOCK_START\n; printer_model = Snapmaker U1\n; filament_type = PLA\nG28\n";
        mz_zip_archive    zip;
        mz_zip_zero_struct(&zip);
        REQUIRE(open_zip_writer(&zip, bare.string()));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/plate_1.gcode", gcode.data(), gcode.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        close_zip_writer(&zip);
    }
    m = read_file_meta(bare.string());
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.filament_types == std::vector<std::string>{ "PLA" });
    // Not a zip at all.
    const fs::path junk = dir / "junk.gcode.3mf";
    {
        boost::nowide::ofstream f(junk.string(), std::ios::binary);
        f << "; printer_model = Snapmaker U1\n";
    }
    CHECK(read_file_meta(junk.string()).printer_model.empty());
    fs::remove_all(dir);
}

TEST_CASE("Work List page: every add ends in a sentence", "[WorkList]")
{
    // The picker closed without a file: no error, but a word on the page.
    json a = add_outcome(0, 0, 0, "", true);
    CHECK(a["action"] == "add");
    CHECK(a["ok"] == true);
    CHECK(a["cancelled"] == true);
    CHECK(a["message"].get<std::string>().find("picker was closed") != std::string::npos);
    a = add_outcome(0, 0, 0, "", false); // a picker that answered OK with no file is the same
    CHECK(a["cancelled"] == true);

    a = add_outcome(2, 2, 0, "", false);
    CHECK(a["ok"] == true);
    CHECK(a["message"] == "2 files added to the Work List.");
    CHECK_FALSE(a.contains("error"));
    CHECK(add_outcome(1, 1, 0, "", false)["message"] == "1 file added to the Work List.");

    // Nothing added: an error with the reason, never ok.
    const std::string why = "The printer model of a file could not be read; add it from a printer's lane instead.";
    a = add_outcome(0, 1, 1, why, false);
    CHECK(a["ok"] == false);
    CHECK(a["skipped"] == 1);
    CHECK(a["error"] == why);
    CHECK(a["message"] == "Nothing was added: " + why);

    // Some added, some refused.
    a = add_outcome(1, 3, 2, why, false);
    CHECK(a["ok"] == false);
    CHECK(a["message"] == "1 file added, 2 files not added: " + why);

    // No error text but nothing added still says so.
    a = add_outcome(0, 2, 0, "", false);
    CHECK(a["ok"] == false);
    CHECK_FALSE(a["message"].get<std::string>().empty());
}

TEST_CASE("Work List page: printer rows in the Work List's own words", "[WorkList]")
{
    const long long now  = 1800000000;
    const json      rows = json::array({
        // A Snapmaker U1 standing idle, watched and current: the plate may be confirmed.
        { { "id", "sm:U1-1" }, { "name", "U1 left" }, { "model", "Snapmaker U1" }, { "online", true }, { "watched", true },
          { "status_at", now - 2 }, { "print_status", "standby" }, { "stale", false } },
        // Printing: no plate button.
        { { "id", "sm:U1-2" }, { "name", "U1 right" }, { "online", true }, { "watched", true }, { "print_status", "printing" } },
        // Idle but the hub's row is stale.
        { { "id", "sm:U1-3" }, { "online", true }, { "watched", true }, { "print_status", "standby" }, { "stale", true } },
        // A word nobody knows.
        { { "id", "ph:moon-1" }, { "alias", "Voron" }, { "online", true }, { "watched", true }, { "status", "INIT" } },
        // Offline.
        { { "id", "ph:moon-2" }, { "online", false }, { "watched", false }, { "status", "standby" } },
        // Not watched (a cloud list row): idle, but no plate.
        { { "id", "ph:moon-3" }, { "online", true }, { "watched", false }, { "status", "complete" } },
        // Not Work List targets, and garbage.
        { { "id", "host" }, { "online", true } }, { { "id", "connect" } }, 5, { { "name", "no id" } } });
    const json out = page_rows(rows, now);
    REQUIRE(out.size() == 6);
    CHECK(out[0] == json({ { "id", "sm:U1-1" }, { "name", "U1 left" }, { "model", "Snapmaker U1" }, { "kind", "" }, { "online", true },
                           { "state", "idle" }, { "plate_offered", true }, { "can_send", false }, { "can_auto", false },
                           { "auto_why", Slic3r::WorkList::manual_only_reason(Slic3r::WorkList::printer_from_row(rows[0], now)) },
                           { "route", "" } })); // PR 12: route; PR 7: can_auto; PR 8: auto_why
    CHECK_FALSE(out[0]["auto_why"].get<std::string>().empty());
    CHECK(out[1]["state"] == "printing");
    CHECK(out[1]["plate_offered"] == false);
    CHECK(out[2]["state"] == "unknown");
    CHECK(out[2]["plate_offered"] == false);
    CHECK(out[2]["name"] == "sm:U1-3");
    CHECK(out[3]["name"] == "Voron");
    CHECK(out[3]["state"] == "unknown");
    CHECK(out[3]["plate_offered"] == false);
    CHECK(out[4]["state"] == "offline");
    CHECK(out[5]["state"] == "finished");
    CHECK(out[5]["plate_offered"] == false);
    CHECK(page_rows(json::object(), now).empty());
}

TEST_CASE("Work List page: PR 11 the sheet is checked again with picked toolheads", "[WorkList]")
{
    Message m = parse_message(R"(worklist_start_preview:{"id":"j1","printer":"sm:U1-1","mapping":"0:1,1:0"})");
    CHECK(m.kind == Kind::StartPreview);
    CHECK(m.printer == "sm:U1-1");
    CHECK(m.body["mapping"] == "0:1,1:0");
    m = parse_message(R"(worklist_start_preview:{"id":"j1","printer":"sm:U1-1"})");
    CHECK(m.kind == Kind::StartPreview);
    CHECK_FALSE(m.body.contains("mapping"));
    for (const char* bad : { R"(worklist_start_preview:{"id":"j1","mapping":"M112"})", R"(worklist_start_preview:{"id":"j1","mapping":""})",
                             R"(worklist_start_preview:{"id":"j1","mapping":{"kind":"slots"}})" })
        CHECK(parse_message(bad).kind == Kind::Invalid);
}

TEST_CASE("Work List page: PR 5 start, hand off, export, queue again, printed", "[WorkList]")
{
    Message m = parse_message("worklist_start_preview:{\"id\":\"j1\"}");
    REQUIRE(m.kind == Kind::StartPreview);
    CHECK(m.id == "j1");
    CHECK(m.printer.empty());
    m = parse_message("worklist_start_preview:{\"id\":\"j1\",\"printer\":\"sm:U1-1\"}");
    REQUIRE(m.kind == Kind::StartPreview);
    CHECK(m.printer == "sm:U1-1");

    // Only the person's tick, the printer and the mapping reach the hub; never a dry run or a force.
    m = parse_message("worklist_start:{\"id\":\"j1\",\"rev\":4,\"plate_clear\":true,\"printer\":\"sm:U1-1\",\"mapping\":\"0:1,1:0\","
                      "\"dry_run\":true,\"force\":true}");
    REQUIRE(m.kind == Kind::Start);
    CHECK(m.id == "j1");
    CHECK(m.rev == 4);
    CHECK(m.body == json({ { "rev", 4 }, { "confirm", true }, { "plate_clear", true }, { "printer", "sm:U1-1" }, { "mapping", "0:1,1:0" } }));
    m = parse_message("worklist_start:{\"id\":\"j1\",\"rev\":4,\"plate_clear\":true,\"ams_mapping\":\"0:0-1\"}");
    REQUIRE(m.kind == Kind::Start);
    CHECK(m.body["ams_mapping"] == "0:0-1");
    CHECK_FALSE(m.body.contains("printer"));

    // The warnings ticked on the sheet go along by id; a malformed list is no Start at all.
    m = parse_message("worklist_start:{\"id\":\"j1\",\"rev\":4,\"plate_clear\":true,\"accept_warnings\":[\"nozzle_size:0=0.4/0.6\"]}");
    REQUIRE(m.kind == Kind::Start);
    CHECK(m.body["accept_warnings"] == json::array({ "nozzle_size:0=0.4/0.6" }));
    for (const char* bad : { "true", "[]", "[true]", "\"nozzle_size\"", "[\"a b\"]" })
        CHECK(parse_message(std::string("worklist_start:{\"id\":\"j1\",\"rev\":4,\"plate_clear\":true,\"accept_warnings\":") + bad + "}").kind ==
              Kind::Invalid);

    m = parse_message("worklist_handoff:7:j1");
    CHECK(m.kind == Kind::HandOff);
    CHECK(m.rev == 7);
    CHECK(m.id == "j1");
    CHECK(parse_message("worklist_requeue:7:j1").kind == Kind::Requeue);
    CHECK(parse_message("worklist_printed:7:j1").kind == Kind::Printed);
    m = parse_message("worklist_export:j1");
    CHECK(m.kind == Kind::Export);
    CHECK(m.id == "j1");
    for (const char* bad : { "worklist_handoff:j1", "worklist_handoff:x:j1", "worklist_requeue:1:a/b", "worklist_printed:1:",
                             "worklist_export:", "worklist_export:a b" })
        CHECK(parse_message(bad).kind == Kind::Invalid);
}
