#include "McpLogTail.hpp"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <istream>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

std::vector<std::string> log_tail(std::istream& in, const std::string& min_level, std::size_t lines)
{
    static const std::vector<std::string> levels{"trace", "debug", "info", "warning", "error", "fatal"};
    const auto level_of = [](const std::string& line) {
        for (std::size_t i = 0; i < levels.size(); ++i)
            if (const std::string field = "[" + levels[i] + "]\t"; line.compare(0, field.size(), field) == 0)
                return int(i);
        return -1;
    };
    const int min = int(std::find(levels.begin(), levels.end(), min_level) - levels.begin());
    // The newest entries kept, each its first line and those that continue it, as many as fit in `lines`.
    std::deque<std::vector<std::string>> entries;
    std::size_t                          held = 0;
    // Lines before the file's first entry, which continue an entry of an earlier file, have no level to filter by.
    bool        keeping = min == 0;
    std::string line;
    while (std::getline(in, line)) {
        // The log is written with the platform's line ending and read as binary text.
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (const int level = level_of(line); level >= 0) {
            keeping = level >= min;
            if (keeping)
                entries.emplace_back();
        } else if (keeping && entries.empty()) {
            entries.emplace_back();
        }
        if (!keeping)
            continue;
        entries.back().push_back(std::move(line));
        ++held;
        while (held > lines && entries.size() > 1) {
            held -= entries.front().size();
            entries.pop_front();
        }
    }
    // An entry longer than `lines` gives its first lines.
    std::vector<std::string> out;
    for (std::vector<std::string>& entry : entries)
        for (std::string& kept : entry)
            if (out.size() < lines)
                out.push_back(std::move(kept));
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
