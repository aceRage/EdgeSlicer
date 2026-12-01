// Order of the printer picker lists (PopupDeviceSort.hpp).
#include <catch2/catch.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include "slic3r/GUI/PopupDeviceSort.hpp"

using namespace Slic3r::GUI;

namespace {
DeviceSortKey key(const std::string &id, const std::string &name, int rank = 0, const std::string &model = "")
{
    DeviceSortKey k;
    k.dev_id      = id;
    k.name        = name;
    k.model       = model;
    k.status_rank = rank;
    return k;
}

std::vector<std::string> sorted_names(DeviceSortMode mode, std::vector<DeviceSortKey> v)
{
    std::sort(v.begin(), v.end(), [mode](const DeviceSortKey &a, const DeviceSortKey &b) { return device_sort_less(mode, a, b); });
    std::vector<std::string> out;
    for (const auto &k : v) out.push_back(k.name);
    return out;
}
} // namespace

TEST_CASE("natural_compare orders digit runs by value", "[PopupDeviceSort]")
{
    CHECK(natural_compare("Printer 2", "Printer 10") < 0);
    CHECK(natural_compare("Printer 10", "Printer 2") > 0);
    CHECK(natural_compare("Printer 02", "Printer 2") == 0);
    CHECK(natural_compare("Printer 1", "Printer 1") == 0);
    CHECK(natural_compare("P3C", "P3C (LAN)") < 0);
    CHECK(natural_compare("a9", "a10b") < 0);
    CHECK(natural_compare("", "a") < 0);
}

TEST_CASE("natural_compare ignores ASCII case", "[PopupDeviceSort]")
{
    CHECK(natural_compare("abc", "ABD") < 0);
    CHECK(natural_compare("Zed", "abc") > 0);
    CHECK(natural_compare("office", "Office") == 0);
}

TEST_CASE("Name mode: Office Printer 1..10 in natural order", "[PopupDeviceSort]")
{
    std::vector<DeviceSortKey> v;
    for (int n : {10, 2, 1, 9, 3}) v.push_back(key("id" + std::to_string(n), "Office Printer " + std::to_string(n)));
    v.push_back(key("idp", "P3C"));
    CHECK(sorted_names(DeviceSortMode::Name, v) ==
          std::vector<std::string>{"Office Printer 1", "Office Printer 2", "Office Printer 3", "Office Printer 9", "Office Printer 10", "P3C"});
}

TEST_CASE("Equal names fall back to dev_id so the order is stable", "[PopupDeviceSort]")
{
    const std::vector<DeviceSortKey> v{key("b", "Same"), key("a", "same")};
    std::vector<DeviceSortKey> s = v;
    std::sort(s.begin(), s.end(), [](const DeviceSortKey &x, const DeviceSortKey &y) { return device_sort_less(DeviceSortMode::Name, x, y); });
    CHECK(s[0].dev_id == "a");
    CHECK(s[1].dev_id == "b");
    CHECK_FALSE(device_sort_less(DeviceSortMode::Name, s[0], s[0]));
}

TEST_CASE("Status mode: ready, busy, needs code, offline, then name", "[PopupDeviceSort]")
{
    const std::vector<DeviceSortKey> v{key("1", "Zeta", 3), key("2", "Beta", 1), key("3", "Alpha", 0), key("4", "Gamma", 2), key("5", "Able", 3), key("6", "Delta", 0)};
    CHECK(sorted_names(DeviceSortMode::Status, v) == std::vector<std::string>{"Alpha", "Delta", "Beta", "Gamma", "Able", "Zeta"});
}

TEST_CASE("Model mode: model then name", "[PopupDeviceSort]")
{
    const std::vector<DeviceSortKey> v{key("1", "B", 0, "O1D"), key("2", "A", 0, "O1D"), key("3", "C", 0, "C11")};
    CHECK(sorted_names(DeviceSortMode::Model, v) == std::vector<std::string>{"C", "A", "B"});
}

TEST_CASE("Sort mode persists as text; unknown text is the default", "[PopupDeviceSort]")
{
    for (auto m : {DeviceSortMode::Name, DeviceSortMode::Status, DeviceSortMode::Model})
        CHECK(device_sort_mode_from_string(device_sort_mode_to_string(m)) == m);
    CHECK(device_sort_mode_from_string("") == DeviceSortMode::Name);
    CHECK(device_sort_mode_from_string("garbage") == DeviceSortMode::Name);
    CHECK(device_sort_next_mode(DeviceSortMode::Name) == DeviceSortMode::Status);
    CHECK(device_sort_next_mode(DeviceSortMode::Status) == DeviceSortMode::Model);
    CHECK(device_sort_next_mode(DeviceSortMode::Model) == DeviceSortMode::Name);
}

TEST_CASE("Status mode: natural name is the secondary key, dev_id last", "[PopupDeviceSort]")
{
    const std::vector<DeviceSortKey> v{key("z", "Printer 10", 0), key("y", "Printer 2", 0), key("x", "Printer 3", 1), key("b", "same", 1), key("a", "SAME", 1)};
    std::vector<DeviceSortKey> s = v;
    std::sort(s.begin(), s.end(), [](const DeviceSortKey &a, const DeviceSortKey &b) { return device_sort_less(DeviceSortMode::Status, a, b); });
    CHECK(s[0].name == "Printer 2");
    CHECK(s[1].name == "Printer 10");
    CHECK(s[2].name == "Printer 3");
    CHECK(s[3].dev_id == "a");
    CHECK(s[4].dev_id == "b");
}

TEST_CASE("Model mode: natural name is the secondary key, dev_id last", "[PopupDeviceSort]")
{
    const std::vector<DeviceSortKey> v{key("d", "Printer 10", 0, "M1"), key("c", "Printer 2", 3, "M1"), key("b", "Other", 0, "M2"), key("a", "other", 0, "M2")};
    std::vector<DeviceSortKey> s = v;
    std::sort(s.begin(), s.end(), [](const DeviceSortKey &a, const DeviceSortKey &b) { return device_sort_less(DeviceSortMode::Model, a, b); });
    CHECK(s[0].name == "Printer 2");  // status is ignored in Model mode
    CHECK(s[1].name == "Printer 10");
    CHECK(s[2].dev_id == "a");
    CHECK(s[3].dev_id == "b");
}

TEST_CASE("short_model_name drops the maker prefix", "[PopupDeviceSort]")
{
    CHECK(short_model_name("Bambu Lab X1 Carbon") == "X1 Carbon");
    CHECK(short_model_name("Bambu Lab H2D") == "H2D");
    CHECK(short_model_name("Bambu Lab A1 mini") == "A1 mini");
    CHECK(short_model_name("Bambu Lab P3C") == "P3C");
    CHECK(short_model_name("Some Other Printer") == "Some Other Printer");
    CHECK(short_model_name("  H2S ") == "H2S");
    CHECK(short_model_name("Bambu Lab ").empty());
    CHECK(short_model_name("").empty());
}

TEST_CASE("picker_show_model_from_string defaults to on", "[PopupDeviceSort]")
{
    CHECK(picker_show_model_from_string(""));
    CHECK(picker_show_model_from_string("true"));
    CHECK(picker_show_model_from_string("1"));
    CHECK_FALSE(picker_show_model_from_string("false"));
    CHECK_FALSE(picker_show_model_from_string("0"));
}
