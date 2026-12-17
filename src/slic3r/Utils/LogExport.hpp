#pragma once

// Help > Export Logs, the part that needs no GUI: which log files go into the ZIP, masking personal
// data in the copies, and keeping the ZIP under a size cap. MainFrame::export_logs only asks the
// user for a scope and a path and calls build_export_zip().
//
// Why it exists: the old export zipped every file in <datadir>/log (weeks of logs, tens of MB) and
// users could not send it on Discord (10 MB limit). Now the default is the last session only, the
// ZIP is held to kDefaultZipCap bytes by trimming the middle of the biggest logs (head and tail are
// kept), and the copies are masked. The files on disk are never touched.
//
// Pure standard C++ plus boost::filesystem and Zipper, so tests/slic3rutils/log_export_tests.cpp
// runs the same code on synthetic logs in a temp directory.

#include <boost/filesystem/path.hpp>

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace Slic3r {
namespace LogExport {

// 9.5 MB: Discord's limit for most users is 10 MB, and the ZIP must also fit a message with text.
constexpr std::uintmax_t kDefaultZipCap = 9500000;

enum class Scope {
    LastSession, // the newest app log (all its rotation parts) and the logs written during that session
    Last24h,     // every log changed in the last 24 hours
    AllLogs      // everything in the log folders
};

// One file that will go into the ZIP.
struct SourceFile {
    boost::filesystem::path path;
    std::string             zip_name; // "log/2026-01-01-10-00-00.log.0"
    std::time_t             mtime = 0;
    std::uintmax_t          size  = 0;
};

// A folder to collect logs from.
struct SourceDir {
    boost::filesystem::path dir;
    std::string             zip_prefix; // "log/" ("" for the zip root); ends with '/' when set
    bool                    recursive = false;
    bool                    text_only = false; // keep only .log / .txt / .json / .yaml (used for the FlashNetwork folder)
};

// ---- session selection ---------------------------------------------------------------------------

// "2026-01-01-10-00-00.log.0" -> "2026-01-01-10-00-00" (the app writes one such name per run, and
// rotates into .0 .1 ...). Empty when `filename` is not an app session log.
std::string session_stem(const std::string& filename);

// The start of the session a stem names (local time), 0 when it cannot be parsed.
std::time_t session_start_time(const std::string& stem);

// True for a log-like file worth exporting (*.log, *.log.<n>, *.txt); false for *.enc, *.dmp and the rest.
bool is_log_name(const std::string& filename);

// Every candidate file of `dirs` (no scope filter yet).
std::vector<SourceFile> list_candidates(const std::vector<SourceDir>& dirs);

// The files `scope` selects out of `candidates`. `now` is the current time (a parameter for tests).
//  LastSession: app logs of the newest session stem, plus any other log (hub, python, plugin host ...)
//               modified at or after that session's start (minus a minute of slack).
//  Last24h:     every log modified within 24 hours of `now`.
//  AllLogs:     everything.
std::vector<SourceFile> select_files(const std::vector<SourceFile>& candidates, Scope scope, std::time_t now);

// ---- masking ---------------------------------------------------------------------------------------

// State that stays the same for the whole export, so one address gets one token everywhere:
// 192.168.1.20 is "ip#1" in every file of this ZIP (and a different number in the next export).
struct MaskState {
    std::map<std::string, int> ips;
    // Names to replace wherever they stand alone (the Windows user name, the computer name).
    std::vector<std::string> user_names;
    std::vector<std::string> host_names;
};

// Masks one line (no newline): the crash-report scrubber (access codes, tokens, keys, serials, e-mail,
// MAC, hosts, home-directory user names, IPv6 ...) plus per-export tokens for IPv4 addresses and the
// user / computer names of `state`.
std::string mask_line(const std::string& line, MaskState& state);

// Masks a whole file's text line by line; line endings are kept.
std::string mask_text(const std::string& text, MaskState& state);

// ---- trimming ---------------------------------------------------------------------------------------

struct TrimInfo {
    std::size_t lines_removed = 0;
    std::size_t bytes_removed = 0;
};

// Cuts `text` to about `budget` bytes: keeps the head (the version banner and start-up lines, at
// most a tenth of the budget) and the tail (the newest lines), drops the middle at line boundaries
// and puts a one-line marker where it was. A text already within the budget comes back unchanged.
std::string trim_to_budget(const std::string& text, std::size_t budget, TrimInfo* info = nullptr);

// Water-filling: the largest per-file limit L such that sum(min(size_i, L)) <= total_budget (at least
// min_each). The big files are cut, the small ones stay whole.
std::size_t per_file_limit(const std::vector<std::size_t>& sizes, std::size_t total_budget, std::size_t min_each = 16 * 1024);

// ---- the export -------------------------------------------------------------------------------------

struct ExportOptions {
    std::vector<SourceDir>                              dirs;
    // Single files that always go in (masked), e.g. go2rtc.yaml: {path, zip name}.
    std::vector<std::pair<boost::filesystem::path, std::string>> extra_files;
    // Folders whose *.dmp files are only listed (name, size, time) in crash_dumps.txt, never packed.
    std::vector<boost::filesystem::path>                crash_dirs;
    Scope                                               scope = Scope::LastSession;
    std::time_t                                         now   = 0; // 0 = std::time(nullptr)
    boost::filesystem::path                             zip_path;
    std::uintmax_t                                      zip_cap = kDefaultZipCap;
    std::string                                         app_version; // for NOTE.txt
    std::vector<std::string>                            user_names;
    std::vector<std::string>                            host_names;
};

struct ExportResult {
    bool           ok = false;
    std::string    error;
    std::uintmax_t zip_size       = 0;
    std::size_t    files_packed   = 0;
    std::size_t    files_trimmed  = 0;
    std::string    note;          // the text written to NOTE.txt
};

// Collects, masks, trims as needed and writes the ZIP (maximum compression). The ZIP is rebuilt with
// a smaller budget until it is <= zip_cap or nothing more can be cut. Never writes to the source files.
ExportResult build_export_zip(const ExportOptions& opt);

std::string scope_label(Scope scope);

} // namespace LogExport
} // namespace Slic3r
