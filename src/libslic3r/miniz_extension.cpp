#include <algorithm>
#include "libslic3r/AsciiCtype.hpp"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "miniz_extension.hpp"
#include "UntrustedInput.hpp"
#include "Utils.hpp"
#include "ZipWorkDir.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#if defined(_MSC_VER) || defined(__MINGW64__) || defined(_WIN32)
#include "boost/nowide/cstdio.hpp"
#include <boost/nowide/convert.hpp>
#endif

#include "I18N.hpp"

//! macro used to mark string used at localization,
//! return same string
#define L(s) Slic3r::I18N::translate(s)

namespace Slic3r {

namespace {
// Decodes the Info-ZIP Unicode Path extra field (0x7075) of a non-UTF-8-flagged entry. The field is
// honoured only when its CRC matches the legacy name; otherwise the legacy name is decoded with the
// system code page, as before.
std::string decode_zip_unicode_path_extra_field(const std::string& extra, const std::string& path)
{
    size_t offset = 0;
    const mz_uint32 path_crc = mz_crc32(0, reinterpret_cast<const unsigned char*>(path.data()), path.size());

    while (offset + 4 <= extra.size()) {
        const unsigned char* field = reinterpret_cast<const unsigned char*>(extra.data() + offset);
        const std::uint16_t len = field[2] | (static_cast<std::uint16_t>(field[3]) << 8);
        if (offset + 4 + len > extra.size())
            break;

        if (field[0] == 0x75 && field[1] == 0x70 && len >= 5 && field[4] == 0x01) {
            const mz_uint32 stored_crc =
                static_cast<mz_uint32>(field[5]) |
                (static_cast<mz_uint32>(field[6]) << 8) |
                (static_cast<mz_uint32>(field[7]) << 16) |
                (static_cast<mz_uint32>(field[8]) << 24);
            if (stored_crc == path_crc)
                return std::string(extra.data() + offset + 9, extra.data() + offset + 4 + len);
        }

        offset += 4 + len;
    }

    return Slic3r::decode_path(path.c_str());
}

bool open_zip(mz_zip_archive *zip, const char *fname, bool isread)
{
    if (!zip) return false;
    const char *mode = isread ? "rb" : "wb";

    FILE *f = nullptr;
#if defined(_WIN32)
    // fname is UTF-8 (the nowide contract). Route it through the shared extended-path helper so an
    // archive stored past MAX_PATH opens even with LongPathsEnabled off.
    const std::wstring wide_path = boost::nowide::widen(fname);
    const std::string  extended  = boost::nowide::narrow(extended_path(boost::filesystem::path(wide_path)).wstring());
    f = boost::nowide::fopen(extended.c_str(), mode);
#elif defined(__GNUC__) && defined(_LARGEFILE64_SOURCE)
    f = fopen64(fname, mode);
#else
    f = fopen(fname, mode);
#endif

    if (!f) {
        zip->m_last_error = MZ_ZIP_FILE_OPEN_FAILED;
        return false;
    }

    bool res = false;
    if (isread)
    {
        res = mz_zip_reader_init_cfile(zip, f, 0, 0);
        if (!res)
            // if we get here it means we tried to open a non-zip file
            // we need to close the file here because the call to mz_zip_get_cfile() made into close_zip() returns a null pointer
            // see: https://github.com/prusa3d/PrusaSlicer/issues/3536
            fclose(f);
    }
    else
        res = mz_zip_writer_init_cfile(zip, f, 0);

    return res;
}

bool close_zip(mz_zip_archive *zip, bool isread)
{
    bool ret = false;
    if (zip) {
        FILE *f = mz_zip_get_cfile(zip);
        ret     = bool(isread ? mz_zip_reader_end(zip)
                          : mz_zip_writer_end(zip));
        if (f) fclose(f);
    }
    return ret;
}

#ifdef _WIN32
// mz_file_write_func writing an extracted entry into an already-open FILE*.
size_t mz_write_to_cfile(void *opaque, mz_uint64 /*file_ofs*/, const void *buffer, size_t size)
{
    return std::fwrite(buffer, 1, size, static_cast<FILE *>(opaque));
}
#endif
}

bool open_zip_reader(mz_zip_archive *zip, const std::string &fname)
{
    return open_zip(zip, fname.c_str(), true);
}

bool open_zip_writer(mz_zip_archive *zip, const std::string &fname)
{
    return open_zip(zip, fname.c_str(), false);
}

bool close_zip_reader(mz_zip_archive *zip) { return close_zip(zip, true); }
bool close_zip_writer(mz_zip_archive *zip) { return close_zip(zip, false); }

std::string decode_archive_entry_path(mz_zip_archive *zip, const mz_zip_archive_file_stat &stat)
{
    if (stat.m_is_utf8)
        return stat.m_filename;

    std::string extra(1024, 0);
    const size_t extra_size = mz_zip_reader_get_extra(zip, stat.m_file_index, extra.data(), extra.size());
    return decode_zip_unicode_path_extra_field(extra.substr(0, extra_size > 0 ? extra_size - 1 : 0), stat.m_filename);
}

bool zip_entry_is_symlink(const mz_zip_archive_file_stat &stat)
{
    const mz_uint32 mode = stat.m_external_attr >> 16;
    return (mode & 0170000u) == 0120000u;
}

namespace {

std::string zip_entry_extra_bytes(mz_zip_archive* zip, mz_uint file_index)
{
    if (zip == nullptr)
        return {};
    // A zero-size buffer makes miniz return the central-directory extra-field length (+1 for its
    // NUL) without copying, so the buffer is sized from the header instead of a 64 KiB block per
    // entry (inspect_zip_entries calls this for up to 10,000 entries). The length is a 16-bit
    // value, so a 0x9901 header anywhere in the field is still found.
    const mz_uint needed = mz_zip_reader_get_extra(zip, file_index, nullptr, 0);
    if (needed <= 1)
        return {};
    std::string  extra(needed, 0);
    const size_t extra_size = mz_zip_reader_get_extra(zip, file_index, extra.data(), static_cast<mz_uint>(extra.size()));
    if (extra_size <= 1)
        return {};
    extra.resize(extra_size - 1);
    return extra;
}

bool extra_field_has_id(const std::string& extra, std::uint16_t id)
{
    size_t offset = 0;
    while (offset + 4 <= extra.size()) {
        const unsigned char* field = reinterpret_cast<const unsigned char*>(extra.data() + offset);
        const std::uint16_t  fid   = static_cast<std::uint16_t>(field[0] | (static_cast<std::uint16_t>(field[1]) << 8));
        const std::uint16_t  len   = static_cast<std::uint16_t>(field[2] | (static_cast<std::uint16_t>(field[3]) << 8));
        if (offset + 4 + len > extra.size())
            break;
        if (fid == id)
            return true;
        offset += 4 + len;
    }
    return false;
}

} // namespace

bool zip_entry_is_encrypted(mz_zip_archive* zip, const mz_zip_archive_file_stat& stat)
{
    if (stat.m_is_encrypted)
        return true;
    if (stat.m_bit_flag & 0x1u) // general-purpose bit 0: traditional PKWARE encryption
        return true;
    if (stat.m_bit_flag & 0x40u) // general-purpose bit 6: strong encryption
        return true;
    if (stat.m_method == 99) // WinZip AES
        return true;
    return extra_field_has_id(zip_entry_extra_bytes(zip, stat.m_file_index), 0x9901);
}

bool zip_name_is_valid_utf8(const std::string& s)
{
    const auto* p   = reinterpret_cast<const unsigned char*>(s.data());
    const auto* end = p + s.size();
    while (p < end) {
        if (*p < 0x80u) {
            ++p;
            continue;
        }
        int extra = 0;
        if ((*p & 0xE0u) == 0xC0u)
            extra = 1;
        else if ((*p & 0xF0u) == 0xE0u)
            extra = 2;
        else if ((*p & 0xF8u) == 0xF0u)
            extra = 3;
        else
            return false;
        if (extra == 1 && *p < 0xC2u) // overlong 2-byte
            return false;
        if (*p > 0xF4u) // above U+10FFFF
            return false;
        // Need `extra` continuation bytes after the lead byte: p[1..extra] must be < end.
        if (end - p <= extra)
            return false;
        const unsigned char lead = p[0];
        const unsigned char next = p[1];
        if (lead == 0xE0u && next < 0xA0u) // overlong 3-byte
            return false;
        if (lead == 0xEDu && next >= 0xA0u) // UTF-16 surrogate U+D800..U+DFFF
            return false;
        if (lead == 0xF0u && next < 0x90u) // overlong 4-byte
            return false;
        if (lead == 0xF4u && next >= 0x90u) // above U+10FFFF
            return false;
        ++p;
        for (int i = 0; i < extra; ++i, ++p)
            if ((*p & 0xC0u) != 0x80u)
                return false;
    }
    return true;
}

std::string escape_zip_entry_bytes(const std::string& raw)
{
    static const char* const hex = "0123456789ABCDEF";
    std::string              out;
    out.reserve(raw.size() * 3);
    for (unsigned char c : raw) {
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (keep)
            out.push_back(static_cast<char>(c));
        else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out.empty() ? std::string("entry") : out;
}

namespace {

std::string sanitize_zip_extract_segment(const std::string& seg)
{
    std::string out;
    out.reserve(seg.size());
    for (unsigned char c : seg) {
        if (c < 0x20 || c == 0x7f || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*')
            out.push_back('_');
        else
            out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();
    if (out.empty())
        return "_";

    // Windows ignores trailing spaces and dots before the extension ("CON .txt" opens CON),
    // so trim them from the stem before the comparison.
    std::string stem = out.substr(0, out.find('.'));
    while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.'))
        stem.pop_back();
    std::string upper;
    upper.reserve(stem.size());
    for (char c : stem)
        upper.push_back(static_cast<char>(Slic3r::ascii_toupper(static_cast<unsigned char>(c))));
    static const char* const reserved[] = {"CON",  "PRN",  "AUX",  "NUL",  "CONIN$", "CONOUT$", "COM1", "COM2",
                                           "COM3", "COM4", "COM5", "COM6", "COM7",   "COM8",    "COM9", "LPT1",
                                           "LPT2", "LPT3", "LPT4", "LPT5", "LPT6",   "LPT7",    "LPT8", "LPT9",
                                           // Superscript digits 1-3 (U+00B9, U+00B2, U+00B3) are also device names.
                                           "COM\xC2\xB9", "COM\xC2\xB2", "COM\xC2\xB3", "LPT\xC2\xB9", "LPT\xC2\xB2", "LPT\xC2\xB3"};
    for (const char* r : reserved)
        if (upper == r) {
            out = "_" + out;
            break;
        }
    // An archive may carry its own work-folder marker; it must never land as a real marker
    // inside a session (review A-3), so it is renamed like a reserved name.
    std::string lower;
    lower.reserve(out.size());
    for (char c : out)
        lower.push_back(static_cast<char>(Slic3r::ascii_tolower(static_cast<unsigned char>(c))));
    if (lower == ZipWorkDir::marker_name())
        out = "_" + out;
    return out;
}

} // namespace

std::string sanitize_zip_extract_path(const std::string& normalized_utf8)
{
    std::string out;
    size_t      start = 0;
    while (start <= normalized_utf8.size()) {
        const size_t      slash = normalized_utf8.find('/', start);
        const std::string seg   = normalized_utf8.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (!seg.empty()) {
            if (!out.empty())
                out += '/';
            out += sanitize_zip_extract_segment(seg);
        }
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return out.empty() ? std::string("_") : out;
}

bool extract_entry_to_file(mz_zip_archive &archive, mz_uint file_index, const boost::filesystem::path &dest_path)
{
#ifdef _WIN32
    // Open the destination ourselves with a Windows extended-length path: miniz's narrow
    // extract_to_file cannot be relied on past MAX_PATH with LongPathsEnabled off, and its wide
    // variant takes a plain (unprefixed) path and a text-mode stream. This keeps the write binary
    // and never goes through the ANSI code page (U+FF0E / U+FF0F look-alikes).
    FILE *file = ::_wfopen(extended_path(dest_path).wstring().c_str(), L"wb");
    if (!file) {
        archive.m_last_error = MZ_ZIP_FILE_OPEN_FAILED;
        return false;
    }

    const bool written = mz_zip_reader_extract_to_callback(&archive, file_index, mz_write_to_cfile, file, 0) != 0;
    const bool closed  = std::fclose(file) == 0;
    if (!written || !closed) {
        if (written && !closed)
            archive.m_last_error = MZ_ZIP_FILE_CLOSE_FAILED;
        // Drop the partial entry rather than leave a truncated file behind.
        boost::system::error_code ec;
        boost::filesystem::remove(extended_path(dest_path), ec);
        return false;
    }
    return true;
#else
    return mz_zip_reader_extract_to_file(&archive, file_index, dest_path.string().c_str(), 0) != MZ_FALSE;
#endif
}

bool extract_entry_to_file(mz_zip_archive &archive, mz_uint file_index, const std::string &dest_path_utf8)
{
#ifdef _WIN32
    return extract_entry_to_file(archive, file_index, boost::filesystem::path(boost::nowide::widen(dest_path_utf8)));
#else
    return mz_zip_reader_extract_to_file(&archive, file_index, dest_path_utf8.c_str(), 0) != MZ_FALSE;
#endif
}

namespace {
struct CappedSink
{
    std::string  *out;
    std::uint64_t cap;
    bool          overflow = false;
};

size_t capped_sink_write(void *opaque, mz_uint64 file_ofs, const void *data, size_t n)
{
    CappedSink *sink = static_cast<CappedSink *>(opaque);
    // Entries are written sequentially; anything else is a corrupt stream.
    if (file_ofs != sink->out->size() || n > sink->cap - std::min<std::uint64_t>(sink->cap, sink->out->size())) {
        sink->overflow = true;
        return 0; // a short write makes miniz abort the extraction
    }
    sink->out->append(static_cast<const char *>(data), n);
    return n;
}

// Streaming file sink used by extract_entries_confined: same overflow rule as CappedSink, so a
// header that understates its size cannot write past the cap. CRC is accumulated as we write.
struct FileCappedSink
{
    FILE*         file     = nullptr;
    std::uint64_t cap      = 0;
    std::uint64_t written  = 0;
    mz_ulong      crc      = 0;
    bool          overflow = false;
    bool          io_error = false;
    bool          cancelled = false;
    // Optional: called after every chunk with the bytes written so far; false cancels.
    const std::function<bool(std::uint64_t)>* on_write = nullptr;
};

size_t file_capped_sink_write(void* opaque, mz_uint64 file_ofs, const void* data, size_t n)
{
    FileCappedSink* sink = static_cast<FileCappedSink*>(opaque);
    if (file_ofs != sink->written || n > sink->cap - std::min<std::uint64_t>(sink->cap, sink->written)) {
        sink->overflow = true;
        return 0;
    }
    if (n > 0 && std::fwrite(data, 1, n, sink->file) != n) {
        sink->io_error = true;
        return 0;
    }
    sink->crc = mz_crc32(sink->crc, static_cast<const unsigned char*>(data), n);
    sink->written += n;
    if (sink->on_write != nullptr && *sink->on_write && !(*sink->on_write)(sink->written)) {
        sink->cancelled = true;
        return 0;
    }
    return n;
}

struct FileCloser
{
    void operator()(FILE* f) const
    {
        if (f != nullptr)
            std::fclose(f);
    }
};

std::unique_ptr<FILE, FileCloser> open_extract_file(const boost::filesystem::path& path)
{
#ifdef _WIN32
    // Extended-length path: the dest may be past MAX_PATH with LongPathsEnabled off.
    return {_wfopen(extended_path(path).c_str(), L"wb"), FileCloser{}};
#else
    return {std::fopen(path.string().c_str(), "wb"), FileCloser{}};
#endif
}

} // namespace

bool read_zip_entry_capped(mz_zip_archive &archive, mz_uint file_index, std::uint64_t cap, std::string &out, std::string *why)
{
    out.clear();
    auto fail = [&](const char *reason) {
        out.clear();
        out.shrink_to_fit();
        if (why != nullptr)
            *why = reason;
        return false;
    };
    mz_zip_archive_file_stat stat;
    if (!mz_zip_reader_file_stat(&archive, file_index, &stat))
        return fail("unreadable entry header");
    if (stat.m_is_directory || stat.m_uncomp_size == 0)
        return true;
    if (stat.m_uncomp_size > cap)
        return fail("entry is larger than the allowed size");
    CappedSink sink{&out, stat.m_uncomp_size}; // stop at the declared size (already within cap)
    out.reserve(static_cast<size_t>(stat.m_uncomp_size)); // the header was just checked against cap
    if (!mz_zip_reader_extract_to_callback(&archive, file_index, capped_sink_write, &sink, 0))
        return fail(sink.overflow ? "entry inflates beyond its declared size" : "entry cannot be inflated");
    if (out.size() != stat.m_uncomp_size)
        return fail("entry size does not match its header");
    return true;
}

namespace {

// An archive entry name is UTF-8. On Windows it is widened explicitly, so the path does not
// depend on whether boost::filesystem has the nowide locale installed (the app installs it,
// a unit test may not).
boost::filesystem::path entry_path(const std::string &name_utf8)
{
#ifdef _WIN32
    return boost::filesystem::path(boost::nowide::widen(name_utf8));
#else
    return boost::filesystem::path(name_utf8);
#endif
}

// UTF-8 text of a path for logs and error messages (path::string() would go through the
// narrow locale, which can throw for characters the code page does not have).
std::string path_utf8(const boost::filesystem::path &p)
{
#ifdef _WIN32
    return boost::nowide::narrow(p.native());
#else
    return p.string();
#endif
}

boost::filesystem::path normalize_dir_path(boost::filesystem::path p)
{
    // Native path only: a generic_string() round-trip is a narrow conversion on Windows.
    // lexically_normal first so "cache/./" becomes a trailing-separator form, then strip
    // that empty (or ".") filename. Do not strip the root ("/", "C:\\"): "C:\\" -> "C:"
    // is a different path (the current directory on that drive).
    p = p.lexically_normal();
    while (!p.empty() && p != p.root_path() && (p.filename().empty() || p.filename() == ".")) {
        const boost::filesystem::path parent = p.parent_path();
        if (parent.empty() || parent == p)
            break;
        p = parent;
    }
    return p;
}

bool leaf_exists(const boost::filesystem::path &p)
{
    boost::system::error_code ec;
    const auto                st = boost::filesystem::symlink_status(extended_path(p), ec);
    return !ec && boost::filesystem::exists(st);
}

bool is_dir_or_dir_symlink(const boost::filesystem::path &p)
{
    boost::system::error_code ec;
    const auto                st = boost::filesystem::symlink_status(extended_path(p), ec);
    if (ec || !boost::filesystem::exists(st))
        return false;
    if (boost::filesystem::is_directory(st))
        return true;
    if (boost::filesystem::is_symlink(st))
        return boost::filesystem::is_directory(extended_path(p), ec);
    return false;
}

// Create missing directories from root toward dir. A regular file already sitting
// on that path (the "blocker" case) is a failure, not an overwrite.
bool ensure_dirs(const boost::filesystem::path &root,
                 const boost::filesystem::path &dir,
                 std::vector<boost::filesystem::path> &created,
                 std::string                         &err)
{
    namespace fs = boost::filesystem;
    const fs::path root_n = normalize_dir_path(root);
    const fs::path dir_n  = normalize_dir_path(dir);
    if (dir_n.empty())
        return true;
    std::vector<fs::path> chain;
    for (fs::path p = dir_n;; p = p.parent_path()) {
        chain.push_back(p);
        if (p == root_n || p.parent_path() == p || p.empty())
            break;
    }
    std::reverse(chain.begin(), chain.end());
    for (const fs::path &p : chain) {
        if (is_dir_or_dir_symlink(p))
            continue;
        if (leaf_exists(p)) {
            err = path_utf8(p) + " is not a directory";
            return false;
        }
        boost::system::error_code ec;
        fs::create_directory(extended_path(p), ec);
        if (ec) {
            err = "create directory failed: " + path_utf8(p) + " (" + ec.message() + ")";
            return false;
        }
        created.push_back(p);
    }
    return true;
}

bool extract_to_path(mz_zip_archive &archive, const mz_zip_archive_file_stat &stat, const boost::filesystem::path &path, std::string &err)
{
    // Wide API only on Windows (see extract_entry_to_file): no narrow attempt first, no fallback.
    const bool res = extract_entry_to_file(archive, stat.m_file_index, path);
    if (!res) {
        const mz_zip_error zip_err = mz_zip_get_last_error(&archive);
        err = std::string("extract failed: ") + stat.m_filename +
              (zip_err != MZ_ZIP_NO_ERROR ? (std::string(" (") + mz_zip_get_error_string(zip_err) + ")") : std::string());
        return false;
    }
    return true;
}

boost::filesystem::path make_part_path(const boost::filesystem::path              &full_dest,
                                       const std::set<boost::filesystem::path>    &reserved)
{
    namespace fs = boost::filesystem;
    // Always a random suffix so an archive that itself contains "x.json.part" cannot steal
    // the staging name of "x.json" (plain dest+".part" collided with that dest).
    for (int attempt = 0; attempt < 64; ++attempt) {
        fs::path unique = full_dest;
        unique += ".part.%%%%%%%%";
        unique = fs::unique_path(unique);
        if (!leaf_exists(unique) && reserved.find(unique) == reserved.end())
            return unique;
    }
    fs::path unique = full_dest;
    unique += ".part.%%%%%%%%";
    return fs::unique_path(unique);
}

bool commit_part(const boost::filesystem::path &part, const boost::filesystem::path &dest, std::string &err)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    // boost::filesystem::rename replaces an existing file (Windows: MoveFileEx REPLACE).
    // A dest-file symlink is replaced rather than followed. A scanner or sync client may hold
    // the fresh .part file for a moment, so a sharing / access error is retried briefly.
    if (!zip_fs_retry([&](boost::system::error_code& e) { fs::rename(extended_path(part), extended_path(dest), e); }, ec)) {
        err = "rename failed: " + path_utf8(part) + " -> " + path_utf8(dest) + " (" + ec.message() + ")";
        return false;
    }
    return true;
}

// First `stem(n).ext` (n = 1, 2, ...) next to `dest` that does not exist on disk. Empty when
// none of the first 10000 candidates is free.
boost::filesystem::path next_free_sibling(const boost::filesystem::path& dest)
{
    namespace fs           = boost::filesystem;
    const std::string leaf = path_utf8(dest.filename());
    const size_t      dot  = leaf.find_last_of('.');
    const std::string stem = (dot != std::string::npos && dot != 0) ? leaf.substr(0, dot) : leaf;
    const std::string ext  = (dot != std::string::npos && dot != 0) ? leaf.substr(dot) : std::string();
    for (unsigned n = 1; n <= 10000; ++n) {
        const fs::path candidate = dest.parent_path() / entry_path(stem + "(" + std::to_string(n) + ")" + ext);
        if (!leaf_exists(candidate))
            return candidate;
    }
    return {};
}

struct StagedFile
{
    boost::filesystem::path dest;
    boost::filesystem::path part;
    bool                    dest_existed = false;
};

void rollback_extract(std::vector<StagedFile>                 &staged,
                      std::vector<boost::filesystem::path>    &created_dirs)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    for (const StagedFile &s : staged) {
        if (!s.part.empty())
            zip_fs_retry([&](boost::system::error_code& e) { fs::remove(extended_path(s.part), e); }, ec);
        // A dest that did not exist before this call and was already committed (rename
        // succeeded) is ours to remove. A pre-existing dest is never deleted.
        if (!s.dest_existed)
            zip_fs_retry([&](boost::system::error_code& e) { fs::remove(extended_path(s.dest), e); }, ec);
    }
    std::sort(created_dirs.begin(), created_dirs.end(), [](const fs::path &a, const fs::path &b) {
        return a.generic_string().size() > b.generic_string().size();
    });
    for (const fs::path &d : created_dirs)
        fs::remove(extended_path(d), ec);
}

enum class ExtractNameVerdict { Ok, Skip, Reject };

ExtractNameVerdict resolve_extract_name(mz_zip_archive&                 archive,
                                        const mz_zip_archive_file_stat& stat,
                                        std::string&                    out_name,
                                        std::string&                    err)
{
    out_name.clear();
    const std::string decoded = decode_archive_entry_path(&archive, stat);
    const std::string raw     = stat.m_filename;
    char              raw_buf[MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE];
    const mz_uint     raw_got = mz_zip_reader_get_filename(&archive, stat.m_file_index, raw_buf, sizeof(raw_buf));
    if (raw_got > 1 && std::strlen(raw_buf) + 1 != raw_got) {
        err = std::string("entry resolves outside the extraction root: ") + raw;
        return ExtractNameVerdict::Reject;
    }
    const std::string safety_src = zip_name_is_valid_utf8(decoded) ? decoded : raw;

    std::string                       normalized;
    const untrusted::ArchiveEntryName verdict = untrusted::normalize_archive_entry_path(safety_src, normalized);
    if (verdict == untrusted::ArchiveEntryName::Skip)
        return ExtractNameVerdict::Skip;
    if (verdict == untrusted::ArchiveEntryName::Reject) {
        err = std::string("entry resolves outside the extraction root: ") + raw;
        return ExtractNameVerdict::Reject;
    }

    std::string name = normalized;
    if (!zip_name_is_valid_utf8(decoded)) {
        std::string escaped;
        size_t      start = 0;
        while (start <= normalized.size()) {
            const size_t      slash = normalized.find('/', start);
            const std::string seg   = normalized.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
            if (!seg.empty()) {
                if (!escaped.empty())
                    escaped += '/';
                escaped += zip_name_is_valid_utf8(seg) ? seg : escape_zip_entry_bytes(seg);
            }
            if (slash == std::string::npos)
                break;
            start = slash + 1;
        }
        name = escaped.empty() ? escape_zip_entry_bytes(raw) : escaped;
    }
    name = sanitize_zip_extract_path(name);

    std::string again;
    if (untrusted::normalize_archive_entry_path(name, again) != untrusted::ArchiveEntryName::Ok) {
        name = sanitize_zip_extract_path(escape_zip_entry_bytes(raw.empty() ? decoded : raw));
        if (untrusted::normalize_archive_entry_path(name, again) != untrusted::ArchiveEntryName::Ok) {
            err = std::string("entry name cannot be sanitized: ") + raw;
            return ExtractNameVerdict::Reject;
        }
    }
    out_name = again;
    return ExtractNameVerdict::Ok;
}

bool exceeds_compression_ratio(std::uint64_t uncomp, std::uint64_t comp, const ZipExtractCaps& caps)
{
    if (uncomp < caps.ratio_min_uncompressed)
        return false;
    if (caps.max_compression_ratio == 0)
        return false;
    if (comp == 0)
        return uncomp > 0;
    if (comp > (std::numeric_limits<std::uint64_t>::max() / caps.max_compression_ratio))
        return false;
    return uncomp > comp * caps.max_compression_ratio;
}

bool extract_entry_capped_to_file(mz_zip_archive&                           archive,
                                  const mz_zip_archive_file_stat&           stat,
                                  const boost::filesystem::path&            path,
                                  std::uint64_t                             cap,
                                  std::string&                              err,
                                  const std::function<bool(std::uint64_t)>* on_write = nullptr)
{
    if (stat.m_is_directory) {
        err = "directory entry cannot be extracted as a file";
        return false;
    }
    if (stat.m_uncomp_size == 0) {
        // Nothing to inflate or CRC: an empty payload's CRC-32 is 0, so a non-zero stored CRC
        // means the header is lying about the size. Reject that instead of writing an empty file.
        if (stat.m_crc32 != 0) {
            err = std::string("CRC check failed: ") + stat.m_filename;
            return false;
        }
        auto f = open_extract_file(path);
        if (!f) {
            err = "create file failed: " + path_utf8(path);
            return false;
        }
        return true;
    }
    if (stat.m_uncomp_size > cap) {
        err = std::string("entry is larger than the allowed size: ") + stat.m_filename;
        return false;
    }

    auto f = open_extract_file(path);
    if (!f) {
        err = "create file failed: " + path_utf8(path);
        return false;
    }

    FileCappedSink sink;
    sink.file = f.get();
    sink.cap  = stat.m_uncomp_size; // stop at the declared size (already within cap)
    sink.crc  = mz_crc32(0, nullptr, 0);
    sink.on_write = on_write;

    if (!mz_zip_reader_extract_to_callback(&archive, stat.m_file_index, file_capped_sink_write, &sink, 0)) {
        const mz_zip_error zip_err = mz_zip_get_last_error(&archive);
        if (sink.cancelled)
            err = ZIP_EXTRACT_CANCELLED;
        else if (sink.overflow)
            err = std::string("entry inflates beyond its declared size: ") + stat.m_filename;
        else if (sink.io_error)
            err = "extract write failed: " + path_utf8(path);
        else if (zip_err == MZ_ZIP_CRC_CHECK_FAILED)
            err = std::string("CRC check failed: ") + stat.m_filename;
        else
            err = std::string("extract failed: ") + stat.m_filename +
                  (zip_err != MZ_ZIP_NO_ERROR ? (std::string(" (") + mz_zip_get_error_string(zip_err) + ")") : std::string());
        return false;
    }
    if (sink.written != stat.m_uncomp_size) {
        err = std::string("entry size does not match its header: ") + stat.m_filename;
        return false;
    }
    if (static_cast<mz_uint32>(sink.crc) != stat.m_crc32) {
        err = std::string("CRC check failed: ") + stat.m_filename;
        return false;
    }
    return true;
}

bool prepare_extract_dest(const boost::filesystem::path&        dest,
                          boost::filesystem::path&              dest_root,
                          std::vector<boost::filesystem::path>& created_dirs,
                          std::string&                          err)
{
    namespace fs = boost::filesystem;
    try {
        dest_root = normalize_dir_path(dest);
        if (!is_dir_or_dir_symlink(dest_root)) {
            if (leaf_exists(dest_root)) {
                err = path_utf8(dest_root) + " is not a directory";
                return false;
            }
            boost::system::error_code ec;
            fs::create_directories(extended_path(dest_root), ec);
            if (ec) {
                err = "create directory failed: " + path_utf8(dest_root) + " (" + ec.message() + ")";
                return false;
            }
            created_dirs.push_back(dest_root);
        }
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        BOOST_LOG_TRIVIAL(error) << "Unzip: dest path: " << err;
        return false;
    }
}

} // namespace

bool extract_archive_confined(mz_zip_archive &archive, const boost::filesystem::path &dest, std::string &err)
{
    namespace fs = boost::filesystem;
    err.clear();
    fs::path              dest_root;
    std::vector<fs::path> created_dirs;
    try {
        dest_root = normalize_dir_path(dest);
        if (!is_dir_or_dir_symlink(dest_root)) {
            if (leaf_exists(dest_root)) {
                err = path_utf8(dest_root) + " is not a directory";
                return false;
            }
            boost::system::error_code ec;
            fs::create_directories(extended_path(dest_root), ec);
            if (ec) {
                err = "create directory failed: " + path_utf8(dest_root) + " (" + ec.message() + ")";
                return false;
            }
            created_dirs.push_back(dest_root);
        }
    } catch (const std::exception &e) {
        err = e.what();
        BOOST_LOG_TRIVIAL(error) << "Unzip: dest path: " << err;
        return false;
    }

    const mz_uint            num_entries = mz_zip_reader_get_num_files(&archive);
    mz_zip_archive_file_stat stat;
    std::vector<StagedFile>  staged;
    std::set<fs::path>       reserved;
    auto                     fail = [&]() {
        rollback_extract(staged, created_dirs);
        return false;
    };

    // Pass 1: validate every entry. Any bad entry rejects the whole archive (D3) so a hostile
    // bundle cannot leave a partial install behind. Dest names are reserved so a staging
    // filename cannot collide with another entry (x.json.part vs x.json).
    // Duplicate names (two entries, or "a\\b" and "a/b", that end up as the same path) are not
    // an error: each is staged to its own .part file and committed in archive order, so the
    // LAST entry in the archive wins, deterministically.
    for (mz_uint i = 0; i < num_entries; ++i) {
        if (!mz_zip_reader_file_stat(&archive, i, &stat)) {
            err = "failed to read archive entry";
            return fail();
        }
        if (zip_entry_is_symlink(stat)) {
            err = std::string("symlink entry rejected: ") + stat.m_filename;
            BOOST_LOG_TRIVIAL(error) << "Unzip: " << err;
            return fail();
        }
        // Backslash separators, "./" prefixes, "a//b" and a trailing separator are normalised
        // first; the result is then judged as strictly as ever. A bare "./" entry has nothing to
        // extract. Two entries that normalise to the same name follow the duplicate rule below.
        std::string name;
        const untrusted::ArchiveEntryName verdict = untrusted::normalize_archive_entry_path(stat.m_filename, name);
        if (verdict == untrusted::ArchiveEntryName::Skip)
            continue;
        if (verdict == untrusted::ArchiveEntryName::Reject ||
            !untrusted::is_path_within_root(dest_root, dest_root / entry_path(name))) {
            err = std::string("entry resolves outside the extraction root: ") + stat.m_filename;
            BOOST_LOG_TRIVIAL(error) << "Unzip: rejecting archive, " << err;
            return fail();
        }
        reserved.insert(dest_root / entry_path(name));
    }

    // Pass 2: stage every file to a unique sibling .part.%%%%%%%%. Dest files are not opened,
    // truncated, or replaced until every entry has been staged. A dest-file symlink is left
    // alone here.
    for (mz_uint i = 0; i < num_entries; ++i) {
        if (!mz_zip_reader_file_stat(&archive, i, &stat)) {
            err = "failed to read archive entry";
            return fail();
        }
        std::string name;
        if (untrusted::normalize_archive_entry_path(stat.m_filename, name) != untrusted::ArchiveEntryName::Ok)
            continue; // Skip: validated as such in pass 1 (a Reject never gets here)
        const fs::path full_dest = dest_root / entry_path(name);
        try {
            if (stat.m_is_directory) {
                if (!ensure_dirs(dest_root, full_dest, created_dirs, err))
                    return fail();
                continue;
            }
            if (stat.m_uncomp_size == 0) {
                BOOST_LOG_TRIVIAL(warning) << "Unzip: invalid size for file " << stat.m_filename;
                continue;
            }
            const fs::path parent = full_dest.parent_path();
            if (!parent.empty() && !ensure_dirs(dest_root, parent, created_dirs, err))
                return fail();
            const fs::path part = make_part_path(full_dest, reserved);
            if (!untrusted::is_path_within_root(dest_root, part)) {
                err = "part path resolves outside the extraction root: " + path_utf8(part);
                return fail();
            }
            reserved.insert(part);
            staged.push_back({full_dest, part, leaf_exists(full_dest)});
            if (!extract_to_path(archive, stat, part, err))
                return fail();
            BOOST_LOG_TRIVIAL(info) << "Unzip: staged file " << stat.m_file_index << " to " << path_utf8(part);
        } catch (const std::exception &e) {
            err = e.what();
            BOOST_LOG_TRIVIAL(error) << "Unzip: archive read exception: " << err;
            return fail();
        }
    }

    // Pass 3: rename each part over its dest. Only now is a pre-existing dest replaced.
    // A failure here can leave a mix of old and new files (already-renamed dests stay;
    // not-yet-renamed dests keep their previous content). Nothing is truncated or deleted,
    // but the result is not atomic across files.
    for (StagedFile &s : staged) {
        if (!commit_part(s.part, s.dest, err))
            return fail();
        s.part.clear();
        BOOST_LOG_TRIVIAL(info) << "Unzip: committed " << path_utf8(s.dest);
    }
    return true;
}

bool extract_archive_confined(const boost::filesystem::path &zip_path, const boost::filesystem::path &dest, std::string &err)
{
    MZ_Archive archive;
    if (!archive.open_reader(path_utf8(zip_path))) {
        err = "unable to open zip reader for " + path_utf8(zip_path);
        BOOST_LOG_TRIVIAL(error) << err;
        return false;
    }
    return extract_archive_confined(archive.arch, dest, err);
}

bool inspect_zip_entries(mz_zip_archive& archive, const ZipExtractCaps& caps, std::vector<ZipEntryInfo>& out, std::string& err)
{
    out.clear();
    err.clear();
    // Central-directory bomb guard: the cap applies to the whole archive (every entry miniz
    // indexed), not just the selected ones, so a zip with millions of tiny headers is refused
    // before any per-entry work.
    const mz_uint num_entries = mz_zip_reader_get_num_files(&archive);
    if (num_entries > caps.max_entries_scanned) {
        err = "ZIP has too many entries (" + std::to_string(num_entries) + "; max " + std::to_string(caps.max_entries_scanned) + ")";
        return false;
    }
    out.reserve(num_entries);
    for (mz_uint i = 0; i < num_entries; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive, i, &stat)) {
            err = "failed to read archive entry";
            out.clear();
            return false;
        }
        ZipEntryInfo info;
        info.index        = i;
        info.raw_name     = stat.m_filename;
        info.decoded_name = decode_archive_entry_path(&archive, stat);
        info.uncomp_size  = stat.m_uncomp_size;
        info.comp_size    = stat.m_comp_size;
        info.crc32        = stat.m_crc32;
        info.is_directory = stat.m_is_directory != 0;
        info.is_symlink   = zip_entry_is_symlink(stat);
        info.is_encrypted = zip_entry_is_encrypted(&archive, stat);
        std::string              name;
        std::string              name_err;
        const ExtractNameVerdict verdict = resolve_extract_name(archive, stat, name, name_err);
        if (verdict == ExtractNameVerdict::Ok) {
            info.extract_name = name;
            info.is_safe      = !info.is_symlink && !info.is_encrypted;
        } else if (verdict == ExtractNameVerdict::Skip) {
            info.is_safe = !info.is_symlink && !info.is_encrypted;
        }
        out.push_back(std::move(info));
    }
    return true;
}

bool extract_entries_confined(mz_zip_archive&                archive,
                              const std::vector<mz_uint>&    indices,
                              const boost::filesystem::path& dest,
                              const ZipExtractCaps&          caps,
                              std::string&                   err)
{
    ZipExtractDests dests;
    return extract_entries_confined(archive, indices, dest, caps, dests, err);
}

bool extract_entries_confined(mz_zip_archive&                archive,
                              const std::vector<mz_uint>&    indices,
                              const boost::filesystem::path& dest,
                              const ZipExtractCaps&          caps,
                              ZipExtractDests&               dests_out,
                              std::string&                   err,
                              const ZipExtractProgressFn&    progress)
{
    namespace fs = boost::filesystem;
    err.clear();
    dests_out.clear();

    fs::path              dest_root;
    std::vector<fs::path> created_dirs;
    if (!prepare_extract_dest(dest, dest_root, created_dirs, err))
        return false;

    std::vector<StagedFile> staged;
    std::vector<mz_uint>    staged_index; // parallel to `staged`
    std::set<fs::path>      reserved;
    auto                    fail = [&]() {
        rollback_extract(staged, created_dirs);
        dests_out.clear();
        return false;
    };

    // Central-directory bomb guard: the cap applies to the whole archive (every entry miniz
    // indexed), not just the selected ones, so a zip with millions of tiny headers is refused
    // before any per-entry work.
    const mz_uint num_entries = mz_zip_reader_get_num_files(&archive);
    if (num_entries > caps.max_entries_scanned) {
        err = "ZIP has too many entries (" + std::to_string(num_entries) + "; max " + std::to_string(caps.max_entries_scanned) + ")";
        return fail();
    }

    struct Planned
    {
        mz_uint                  index;
        mz_zip_archive_file_stat stat;
        std::string              name;
        fs::path                 dest;
        bool                     is_directory = false;
    };
    std::vector<Planned>     planned;
    std::vector<fs::path>    taken;
    std::vector<std::string> encrypted_names;
    std::uint64_t            total_uncomp = 0;

    std::set<mz_uint> seen_indices;
    for (mz_uint index : indices) {
        // A caller passing the same index twice gets one copy, not `name` plus `name(1)`.
        if (!seen_indices.insert(index).second)
            continue;
        if (index >= num_entries) {
            err = "archive entry index out of range";
            return fail();
        }
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&archive, index, &stat)) {
            err = "failed to read archive entry";
            return fail();
        }
        if (zip_entry_is_symlink(stat)) {
            err = std::string("symlink entry rejected: ") + stat.m_filename;
            BOOST_LOG_TRIVIAL(error) << "Unzip: " << err;
            return fail();
        }
        if (zip_entry_is_encrypted(&archive, stat)) {
            const std::string decoded = decode_archive_entry_path(&archive, stat);
            encrypted_names.push_back(decoded.empty() ? std::string(stat.m_filename) : decoded);
            continue;
        }
        std::string              name;
        const ExtractNameVerdict verdict = resolve_extract_name(archive, stat, name, err);
        if (verdict == ExtractNameVerdict::Reject) {
            BOOST_LOG_TRIVIAL(error) << "Unzip: rejecting archive, " << err;
            return fail();
        }
        if (verdict == ExtractNameVerdict::Skip)
            continue;
        if (!untrusted::is_path_within_root(dest_root, dest_root / entry_path(name))) {
            err = std::string("entry resolves outside the extraction root: ") + stat.m_filename;
            BOOST_LOG_TRIVIAL(error) << "Unzip: rejecting archive, " << err;
            return fail();
        }
        if (!stat.m_is_directory) {
            if (stat.m_uncomp_size > caps.max_entry_uncompressed) {
                err = std::string("entry is larger than the allowed size: ") + stat.m_filename;
                return fail();
            }
            if (exceeds_compression_ratio(stat.m_uncomp_size, stat.m_comp_size, caps)) {
                err = std::string("entry compression ratio exceeds the allowed limit: ") + stat.m_filename;
                return fail();
            }
            if (total_uncomp > caps.max_total_uncompressed || stat.m_uncomp_size > caps.max_total_uncompressed - total_uncomp) {
                err = "selected entries exceed the allowed total uncompressed size";
                return fail();
            }
            total_uncomp += stat.m_uncomp_size;
        }
        planned.push_back({index, stat, name, fs::path(), stat.m_is_directory != 0});
    }

    // Every folder the plan needs: directory entries plus every parent of every entry. A file
    // whose name equals one of these ('a' next to 'a/b.stl') would collide with the folder, so
    // it is renamed (`a(1)`) here instead of failing half-way through staging.
    std::vector<fs::path> plan_dirs;
    for (const Planned& p : planned) {
        if (p.is_directory)
            plan_dirs.push_back(dest_root / entry_path(p.name));
        for (size_t slash = p.name.find('/'); slash != std::string::npos; slash = p.name.find('/', slash + 1))
            if (slash > 0)
                plan_dirs.push_back(dest_root / entry_path(p.name.substr(0, slash)));
    }
    for (Planned& p : planned) {
        if (p.is_directory) {
            // Folders merge; they never get a suffix.
            p.dest = dest_root / entry_path(p.name);
        } else {
            std::vector<fs::path> blocked = taken;
            blocked.insert(blocked.end(), plan_dirs.begin(), plan_dirs.end());
            p.dest = ZipWorkDir::uniquify_entry_path(dest_root, p.name, blocked);
            taken.push_back(p.dest);
        }
        if (!untrusted::is_path_within_root(dest_root, p.dest)) {
            err = "entry resolves outside the extraction root: " + path_utf8(p.dest);
            return fail();
        }
        // A file already in the destination where the plan needs a folder cannot be replaced.
        const fs::path root_n = normalize_dir_path(dest_root);
        for (fs::path anc = normalize_dir_path(p.is_directory ? p.dest : p.dest.parent_path());
             !anc.empty() && anc != root_n && anc.parent_path() != anc; anc = anc.parent_path()) {
            if (leaf_exists(anc) && !is_dir_or_dir_symlink(anc)) {
                err = "cannot create folder " + path_utf8(anc) + ": a file with that name already exists in the destination";
                BOOST_LOG_TRIVIAL(error) << "Unzip: " << err;
                return fail();
            }
        }
        reserved.insert(p.dest);
    }

    if (!encrypted_names.empty()) {
        err = (encrypted_names.size() == 1) ? "encrypted entry: " + encrypted_names.front() :
                                              "encrypted entries: " + encrypted_names.front();
        for (size_t i = 1; i < encrypted_names.size(); ++i)
            err += ", " + encrypted_names[i];
        BOOST_LOG_TRIVIAL(error) << "Unzip: " << err;
        return fail();
    }

    if (total_uncomp > 0) {
        boost::system::error_code ec;
        const fs::space_info      space = fs::space(extended_path(dest_root), ec);
        if (!ec && space.capacity > 0 && space.available < total_uncomp) {
            err = "not enough free disk space to extract the selected entries";
            return fail();
        }
    }

    std::uint64_t done_bytes = 0;
    if (progress && !progress(0, total_uncomp)) {
        err = ZIP_EXTRACT_CANCELLED;
        return fail();
    }
    for (const Planned& p : planned) {
        try {
            if (p.is_directory) {
                if (!ensure_dirs(dest_root, p.dest, created_dirs, err))
                    return fail();
                continue;
            }
            const fs::path parent = p.dest.parent_path();
            if (!parent.empty() && !ensure_dirs(dest_root, parent, created_dirs, err))
                return fail();
            const fs::path part = make_part_path(p.dest, reserved);
            if (!untrusted::is_path_within_root(dest_root, part)) {
                err = "part path resolves outside the extraction root: " + path_utf8(part);
                return fail();
            }
            reserved.insert(part);
            staged.push_back({p.dest, part, leaf_exists(p.dest)});
            staged_index.push_back(p.index);
            const std::uint64_t                      base = done_bytes;
            const std::function<bool(std::uint64_t)> on_write =
                progress ? std::function<bool(std::uint64_t)>([&](std::uint64_t w) { return progress(base + w, total_uncomp); }) :
                           std::function<bool(std::uint64_t)>();
            if (!extract_entry_capped_to_file(archive, p.stat, part, caps.max_entry_uncompressed, err, &on_write))
                return fail();
            done_bytes += p.stat.m_uncomp_size;
            if (progress && !progress(done_bytes, total_uncomp)) {
                err = ZIP_EXTRACT_CANCELLED;
                return fail();
            }
            BOOST_LOG_TRIVIAL(info) << "Unzip: staged file " << p.index << " to " << path_utf8(part);
        } catch (const std::exception& e) {
            err = e.what();
            BOOST_LOG_TRIVIAL(error) << "Unzip: archive read exception: " << err;
            return fail();
        }
    }

    for (size_t si = 0; si < staged.size(); ++si) {
        StagedFile& s = staged[si];
        // Planning folds case with ASCII rules only. On a case- or normalization-insensitive
        // file system (APFS, NTFS) 'É.stl' / 'é.stl', or NFC / NFD spellings of one name, are
        // the same file, and the first commit makes the second dest "exist". Ask the file
        // system instead of overwriting: pick the next free `name(n).ext` beside it.
        if (!s.dest_existed && leaf_exists(s.dest)) {
            const fs::path renamed = next_free_sibling(s.dest);
            if (renamed.empty() || !untrusted::is_path_within_root(dest_root, renamed)) {
                err = "could not choose a unique name for " + path_utf8(s.dest);
                return fail();
            }
            BOOST_LOG_TRIVIAL(info) << "Unzip: " << path_utf8(s.dest) << " collides with an extracted file, using " << path_utf8(renamed);
            s.dest = renamed;
        }
        if (!commit_part(s.part, s.dest, err))
            return fail();
        s.part.clear();
        dests_out[staged_index[si]] = s.dest;
        BOOST_LOG_TRIVIAL(info) << "Unzip: committed " << path_utf8(s.dest);
    }
    return true;
}

bool extract_entries_confined(const boost::filesystem::path& zip_path,
                              const std::vector<mz_uint>&    indices,
                              const boost::filesystem::path& dest,
                              const ZipExtractCaps&          caps,
                              std::string&                   err)
{
    ZipExtractDests dests;
    return extract_entries_confined(zip_path, indices, dest, caps, dests, err);
}

bool extract_entries_confined(const boost::filesystem::path& zip_path,
                              const std::vector<mz_uint>&    indices,
                              const boost::filesystem::path& dest,
                              const ZipExtractCaps&          caps,
                              ZipExtractDests&               dests_out,
                              std::string&                   err,
                              const ZipExtractProgressFn&    progress)
{
    dests_out.clear();
    MZ_Archive archive;
    if (!archive.open_reader(path_utf8(zip_path))) {
        if (archive.arch.m_last_error == MZ_ZIP_UNSUPPORTED_MULTIDISK)
            err = "This is a split ZIP archive (.z01 / multi-disk). Edge cannot open split archives; combine the parts first.";
        else
            err = "unable to open zip reader for " + path_utf8(zip_path);
        BOOST_LOG_TRIVIAL(error) << err;
        return false;
    }
    return extract_entries_confined(archive.arch, indices, dest, caps, dests_out, err, progress);
}

MZ_Archive::MZ_Archive() { mz_zip_zero_struct(&arch); }

MZ_Archive::~MZ_Archive() { close(); }

bool MZ_Archive::open_reader(const std::string& fname_utf8)
{
    close();
    mz_zip_zero_struct(&arch);
    if (!open_zip_reader(&arch, fname_utf8))
        return false;
    m_kind = Kind::Reader;
    return true;
}

bool MZ_Archive::open_writer(const std::string& fname_utf8)
{
    close();
    mz_zip_zero_struct(&arch);
    if (!open_zip_writer(&arch, fname_utf8))
        return false;
    m_kind = Kind::Writer;
    return true;
}

bool MZ_Archive::close()
{
    if (m_kind == Kind::Reader) {
        const bool ok = close_zip_reader(&arch);
        m_kind        = Kind::None;
        return ok;
    }
    if (m_kind == Kind::Writer) {
        const bool ok = close_zip_writer(&arch);
        m_kind        = Kind::None;
        return ok;
    }
    return true;
}

std::string MZ_Archive::get_errorstr(mz_zip_error mz_err)
{
    switch (mz_err)
    {
    case MZ_ZIP_NO_ERROR:
        return "no error";
    case MZ_ZIP_UNDEFINED_ERROR:
        return L("undefined error");
    case MZ_ZIP_TOO_MANY_FILES:
        return L("too many files");
    case MZ_ZIP_FILE_TOO_LARGE:
        return L("file too large");
    case MZ_ZIP_UNSUPPORTED_METHOD:
        return L("unsupported method");
    case MZ_ZIP_UNSUPPORTED_ENCRYPTION:
        return L("unsupported encryption");
    case MZ_ZIP_UNSUPPORTED_FEATURE:
        return L("unsupported feature");
    case MZ_ZIP_FAILED_FINDING_CENTRAL_DIR:
        return L("failed finding central directory");
    case MZ_ZIP_NOT_AN_ARCHIVE:
        return L("not a ZIP archive");
    case MZ_ZIP_INVALID_HEADER_OR_CORRUPTED:
        return L("invalid header or corrupted");
    case MZ_ZIP_UNSUPPORTED_MULTIDISK:
        return L("unsupported multidisk");
    case MZ_ZIP_DECOMPRESSION_FAILED:
        return L("decompression failed");
    case MZ_ZIP_COMPRESSION_FAILED:
        return L("compression failed");
    case MZ_ZIP_UNEXPECTED_DECOMPRESSED_SIZE:
        return L("unexpected decompressed size");
    case MZ_ZIP_CRC_CHECK_FAILED:
        return L("CRC check failed");
    case MZ_ZIP_UNSUPPORTED_CDIR_SIZE:
        return L("unsupported central directory size");
    case MZ_ZIP_ALLOC_FAILED:
        return L("allocation failed");
    case MZ_ZIP_FILE_OPEN_FAILED:
        return L("file open failed");
    case MZ_ZIP_FILE_CREATE_FAILED:
        return L("file create failed");
    case MZ_ZIP_FILE_WRITE_FAILED:
        return L("file write failed");
    case MZ_ZIP_FILE_READ_FAILED:
        return L("file read failed");
    case MZ_ZIP_FILE_CLOSE_FAILED:
        return L("file close failed");
    case MZ_ZIP_FILE_SEEK_FAILED:
        return L("file seek failed");
    case MZ_ZIP_FILE_STAT_FAILED:
        return L("file stat failed");
    case MZ_ZIP_INVALID_PARAMETER:
        return L("invalid parameter");
    case MZ_ZIP_INVALID_FILENAME:
        return L("invalid filename");
    case MZ_ZIP_BUF_TOO_SMALL:
        return L("buffer too small");
    case MZ_ZIP_INTERNAL_ERROR:
        return L("internal error");
    case MZ_ZIP_FILE_NOT_FOUND:
        return L("file not found");
    case MZ_ZIP_ARCHIVE_TOO_LARGE:
        return L("archive too large");
    case MZ_ZIP_VALIDATION_FAILED:
        return L("validation failed");
    case MZ_ZIP_WRITE_CALLBACK_FAILED:
        return L("write callback failed");
    default:
        break;
    }

    return "unknown error";
}

} // namespace Slic3r
