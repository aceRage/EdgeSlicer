#include <catch2/catch.hpp>

// Edge (mcp gaps PR-16): get_gcode_text's reading of a G-code file (GcodeText.hpp): which lines belong to a layer, the
// bounds of a reply, and the lines that never come out.

#include "slic3r/GUI/Mcp/GcodeText.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r::GUI::Mcp;

namespace {

GcodeTextPage read(const std::string& text, const GcodeTextQuery& query = {}, const std::vector<std::string>& secrets = {})
{
    std::istringstream in(text);
    return read_gcode_text(in, query, secrets);
}

std::vector<std::size_t> numbers(const GcodeTextPage& page)
{
    std::vector<std::size_t> out;
    for (const GcodeTextLine& line : page.lines)
        out.push_back(line.number);
    return out;
}

GcodeTextQuery layer_query(int layer)
{
    GcodeTextQuery query;
    query.layer = layer;
    return query;
}

// As the app writes it for a printer that is no Bambu: the settings behind the layers. Printers' own G-code holds names
// like the tag's, and the settings hold that G-code again.
const std::string kGcode = "; HEADER_BLOCK_START\n"          // 1
                           "G28\n"                           // 2
                           ";LAYER_CHANGE\n"                 // 3
                           ";Z:0.2\n"                        // 4
                           ";BEFORE_LAYER_CHANGE\n"          // 5
                           "G1 X1 Y1 E1\n"                   // 6
                           ";AFTER_LAYER_CHANGE\n"           // 7
                           ";LAYER_CHANGE\n"                 // 8
                           ";Z:0.45\n"                       // 9
                           ";PAUSE_PRINT\n"                  // 10
                           "M600\n"                          // 11
                           "G1 X2 ;LAYER_CHANGE\n"           // 12
                           ";LAYER_CHANGE of a comment\n"    // 13
                           "M104 S0\n"                       // 14
                           "; CONFIG_BLOCK_START\n"          // 15
                           ";LAYER_CHANGE\n"                 // 16
                           "; layer_height = 0.2\n"          // 17
                           "; CONFIG_BLOCK_END\n"            // 18
                           "; estimated printing time = 1m"; // 19

} // namespace

TEST_CASE("G-code text: layers are the ones the slicer counts", "[McpGcodeText]")
{
    const GcodeTextPage all = read(kGcode);
    CHECK(all.line_count == 19);
    CHECK(all.layer_count == 2);
    CHECK(all.matching == 19);
    CHECK(all.next_line == 0);
    REQUIRE(all.lines.size() == 19);
    CHECK(all.lines[1].layer == 0);
    CHECK(all.lines[2].layer == 1);
    CHECK(all.lines[13].layer == 2);
    CHECK(all.lines[16].layer == -1);
    CHECK(all.lines[18].layer == -1);
    CHECK(all.lines[18].text == "; estimated printing time = 1m");

    const GcodeTextPage before = read(kGcode, layer_query(0));
    CHECK(numbers(before) == std::vector<std::size_t>{1, 2});
    CHECK_FALSE(before.layer_z);

    const GcodeTextPage first = read(kGcode, layer_query(1));
    CHECK(numbers(first) == std::vector<std::size_t>{3, 4, 5, 6, 7});
    REQUIRE(first.layer_z);
    CHECK(*first.layer_z == Approx(0.2));

    const GcodeTextPage second = read(kGcode, layer_query(2));
    CHECK(second.layer_first_line == 8);
    CHECK(second.layer_last_line == 14);
    REQUIRE(second.layer_z);
    CHECK(*second.layer_z == Approx(0.45));

    // Indented, as in an {if} block of custom G-code, the tag still counts for the slicer.
    CHECK(read("G28\n  ;LAYER_CHANGE\nG1\n").layer_count == 1);

    const GcodeTextPage none = read(kGcode, layer_query(3));
    CHECK(none.lines.empty());
    CHECK(none.layer_first_line == 0);
}

TEST_CASE("G-code text: a Bambu file has its settings first and its own tag", "[McpGcodeText]")
{
    const std::string text = "; CONFIG_BLOCK_START\n; CHANGE_LAYER\n; CONFIG_BLOCK_END\nG28\n; CHANGE_LAYER\n; Z_HEIGHT: 0.2\n;LAYER_CHANGE\nG1\n; CHANGE_LAYER\n; Z_HEIGHT: 0.4\n";
    const GcodeTextPage page = read(text, layer_query(1));
    CHECK(page.layer_count == 2);
    CHECK(numbers(page) == std::vector<std::size_t>{5, 6, 7, 8});
    REQUIRE(page.layer_z);
    CHECK(*page.layer_z == Approx(0.2));
    CHECK(numbers(read(text, layer_query(0))) == std::vector<std::size_t>{4});
}

TEST_CASE("G-code text: search and line range", "[McpGcodeText]")
{
    GcodeTextQuery query;
    query.search = "layer_change";
    CHECK(numbers(read(kGcode, query)) == std::vector<std::size_t>{3, 5, 7, 8, 12, 13, 16});
    query.layer = 2;
    CHECK(numbers(read(kGcode, query)) == std::vector<std::size_t>{8, 12, 13});
    query.layer.reset();
    query.first_line = 5;
    query.last_line  = 8;
    CHECK(numbers(read(kGcode, query)) == std::vector<std::size_t>{5, 7, 8});
    query.search = "x1.y1"; // no pattern
    CHECK(read(kGcode, query).matching == 0);
}

TEST_CASE("G-code text: a reply is bounded and says where it goes on", "[McpGcodeText]")
{
    std::string text;
    for (int i = 1; i <= 3000; ++i)
        text += "G1 X" + std::to_string(i) + "\n";

    GcodeTextQuery query;
    GcodeTextPage  page = read(text, query);
    CHECK(page.lines.size() == kGcodeTextDefaultLines);
    CHECK(page.matching == 3000);
    CHECK(page.next_line == kGcodeTextDefaultLines + 1);

    query.max_lines = 1000000; // more than a reply carries
    page            = read(text, query);
    CHECK(page.lines.size() == kGcodeTextMaxLines);
    CHECK(page.next_line == kGcodeTextMaxLines + 1);

    // Page by page, every match comes out once.
    query.search    = "X2";
    query.max_lines = 100;
    std::vector<std::size_t> seen;
    int                      pages = 0;
    do {
        page = read(text, query);
        for (std::size_t n : numbers(page))
            seen.push_back(n);
        query.first_line = page.next_line;
    } while (page.next_line != 0 && ++pages < 100);
    CHECK(seen.size() == 1111); // 2, 20-29, 200-299, 2000-2999
    CHECK(std::is_sorted(seen.begin(), seen.end()));

    // Long lines: by bytes.
    std::string wide;
    for (int i = 0; i < 400; ++i)
        wide += "; " + std::string(490, 'a') + "\n";
    query           = GcodeTextQuery();
    query.max_lines = kGcodeTextMaxLines;
    page            = read(wide, query);
    std::size_t bytes = 0;
    for (const GcodeTextLine& line : page.lines)
        bytes += line.text.size();
    CHECK(bytes <= kGcodeTextMaxBytes);
    CHECK(page.lines.size() < 400);
    CHECK(page.next_line == page.lines.size() + 1);
}

TEST_CASE("G-code text: a long line is cut and can be read on", "[McpGcodeText]")
{
    const std::string head(kGcodeTextMaxLine, 'a');
    GcodeTextPage     page = read(head + "tail\r\nG28\r\n");
    REQUIRE(page.lines.size() == 2);
    CHECK(page.lines[0].cut);
    CHECK(page.lines[0].text == head);
    CHECK(page.lines[0].length == kGcodeTextMaxLine + 4);
    CHECK(page.lines[1].text == "G28");
    CHECK_FALSE(page.lines[1].cut);

    GcodeTextQuery query;
    query.column = kGcodeTextMaxLine + 1;
    page         = read(head + "tail\r\nG28\r\n", query);
    REQUIRE(page.lines.size() == 2);
    CHECK(page.lines[0].text == "tail");
    CHECK_FALSE(page.lines[0].cut);
    CHECK(page.lines[1].text.empty());

    // A line without an end is not kept whole.
    page = read(std::string(5 * 1024 * 1024, 'b'));
    REQUIRE(page.lines.size() == 1);
    CHECK(page.lines[0].length == 5 * 1024 * 1024);
    CHECK(page.lines[0].cut);
}

TEST_CASE("G-code text: any bytes can be written as JSON, and no character is split", "[McpGcodeText]")
{
    const std::string euro = "\xE2\x82\xAC";
    GcodeTextPage     page = read("; \xFF\xC3 x\n" + std::string(kGcodeTextMaxLine - 1, 'a') + euro + "\n");
    REQUIRE(page.lines.size() == 2);
    for (const GcodeTextLine& line : page.lines)
        CHECK_NOTHROW(nlohmann::json(line.text).dump());
    CHECK(page.lines[1].text == std::string(kGcodeTextMaxLine - 1, 'a'));
    CHECK(page.lines[1].cut);
    CHECK(read("").line_count == 0);
    CHECK(read("\n").line_count == 1);
}

TEST_CASE("G-code text: lines that can hold a secret never come out", "[McpGcodeText]")
{
    for (const char* line : {"; printhost_apikey = abc", "; printhost_user = joe", ";printhost_password=x", "; printhost_cafile = C:/a.pem",
                             "; printhost_something_new = 1", "; hub_token = 1", "; flashforge_serial_number = SN1", "; PrintHost_ApiKey = a",
                             "  ; printhost_apikey = abc", "; my_access_code = 12345678", "; bambu_password = x",
                             "; print_host = http://joe:pw@192.0.2.1", "; client_secret = x"}) {
        INFO(line);
        CHECK(hides_gcode_line(line, {}));
    }
    for (const char* line : {"; layer_height = 0.2", "; print_host = 192.0.2.1", "G1 X1", "", ";", "; printhost_apikey", "M117 user = x",
                             "; filament_type = PLA;PLA", "; printer_model = Snapmaker J1"}) {
        INFO(line);
        CHECK_FALSE(hides_gcode_line(line, {}));
    }

    // A preset's own secret, wherever it stands.
    const std::vector<std::string> secrets{"s3cr3tKey", "abc", ""};
    CHECK(hides_gcode_line("M118 key=s3cr3tKey;", secrets));
    CHECK(hides_gcode_line("s3cr3tKey", secrets));
    CHECK_FALSE(hides_gcode_line("M118 s3cr3tKeyring", secrets)); // another word
    CHECK_FALSE(hides_gcode_line("G1 abc", secrets));              // too short to look for
    CHECK_FALSE(is_searchable_secret("abc"));

    // Not by search, not by line, not by column; only counted.
    const std::string text = "G28\n; printhost_apikey = TOPSECRET\nM118 s3cr3tKey\nG1\n";
    GcodeTextQuery    query;
    for (const char* search : {"", "TOPSECRET", "printhost", "s3cr3t"}) {
        INFO(search);
        query.search             = search;
        const GcodeTextPage page = read(text, query, secrets);
        CHECK(page.hidden == 2);
        CHECK(page.matching == (query.search.empty() ? 2 : 0));
        for (const GcodeTextLine& line : page.lines) {
            CHECK(line.text.find("SECRET") == std::string::npos);
            CHECK(line.text.find("s3cr3t") == std::string::npos);
        }
    }
    query            = GcodeTextQuery();
    query.first_line = 2;
    query.last_line  = 2;
    query.column     = 22;
    CHECK(read(text, query, secrets).lines.empty());
}
