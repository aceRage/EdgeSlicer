#include <catch2/catch.hpp>

#include "slic3r/GUI/TabVisibility.hpp"

#include <set>
#include <string>
#include <vector>

using namespace Slic3r::GUI;

TEST_CASE("tab visibility: built-in keys", "[TabVisibility]")
{
    CHECK(TabVisibility::key_for_position(MainTabs::Home) == "home");
    CHECK(TabVisibility::key_for_position(MainTabs::Editor3D) == "prepare");
    CHECK(TabVisibility::key_for_position(MainTabs::Preview) == "preview");
    CHECK(TabVisibility::key_for_position(MainTabs::Showcase) == "showcase");
    CHECK(TabVisibility::key_for_position(MainTabs::Monitor) == "device");
    CHECK(TabVisibility::key_for_position(MainTabs::Stream) == "stream");
    CHECK(TabVisibility::key_for_position(MainTabs::Printers) == "printers");
    CHECK(TabVisibility::key_for_position(MainTabs::Project) == "project");
    // Calibration and Layerling move, so they are found by window, not by position.
    CHECK(TabVisibility::key_for_position(MainTabs::Calibration).empty());
    CHECK(TabVisibility::key_for_position(MainTabs::Auxiliary).empty());
    CHECK(TabVisibility::key_for_position(42).empty());
    CHECK(TabVisibility::plugin_page_key("acme.tools", "Panel") == "plugin:acme.tools/Panel");
}

TEST_CASE("tab visibility: Prepare, Preview and Device are locked", "[TabVisibility]")
{
    for (const char *k : {"prepare", "preview", "device"}) {
        CHECK(TabVisibility::is_locked(k));
        CHECK_FALSE(TabVisibility::can_hide(k));
    }
    for (const char *k : {"home", "showcase", "stream", "printers", "project", "calibration", "layerling", "worklist", "plugin:a/b"})
        CHECK(TabVisibility::can_hide(k));
    CHECK(std::string(TabVisibility::worklist_key()) == "worklist");
    CHECK_FALSE(TabVisibility::can_hide(""));

    std::set<std::string> hidden;
    CHECK_FALSE(TabVisibility::set_hidden(hidden, "device", true));
    CHECK_FALSE(TabVisibility::set_hidden(hidden, "prepare", true));
    CHECK_FALSE(TabVisibility::set_hidden(hidden, "", true));
    CHECK(hidden.empty());
    CHECK(TabVisibility::set_hidden(hidden, "home", true));
    CHECK_FALSE(TabVisibility::set_hidden(hidden, "home", true)); // already hidden
    CHECK(TabVisibility::set_hidden(hidden, "home", false));
    CHECK_FALSE(TabVisibility::set_hidden(hidden, "home", false));
    CHECK(hidden.empty());

    // A hand-edited config cannot hide them either.
    CHECK(TabVisibility::parse("prepare;preview;device").empty());
    CHECK(TabVisibility::parse("device;home") == std::set<std::string>{"home"});
    CHECK(TabVisibility::serialize({"device", "home", "preview"}) == "home");
}

TEST_CASE("tab visibility: parse and serialize round trip", "[TabVisibility]")
{
    CHECK(TabVisibility::parse("").empty());
    CHECK(TabVisibility::serialize({}).empty());
    CHECK(TabVisibility::parse(" ; ;;").empty());
    CHECK(TabVisibility::parse(" home ; calibration ;home") == std::set<std::string>{"calibration", "home"});
    CHECK(TabVisibility::serialize({"stream", "home", "calibration"}) == "calibration;home;stream");

    // Plugin keys with the separator, the escape character and line breaks survive.
    const std::set<std::string> odd = {
        TabVisibility::plugin_page_key("a;b", "100% done"),
        TabVisibility::plugin_page_key("x", "line\nbreak\r"),
        TabVisibility::plugin_page_key("p", "%3B literal"),
        "layerling",
    };
    const std::string saved = TabVisibility::serialize(odd);
    CHECK(saved.find('\n') == std::string::npos);
    CHECK(TabVisibility::parse(saved) == odd);

    // A stray '%' that is not an escape is kept as it is.
    CHECK(TabVisibility::parse("plugin:a/50%") == std::set<std::string>{"plugin:a/50%"});
    CHECK(TabVisibility::parse("plugin:a/%zz") == std::set<std::string>{"plugin:a/%zz"});
}

TEST_CASE("tab visibility: selecting a hidden tab shows it again", "[TabVisibility]")
{
    const std::set<std::string> hidden = {"calibration", "plugin:demo/Page"};
    CHECK(TabVisibility::unhide_on_select(hidden, "calibration", false));
    CHECK(TabVisibility::unhide_on_select(hidden, "plugin:demo/Page", false));
    CHECK_FALSE(TabVisibility::unhide_on_select(hidden, "home", false));
    CHECK_FALSE(TabVisibility::unhide_on_select(hidden, "", false));
    // The notebook's own pick after a removal never shows a hidden tab again.
    CHECK_FALSE(TabVisibility::unhide_on_select(hidden, "calibration", true));
}

TEST_CASE("tab visibility: fallback after a removal skips hidden tabs", "[TabVisibility]")
{
    // Home, Prepare, Preview, Showcase(hidden), Device ...
    std::vector<bool> shown = {true, true, true, false, true};
    CHECK(TabVisibility::fallback_selection(4, shown) == 4);
    CHECK(TabVisibility::fallback_selection(3, shown) == 2);
    shown = {false, true};
    CHECK(TabVisibility::fallback_selection(0, shown) == 1);
    shown = {false, false};
    CHECK(TabVisibility::fallback_selection(1, shown) == 1);
    CHECK(TabVisibility::fallback_selection(-1, shown) == -1);
}

TEST_CASE("tab visibility: stepping skips hidden tabs", "[TabVisibility]")
{
    const std::vector<bool> shown = {false, true, true, false, true};
    CHECK(TabVisibility::next_shown(1, true, shown) == 2);
    CHECK(TabVisibility::next_shown(2, true, shown) == 4);
    CHECK(TabVisibility::next_shown(4, true, shown) == 1);
    CHECK(TabVisibility::next_shown(1, false, shown) == 4);
    CHECK(TabVisibility::next_shown(0, true, {true}) == -1);
    CHECK(TabVisibility::next_shown(0, true, {}) == -1);
}
