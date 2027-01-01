#include <catch2/catch.hpp>

// Which page an item of the settings page strip stands for (SettingsPageStrip.hpp). In the Basic view the Speed page is
// hidden: "Jump to" on an error about spiral vase then looked for the setting on the pages before Others and stayed
// where it was, because the item's number was taken for the page's number.

#include "slic3r/GUI/SettingsPageStrip.hpp"

#include <set>
#include <string>
#include <vector>

using Titles = std::vector<std::string>;

namespace {

const Titles                             PAGES{"Quality", "Strength", "Speed", "Support", "Multimaterial", "Others"};
const std::vector<std::set<std::string>> SETTINGS{{"layer_height"}, {"wall_loops"},         {"outer_wall_speed"},
                                                  {"enable_support"}, {"enable_prime_tower"}, {"spiral_mode"}};

int item_with(const Titles& strip, const std::string& key)
{
    return SettingsPageStrip::item_of_page(strip, PAGES, [&key](int page) { return SETTINGS[page].count(key) > 0; });
}

} // namespace

TEST_CASE("A setting is found on its page when an earlier page is hidden", "[SettingsPageStrip]")
{
    const Titles all = PAGES;
    CHECK(item_with(all, "spiral_mode") == 5);

    const Titles basic{"Quality", "Strength", "Support", "Multimaterial", "Others"};
    CHECK(item_with(basic, "layer_height") == 0);
    CHECK(item_with(basic, "enable_support") == 2);
    CHECK(item_with(basic, "enable_prime_tower") == 3);
    CHECK(item_with(basic, "spiral_mode") == 4);

    const Titles last_only{"Others"};
    CHECK(item_with(last_only, "spiral_mode") == 0);
}

TEST_CASE("A setting on a page the strip does not show has no item", "[SettingsPageStrip]")
{
    const Titles basic{"Quality", "Strength", "Support", "Multimaterial", "Others"};
    CHECK(item_with(basic, "outer_wall_speed") == -1);
    CHECK(item_with(basic, "no_such_setting") == -1);
    CHECK(item_with({}, "layer_height") == -1);
    // An item no page has the title of is passed over, not taken for another page.
    CHECK(item_with({"Gone", "Others"}, "spiral_mode") == 1);
}
