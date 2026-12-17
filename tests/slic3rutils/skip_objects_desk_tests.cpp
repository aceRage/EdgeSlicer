// Skip objects P3: the desktop's Skip objects window and the Device tab's buttons. These pin the part
// that needs no wx (SkipObjectsDesk.hpp) and the calls the window shares with the phone's routes
// (SkipObjects.hpp "the shared calls"), with the printer's read and the Bambu job lookup stubbed.

#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/SkipObjects.hpp"
#include "slic3r/GUI/SkipObjectsDesk.hpp"

#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <memory>
#include <sstream>
#include <string>
#include <vector>

using nlohmann::json;
using Catch::Matchers::WithinAbs;
namespace SO   = Slic3r::GUI::SkipObjects;
namespace Desk = Slic3r::GUI::SkipObjects::Desk;

namespace {

std::string desk_fixture(const std::string& name)
{
    boost::nowide::ifstream in(std::string(SKIP_OBJECTS_V1_FIXTURES_DIR) + "/" + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

SO::Object desk_object(const std::string& id, double cx, double cy, double half)
{
    SO::Object o;
    o.id         = id;
    o.has_center = true;
    o.center     = { cx, cy };
    o.polygon    = { { cx - half, cy - half }, { cx + half, cy - half }, { cx + half, cy + half }, { cx - half, cy + half } };
    return o;
}

// A U1 printing three objects, the second one skipped, the first one printing now.
SO::Reading desk_reading()
{
    SO::Reading r;
    r.state          = "printing";
    r.skip.supported = true;
    r.skip.objects   = { desk_object("CUBE_ID_0_COPY_0", 100, 100, 10), desk_object("CUBE_ID_0_COPY_1", 140, 100, 10),
                         desk_object("BENCHY_ID_1_COPY_0", 120, 160, 15) };
    r.skip.excluded  = { "CUBE_ID_0_COPY_1" };
    r.skip.current   = "CUBE_ID_0_COPY_0";
    r.bed.known      = true;
    r.bed.min        = { 0, 0 };
    r.bed.max        = { 270, 270 };
    return r;
}

// A read that answers `r` (or refuses with `refusal`) and counts its calls.
struct StubRead
{
    SO::Reading                 reading;
    SO::Refusal                 refusal;
    std::shared_ptr<int>        calls { std::make_shared<int>(0) };
    SO::ReadFn fn() const
    {
        const SO::Reading r = reading;
        const SO::Refusal x = refusal;
        auto              n = calls;
        return [r, x, n](SO::Reading& out) {
            ++*n;
            if (x.refused()) return x;
            out = r;
            return SO::Refusal();
        };
    }
};

const json WHO = json{ { "id", "sm:u1" }, { "name", "U1" }, { "kind", "snapmaker" } };

Desk::View desk_view_of(const SO::Reading& r)
{
    const json body = SO::objects_json(WHO, r.state, r.skip, r.bed);
    return Desk::parse_view(200, body.dump());
}

// ---- Bambu ----

std::shared_ptr<const SO::Bambu::Job> bambu_job(size_t objects = 3)
{
    auto job           = std::make_shared<SO::Bambu::Job>();
    job->plate         = 1;
    job->label_objects = true;
    job->bed.known     = true;
    job->bed.max       = { 256, 256 };
    for (size_t i = 0; i < objects; ++i) {
        SO::Bambu::SliceObject o;
        o.identify_id = int(100 + i);
        o.name        = "Part";
        job->objects.push_back(o);
    }
    return job;
}

SO::Bambu::Push bambu_push()
{
    SO::Bambu::Push p;
    p.dev_id       = "01P00A000000001";
    p.name         = "X1C";
    p.found        = true;
    p.online       = true;
    p.connected    = true;
    p.supported    = true;
    p.print_status = "RUNNING";
    p.subtask_name = "Plate";
    p.plate        = 1;
    return p;
}

struct StubJob
{
    std::shared_ptr<const SO::Bambu::Job> job;
    std::shared_ptr<int>                  calls { std::make_shared<int>(0) };
    std::shared_ptr<bool>                 footprints { std::make_shared<bool>(false) };
    SO::Bambu::JobFn fn() const
    {
        auto j = job;
        auto n = calls;
        auto f = footprints;
        return [j, n, f](const SO::Bambu::Push&, bool fp) {
            ++*n;
            *f = fp;
            return j;
        };
    }
};

} // namespace

// ---- the shared calls: Moonraker ----------------------------------------------------------------------

TEST_CASE("Skip objects desk: the control form is the contract's, and the route reads it back", "[SkipObjects]")
{
    const std::vector<std::string> ids  = { "3DBENCHY.STL_ID_0_COPY_0", "T\xC3\x84ST_ID_1_COPY_0", "A+B_ID_2_COPY_0" };
    const std::string              form = SO::control_form(ids);
    CHECK(form.rfind("action=skip_objects&ids=3DBENCHY.STL_ID_0_COPY_0,T%C3%84ST_ID_1_COPY_0,A%2BB_ID_2_COPY_0", 0) == 0);
    CHECK(form.find("&confirm=1") != std::string::npos);
    CHECK(form.find("dry_run") == std::string::npos);
    CHECK(SO::control_form({ "A" }, true) == "action=skip_objects&ids=A&confirm=1&dry_run=1");

    // What the control route makes of it: the same ids, checked by the phone's check_form.
    using Slic3r::GUI::RemoteAccessForm::value;
    CHECK(value(form, "action") == "skip_objects");
    CHECK(value(form, "confirm") == "1");
    std::vector<std::string> back;
    REQUIRE_FALSE(SO::check_form(value(form, "ids"), value(form, "confirm") == "1", back).refused());
    CHECK(back == ids);
}

TEST_CASE("Skip objects desk: objects_call answers the phone's /objects from one read", "[SkipObjects]")
{
    StubRead read;
    read.reading = desk_reading();
    const SO::Answer a = SO::objects_call(WHO, read.fn());
    CHECK(*read.calls == 1);
    CHECK(a.status == 200);
    CHECK(a.body == SO::objects_json(WHO, "printing", read.reading.skip, read.reading.bed));

    SECTION("a read that fails is the answer")
    {
        StubRead off;
        off.refusal      = SO::refuse(409, "offline", "U1 did not answer");
        const SO::Answer b = SO::objects_call(WHO, off.fn());
        CHECK(b.status == 409);
        CHECK(b.body == SO::error_json(off.refusal));
    }
    SECTION("no exclude_object module: 501")
    {
        StubRead r;
        r.reading.state = "printing";
        const SO::Answer b = SO::objects_call(WHO, r.fn());
        CHECK(b.status == 501);
        CHECK(b.body.value("message", "") == std::string(SO::Msg::NO_MODULE));
    }
    SECTION("printing with no objects: 409 labels_off")
    {
        StubRead r;
        r.reading.state          = "paused";
        r.reading.skip.supported = true;
        const SO::Answer b = SO::objects_call(WHO, r.fn());
        CHECK(b.status == 409);
        CHECK(b.body.value("error", "") == "labels_off");
    }
    SECTION("not printing: 200 with can_skip false")
    {
        StubRead r;
        r.reading       = desk_reading();
        r.reading.state = "complete";
        const SO::Answer b = SO::objects_call(WHO, r.fn());
        CHECK(b.status == 200);
        CHECK(b.body.value("can_skip", true) == false);
        CHECK(b.body.value("reason", "") == "not_printing");
    }
}

TEST_CASE("Skip objects desk: skip_call checks against one fresh read", "[SkipObjects]")
{
    StubRead read;
    read.reading = desk_reading();
    SO::Reading              reading;
    std::vector<std::string> named;

    SECTION("ok: the printer's own spelling")
    {
        REQUIRE_FALSE(SO::skip_call({ "cube_id_0_copy_0" }, read.fn(), reading, named).refused());
        CHECK(*read.calls == 1);
        CHECK(named == std::vector<std::string>{ "CUBE_ID_0_COPY_0" });
        CHECK(reading.state == "printing");
    }
    SECTION("every object left is Stop")
    {
        const SO::Refusal r = SO::skip_call({ "CUBE_ID_0_COPY_0", "BENCHY_ID_1_COPY_0" }, read.fn(), reading, named);
        CHECK(r.status == 400);
        CHECK(r.code == "would_skip_all");
        CHECK(r.message == SO::Msg::WOULD_SKIP_ALL);
        CHECK(named.empty());
    }
    SECTION("already skipped, unknown, not printing")
    {
        CHECK(SO::skip_call({ "CUBE_ID_0_COPY_1" }, read.fn(), reading, named).code == "already_skipped");
        CHECK(SO::skip_call({ "NOPE" }, read.fn(), reading, named).code == "unknown_object");
        StubRead idle;
        idle.reading       = desk_reading();
        idle.reading.state = "standby";
        CHECK(SO::skip_call({ "CUBE_ID_0_COPY_0" }, idle.fn(), reading, named).code == "not_printing");
    }
    SECTION("a read that fails")
    {
        StubRead off;
        off.refusal = SO::refuse(409, "offline", "U1 did not answer");
        const SO::Refusal r = SO::skip_call({ "CUBE_ID_0_COPY_0" }, off.fn(), reading, named);
        CHECK(r.code == "offline");
        CHECK(named.empty());
    }
}

TEST_CASE("Skip objects desk: row_call is the row /api/printers carries", "[SkipObjects]")
{
    StubRead read;
    read.reading = desk_reading();
    CHECK(SO::row_call("sm:u1", SO::Refusal(), read.fn()) == SO::available_json(3, 1));

    SECTION("a ph: device is read-only and never read")
    {
        StubRead r;
        r.reading = desk_reading();
        CHECK(SO::row_call("ph:abc", SO::Refusal(), r.fn()) == SO::unavailable_json("unsupported", SO::Msg::READ_ONLY));
        CHECK(*r.calls == 0);
    }
    SECTION("finding the printer refused: its reason, or offline")
    {
        StubRead r;
        CHECK(SO::row_call("connect", SO::refuse(501, "unsupported", SO::Msg::NOT_ON_LAN), r.fn()) ==
              SO::unavailable_json("unsupported", SO::Msg::NOT_ON_LAN));
        CHECK(SO::row_call("connect", SO::refuse(404, "no_printer", "no such printer: connect"), r.fn()) ==
              SO::unavailable_json("offline", SO::Msg::OFFLINE));
        CHECK(SO::row_call("host", SO::refuse(503, "busy", "the slicer is busy"), r.fn()) == SO::unavailable_json("offline", SO::Msg::OFFLINE));
        CHECK(*r.calls == 0);
    }
    SECTION("a read that fails is offline, as the status poll says")
    {
        StubRead r;
        r.refusal = SO::refuse(502, "printer_error", "Voron answered HTTP 404");
        CHECK(SO::row_call("host", SO::Refusal(), r.fn()) == SO::unavailable_json("offline", SO::Msg::OFFLINE));
    }
    SECTION("not printing, labels off, no module")
    {
        StubRead r;
        r.reading       = desk_reading();
        r.reading.state = "standby";
        CHECK(SO::row_call("host", SO::Refusal(), r.fn())["reason"] == "not_printing");
        r.reading.state        = "printing";
        r.reading.skip.objects = {};
        CHECK(SO::row_call("host", SO::Refusal(), r.fn())["reason"] == "labels_off");
        r.reading.skip.supported = false;
        CHECK(SO::row_call("host", SO::Refusal(), r.fn())["reason"] == "unsupported");
    }
    SECTION("row_of_refusal keeps the reasons a row knows")
    {
        CHECK(SO::row_of_refusal(SO::refuse(409, "labels_off", SO::Msg::LABELS_OFF)) == SO::unavailable_json("labels_off", SO::Msg::LABELS_OFF));
        CHECK(SO::row_of_refusal(SO::refuse(409, "not_from_edgeslicer", "x")) == SO::unavailable_json("not_from_edgeslicer", "x"));
        CHECK(SO::row_of_refusal(SO::refuse(502, "printer_error", "x")) == SO::unavailable_json("offline", SO::Msg::OFFLINE));
    }
}

// ---- the shared calls: Bambu --------------------------------------------------------------------------

TEST_CASE("Skip objects desk: the Bambu calls look the job up only when it can matter", "[SkipObjects]")
{
    const json who = json{ { "id", "01P00A000000001" }, { "name", "X1C" }, { "kind", "bambu" } };
    StubJob    stub;
    stub.job = bambu_job();

    SECTION("objects: printing, with footprints")
    {
        const SO::Bambu::ObjectsAnswer a = SO::Bambu::objects_call(who, bambu_push(), stub.fn());
        CHECK(a.status == 200);
        CHECK(*stub.calls == 1);
        CHECK(*stub.footprints);
        CHECK(a.body["objects"].size() == 3);
        CHECK(a.body["can_skip"] == true);
    }
    SECTION("a printer the PC doesn't know: 404, no lookup")
    {
        SO::Bambu::Push p = bambu_push();
        p.found           = false;
        CHECK(SO::Bambu::objects_call(who, p, stub.fn()).status == 404);
        std::vector<int> out;
        CHECK(SO::Bambu::skip_call({ "100" }, p, stub.fn(), out).status == 404);
        CHECK(*stub.calls == 0);
    }
    SECTION("offline or no Part Skip: no lookup")
    {
        SO::Bambu::Push p = bambu_push();
        p.online          = false;
        CHECK(SO::Bambu::row_call(p, stub.fn()) == SO::unavailable_json("offline", SO::Msg::OFFLINE));
        p.online    = true;
        p.supported = false;
        CHECK(SO::Bambu::row_call(p, stub.fn())["reason"] == "unsupported");
        CHECK(*stub.calls == 0);
    }
    SECTION("not printing: the row and the skip don't look the job up")
    {
        SO::Bambu::Push p = bambu_push();
        p.print_status    = "FINISH";
        CHECK(SO::Bambu::row_call(p, stub.fn())["reason"] == "not_printing");
        std::vector<int> out;
        CHECK(SO::Bambu::skip_call({ "100" }, p, stub.fn(), out).code == "not_printing");
        CHECK(*stub.calls == 0);
    }
    SECTION("a job EdgeSlicer didn't send")
    {
        StubJob none;
        CHECK(SO::Bambu::row_call(bambu_push(), none.fn())["reason"] == "not_from_edgeslicer");
        CHECK(*none.calls == 1);
    }
    SECTION("the row counts s_obj")
    {
        SO::Bambu::Push p = bambu_push();
        p.skipped         = { 101 };
        CHECK(SO::Bambu::row_call(p, stub.fn()) == SO::available_json(3, 1));
    }
    SECTION("skip: the ids, else the connection the command needs")
    {
        std::vector<int> out;
        REQUIRE_FALSE(SO::Bambu::skip_call({ "100", "102" }, bambu_push(), stub.fn(), out).refused());
        CHECK(out == std::vector<int>{ 100, 102 });
        CHECK_FALSE(*stub.footprints);
        CHECK(SO::Bambu::skip_call({ "100", "101", "102" }, bambu_push(), stub.fn(), out).code == "would_skip_all");
        SO::Bambu::Push p = bambu_push();
        p.connected       = false;
        const SO::Refusal r = SO::Bambu::skip_call({ "100" }, p, stub.fn(), out);
        CHECK(r.status == 409);
        CHECK(r.code == "offline");
        CHECK(r.message == SO::Bambu::Msg::NOT_CONNECTED);
        CHECK(out.empty());
    }
}

// ---- the window's view --------------------------------------------------------------------------------

TEST_CASE("Skip objects desk: the window reads the contract's fixtures", "[SkipObjects]")
{
    const Desk::View v = Desk::parse_view(200, desk_fixture("objects_printing.json"));
    REQUIRE(v.ok());
    CHECK(v.printer_id == "sm:u1-a1b2");
    CHECK(v.printer_name == "U1");
    CHECK(v.printing);
    CHECK(v.can_skip);
    CHECK(v.bed.known);
    CHECK_THAT(v.bed.max.x, WithinAbs(270, 1e-9));
    REQUIRE(v.items.size() == 3);
    CHECK(v.items[0].name == "Cube");
    CHECK(v.items[0].current);
    CHECK(v.items[1].skipped);
    CHECK(v.items[2].polygon.size() == 4);
    CHECK(v.left() == 2);
    CHECK(v.skipped() == 1);
    CHECK(v.find("CUBE_ID_0_COPY_1") == 1);
    CHECK(v.find("nope") == -1);

    const Desk::View n = Desk::parse_view(200, desk_fixture("objects_no_outlines.json"));
    REQUIRE(n.items.size() == 2);
    CHECK(n.items[0].has_center);
    CHECK(n.items[0].polygon.empty());
    CHECK_FALSE(n.items[1].has_center);

    const Desk::View off = Desk::parse_view(409, desk_fixture("objects_labels_off.json"));
    CHECK_FALSE(off.ok());
    CHECK(off.error == "labels_off");
    CHECK(off.message == SO::Msg::LABELS_OFF);
}

TEST_CASE("Skip objects desk: what the shared call answers is what the window draws", "[SkipObjects]")
{
    StubRead read;
    read.reading       = desk_reading();
    const SO::Answer a = SO::objects_call(WHO, read.fn());
    const Desk::View v = Desk::parse_view(a.status, a.body.dump());
    REQUIRE(v.items.size() == 3);
    CHECK(v.items[1].skipped);
    CHECK(v.items[0].current);
    CHECK(v.items[2].name == "Benchy");

    SECTION("a refusal, a body that isn't JSON, a 200 without objects")
    {
        StubRead off;
        off.refusal = SO::refuse(409, "offline", "U1 did not answer");
        const SO::Answer b = SO::objects_call(WHO, off.fn());
        const Desk::View w = Desk::parse_view(b.status, b.body.dump());
        CHECK(w.status == 409);
        CHECK(w.message == "U1 did not answer");
        const Desk::View g = Desk::parse_view(200, "<html>");
        CHECK(g.status == 0);
        CHECK(g.message == Desk::FALLBACK_MESSAGE);
        CHECK(Desk::parse_view(200, "{}").status == 0);
        CHECK(Desk::parse_view(500, "{\"error\":\"x\"}").message == Desk::FALLBACK_MESSAGE);
    }
    SECTION("not printing keeps the hub's message")
    {
        StubRead idle;
        idle.reading       = desk_reading();
        idle.reading.state = "complete";
        const SO::Answer b = SO::objects_call(WHO, idle.fn());
        const Desk::View w = Desk::parse_view(b.status, b.body.dump());
        CHECK(w.ok());
        CHECK_FALSE(w.can_skip);
        CHECK(w.reason == "not_printing");
        CHECK(w.message == SO::Msg::NOT_PRINTING);
    }
}

// ---- geometry -------------------------------------------------------------------------------------------

TEST_CASE("Skip objects desk: point in polygon", "[SkipObjects]")
{
    const std::vector<SO::Point> sq = { { 0, 0 }, { 10, 0 }, { 10, 10 }, { 0, 10 } };
    CHECK(Desk::point_in_polygon(sq, { 5, 5 }));
    CHECK_FALSE(Desk::point_in_polygon(sq, { 11, 5 }));
    CHECK_FALSE(Desk::point_in_polygon(sq, { 5, -1 }));
    // An L shape: the notch is outside.
    const std::vector<SO::Point> l = { { 0, 0 }, { 20, 0 }, { 20, 10 }, { 10, 10 }, { 10, 20 }, { 0, 20 } };
    CHECK(Desk::point_in_polygon(l, { 5, 15 }));
    CHECK(Desk::point_in_polygon(l, { 15, 5 }));
    CHECK_FALSE(Desk::point_in_polygon(l, { 15, 15 }));
    CHECK_FALSE(Desk::point_in_polygon({ { 0, 0 }, { 1, 1 } }, { 0.5, 0.5 }));
    CHECK_THAT(Desk::polygon_area(sq), WithinAbs(100, 1e-9));
    CHECK_THAT(Desk::polygon_area(l), WithinAbs(300, 1e-9));
}

TEST_CASE("Skip objects desk: hit test", "[SkipObjects]")
{
    const Desk::View v = desk_view_of(desk_reading());
    CHECK(Desk::hit_test(v, { 100, 100 }) == 0);     // inside the first cube
    CHECK(Desk::hit_test(v, { 145, 95 }) == 1);      // the skipped one is still found (it just can't be picked)
    CHECK(Desk::hit_test(v, { 120, 140 }) == -1);    // between them, more than 8 mm from any centre
    CHECK(Desk::hit_test(v, { 100, 115 }) == -1);    // outside the outline, 15 mm from the centre: no
    CHECK(Desk::hit_test(v, { 100, 115 }, 16) == 0); // ... but within a larger radius
    CHECK(Desk::hit_test(v, { 100, 117 }) == -1);    // 7 mm past the outline is 17 mm from the centre: no

    SECTION("overlapping outlines: a pickable one before a skipped one, then the smaller")
    {
        SO::Reading r = desk_reading();
        r.skip.objects.push_back(desk_object("BIG_ID_5_COPY_0", 100, 100, 40));
        r.skip.objects.push_back(desk_object("TINY_ID_6_COPY_0", 100, 100, 2));
        const Desk::View w = desk_view_of(r);
        CHECK(Desk::hit_test(w, { 100, 100 }) == 4);  // tiny, inside the cube and the big one
        CHECK(Desk::hit_test(w, { 105, 105 }) == 0);  // the cube, inside the big one
        CHECK(Desk::hit_test(w, { 135, 100 }) == 3);  // the big one before the skipped cube under it
    }
    SECTION("no outlines: the nearest centre within 8 mm; an object with neither is never hit")
    {
        const Desk::View n = Desk::parse_view(200, desk_fixture("objects_no_outlines.json"));
        CHECK(Desk::hit_test(n, { 105, 104 }) == 0);
        CHECK(Desk::hit_test(n, { 108, 100 }) == 0);
        CHECK(Desk::hit_test(n, { 109, 100 }) == -1);
        CHECK(Desk::hit_test(n, { 0, 0 }, 1000) == 0);
    }
    SECTION("nearest centre prefers a pickable object")
    {
        SO::Reading r = desk_reading();
        r.skip.objects   = { desk_object("A_ID_0_COPY_0", 100, 100, 0), desk_object("B_ID_1_COPY_0", 103, 100, 0) };
        r.skip.objects[0].polygon.clear();
        r.skip.objects[1].polygon.clear();
        r.skip.excluded = { "A_ID_0_COPY_0" };
        const Desk::View w = desk_view_of(r);
        CHECK(Desk::hit_test(w, { 100, 100 }) == 1);
    }
}

TEST_CASE("Skip objects desk: the drawing's extent and transform", "[SkipObjects]")
{
    const Desk::View v = desk_view_of(desk_reading());
    const SO::Bed    e = Desk::drawing_extent(v);
    CHECK(e.known);
    CHECK_THAT(e.max.x, WithinAbs(270, 1e-9));

    // No bed: the objects plus the margin.
    SO::Reading r = desk_reading();
    r.bed         = SO::Bed();
    const SO::Bed o = Desk::drawing_extent(desk_view_of(r), 10);
    CHECK_THAT(o.min.x, WithinAbs(80, 1e-9));
    CHECK_THAT(o.min.y, WithinAbs(80, 1e-9));
    CHECK_THAT(o.max.x, WithinAbs(160, 1e-9));
    CHECK_THAT(o.max.y, WithinAbs(185, 1e-9));
    // Nothing to place.
    Desk::View empty;
    CHECK_FALSE(Desk::drawing_extent(empty).known);

    // A 270 mm bed in 300 x 200 px with a 10 px margin: 180 px for 270 mm, centred across.
    const Desk::Transform t = Desk::fit(e, 300, 200, 10);
    REQUIRE(t.valid);
    CHECK_THAT(t.scale, WithinAbs(180.0 / 270.0, 1e-9));
    double x = 0, y = 0;
    t.to_px({ 0, 0 }, x, y); // the front left corner: bottom left
    CHECK_THAT(x, WithinAbs(60, 1e-9));
    CHECK_THAT(y, WithinAbs(190, 1e-9));
    t.to_px({ 270, 270 }, x, y);
    CHECK_THAT(x, WithinAbs(240, 1e-9));
    CHECK_THAT(y, WithinAbs(10, 1e-9));
    const SO::Point back = t.to_mm(150, 100);
    CHECK_THAT(back.x, WithinAbs(135, 1e-9));
    CHECK_THAT(back.y, WithinAbs(135, 1e-9));
    CHECK_FALSE(Desk::fit(e, 10, 10, 10).valid);
    CHECK_FALSE(Desk::fit(SO::Bed(), 300, 300, 10).valid);
}

// ---- selection ------------------------------------------------------------------------------------------

TEST_CASE("Skip objects desk: selection rules", "[SkipObjects]")
{
    const Desk::View v = desk_view_of(desk_reading());
    Desk::Selection  sel;
    CHECK(Desk::check(sel, v) == Desk::Pick::Nothing);
    CHECK_FALSE(Desk::toggle(sel, v, 1)); // skipped: not selectable
    CHECK_FALSE(Desk::toggle(sel, v, 7));
    CHECK(sel.empty());
    CHECK(Desk::toggle(sel, v, 2));
    CHECK(Desk::check(sel, v) == Desk::Pick::Ok);
    CHECK(Desk::toggle(sel, v, 0));
    // Both objects left: Stop, not a skip - refused before sending.
    CHECK(Desk::check(sel, v) == Desk::Pick::WouldSkipAll);
    CHECK(Desk::ordered(sel, v) == std::vector<std::string>{ "CUBE_ID_0_COPY_0", "BENCHY_ID_1_COPY_0" });
    CHECK(Desk::toggle(sel, v, 0)); // and off again
    CHECK(Desk::ordered(sel, v) == std::vector<std::string>{ "BENCHY_ID_1_COPY_0" });

    SECTION("after a refresh: gone or now skipped ids are dropped")
    {
        Desk::Selection s = { "CUBE_ID_0_COPY_0", "BENCHY_ID_1_COPY_0", "GONE" };
        SO::Reading     r = desk_reading();
        r.skip.excluded.push_back("BENCHY_ID_1_COPY_0");
        Desk::keep_valid(s, desk_view_of(r));
        CHECK(s == Desk::Selection{ "CUBE_ID_0_COPY_0" });
    }
    SECTION("a print that can't skip: nothing can be picked")
    {
        SO::Reading r = desk_reading();
        r.state       = "complete";
        const Desk::View idle = desk_view_of(r);
        Desk::Selection  s;
        CHECK_FALSE(Desk::toggle(s, idle, 0));
        Desk::Selection kept = { "CUBE_ID_0_COPY_0" };
        CHECK(Desk::check(kept, idle) == Desk::Pick::CannotSkip);
        Desk::keep_valid(kept, idle);
        CHECK(kept.empty());
        CHECK(Desk::check(s, Desk::parse_view(409, desk_fixture("objects_labels_off.json"))) == Desk::Pick::CannotSkip);
    }
}

// ---- the button, the send and the job ------------------------------------------------------------------

TEST_CASE("Skip objects desk: a row as the Device tab's button shows it", "[SkipObjects]")
{
    const json rows = json::parse(desk_fixture("printers_rows.json"));
    Desk::ButtonState b = Desk::button_state(rows["printing_u1"]["skip_objects"]);
    CHECK(b.known);
    CHECK(b.enable);
    CHECK(b.total == 3);
    CHECK(b.skipped == 1);
    b = Desk::button_state(rows["u1_labels_off"]["skip_objects"]);
    CHECK_FALSE(b.enable);
    CHECK(b.reason == "labels_off");
    CHECK(b.message == SO::Msg::LABELS_OFF);
    b = Desk::button_state(rows["idle_u1"]["skip_objects"]);
    CHECK(b.message == SO::Msg::NOT_PRINTING);
    b = Desk::button_state(json{ { "available", false }, { "reason", "weird" } });
    CHECK(b.message == Desk::FALLBACK_MESSAGE);
    b = Desk::button_state(json());
    CHECK_FALSE(b.known);
    CHECK_FALSE(b.enable);
    CHECK(b.message == Desk::FALLBACK_MESSAGE);
    // What the shared row call answers reads back the same.
    b = Desk::button_state(SO::Bambu::row_call(bambu_push(), StubJob().fn()));
    CHECK(b.message == SO::Bambu::Msg::NOT_FROM_EDGESLICER);
}

TEST_CASE("Skip objects desk: the button asks again when its printer changed, or after the period", "[SkipObjects]")
{
    Desk::Throttle t;
    CHECK(t.due("a", 1000, 10000));
    t.mark("a", 1000);
    CHECK_FALSE(t.due("a", 5000, 10000));
    CHECK(t.due("b", 5000, 10000));
    CHECK(t.due("a", 11000, 10000));
    CHECK(t.due("a", 500, 10000)); // a clock that went back

    SO::Bambu::Push p = bambu_push();
    const std::string k = Desk::push_key(p);
    CHECK(Desk::push_key(p) == k);
    p.skipped = { 101 };
    CHECK(Desk::push_key(p) != k);
    p = bambu_push();
    p.print_status = "PAUSE";
    CHECK(Desk::push_key(p) != k);
    p = bambu_push();
    p.connected = false;
    CHECK(Desk::push_key(p) != k);
}

TEST_CASE("Skip objects desk: the control route's answers", "[SkipObjects]")
{
    Desk::SendAnswer a = Desk::parse_send(200, R"({"job": 7, "kind": "snapmaker", "dry_run": false})");
    CHECK(a.ok);
    CHECK(a.job == 7);
    a = Desk::parse_send(400, SO::error_json(SO::refuse(400, "would_skip_all", SO::Msg::WOULD_SKIP_ALL)).dump());
    CHECK_FALSE(a.ok);
    CHECK(a.code == "would_skip_all");
    CHECK(a.message == SO::Msg::WOULD_SKIP_ALL);
    a = Desk::parse_send(403, R"({"error": "printer control is off in agent test mode"})");
    CHECK(a.code.empty());
    CHECK(a.message == "printer control is off in agent test mode");
    a = Desk::parse_send(500, "");
    CHECK(a.message == Desk::REFUSED_MESSAGE);

    Desk::JobAnswer j = Desk::parse_job(200, R"({"id": 7, "state": "running"})");
    CHECK_FALSE(j.finished);
    j = Desk::parse_job(200, R"({"id": 7, "state": "done", "error": ""})");
    CHECK(j.finished);
    CHECK(j.ok);
    j = Desk::parse_job(200, R"({"id": 7, "state": "error", "error": "U1 refused the command: HTTP 400"})");
    CHECK(j.finished);
    CHECK_FALSE(j.ok);
    CHECK(j.message == "U1 refused the command: HTTP 400");
    j = Desk::parse_job(404, R"({"error": "no such job"})");
    CHECK(j.finished);
    CHECK_FALSE(j.ok);
}

TEST_CASE("Skip objects desk: which hub id the Device tab's printer goes by", "[SkipObjects]")
{
    CHECK(Desk::printhost_target("10.0.0.5", "", "") == "host");
    CHECK(Desk::printhost_target("10.0.0.5", "d1", "10.0.0.5") == "host");
    CHECK(Desk::printhost_target("10.0.0.5", "d2", "10.0.0.6") == "ph:d2");
    CHECK(Desk::printhost_target("", "d2", "10.0.0.6") == "ph:d2");
    CHECK(Desk::snapmaker_target(true, "sm:SN1") == "connect");
    CHECK(Desk::snapmaker_target(false, "sm:SN1") == "sm:SN1");
    CHECK(Desk::snapmaker_target(false, "") == "connect");
}
