#include "LogExport.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "libslic3r/Zipper.hpp"
#include "sentry_wrapper/SentryScrub.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

namespace fs = boost::filesystem;

namespace Slic3r {
namespace LogExport {

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool ends_with(const std::string& s, const char* suffix)
{
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = char(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_word_char(char c) { return Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)) || c == '_'; }

// Replaces `name` (case-insensitive) where it is not part of a longer word.
std::string replace_word_ci(const std::string& line, const std::string& name, const std::string& repl)
{
    if (name.size() < 3 || line.size() < name.size())
        return line;
    const std::string l = lower(line), n = lower(name);
    std::string       out;
    size_t            pos = 0;
    while (true) {
        const size_t hit = l.find(n, pos);
        if (hit == std::string::npos)
            break;
        const bool left_ok  = hit == 0 || !is_word_char(line[hit - 1]);
        const bool right_ok = hit + n.size() >= line.size() || !is_word_char(line[hit + n.size()]);
        out.append(line, pos, hit - pos);
        if (left_ok && right_ok)
            out += repl;
        else
            out.append(line, hit, n.size());
        pos = hit + n.size();
    }
    out.append(line, pos, std::string::npos);
    return out;
}

// True when the four-part number ending right before `start` looks like a version, not an address.
bool version_context(const std::string& s, size_t start)
{
    if (start > 0 && (s[start - 1] == 'v' || s[start - 1] == 'V' || s[start - 1] == '/'))
        return true;
    const size_t from = start > 18 ? start - 18 : 0;
    const std::string before = lower(s.substr(from, start - from));
    for (const char* w : {"version", "ver ", "ver:", "_ver", "\"ver", "firmware", "fw", "edgeslicer", "slicer", "build", "release", "plugin"})
        if (before.find(w) != std::string::npos)
            return true;
    return false;
}

// Replaces dotted-quad IPv4 addresses with "ip#N" (N stable for the export).
std::string tokenize_ipv4(const std::string& s, MaskState& st)
{
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const bool at_start = is_digit(s[i]) && (i == 0 || (!is_digit(s[i - 1]) && s[i - 1] != '.'));
        if (!at_start) {
            out += s[i++];
            continue;
        }
        // parse a.b.c.d
        size_t p = i;
        int    parts[4];
        bool   ok = true;
        for (int k = 0; k < 4 && ok; ++k) {
            size_t q = p;
            int    v = 0;
            while (q < s.size() && is_digit(s[q]) && q - p < 3) {
                v = v * 10 + (s[q] - '0');
                ++q;
            }
            // 01.08.02.00 is a firmware version, not an address: no octet of a real address has a leading zero
            if (q == p || v > 255 || (q - p > 1 && s[p] == '0')) {
                ok = false;
                break;
            }
            parts[k] = v;
            p        = q;
            if (k < 3) {
                if (p < s.size() && s[p] == '.')
                    ++p;
                else
                    ok = false;
            }
        }
        // a fifth group or more digits means this is not an address (1.2.3.4.5, 1.2.3.4567)
        if (ok && p < s.size() && (is_digit(s[p]) || (s[p] == '.' && p + 1 < s.size() && is_digit(s[p + 1]))))
            ok = false;
        if (ok && (version_context(s, i) || parts[0] == 127 || (parts[0] == 0 && parts[1] == 0 && parts[2] == 0 && parts[3] == 0)))
            ok = false;
        if (!ok) {
            // copy the digit run unchanged and move on
            size_t q = i;
            while (q < s.size() && (is_digit(s[q]) || s[q] == '.'))
                ++q;
            out.append(s, i, q - i);
            i = q;
            continue;
        }
        const std::string addr = s.substr(i, p - i);
        auto              it   = st.ips.find(addr);
        if (it == st.ips.end())
            it = st.ips.emplace(addr, int(st.ips.size()) + 1).first;
        out += "ipx" + std::to_string(it->second) + "x"; // no # here: the scrubber reads # as a URL fragment; swapped for ip#N afterwards
        i = p;
    }
    return out;
}

// Reads at most `max_bytes` of a file. A bigger file comes back as head + tail with a marker line,
// cut at line boundaries. `cut` says whether that happened.
std::string read_file_limited(const fs::path& p, std::uintmax_t max_bytes, bool& cut)
{
    cut = false;
    boost::nowide::ifstream f(p.string().c_str(), std::ios::binary);
    if (!f.is_open())
        return {};
    f.seekg(0, std::ios::end);
    const std::uintmax_t size = std::uintmax_t(f.tellg());
    f.seekg(0, std::ios::beg);
    if (size <= max_bytes) {
        std::string s(size_t(size), '\0');
        if (size > 0)
            f.read(&s[0], std::streamsize(size));
        s.resize(size_t(f.gcount()));
        return s;
    }
    cut                       = true;
    const std::uintmax_t head = max_bytes / 10, tail = max_bytes - head;
    std::string          h(size_t(head), '\0'), t(size_t(tail), '\0');
    f.read(&h[0], std::streamsize(head));
    h.resize(size_t(f.gcount()));
    f.clear();
    f.seekg(std::streamoff(size - tail), std::ios::beg);
    f.read(&t[0], std::streamsize(tail));
    t.resize(size_t(f.gcount()));
    const size_t hn = h.find_last_of('\n');
    h.resize(hn == std::string::npos ? 0 : hn + 1);
    const size_t tn = t.find('\n');
    t.erase(0, tn == std::string::npos ? t.size() : tn + 1);
    return h + "[... the middle of this file was left out before masking: it was larger than " + std::to_string(max_bytes) + " bytes ...]\n" + t;
}

std::string time_text(std::time_t t)
{
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
}

std::string size_text(std::uintmax_t b)
{
    char buf[48];
    if (b >= 1024 * 1024)
        std::snprintf(buf, sizeof(buf), "%.2f MB", double(b) / (1024.0 * 1024.0));
    else
        std::snprintf(buf, sizeof(buf), "%.1f KB", double(b) / 1024.0);
    return buf;
}

struct Packed {
    std::string  zip_name;
    std::string  masked;       // masked full text
    std::string  original_note; // "from <size>"
    std::uintmax_t original_size = 0;
    bool         pre_cut = false;
};

} // namespace

// ---------------------------------------------------------------------------------------------------

std::string session_stem(const std::string& f)
{
    // YYYY-MM-DD-HH-MM-SS.log or .log.<n>
    if (f.size() < 23 || f.compare(19, 4, ".log") != 0)
        return {};
    static const char pattern[] = "dddd-dd-dd-dd-dd-dd";
    for (size_t i = 0; i < 19; ++i) {
        if (pattern[i] == 'd' ? !is_digit(f[i]) : f[i] != '-')
            return {};
    }
    if (f.size() > 23) {
        if (f[23] != '.' || f.size() == 24)
            return {};
        for (size_t i = 24; i < f.size(); ++i)
            if (!is_digit(f[i]))
                return {};
    }
    return f.substr(0, 19);
}

std::time_t session_start_time(const std::string& stem)
{
    if (stem.size() != 19)
        return 0;
    std::tm tmv{};
    tmv.tm_year  = std::atoi(stem.substr(0, 4).c_str()) - 1900;
    tmv.tm_mon   = std::atoi(stem.substr(5, 2).c_str()) - 1;
    tmv.tm_mday  = std::atoi(stem.substr(8, 2).c_str());
    tmv.tm_hour  = std::atoi(stem.substr(11, 2).c_str());
    tmv.tm_min   = std::atoi(stem.substr(14, 2).c_str());
    tmv.tm_sec   = std::atoi(stem.substr(17, 2).c_str());
    tmv.tm_isdst = -1;
    const std::time_t t = std::mktime(&tmv);
    return t == std::time_t(-1) ? 0 : t;
}

bool is_log_name(const std::string& filename)
{
    const std::string n = lower(filename);
    if (ends_with(n, ".enc") || ends_with(n, ".dmp") || ends_with(n, ".part"))
        return false;
    if (ends_with(n, ".log") || ends_with(n, ".txt"))
        return true;
    const size_t pos = n.rfind(".log.");
    if (pos == std::string::npos)
        return false;
    for (size_t i = pos + 5; i < n.size(); ++i)
        if (!is_digit(n[i]))
            return false;
    return n.size() > pos + 5;
}

std::vector<SourceFile> list_candidates(const std::vector<SourceDir>& dirs)
{
    std::vector<SourceFile> out;
    for (const SourceDir& d : dirs) {
        boost::system::error_code ec;
        if (!fs::is_directory(d.dir, ec))
            continue;
        auto consider = [&](const fs::path& p) {
            boost::system::error_code e;
            if (!fs::is_regular_file(p, e))
                return;
            const std::string name = p.filename().string();
            bool              take = is_log_name(name);
            if (!take && d.text_only) {
                const std::string ext = lower(p.extension().string());
                take                  = ext == ".log" || ext == ".txt" || ext == ".json" || ext == ".yaml" || ext == ".yml";
            }
            if (!take)
                return;
            SourceFile sf;
            sf.path      = p;
            sf.size      = fs::file_size(p, e);
            sf.mtime     = fs::last_write_time(p, e);
            sf.zip_name  = d.zip_prefix + fs::relative(p, d.dir).generic_string();
            out.push_back(std::move(sf));
        };
        if (d.recursive) {
            for (fs::recursive_directory_iterator it(d.dir, ec), end; !ec && it != end; it.increment(ec))
                consider(it->path());
        } else {
            for (fs::directory_iterator it(d.dir, ec), end; !ec && it != end; it.increment(ec))
                consider(it->path());
        }
    }
    std::sort(out.begin(), out.end(), [](const SourceFile& a, const SourceFile& b) { return a.zip_name < b.zip_name; });
    return out;
}

std::vector<SourceFile> select_files(const std::vector<SourceFile>& candidates, Scope scope, std::time_t now)
{
    if (scope == Scope::AllLogs)
        return candidates;

    std::vector<SourceFile> out;
    if (scope == Scope::Last24h) {
        for (const SourceFile& f : candidates)
            if (f.mtime >= now - 24 * 3600)
                out.push_back(f);
        return out;
    }

    // Last session: the newest session stem decides the start time.
    std::string newest;
    for (const SourceFile& f : candidates) {
        const std::string stem = session_stem(f.path.filename().string());
        if (!stem.empty() && stem > newest)
            newest = stem;
    }
    std::time_t start = newest.empty() ? 0 : session_start_time(newest);
    if (start == 0)
        start = now - 24 * 3600;
    for (const SourceFile& f : candidates) {
        const std::string stem = session_stem(f.path.filename().string());
        if (!stem.empty()) {
            if (stem == newest)
                out.push_back(f);
        } else if (f.mtime >= start - 60) {
            out.push_back(f);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------

std::string mask_line(const std::string& line, MaskState& state)
{
    std::string s = line;
    bool        cr = false;
    if (!s.empty() && s.back() == '\r') {
        cr = true;
        s.pop_back();
    }
    for (const std::string& n : state.user_names)
        s = replace_word_ci(s, n, "<user>");
    for (const std::string& n : state.host_names)
        s = replace_word_ci(s, n, "<computer>");
    s = tokenize_ipv4(s, state);
    // std::regex recurses per character and overflows the stack on very long lines (a one-line JSON
    // dump of 200 KB did), so a long line goes through the scrubber in pieces cut at a space, comma
    // or quote. A secret is never longer than a piece.
    constexpr size_t kPiece = 2000;
    if (s.size() <= kPiece) {
        s = scrub_for_crash_report(s, 0);
    } else {
        std::string joined;
        joined.reserve(s.size());
        size_t pos = 0;
        while (pos < s.size()) {
            size_t end = std::min(s.size(), pos + kPiece);
            if (end < s.size()) {
                const size_t cut = s.find_last_of(" ,\"", end - 1);
                if (cut != std::string::npos && cut > pos + kPiece / 2)
                    end = cut + 1;
            }
            joined += scrub_for_crash_report(s.substr(pos, end - pos), 0);
            pos = end;
        }
        s = std::move(joined);
    }
    // ipx<N>x -> ip#<N>
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            if (s.compare(i, 3, "ipx") == 0 && (i == 0 || !is_word_char(s[i - 1]))) {
                size_t q = i + 3;
                while (q < s.size() && is_digit(s[q]))
                    ++q;
                if (q > i + 3 && q < s.size() && s[q] == 'x' && (q + 1 >= s.size() || !is_word_char(s[q + 1]))) {
                    out += "ip#" + s.substr(i + 3, q - i - 3);
                    i = q + 1;
                    continue;
                }
            }
            out += s[i++];
        }
        s = std::move(out);
    }
    if (cr)
        s += '\r';
    return s;
}

std::string mask_text(const std::string& text, MaskState& state)
{
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        const bool has_nl = nl != std::string::npos;
        if (!has_nl)
            nl = text.size();
        out += mask_line(text.substr(pos, nl - pos), state);
        if (has_nl)
            out += '\n';
        pos = nl + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------

std::string trim_to_budget(const std::string& text, std::size_t budget, TrimInfo* info)
{
    if (info)
        *info = TrimInfo{};
    if (text.size() <= budget)
        return text;
    constexpr size_t kMarker = 200;
    budget                   = std::max<size_t>(budget, 1024);
    const size_t head_target = std::min<size_t>(budget / 10, 64 * 1024);
    const size_t tail_target = budget > head_target + kMarker ? budget - head_target - kMarker : 0;

    size_t head_end = 0;
    if (head_target > 0) {
        const size_t nl = text.rfind('\n', head_target - 1);
        if (nl != std::string::npos)
            head_end = nl + 1;
    }
    size_t tail_start = text.size();
    if (tail_target > 0 && tail_target < text.size()) {
        const size_t nl = text.find('\n', text.size() - tail_target);
        if (nl != std::string::npos)
            tail_start = nl + 1;
    } else if (tail_target >= text.size()) {
        tail_start = head_end;
    }
    if (tail_start <= head_end)
        return text;

    const size_t removed_bytes = tail_start - head_end;
    const size_t removed_lines = size_t(std::count(text.begin() + head_end, text.begin() + tail_start, '\n'));
    if (info) {
        info->lines_removed = removed_lines;
        info->bytes_removed = removed_bytes;
    }
    std::string out;
    out.reserve(head_end + kMarker + (text.size() - tail_start));
    out.append(text, 0, head_end);
    out += "[... " + std::to_string(removed_lines) + " lines (" + std::to_string(removed_bytes) + " bytes) trimmed by Export Logs to fit the size limit ...]\n";
    out.append(text, tail_start, std::string::npos);
    return out;
}

std::size_t per_file_limit(const std::vector<std::size_t>& sizes, std::size_t total_budget, std::size_t min_each)
{
    auto total_at = [&](size_t limit) {
        size_t sum = 0;
        for (size_t s : sizes)
            sum += std::min(s, limit);
        return sum;
    };
    size_t biggest = 0;
    for (size_t s : sizes)
        biggest = std::max(biggest, s);
    if (total_at(biggest) <= total_budget)
        return std::numeric_limits<size_t>::max();
    size_t lo = min_each, hi = biggest;
    if (total_at(lo) > total_budget)
        return min_each;
    while (lo < hi) { // largest limit with total_at(limit) <= budget
        const size_t mid = lo + (hi - lo + 1) / 2;
        if (total_at(mid) <= total_budget)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

std::string scope_label(Scope scope)
{
    switch (scope) {
    case Scope::LastSession: return "Last session";
    case Scope::Last24h: return "Last 24 hours";
    case Scope::AllLogs: return "All logs";
    }
    return {};
}

// ---------------------------------------------------------------------------------------------------

ExportResult build_export_zip(const ExportOptions& opt)
{
    ExportResult res;
    try {
        const std::time_t now = opt.now != 0 ? opt.now : std::time(nullptr);

        const std::vector<SourceFile> selected = select_files(list_candidates(opt.dirs), opt.scope, now);

        MaskState mask;
        for (const std::string& n : opt.user_names)
            if (n.size() >= 3)
                mask.user_names.push_back(n);
        for (const std::string& n : opt.host_names)
            if (n.size() >= 3)
                mask.host_names.push_back(n);

        constexpr std::uintmax_t kReadLimit = 24ull * 1024 * 1024; // per file, before masking
        std::vector<Packed>      packed;
        {
            // Read, then cut the raw text to a first budget (masking is the slow part, so mask only what
            // can possibly fit: a log compresses at most about 8:1 and the cap is on the compressed ZIP).
            std::vector<std::string> raws;
            std::vector<size_t>      raw_sizes;
            for (const SourceFile& f : selected) {
                Packed p;
                p.zip_name      = f.zip_name;
                p.original_size = f.size;
                raws.push_back(read_file_limited(f.path, kReadLimit, p.pre_cut));
                raw_sizes.push_back(raws.back().size());
                packed.push_back(std::move(p));
            }
            const size_t raw_limit = per_file_limit(raw_sizes, size_t(opt.zip_cap) * 8);
            for (size_t i = 0; i < packed.size(); ++i) {
                TrimInfo ti;
                if (raw_limit != std::numeric_limits<size_t>::max())
                    raws[i] = trim_to_budget(raws[i], raw_limit, &ti);
                if (ti.bytes_removed > 0)
                    packed[i].pre_cut = true;
                packed[i].masked = mask_text(raws[i], mask);
                std::string().swap(raws[i]);
            }
        }
        for (const auto& ex : opt.extra_files) {
            boost::system::error_code ec;
            if (!fs::is_regular_file(ex.first, ec))
                continue;
            Packed p;
            p.zip_name      = ex.second;
            p.original_size = fs::file_size(ex.first, ec);
            p.masked        = mask_text(read_file_limited(ex.first, 4ull * 1024 * 1024, p.pre_cut), mask);
            packed.push_back(std::move(p));
        }

        // Crash dumps are listed, never packed: they hold process memory and cannot be masked.
        std::string crash_list;
        {
            std::time_t from = now - 24 * 3600;
            if (opt.scope == Scope::AllLogs)
                from = 0;
            if (opt.scope == Scope::LastSession) {
                std::string newest;
                for (const SourceFile& f : selected) {
                    const std::string stem = session_stem(f.path.filename().string());
                    if (stem > newest)
                        newest = stem;
                }
                const std::time_t st = newest.empty() ? 0 : session_start_time(newest);
                if (st != 0)
                    from = st - 60;
            }
            for (const fs::path& dir : opt.crash_dirs) {
                boost::system::error_code ec;
                if (!fs::is_directory(dir, ec))
                    continue;
                for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                    boost::system::error_code e;
                    if (!fs::is_regular_file(it->path(), e) || lower(it->path().extension().string()) != ".dmp")
                        continue;
                    const std::time_t mt = fs::last_write_time(it->path(), e);
                    if (mt < from)
                        continue;
                    crash_list += time_text(mt) + "  " + size_text(fs::file_size(it->path(), e)) + "  " + it->path().filename().string() + "\n";
                }
            }
        }
        if (!crash_list.empty()) {
            Packed p;
            p.zip_name      = "crash_dumps.txt";
            p.original_size = crash_list.size();
            p.masked        = "Crash dump files from this period (listed only, the dumps themselves are not in this ZIP):\n" + crash_list;
            packed.push_back(std::move(p));
        }

        std::vector<std::size_t> sizes;
        for (const Packed& p : packed)
            sizes.push_back(p.masked.size());
        size_t total_raw = 0;
        for (size_t s : sizes)
            total_raw += s;

        const fs::path part = fs::path(opt.zip_path.string() + ".part");
        size_t         budget = std::numeric_limits<size_t>::max(); // total raw bytes allowed
        size_t         floor_budget = packed.size() * 16 * 1024;

        for (int attempt = 0; attempt < 12; ++attempt) {
            const size_t limit = budget == std::numeric_limits<size_t>::max() ? std::numeric_limits<size_t>::max() : per_file_limit(sizes, budget);

            // Build the note first: it is part of the ZIP, so its size counts.
            std::vector<std::string> contents;
            std::string              note;
            size_t                   trimmed_files = 0, used_raw = 0;
            std::string              file_lines;
            for (const Packed& p : packed) {
                TrimInfo    ti;
                std::string c = limit == std::numeric_limits<size_t>::max() ? p.masked : trim_to_budget(p.masked, limit, &ti);
                file_lines += "  " + p.zip_name + "  (" + size_text(p.original_size) + " on disk";
                if (ti.bytes_removed > 0) {
                    ++trimmed_files;
                    file_lines += ", TRIMMED: " + std::to_string(ti.lines_removed) + " lines from the middle removed, first and last lines kept";
                } else if (p.pre_cut) {
                    ++trimmed_files;
                    file_lines += ", TRIMMED: middle of a very large file removed, first and last lines kept";
                }
                file_lines += ")\n";
                used_raw += c.size();
                contents.push_back(std::move(c));
            }
            note += "EdgeSlicer log export\n";
            if (!opt.app_version.empty())
                note += "Version: " + opt.app_version + "\n";
            note += "Exported: " + time_text(now) + "\n";
            note += "Choice: " + scope_label(opt.scope) + "\n";
            note += "Size limit: " + size_text(opt.zip_cap) + "\n\n";
            note += "Masked in these copies (your originals are not changed): printer serial numbers, IP addresses\n"
                    "(one token per address, such as ip#1, the same in every file of this ZIP), access codes, tokens and keys,\n"
                    "e-mail addresses, MAC addresses, the Windows user name and computer name, and web addresses with\n"
                    "credentials.\n";
            note += "Not included: crash dump files (listed in crash_dumps.txt when there are any), encrypted network logs.\n\n";
            if (trimmed_files > 0)
                note += "Some logs were TRIMMED to stay under the size limit. For each trimmed file the first lines (version banner,\n"
                        "start-up) and the last lines (the newest) are kept; a line starting with \"[... \" marks the cut.\n\n";
            else
                note += "Nothing was trimmed.\n\n";
            note += "Files:\n" + file_lines;

            fs::remove(part);
            {
                Zipper z(part.string(), Zipper::TIGHT_COMPRESSION);
                z.add_entry("NOTE.txt", note.data(), note.size());
                for (size_t i = 0; i < packed.size(); ++i)
                    z.add_entry(packed[i].zip_name, contents[i].data(), contents[i].size());
                z.finalize();
            }
            boost::system::error_code ec;
            const std::uintmax_t      zip_size = fs::file_size(part, ec);
            res.zip_size      = zip_size;
            res.files_packed  = packed.size();
            res.files_trimmed = trimmed_files;
            res.note          = note;

            if (zip_size <= opt.zip_cap || used_raw <= floor_budget)
                break;
            // Shrink the raw budget in proportion to how far over we are, with a margin.
            const double ratio = double(opt.zip_cap) * 0.92 / double(zip_size);
            size_t       next  = size_t(double(used_raw) * ratio);
            if (next >= used_raw)
                next = used_raw - used_raw / 20;
            budget = std::max(next, floor_budget);
        }

        fs::remove(opt.zip_path);
        boost::system::error_code ec;
        fs::rename(part, opt.zip_path, ec);
        if (ec) {
            fs::copy_file(part, opt.zip_path);
            fs::remove(part);
        }
        res.zip_size = fs::file_size(opt.zip_path, ec);
        res.ok       = true;
    } catch (const std::exception& e) {
        res.ok    = false;
        res.error = e.what();
    }
    return res;
}

} // namespace LogExport
} // namespace Slic3r
