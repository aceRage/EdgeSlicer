#pragma once

#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port (mcp gaps PR-16): get_gcode_text's reading of a plate's G-code. Not in OrcaSlicer (#17819).
// Pure text work: it takes a stream, so it is tested without the app. Which file it reads is the command's business
// (Tools/PreviewTools.cpp takes the app's own slice result, never a path of the caller).
//
// Layers are counted as GCodeProcessor counts them, which is what the Preview's layer slider shows: one per comment
// line that is the layer-change tag and nothing else, indented or not ("; CHANGE_LAYER" for a Bambu printer, ";LAYER_CHANGE" for the
// others). ";BEFORE_LAYER_CHANGE" and the like, which printers' own G-code holds, are no such line, and the
// settings block (CONFIG_BLOCK_START to CONFIG_BLOCK_END) is not looked at.

struct GcodeTextQuery
{
    // One layer, 1-based as the slider and view_set number them; 0 is what comes before the first layer.
    std::optional<int> layer;
    std::size_t        first_line = 0;   // 1-based; 0: from the start (of the layer)
    std::size_t        last_line  = 0;   // 1-based, included; 0: to the end (of the layer)
    std::string        search;           // plain text, ASCII letters without case; empty: every line
    std::size_t        max_lines = 200;
    std::size_t        column    = 1;    // 1-based: lines are given from this byte on, for one that was cut
};

struct GcodeTextLine
{
    std::size_t number = 0;
    int         layer  = 0;  // -1: in or behind the settings block, which belongs to no layer
    std::string text;        // valid UTF-8, without the line end
    std::size_t length = 0;  // bytes the whole line has
    bool        cut    = false; // `text` is not the rest of the line from `column` on
};

struct GcodeTextPage
{
    std::vector<GcodeTextLine> lines;
    std::size_t line_count  = 0; // of the whole file
    std::size_t layer_count = 0;
    std::size_t matching    = 0; // lines the query asks for, on this page or not; hidden ones are not counted
    std::size_t hidden      = 0; // lines in the asked range left out because they can hold a secret
    std::size_t next_line   = 0; // first_line of the next page; 0 when this is the last
    // The asked layer: where it is and its height. first is 0 when the file has no such layer.
    std::size_t         layer_first_line = 0;
    std::size_t         layer_last_line  = 0;
    std::optional<double> layer_z;
};

// The most a reply carries.
inline constexpr std::size_t kGcodeTextMaxLines     = 1000;
inline constexpr std::size_t kGcodeTextDefaultLines = 200;
inline constexpr std::size_t kGcodeTextMaxLine      = 500;       // bytes of one line
inline constexpr std::size_t kGcodeTextMaxBytes     = 64 * 1024; // of all lines together

// Reads the whole stream once. `secrets` are values that must not come out (secret_values_of_presets in the command);
// see hides_gcode_line().
GcodeTextPage read_gcode_text(std::istream& in, const GcodeTextQuery& query, const std::vector<std::string>& secrets = {});

// True for a line that can hold a secret: a settings line ("; key = value") whose key settings_get does not read or
// that is named like a password, key, token or access code, an address with a user name in it, and any line holding
// one of `secrets` as a word of its own. (The app leaves print_host and the printhost keys out of the block it writes;
// a file opened from elsewhere can hold anything.)
bool hides_gcode_line(const std::string& line, const std::vector<std::string>& secrets);

// `value` may be looked for in lines: long enough that hiding every line with it does not hide ordinary G-code.
bool is_searchable_secret(const std::string& value);

}}} // namespace Slic3r::GUI::Mcp
