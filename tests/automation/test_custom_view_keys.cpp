#include <catch2/catch.hpp>

// The Custom settings view's file names pages and sections by the title Tab.cpp gives them in English
// (libslic3r/CustomView.hpp). A translated title would name another section in every language, and two sections of one
// page with one title would hide together.

#include <boost/nowide/fstream.hpp>

#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>

namespace {

std::string tab_source()
{
    boost::nowide::ifstream file(std::string(EDGE_SOURCE_DIR) + "/src/slic3r/GUI/Tab.cpp", std::ios::binary);
    std::stringstream       text;
    text << file.rdbuf();
    return text.str();
}

} // namespace

TEST_CASE("Every settings page and section has a name that does not depend on the language", "[CustomView]")
{
    const std::string source = tab_source();
    REQUIRE(!source.empty());

    const std::regex page_call(R"rx(=\s*add_options_page\(\s*([^,]*))rx");
    const std::regex section_call(R"rx(->new_optgroup\(\s*(L\("[^"]*"\)|"[^"]*"|\w+))rx");
    const std::regex literal(R"rx(L\("[^"]+"\))rx");

    std::istringstream    lines(source);
    std::string           line, page;
    std::set<std::string> sections;
    int                   pages = 0, groups = 0, number = 0;
    bool                  extruder_key = true; // the line after an extruder page's creation names it
    while (std::getline(lines, line)) {
        ++number;
        const size_t text = line.find_first_not_of(" \t\r");
        if (text == std::string::npos || line.compare(text, 2, "//") == 0)
            continue;
        if (!extruder_key) {
            INFO("Tab.cpp line " << number);
            CHECK(line.find("view_key = extruder_page_view_key") != std::string::npos);
            extruder_key = true;
        }
        std::smatch match;
        if (std::regex_search(line, match, page_call)) {
            page = match[1];
            sections.clear();
            ++pages;
            INFO("Tab.cpp line " << number << ": page " << page);
            if (std::regex_match(page, literal))
                continue;
            // The extruder pages: numbered and translated titles, one name for all.
            CHECK(page == "page_name");
            extruder_key = false;
        } else if (std::regex_search(line, match, section_call)) {
            const std::string section = match[1];
            ++groups;
            INFO("Tab.cpp line " << number << ": page " << page << ", section " << section);
            const bool named = std::regex_match(section, literal);
            // "": numbered per page. group_title: the auxiliary fans', whose callers pass L() titles.
            const bool known = section == "\"\"" || section == "group_title";
            CHECK((named || known));
            if (named)
                CHECK(sections.insert(section).second);
        }
    }
    // Reads the file's calls at all.
    CHECK(pages > 15);
    CHECK(groups > 100);
}
