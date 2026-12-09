#pragma once

#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// The newest whole entries of a log, at most `lines` lines of them, that are at or above `min_level` ("trace",
// "debug", "info", "warning", "error" or "fatal"). The log file sink starts an entry with its level, "[error]<tab>"
// (set_log_path_and_level(), utils.cpp); a line without one continues the message of the entry above it. An entry
// longer than `lines` gives its first lines. app_log's reader, from OrcaSlicer #17819 (Tools/AppTools.cpp), kept in
// the wx-free core so its test needs no GUI.
std::vector<std::string> log_tail(std::istream& in, const std::string& min_level, std::size_t lines);

}}} // namespace Slic3r::GUI::Mcp
