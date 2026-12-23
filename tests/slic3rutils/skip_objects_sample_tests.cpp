// Skip objects: the sample plate the desktop's Skip objects window opens on through the MCP tool
// skip_objects_sample (SkipObjectsSample.hpp). It answers through the hub's shared calls with the
// printer's read stubbed, so these pin that the window gets a valid route answer with every case the
// sample promises, and that a sample skip marks objects as the route's checks allow.

#include <catch2/catch.hpp>

#include "slic3r/GUI/SkipObjects.hpp"
#include "slic3r/GUI/SkipObjectsDesk.hpp"
#include "slic3r/GUI/SkipObjectsSample.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using nlohmann::json;
namespace SO     = Slic3r::GUI::SkipObjects;
namespace Desk   = Slic3r::GUI::SkipObjects::Desk;
namespace Sample = Slic3r::GUI::SkipObjects::Desk::Sample;

namespace {

Sample::Options sample_options(Sample::Kind kind, Sample::Mode mode = Sample::Mode::Printing)
{
    Sample::Options o;
    o.kind = kind;
    o.mode = mode;
    return o;
}

int count_if_item(const Desk::View& v, bool (*pred)(const Desk::Item&))
{
    int n = 0;
    for (const Desk::Item& it : v.items)
        if (pred(it)) ++n;
    return n;
}

bool has_non_ascii(const std::string& s)
{
    for (char c : s)
        if ((unsigned char) c >= 0x80) return true;
    return false;
}

bool all_digits(const std::string& s)
{
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

int index_of_name(const Desk::View& v, const std::string& name)
{
    for (size_t i = 0; i < v.items.size(); ++i)
        if (v.items[i].name == name) return int(i);
    return -1;
}

// The cases every printing sample has, whatever the printer.
void check_plate_cases(const Desk::View& v)
{
    REQUIRE(v.ok());
    CHECK(v.can_skip);
    CHECK(v.printing);
    REQUIRE(v.items.size() == size_t(Sample::OBJECTS));
    REQUIRE(v.bed.known);
    CHECK(v.bed.min.x == 0);
    CHECK(v.bed.min.y == 0);
    CHECK(v.bed.max.x == Sample::BED_MM);
    CHECK(v.bed.max.y == Sample::BED_MM);

    // One skipped already.
    CHECK(v.skipped() == 1);
    // One with no outline: drawn as a dot at its centre.
    CHECK(count_if_item(v, [](const Desk::Item& it) { return it.polygon.size() < 3; }) == 1);
    for (const Desk::Item& it : v.items) {
        SO::Point c;
        INFO(it.id);
        CHECK(Desk::item_center(it, c));
        CHECK(c.x > 0);
        CHECK(c.x < Sample::BED_MM);
        CHECK(c.y > 0);
        CHECK(c.y < Sample::BED_MM);
    }
    // A small object inside a bigger one's outline, which the hit test still reaches.
    const int ring = index_of_name(v, "Ring");
    const int pin  = index_of_name(v, "Pin");
    REQUIRE(ring >= 0);
    REQUIRE(pin >= 0);
    for (const SO::Point& p : v.items[pin].polygon) CHECK(Desk::point_in_polygon(v.items[ring].polygon, p));
    CHECK(Desk::polygon_area(v.items[pin].polygon) < Desk::polygon_area(v.items[ring].polygon));
    SO::Point pin_c;
    REQUIRE(Desk::item_center(v.items[pin], pin_c));
    CHECK(Desk::hit_test(v, pin_c) == pin);
    // A long name and a non-ASCII one.
    CHECK(count_if_item(v, [](const Desk::Item& it) { return it.name.size() > 50; }) == 1);
    CHECK(count_if_item(v, [](const Desk::Item& it) { return has_non_ascii(it.name); }) == 1);
    // Two copies of one object.
    CHECK(count_if_item(v, [](const Desk::Item& it) { return it.name.size() > 4 && it.name.compare(it.name.size() - 4, 4, " (2)") == 0; }) == 1);
    // Every id is one a skip can send.
    for (const Desk::Item& it : v.items) CHECK(SO::valid_id(it.id));
}

} // namespace

TEST_CASE("Skip objects sample: the words the MCP tool takes", "[SkipObjects]")
{
    Sample::Kind k = Sample::Kind::Moonraker;
    CHECK(Sample::kind_of("bambu", k));
    CHECK(k == Sample::Kind::Bambu);
    CHECK(Sample::kind_of("moonraker", k));
    CHECK(k == Sample::Kind::Moonraker);
    CHECK_FALSE(Sample::kind_of("elegoo", k));
    CHECK(Sample::kind_name(Sample::Kind::Bambu) == "bambu");

    Sample::Mode m = Sample::Mode::Printing;
    for (const char* word : { "printing", "not_printing", "labels_off" }) {
        INFO(word);
        CHECK(Sample::mode_of(word, m));
        CHECK(Sample::mode_name(m) == word);
    }
    CHECK_FALSE(Sample::mode_of("empty", m));
}

TEST_CASE("Skip objects sample: the Moonraker plate parses into a view with every case", "[SkipObjects]")
{
    const Sample::Plate plate(sample_options(Sample::Kind::Moonraker));
    const auto          answer = plate.objects();
    CHECK(answer.first == 200);
    const Desk::View v = plate.view();
    check_plate_cases(v);
    CHECK(v.source == "moonraker");
    CHECK(v.printer_id == plate.printer_id());
    CHECK(v.printer_name == plate.printer_name());

    // Klipper's labels, and the hub's display names for them.
    for (const Desk::Item& it : v.items) {
        std::string base;
        long long   id = 0, copy = 0;
        INFO(it.id);
        CHECK(SO::parse_label(it.id, base, id, copy));
    }
    const int skipped = v.find("BENCHY_ID_0_COPY_0");
    REQUIRE(skipped >= 0);
    CHECK(v.items[skipped].skipped);
    CHECK(v.items[skipped].name == "Benchy");
    // Printing now: one object, not a skipped one.
    REQUIRE(count_if_item(v, [](const Desk::Item& it) { return it.current; }) == 1);
    const int current = v.find("CALIBRATION_CUBE_ID_1_COPY_0");
    REQUIRE(current >= 0);
    CHECK(v.items[current].current);
    CHECK_FALSE(v.items[current].skipped);
    CHECK(index_of_name(v, "Calibration Cube (2)") >= 0);
    CHECK(index_of_name(v, "\xE9\xBD\xBF\xE8\xBD\xAE Gear") >= 0);
    // The dot has a centre and no outline.
    const int dot = v.find("SPACER_ID_4_COPY_0");
    REQUIRE(dot >= 0);
    CHECK(v.items[dot].has_center);
    CHECK(v.items[dot].polygon.empty());
}

TEST_CASE("Skip objects sample: the Bambu plate parses into a view with every case", "[SkipObjects]")
{
    const Sample::Plate plate(sample_options(Sample::Kind::Bambu));
    const Desk::View    v = plate.view();
    check_plate_cases(v);
    CHECK(v.source == "bambu");
    CHECK(v.kind == "bambu");
    // Bambu's ids are the identify_ids; a Bambu printer doesn't say which object it prints now.
    for (const Desk::Item& it : v.items) {
        INFO(it.id);
        CHECK(all_digits(it.id));
        CHECK_FALSE(it.current);
    }
    const int skipped = v.find("75");
    REQUIRE(skipped >= 0);
    CHECK(v.items[skipped].skipped);
    CHECK(v.items[skipped].name == "3DBenchy");
    CHECK(index_of_name(v, "Calibration cube (2)") >= 0);
    // The dot: a footprint of one point.
    const int dot = v.find("270");
    REQUIRE(dot >= 0);
    CHECK(v.items[dot].polygon.size() < 3);
    SO::Point c;
    CHECK(Desk::item_center(v.items[dot], c));
}

TEST_CASE("Skip objects sample: a skip marks the objects and refuses skipping every object left", "[SkipObjects]")
{
    for (const Sample::Kind kind : { Sample::Kind::Moonraker, Sample::Kind::Bambu }) {
        DYNAMIC_SECTION("kind " << Sample::kind_name(kind))
        {
            Sample::Plate    plate(sample_options(kind));
            const Desk::View before = plate.view();
            REQUIRE(before.ok());
            const std::string ring = before.items[size_t(index_of_name(before, "Ring"))].id;
            const std::string pin  = before.items[size_t(index_of_name(before, "Pin"))].id;

            // The window's own rules before anything is sent.
            Desk::Selection sel;
            for (size_t i = 0; i < before.items.size(); ++i) Desk::toggle(sel, before, int(i));
            CHECK(Desk::check(sel, before) == Desk::Pick::WouldSkipAll);

            // Every object left: the route's refusal, and nothing marked.
            std::vector<std::string> all_left;
            for (const Desk::Item& it : before.items)
                if (!it.skipped) all_left.push_back(it.id);
            const auto all = plate.skip(all_left);
            CHECK(all.first == 400);
            const Desk::SendAnswer all_a = Desk::parse_send(all.first, all.second);
            CHECK_FALSE(all_a.ok);
            CHECK(all_a.code == "would_skip_all");
            CHECK(all_a.message == SO::Msg::WOULD_SKIP_ALL);
            CHECK(plate.view().skipped() == 1);

            // Unknown, already skipped and no ids: refused, nothing marked.
            const auto unknown = plate.skip({ "NOPE_ID_9_COPY_0" });
            CHECK(Desk::parse_send(unknown.first, unknown.second).code == "unknown_object");
            const std::string skipped_id = before.items[size_t(before.find(kind == Sample::Kind::Bambu ? "75" : "BENCHY_ID_0_COPY_0"))].id;
            const auto again = plate.skip({ skipped_id });
            CHECK(Desk::parse_send(again.first, again.second).code == "already_skipped");
            CHECK(plate.skip({}).first == 400);
            CHECK(plate.view().skipped() == 1);

            // Two objects: a job, and both now skipped.
            const auto             sent = plate.skip({ ring, pin });
            const Desk::SendAnswer a    = Desk::parse_send(sent.first, sent.second);
            CHECK(a.ok);
            CHECK(a.job == 1);
            CHECK_FALSE(a.dry_run);
            const Desk::View after = plate.view();
            CHECK(after.skipped() == 3);
            CHECK(after.items[size_t(after.find(ring))].skipped);
            CHECK(after.items[size_t(after.find(pin))].skipped);
            CHECK_FALSE(Desk::selectable(after, after.find(pin)));

            // The next skip is the next job.
            const std::string spacer = after.items[size_t(index_of_name(after, "Spacer"))].id;
            const auto        next   = plate.skip({ spacer });
            CHECK(Desk::parse_send(next.first, next.second).job == 2);
            CHECK(plate.view().skipped() == 4);
        }
    }
}

TEST_CASE("Skip objects sample: skipping the object printing now moves Printing now on", "[SkipObjects]")
{
    Sample::Plate    plate(sample_options(Sample::Kind::Moonraker));
    const auto       sent = plate.skip({ "CALIBRATION_CUBE_ID_1_COPY_0" });
    CHECK(sent.first == 200);
    const Desk::View v = plate.view();
    CHECK(v.items[size_t(v.find("CALIBRATION_CUBE_ID_1_COPY_0"))].skipped);
    REQUIRE(count_if_item(v, [](const Desk::Item& it) { return it.current; }) == 1);
    for (const Desk::Item& it : v.items)
        if (it.current) CHECK_FALSE(it.skipped);
}

TEST_CASE("Skip objects sample: the not printing and labels off states are the route's refusals", "[SkipObjects]")
{
    for (const Sample::Kind kind : { Sample::Kind::Moonraker, Sample::Kind::Bambu }) {
        DYNAMIC_SECTION("not printing, " << Sample::kind_name(kind))
        {
            Sample::Plate    plate(sample_options(kind, Sample::Mode::NotPrinting));
            const Desk::View v = plate.view();
            REQUIRE(v.ok());
            CHECK_FALSE(v.can_skip);
            CHECK_FALSE(v.printing);
            CHECK(v.reason == "not_printing");
            CHECK(v.message == SO::Msg::NOT_PRINTING);
            CHECK(v.items.size() == size_t(Sample::OBJECTS));
            CHECK(count_if_item(v, [](const Desk::Item& it) { return it.current; }) == 0);
            CHECK_FALSE(Desk::selectable(v, 1));
            const auto sent = plate.skip({ v.items[1].id });
            CHECK(sent.first == 409);
            CHECK(Desk::parse_send(sent.first, sent.second).code == "not_printing");
        }
        DYNAMIC_SECTION("labels off, " << Sample::kind_name(kind))
        {
            Sample::Plate    plate(sample_options(kind, Sample::Mode::LabelsOff));
            const Desk::View v = plate.view();
            CHECK(v.status == 409);
            CHECK(v.error == "labels_off");
            CHECK(v.message == SO::Msg::LABELS_OFF);
            CHECK(v.items.empty());
            CHECK(Desk::check(Desk::Selection(), v) == Desk::Pick::CannotSkip);
            const auto sent = plate.skip({ "1" });
            CHECK(Desk::parse_send(sent.first, sent.second).code == "labels_off");
        }
    }
}
