#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkList.hpp"
#include "slic3r/Utils/WorkListDispatch.hpp"

#include <string>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json = nlohmann::json;

// Work List PR 5 (tests/design_work_list_queue.md, 4.3 and 6.3): following a started job, and the
// executor's side of a dispatch (ticket form, the send a job asks for, the payload's sidecar).

namespace {

constexpr Time NOW = 1800000000;

Printer printer_row(const std::string& state, const std::string& job, Time at = NOW - 5)
{
    Printer p;
    p.id        = "sm:U1-0001";
    p.kind      = "snapmaker";
    p.model     = "Snapmaker U1";
    p.watched   = true;
    p.online    = true;
    p.state     = state;
    p.job       = job;
    p.status_at = at;
    return p;
}

Job printing_job(bool seen)
{
    Job j;
    j.id                    = "job1";
    j.state                 = State::Printing;
    j.target_printer        = "sm:U1-0001";
    j.attempt.id            = "a1";
    j.attempt.printer       = "sm:U1-0001";
    j.attempt.file          = "Bracket_plate_1.gcode";
    j.attempt.seen_printing = seen;
    return j;
}

} // namespace

TEST_CASE("work list follow: job names", "[WorkList]")
{
    CHECK(job_name_matches("Bracket_plate_1.gcode", "Bracket_plate_1.gcode"));
    CHECK(job_name_matches("/local/Bracket_plate_1.gcode", "Bracket_plate_1.gcode"));
    CHECK(job_name_matches("BRACKET_PLATE_1", "Bracket_plate_1.gcode.3mf"));
    CHECK(job_name_matches("", "Bracket.gcode"));     // the printer does not say
    CHECK_FALSE(job_name_matches("Benchy.gcode", "Bracket.gcode"));
    // A name cut short still matches, a mere fragment does not.
    CHECK(job_name_matches("A_very_long_project_name_plate", "A_very_long_project_name_plate_1_PLA_2h.gcode"));
    CHECK_FALSE(job_name_matches("A", "A_very_long_name.gcode"));
}

TEST_CASE("work list follow: the printer row decides the end", "[WorkList]")
{
    // Before the latch: the previous print's "finished" never ends the new job.
    CHECK(follow(printing_job(false), printer_row("finished", "last.gcode"), NOW) == Follow::None);
    CHECK(follow(printing_job(false), printer_row("idle", ""), NOW) == Follow::None);
    CHECK(follow(printing_job(false), printer_row("printing", "other.gcode"), NOW) == Follow::None);
    CHECK(follow(printing_job(false), printer_row("printing", "Bracket_plate_1.gcode"), NOW) == Follow::SeenPrinting);
    CHECK(follow(printing_job(false), printer_row("preparing", "Bracket_plate_1"), NOW) == Follow::SeenPrinting);
    // After it.
    CHECK(follow(printing_job(true), printer_row("printing", "Bracket_plate_1.gcode"), NOW) == Follow::None);
    CHECK(follow(printing_job(true), printer_row("paused", "Bracket_plate_1.gcode"), NOW) == Follow::None);
    CHECK(follow(printing_job(true), printer_row("finished", "Bracket_plate_1.gcode"), NOW) == Follow::Finished);
    CHECK(follow(printing_job(true), printer_row("idle", ""), NOW) == Follow::Finished);
    CHECK(follow(printing_job(true), printer_row("failed", "Bracket_plate_1.gcode"), NOW) == Follow::Failed);
    CHECK(follow(printing_job(true), printer_row("cancelled", "Bracket_plate_1.gcode"), NOW) == Follow::Cancelled);
    CHECK(follow(printing_job(true), printer_row("printing", "someone_else.gcode"), NOW) == Follow::Finished);
    CHECK(follow(printing_job(true), printer_row("", "Bracket_plate_1.gcode"), NOW) == Follow::None);
    // Facts only: old, unwatched, offline or another printer's rows say nothing.
    CHECK(follow(printing_job(true), printer_row("finished", "", NOW - FOLLOW_FRESH_S - 1), NOW) == Follow::None);
    Printer p = printer_row("finished", "");
    p.watched = false;
    CHECK(follow(printing_job(true), p, NOW) == Follow::None);
    p         = printer_row("finished", "");
    p.online  = false;
    CHECK(follow(printing_job(true), p, NOW) == Follow::None);
    p    = printer_row("finished", "");
    p.id = "sm:U1-0002";
    CHECK(follow(printing_job(true), p, NOW) == Follow::None);
    Job waiting  = printing_job(true);
    waiting.state = State::Queued;
    CHECK(follow(waiting, printer_row("finished", ""), NOW) == Follow::None);
    CHECK(std::string(follow_name(Follow::Finished)) == "finished");
}

TEST_CASE("work list attempt: the PR 5 fields survive the file", "[WorkList]")
{
    Job j                   = printing_job(true);
    j.attempt.sent_at       = NOW;
    j.attempt.error         = "x";
    Job back;
    REQUIRE(job_from_json(job_to_json(j), back));
    CHECK(back.attempt.file == "Bracket_plate_1.gcode");
    CHECK(back.attempt.seen_printing);
    CHECK(back.attempt.sent_at == NOW);
    CHECK(back.attempt.error == "x");
}

TEST_CASE("work list dispatch: tickets", "[WorkList]")
{
    const std::string a = WorkListDispatch::new_ticket(), b = WorkListDispatch::new_ticket();
    CHECK(WorkListDispatch::valid_ticket(a));
    CHECK(a != b);
    CHECK_FALSE(WorkListDispatch::valid_ticket(""));
    CHECK_FALSE(WorkListDispatch::valid_ticket(std::string(32, 'G')));
    CHECK_FALSE(WorkListDispatch::valid_ticket(a + "0"));
    CHECK(WorkListDispatch::target_kind("sm:U1") == "snapmaker");
    CHECK(WorkListDispatch::target_kind("ph:abc") == "printhost");
    CHECK(WorkListDispatch::target_kind("01P00A000000001") == "bambu");
}

TEST_CASE("work list dispatch: the send a job asks for", "[WorkList]")
{
    json job = { { "payload", { { "name", "Box.gcode.3mf" } } },
                 { "options", { { "bed_leveling", true }, { "timelapse", false }, { "use_ams", true }, { "unload_at_end", true },
                                { "extended", { { "storage", "local" }, { "bad", 3 } } } } },
                 { "mapping", { { "kind", "ams" }, { "wire", "0:0-1,1:0-2" } } } };
    auto p = WorkListDispatch::send_plan(job, "01P00A000000001", json::object(), false);
    CHECK(p.mode == "print");
    CHECK(p.name == "Box.gcode.3mf");
    CHECK(p.bed_leveling == 1);
    CHECK(p.timelapse == 0);
    CHECK(p.flow_cali == -1);
    CHECK(p.use_ams == 1);
    CHECK(p.unload_at_end == "1");
    CHECK(p.ams_mapping == "0:0-1,1:0-2");
    CHECK(p.mapping.empty());
    CHECK(p.extended.size() == 1);
    CHECK(p.extended["storage"] == "local");
    // The confirm sheet's choice wins; an empty one means automatic.
    p = WorkListDispatch::send_plan(job, "01P00A000000001", json{ { "ams_mapping", "" } }, true);
    CHECK(p.ams_mapping.empty());
    CHECK(p.dry_run);
    // A slot mapping for a non-Bambu printer; an AMS mapping never reaches it.
    json host = { { "mapping", { { "kind", "slots" }, { "wire", "0:2" } } } };
    p         = WorkListDispatch::send_plan(host, "ph:cc1", json::object(), false);
    CHECK(p.mapping == "0:2");
    p = WorkListDispatch::send_plan(host, "ph:cc1", json{ { "mapping", "0:3" }, { "ams_mapping", "0:0-1" } }, false);
    CHECK(p.mapping == "0:3");
    CHECK(p.ams_mapping.empty());
    // Anything odd in a wire is dropped (automatic), never passed on.
    p = WorkListDispatch::send_plan(host, "ph:cc1", json{ { "mapping", "0:1;rm -rf" } }, false);
    CHECK(p.mapping.empty());
    // "auto" mapping
    p = WorkListDispatch::send_plan(json{ { "mapping", "auto" } }, "sm:U1", json::object(), false);
    CHECK(p.mapping.empty());
}

TEST_CASE("work list dispatch: the payload sidecar", "[WorkList]")
{
    json job = { { "payload", { { "name", "Bracket.gcode" } } },
                 { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4, 0.4 } } } },
                 { "filaments", { { { "index", 0 }, { "type", "PLA" }, { "colour", "#FF0000" }, { "grams", 12.5 } },
                                  { { "index", -1 }, { "type", "bad" } } } },
                 { "mapping", { { "kind", "slots" }, { "wire", "0:2" } } },
                 { "options", { { "unload_at_end", false } } } };
    const json s = WorkListDispatch::payload_sidecar(job, "sm:U1-0001");
    CHECK(s["printer"]["id"] == "sm:U1-0001");
    CHECK(s["printer"]["kind"] == "snapmaker");
    CHECK(s["printer"]["model"] == "Snapmaker U1");
    CHECK(s["source"] == "worklist");
    CHECK(s["mode"] == "print");
    REQUIRE(s["filaments"].size() == 1);
    CHECK(s["filaments"][0]["colour"] == "#FF0000");
    CHECK(s["mapping"] == "0:2");
    CHECK(s["unload_at_end"] == false);
    CHECK(s["sent_name"] == "Bracket.gcode");
    CHECK(s["nozzle_diameters"].size() == 2);
}

TEST_CASE("work list dispatch: the sidecar names the G-code's tool of a moved filament", "[WorkList]")
{
    // A project that prints filament 1 on tool 2 and filament 2 on tool 1.
    const json job = { { "filaments", json::array({ json{ { "index", 0 }, { "type", "PLA" }, { "colour", "#D93A2B" }, { "grams", 3.0 }, { "tool", 1 } },
                                                    json{ { "index", 1 }, { "type", "PLA" }, { "colour", "#F5F5F5" }, { "grams", 2.0 }, { "tool", 0 } } }) } };
    const json s = WorkListDispatch::payload_sidecar(job, "sm:U1-0001");
    REQUIRE(s["filaments"].size() == 2);
    CHECK(s["filaments"][0]["tool"] == 1);
    CHECK(s["filaments"][1]["tool"] == 0);

    SECTION("an unmoved filament has no tool, a senseless one is dropped") {
        const json plain = { { "filaments", json::array({ json{ { "index", 0 }, { "type", "PLA" }, { "grams", 3.0 } },
                                                          json{ { "index", 1 }, { "type", "PLA" }, { "grams", 3.0 }, { "tool", -1 } },
                                                          json{ { "index", 2 }, { "type", "PLA" }, { "grams", 3.0 }, { "tool", "1" } } }) } };
        for (const json& f : WorkListDispatch::payload_sidecar(plain, "sm:U1-0001")["filaments"]) CHECK_FALSE(f.contains("tool"));
    }
    SECTION("filaments the print does not use need no toolhead") {
        const json file = { { "filaments", json::array({ json{ { "index", 0 }, { "type", "PLA" }, { "grams", 0.0 } },
                                                         json{ { "index", 1 }, { "type", "PLA" }, { "grams", 4.5 } } }) } };
        const json used = WorkListDispatch::payload_sidecar(file, "sm:U1-0001")["filaments"];
        REQUIRE(used.size() == 1);
        CHECK(used[0]["index"] == 1);
    }
    SECTION("no amounts at all: every filament is listed") {
        const json file = { { "filaments", json::array({ json{ { "index", 0 }, { "type", "PLA" } }, json{ { "index", 1 }, { "type", "PLA" } } }) } };
        CHECK(WorkListDispatch::payload_sidecar(file, "sm:U1-0001")["filaments"].size() == 2);
    }
}

TEST_CASE("work list dispatch: outcome words", "[WorkList]")
{
    CHECK(WorkListDispatch::outcome_word(true, true, false) == "dry_run");
    CHECK(WorkListDispatch::outcome_word(false, true, true) == "dry_run");
    CHECK(WorkListDispatch::outcome_word(true, false, true) == "sent");
    CHECK(WorkListDispatch::outcome_word(false, false, false) == "failed");
    CHECK(WorkListDispatch::outcome_word(false, false, true) == "lost");
}

TEST_CASE("work list dispatch: the warnings a Start accepted", "[WorkList]")
{
    using WorkListDispatch::accepted_warnings;
    using WorkListDispatch::valid_warning_ids;
    const std::string id = "nozzle_size:0=0.4/0.6,1=0.4/0.8";
    CHECK(accepted_warnings(json{ { "accept_warnings", { id } } }) == std::vector<std::string>{ id });
    CHECK(accepted_warnings(json::object()).empty());
    CHECK(accepted_warnings(json()).empty());
    for (const json& bad : { json(true), json("nozzle_size"), json::array(), json::array({ true }), json::array({ "" }), json::array({ "a b" }),
                             json::array({ std::string(201, 'a') }), json(std::vector<std::string>(9, "a")) }) {
        INFO(bad.dump());
        CHECK_FALSE(valid_warning_ids(bad));
        CHECK(accepted_warnings(json{ { "accept_warnings", bad } }).empty());
    }
}

TEST_CASE("work list: a send's reason never keeps the force=1 advice", "[WorkList]")
{
    CHECK(plain_reason("X1C has 0.6 mm; change the nozzle; send with force=1 to ignore") == "X1C has 0.6 mm; change the nozzle");
    CHECK(plain_reason("toolhead 2 is empty; load it, pick another, or send force=1") == "toolhead 2 is empty; load it, pick another");
    CHECK(plain_reason("Not sent by itself: 0.6 mm; send with force=1 to ignore.") == "Not sent by itself: 0.6 mm.");
    CHECK(plain_reason("force=1") == "");
    CHECK(plain_reason("the printer is offline") == "the printer is offline");
    // A list written before this: cleaned when it is read.
    Job j           = printing_job(false);
    j.attempt.error = "no; send with force=1 to ignore";
    Job back;
    REQUIRE(job_from_json(job_to_json(j), back));
    CHECK(back.attempt.error == "no");
}
