// The folded groups of the settings pages: what is kept of them, and where the page is scrolled to after a click. See
// src/libslic3r/SettingsFolds.hpp.
#include <catch2/catch.hpp>

#include "libslic3r/SettingsFolds.hpp"

#include <nlohmann/json.hpp>

#include <string>

using namespace Slic3r;
using nlohmann::json;

using Kind = SettingsFoldKind;

TEST_CASE("nothing is folded at first", "[SettingsFolds]")
{
    SettingsFolds folds;
    CHECK(folds.text().empty());
    CHECK_FALSE(folds.folded(Kind::Process, "Quality", "Seam"));
    folds.parse("");
    CHECK_FALSE(folds.folded(Kind::Process, "Quality", "Seam"));
}

TEST_CASE("a fold belongs to its kind, page and group", "[SettingsFolds]")
{
    SettingsFolds folds;
    CHECK(folds.set(Kind::Process, "Quality", "Seam", true));
    CHECK_FALSE(folds.set(Kind::Process, "Quality", "Seam", true)); // already
    CHECK(folds.folded(Kind::Process, "Quality", "Seam"));
    CHECK_FALSE(folds.folded(Kind::Process, "Quality", "Precision"));
    CHECK_FALSE(folds.folded(Kind::Process, "Strength", "Seam"));
    CHECK_FALSE(folds.folded(Kind::Filament, "Quality", "Seam"));
    CHECK_FALSE(folds.folded(Kind::Printer, "Quality", "Seam"));
}

TEST_CASE("extruder pages share one name and titles may hold a slash", "[SettingsFolds]")
{
    SettingsFolds folds;
    CHECK(folds.set(Kind::Printer, "extruder", "Retraction", true));
    CHECK(folds.set(Kind::Process, "Strength", "Top/bottom shells", true));
    SettingsFolds again;
    again.parse(folds.text());
    CHECK(again.folded(Kind::Printer, "extruder", "Retraction"));
    CHECK(again.folded(Kind::Process, "Strength", "Top/bottom shells"));
    CHECK_FALSE(again.folded(Kind::Process, "Strength", "Top"));
}

TEST_CASE("a group without a title cannot be folded", "[SettingsFolds]")
{
    SettingsFolds folds;
    CHECK_FALSE(SettingsFolds::can_fold(Kind::Process, "Frequent", "#1"));
    CHECK_FALSE(SettingsFolds::can_fold(Kind::Process, "Quality", ""));
    CHECK_FALSE(SettingsFolds::can_fold(Kind::Process, "", "Seam"));
    CHECK_FALSE(SettingsFolds::can_fold(Kind::None, "Quality", "Seam"));
    CHECK(SettingsFolds::can_fold(Kind::Process, "Quality", "Seam"));
    CHECK_FALSE(folds.set(Kind::Process, "Frequent", "#1", true));
    CHECK_FALSE(folds.set(Kind::None, "Quality", "Seam", true));
    CHECK(folds.text().empty());
}

TEST_CASE("opening a group takes its name out again", "[SettingsFolds]")
{
    SettingsFolds folds;
    folds.set(Kind::Process, "Quality", "Seam", true);
    folds.set(Kind::Process, "Quality", "Precision", true);
    CHECK(json::parse(folds.text()) == json::parse(R"({"process": {"Quality": ["Precision", "Seam"]}})"));
    CHECK(folds.set(Kind::Process, "Quality", "Seam", false));
    CHECK_FALSE(folds.set(Kind::Process, "Quality", "Seam", false));
    CHECK(json::parse(folds.text()) == json::parse(R"({"process": {"Quality": ["Precision"]}})"));
    folds.set(Kind::Process, "Quality", "Precision", false);
    CHECK(folds.text().empty());
}

TEST_CASE("what the text holds besides the folds stays", "[SettingsFolds]")
{
    SettingsFolds folds;
    folds.parse(R"({"version": 7, "sla": {"Pad": ["Pad"]}, "process": {"Quality": ["Seam", 5], "Later": {"a": 1}}, "printer": "x"})");
    CHECK(folds.folded(Kind::Process, "Quality", "Seam"));
    CHECK(folds.set(Kind::Process, "Quality", "Seam", false));
    CHECK(folds.set(Kind::Printer, "Basic information", "Printable space", true));
    const json root = json::parse(folds.text());
    CHECK(root["version"] == 7);
    CHECK(root["sla"] == json::parse(R"({"Pad": ["Pad"]})"));
    CHECK(root["process"]["Quality"] == json::parse("[5]"));
    CHECK(root["process"]["Later"] == json::parse(R"({"a": 1})"));
    CHECK(root["printer"] == json::parse(R"({"Basic information": ["Printable space"]})"));
}

TEST_CASE("a damaged text means nothing is folded, and the next fold replaces it", "[SettingsFolds]")
{
    for (const char *text : {"{", "[1, 2]", "\"process\"", "null", "{\"process\": [\"Quality\"]}"}) {
        INFO(text);
        SettingsFolds folds;
        folds.parse(text);
        CHECK_FALSE(folds.folded(Kind::Process, "Quality", "Seam"));
        CHECK(folds.set(Kind::Process, "Quality", "Seam", true));
        CHECK(json::parse(folds.text()) == json::parse(R"({"process": {"Quality": ["Seam"]}})"));
    }
}

TEST_CASE("a visit opens one group and is not kept", "[SettingsFolds]")
{
    SettingsFoldVisit visit;
    CHECK_FALSE(visit.opens("Quality", "Seam"));
    CHECK_FALSE(visit.opens("", ""));
    visit.open("Quality", "Seam");
    CHECK(visit.opens("Quality", "Seam"));
    CHECK_FALSE(visit.opens("Quality", "Precision"));
    CHECK_FALSE(visit.opens("Strength", "Seam"));
    visit.open("Quality", "Precision"); // the next jump
    CHECK_FALSE(visit.opens("Quality", "Seam"));
    visit.end(); // another page
    CHECK_FALSE(visit.opens("Quality", "Precision"));
}

namespace {

SettingsFoldScroll page(int row, int title, int page_height)
{
    SettingsFoldScroll s;
    s.unit         = 20;
    s.row          = row;
    s.title_before = s.title_after = title;
    s.page_height  = page_height;
    s.view_height  = 400;
    return s;
}

} // namespace

TEST_CASE("the clicked title stays under the pointer", "[SettingsFolds]")
{
    CHECK(settings_fold_scroll_row(page(0, 100, 1000)) == 0);
    CHECK(settings_fold_scroll_row(page(10, 300, 1000)) == 10);

    // Groups above it folded with it.
    SettingsFoldScroll s = page(20, 600, 1000);
    s.title_after        = 400;
    CHECK(settings_fold_scroll_row(s) == 10);
    s.title_after = 407; // to the nearest row
    CHECK(settings_fold_scroll_row(s) == 10);
    s.title_after = 800;
    CHECK(settings_fold_scroll_row(s) == 30);
}

TEST_CASE("a page that got shorter does not scroll past its end", "[SettingsFolds]")
{
    CHECK(settings_fold_scroll_row(page(25, 800, 850)) == 23); // (850 - 400) / 20, rounded up
    CHECK(settings_fold_scroll_row(page(25, 800, 300)) == 0);  // it all fits now
    CHECK(settings_fold_scroll_row(page(0, 0, 0)) == 0);
}

TEST_CASE("the first rows of an opened group come into view", "[SettingsFolds]")
{
    // The last title of the page, near the lower edge of the view.
    SettingsFoldScroll s = page(10, 570, 1200);
    s.show_to            = 690;
    CHECK(settings_fold_scroll_row(s) == 15);
    // They are in view already.
    s.title_before = s.title_after = 300;
    s.show_to                      = 420;
    CHECK(settings_fold_scroll_row(s) == 10);
    // More than the view holds: the title stays in it.
    s.title_before = s.title_after = 570;
    s.show_to                      = 1200;
    CHECK(settings_fold_scroll_row(s) == 28);
}

TEST_CASE("a page without a scroll unit does not divide by zero", "[SettingsFolds]")
{
    SettingsFoldScroll s = page(5, 100, 500);
    s.unit               = 0;
    CHECK(settings_fold_scroll_row(s) == 5);
}
