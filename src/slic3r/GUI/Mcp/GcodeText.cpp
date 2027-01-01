#include "GcodeText.hpp"

#include "McpSettingRules.hpp"

#include "libslic3r/AsciiCtype.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <istream>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

// What is kept of one line. The app writes none as long; a file from elsewhere may be one line without an end.
constexpr std::size_t kKeptLine = 256 * 1024;

std::string lowered(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
    return s;
}

bool starts_with(const std::string& s, const char* head) { return s.rfind(head, 0) == 0; }

// Reads one line, "\n" or "\r\n" ended, into `line`; `length` is what the line has, also when less was kept.
bool next_line(std::istream& in, std::string& line, std::size_t& length)
{
    line.clear();
    length = 0;
    std::streambuf* buf  = in.rdbuf();
    using Traits         = std::streambuf::traits_type;
    bool any             = false;
    bool last_was_return = false;
    for (;;) {
        const int c = buf->sbumpc();
        if (Traits::eq_int_type(c, Traits::eof()))
            break;
        any = true;
        if (c == '\n')
            break;
        ++length;
        last_was_return = c == '\r';
        if (line.size() < kKeptLine)
            line.push_back(Traits::to_char_type(c));
    }
    if (last_was_return) {
        if (line.size() == length)
            line.pop_back();
        --length;
    }
    return any;
}

// `text` with every byte that is no UTF-8 replaced, so the reply can be written as JSON.
std::string valid_utf8(const std::string& text)
{
    using nlohmann::json;
    return json::parse(json(text).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
}

// The first or last place in `text`, at or before `at`, where a UTF-8 character starts.
std::size_t character_start(const std::string& text, std::size_t at)
{
    for (int back = 0; back < 3 && at > 0 && at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80; ++back)
        --at;
    return at;
}

bool holds_word(const std::string& line, const std::string& word)
{
    const auto in_word = [](char c) { return Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)); };
    for (std::size_t at = line.find(word); at != std::string::npos; at = line.find(word, at + 1)) {
        const std::size_t end = at + word.size();
        if ((at == 0 || !in_word(line[at - 1]) || !in_word(word.front())) &&
            (end >= line.size() || !in_word(line[end]) || !in_word(word.back())))
            return true;
    }
    return false;
}

} // namespace

bool is_searchable_secret(const std::string& value) { return value.size() >= 4; }

bool hides_gcode_line(const std::string& line, const std::vector<std::string>& secrets)
{
    for (const std::string& secret : secrets)
        if (is_searchable_secret(secret) && holds_word(line, secret))
            return true;

    // "; key = value", as the settings block and the header write them.
    std::size_t at = line.find_first_not_of(" \t");
    if (at == std::string::npos || line[at] != ';')
        return false;
    const std::size_t equals = line.find('=', at);
    if (equals == std::string::npos)
        return false;
    const auto trimmed = [](const std::string& s) {
        const std::size_t first = s.find_first_not_of(" \t;");
        return first == std::string::npos ? std::string() : s.substr(first, s.find_last_not_of(" \t") - first + 1);
    };
    const std::string key = lowered(trimmed(line.substr(at, equals - at)));
    if (refused_read(key) || starts_with(key, "printhost_") || refused_read_value(key, line.substr(equals + 1)))
        return true;
    for (const char* part : {"password", "passwd", "api_key", "apikey", "access_code", "accesscode", "access_token", "auth_token", "secret"})
        if (key.find(part) != std::string::npos)
            return true;
    return false;
}

GcodeTextPage read_gcode_text(std::istream& in, const GcodeTextQuery& query, const std::vector<std::string>& secrets)
{
    static const char* const tags[] = {"; CHANGE_LAYER", ";LAYER_CHANGE"};

    GcodeTextPage     page;
    const std::string wanted    = lowered(query.search);
    const std::size_t max_lines = std::clamp<std::size_t>(query.max_lines, 1, kGcodeTextMaxLines);
    const std::size_t column    = std::max<std::size_t>(query.column, 1) - 1;
    const char*       tag       = nullptr; // the file's own, known from its first layer
    bool              settings  = false; // in the settings block, or behind one that follows the layers
    bool              full      = false;
    bool              want_z    = false;
    std::size_t       bytes     = 0;
    std::string       line;
    std::size_t       length    = 0;

    while (next_line(in, line, length)) {
        const std::size_t number = ++page.line_count;
        if (starts_with(line, "; CONFIG_BLOCK_START"))
            settings = true;
        // Indentation before the ';' is skipped, as GCodeProcessor does.
        const std::size_t indent = line.find_first_not_of(" \t");
        const auto        is     = [&line, indent](const char* text) { return indent != std::string::npos && line.compare(indent, std::string::npos, text) == 0; };
        if (!settings && (tag != nullptr ? is(tag) : is(tags[0]) || is(tags[1]))) {
            if (tag == nullptr)
                tag = is(tags[0]) ? tags[0] : tags[1];
            ++page.layer_count;
            want_z = query.layer && std::size_t(*query.layer) == page.layer_count;
        }
        const int layer = settings ? -1 : int(page.layer_count);
        // A Bambu file has the block ahead of its layers, the others behind them, with only comments after it.
        if (starts_with(line, "; CONFIG_BLOCK_END"))
            settings = page.layer_count > 0;

        if (query.layer) {
            if (layer != *query.layer)
                continue;
            if (page.layer_first_line == 0)
                page.layer_first_line = number;
            page.layer_last_line = number;
            if (want_z)
                for (const char* head : {"; Z_HEIGHT: ", ";Z:"})
                    if (starts_with(line, head)) {
                        page.layer_z = std::strtod(line.c_str() + std::char_traits<char>::length(head), nullptr);
                        want_z       = false;
                    }
        }
        if (number < query.first_line || (query.last_line != 0 && number > query.last_line))
            continue;
        if (hides_gcode_line(line, secrets)) {
            ++page.hidden;
            continue;
        }
        if (!wanted.empty() && lowered(line).find(wanted) == std::string::npos)
            continue;
        ++page.matching;
        if (full)
            continue;

        GcodeTextLine out;
        out.number              = number;
        out.layer               = layer;
        out.length              = length;
        const std::size_t from  = character_start(line, std::min(column, line.size()));
        std::size_t       until = line.size();
        if (until - from > kGcodeTextMaxLine)
            until = character_start(line, from + kGcodeTextMaxLine);
        if (page.lines.size() >= max_lines || bytes + (until - from) > kGcodeTextMaxBytes) {
            page.next_line = number;
            full           = true;
            continue;
        }
        out.cut  = until < length;
        out.text = valid_utf8(line.substr(from, until - from));
        bytes += until - from;
        page.lines.push_back(std::move(out));
    }
    return page;
}

}}} // namespace Slic3r::GUI::Mcp
