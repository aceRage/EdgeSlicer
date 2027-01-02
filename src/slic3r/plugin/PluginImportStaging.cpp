#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "PluginImportStaging.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "PluginFsUtils.hpp"
#include "PluginOpenApi.hpp"

#include <libslic3r/UntrustedInput.hpp>
#include <libslic3r/Utils.hpp>
#include <libslic3r/ZipOpen.hpp>
#include <libslic3r/ZipWorkCleaner.hpp>
#include <libslic3r/ZipWorkDir.hpp>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <random>

#ifndef _WIN32
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <sys/vfs.h>
#endif
#include <unistd.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#endif

namespace fs = boost::filesystem;

namespace Slic3r { namespace plugin_import {

namespace {

std::mutex& settings_mutex()
{
    static std::mutex m;
    return m;
}

Limits& active_limits()
{
    static Limits l;
    return l;
}

fs::path& test_imports_root()
{
    static fs::path p;
    return p;
}

std::string to_lower(std::string s)
{
    for (char& c : s)
        c = char(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ends_with_ci(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && to_lower(s.substr(s.size() - suffix.size())) == suffix;
}

std::string utf8_of(const fs::path& p)
{
#ifdef _WIN32
    return boost::nowide::narrow(p.wstring());
#else
    return p.string();
#endif
}

fs::path path_of_utf8(const std::string& s)
{
#ifdef _WIN32
    return fs::path(boost::nowide::widen(s));
#else
    return fs::path(s);
#endif
}

std::string leaf_of(const std::string& s)
{
    const size_t cut = s.find_last_of("/\\");
    return cut == std::string::npos ? s : s.substr(cut + 1);
}

std::string random_hex(size_t chars)
{
    static const char* digits = "0123456789abcdef";
    std::random_device rd;
    std::string        out;
    out.reserve(chars);
    for (size_t i = 0; i < chars; ++i)
        out.push_back(digits[rd() & 0xF]);
    return out;
}

bool components_equal(const fs::path& a, const fs::path& b)
{
#ifdef _WIN32
    return to_lower(utf8_of(a)) == to_lower(utf8_of(b));
#else
    return a == b;
#endif
}

// Path components without the separator entries boost yields for the root directory. With
// is_dir, the "." boost yields for a trailing separator is dropped too.
std::vector<fs::path> components(const fs::path& p, bool is_dir = false)
{
    std::vector<fs::path> out;
    for (const fs::path& c : p) {
        const std::string s = utf8_of(c);
        if (s == "/" || s == "\\")
            continue;
        out.push_back(c);
    }
    if (is_dir && !out.empty() && utf8_of(out.back()) == ".")
        out.pop_back();
    return out;
}

// Removes `p` and everything below it; links (symlinks, junctions) are removed as links, never
// descended into. Counts what was removed.
void remove_no_follow(const fs::path& p, std::size_t& removed)
{
    boost::system::error_code ec;
    const fs::file_status     st = fs::symlink_status(p, ec);
    if (ec || !fs::exists(st))
        return;
    if (fs::is_directory(st) && !ZipWorkCleaner::is_link_or_reparse(p)) {
        std::vector<fs::path> children;
        for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec))
            children.push_back(it->path());
        for (const fs::path& c : children)
            remove_no_follow(c, removed);
    }
#ifdef _WIN32
    const DWORD attr = ::GetFileAttributesW(p.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if (attr & FILE_ATTRIBUTE_READONLY)
            ::SetFileAttributesW(p.c_str(), attr & ~DWORD(FILE_ATTRIBUTE_READONLY));
        const BOOL ok = (attr & FILE_ATTRIBUTE_DIRECTORY) ? ::RemoveDirectoryW(p.c_str()) : ::DeleteFileW(p.c_str());
        if (ok)
            ++removed;
    }
#else
    if (fs::remove(p, ec) && !ec)
        ++removed;
#endif
}

// Stems a file browser may hide the last extension of: "model.exe.stl" shows as "model.exe".
bool stem_has_program_extension(const std::string& name)
{
    const size_t last = name.find_last_of('.');
    if (last == std::string::npos || last == 0)
        return false;
    const std::string stem = to_lower(name.substr(0, last));
    static const char* const k_program[] = {".exe", ".com", ".bat", ".cmd", ".scr", ".pif", ".lnk", ".url", ".msi", ".msp",
                                            ".dll", ".cpl", ".ps1", ".psm1", ".vbs", ".vbe", ".js", ".jse", ".wsf", ".wsh",
                                            ".hta", ".jar", ".py", ".pyw", ".sh", ".command", ".app", ".gcode", ".bgcode",
                                            ".reg", ".inf", ".desktop"};
    for (const char* ext : k_program)
        if (ends_with_ci(stem, ext))
            return true;
    return false;
}

// ---- no-follow open of a file inside the storage folder ----------------------------------------

struct OpenedSource
{
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    std::uint64_t size = 0;

    OpenedSource() = default;
    OpenedSource(const OpenedSource&)            = delete;
    OpenedSource& operator=(const OpenedSource&) = delete;
    ~OpenedSource()
    {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(handle);
#else
        if (fd >= 0)
            ::close(fd);
#endif
    }

    // Bytes read, 0 at the end, -1 on error.
    long long read(char* buf, size_t len)
    {
#ifdef _WIN32
        DWORD got = 0;
        if (!::ReadFile(handle, buf, DWORD(std::min<size_t>(len, 1 << 20)), &got, nullptr))
            return -1;
        return (long long) got;
#else
        for (;;) {
            const ssize_t got = ::read(fd, buf, len);
            if (got < 0 && errno == EINTR)
                continue;
            return (long long) got;
        }
#endif
    }
};

#ifdef _WIN32
// "\\?\C:\x" -> "C:\x". "\\?\UNC\..." and anything else unusual -> "".
std::wstring final_path_of(HANDLE h)
{
    std::wstring buf(1024, L'\0');
    DWORD        n = ::GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= buf.size()) {
        buf.assign(n + 1, L'\0');
        n = ::GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    if (n == 0 || n >= buf.size())
        return {};
    buf.resize(n);
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0)
        return {};
    if (buf.rfind(L"\\\\?\\", 0) == 0)
        buf = buf.substr(4);
    return buf;
}

// The storage folder's real location, spelled the way GetFinalPathNameByHandle spells the file.
std::wstring final_dir_path(const fs::path& dir)
{
    HANDLE h = ::CreateFileW(dir.wstring().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    std::wstring out = final_path_of(h);
    ::CloseHandle(h);
    return out;
}

std::wstring lower_w(std::wstring s)
{
    if (!s.empty())
        ::CharLowerBuffW(s.data(), DWORD(s.size()));
    for (wchar_t& c : s)
        if (c == L'/')
            c = L'\\';
    return s;
}
#endif

#ifdef _WIN32
// Opens one file to copy from, without following a link in its last part, and checks that it is one.
// Share read only: a writer that still holds the file makes this fail, and nobody can change it
// while it is copied.
std::string open_regular_file(const fs::path& full, OpenedSource& out)
{
    out.handle = ::CreateFileW(full.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out.handle == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return "the file does not exist";
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION)
            return "the file is still open for writing";
        return "the file could not be opened (error " + std::to_string(err) + ")";
    }
    if (::GetFileType(out.handle) != FILE_TYPE_DISK)
        return "the path is not a regular file";
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(out.handle, &info))
        return "the file could not be inspected";
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return "the file is a link (symlink, junction or other reparse point)";
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        return "the path is a folder, not a file";
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DEVICE)
        return "the path is not a regular file";
    if (info.nNumberOfLinks != 1)
        return "the file has more than one name (hard link)";
    out.size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    return {};
}
#else
// The open file is a regular one with one name; then blocking reads for the copy.
std::string check_regular_file(OpenedSource& out)
{
    struct stat st {};
    if (::fstat(out.fd, &st) != 0)
        return "the file could not be inspected";
    if (!S_ISREG(st.st_mode))
        return "the path is not a regular file";
    if (st.st_nlink != 1)
        return "the file has more than one name (hard link)";
    const int flags = ::fcntl(out.fd, F_GETFL);
    if (flags >= 0)
        ::fcntl(out.fd, F_SETFL, flags & ~O_NONBLOCK);
    out.size = std::uint64_t(st.st_size);
    return {};
}
#endif

// Opens storage_dir / rel (rel: plain components, checked lexically before) without following any
// link on the way and checks what was opened. Returns "" or the reason it was refused.
std::string open_no_follow(const fs::path& storage_dir, const std::vector<fs::path>& rel, OpenedSource& out)
{
#ifdef _WIN32
    const std::wstring root_final = final_dir_path(storage_dir);
    if (root_final.empty())
        return "the plugin's storage folder could not be resolved";
    fs::path full = storage_dir;
    for (const fs::path& c : rel)
        full /= c;
    if (std::string why = open_regular_file(full, out); !why.empty())
        return why;
    // Where the opened file really is must be exactly where the path says: a junction or a
    // symlinked folder on the way (even one pointing back inside the storage folder) is refused.
    std::wstring expected = root_final;
    for (const fs::path& c : rel) {
        if (!expected.empty() && expected.back() != L'\\')
            expected.push_back(L'\\');
        expected += c.wstring();
    }
    const std::wstring actual = final_path_of(out.handle);
    if (actual.empty() || lower_w(actual) != lower_w(expected))
        return "the path goes through a link or does not lead to where it says";
    return {};
#else
    boost::system::error_code ec;
    const fs::path            root = fs::canonical(storage_dir, ec); // the storage folder itself may sit behind a link
    if (ec)
        return "the plugin's storage folder could not be resolved";
    int dfd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return "the plugin's storage folder could not be opened";
    for (size_t i = 0; i + 1 < rel.size(); ++i) {
        const int next = ::openat(dfd, rel[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int err  = errno;
        ::close(dfd);
        if (next < 0)
            return (err == ELOOP || err == ENOTDIR) ? "the path goes through a link" : "a folder on the path does not exist";
        dfd = next;
    }
    out.fd        = ::openat(dfd, rel.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    const int err = errno;
    ::close(dfd);
    if (out.fd < 0) {
        if (err == ELOOP)
            return "the file is a link";
        if (err == ENOENT)
            return "the file does not exist";
        return "the file could not be opened";
    }
    return check_regular_file(out);
#endif
}

// ---- a file outside the storage folder ----------------------------------------------------------

// One text for everything that says something about the disk outside the plugin's own folder.
const char* const k_not_readable = "the file is missing, in use, behind a link, or not in a folder this plugin may read";

#ifdef _WIN32
// `path` (checked lexically) with its short 8.3 names written out. Looks at one part after the other
// and stops at a symbolic link, which could lead to another computer; a junction cannot, and where
// it leads is checked on the open file. Empty: refused.
fs::path written_out(const fs::path& path)
{
    std::wstring cur = path.root_name().wstring() + L"\\";
    for (const fs::path& part : components(path.relative_path())) {
        if (part.wstring().find_first_of(L"*?\"<>|") != std::wstring::npos)
            return {};
        if (cur.back() != L'\\')
            cur.push_back(L'\\');
        WIN32_FIND_DATAW found{};
        const HANDLE     h = ::FindFirstFileW((cur + part.wstring()).c_str(), &found);
        if (h == INVALID_HANDLE_VALUE)
            return {};
        ::FindClose(h);
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(found.dwReserved0) &&
            found.dwReserved0 != IO_REPARSE_TAG_MOUNT_POINT)
            return {};
        cur += found.cFileName;
    }
    return fs::path(cur);
}

bool is_local_drive(const fs::path& path)
{
    switch (::GetDriveTypeW((path.root_name().wstring() + L"\\").c_str())) {
    case DRIVE_FIXED:
    case DRIVE_REMOVABLE:
    case DRIVE_CDROM:
    case DRIVE_RAMDISK: return true;
    default: return false;
    }
}
#else
// Where the open file is, from the system itself; empty when it does not say.
std::string path_of_open_file(int fd)
{
#ifdef __APPLE__
    char buf[PATH_MAX] = {};
    return ::fcntl(fd, F_GETPATH, buf) == 0 ? std::string(buf) : std::string();
#else
    boost::system::error_code ec;
    const fs::path            p = fs::read_symlink("/proc/self/fd/" + std::to_string(fd), ec);
    return ec ? std::string() : p.string();
#endif
}

bool on_local_disk(int fd)
{
    struct statfs st {};
    if (::fstatfs(fd, &st) != 0)
        return false;
#ifdef __APPLE__
    return (st.f_flags & MNT_LOCAL) != 0;
#else
    switch (static_cast<unsigned long>(st.f_type) & 0xFFFFFFFFul) {
    case 0x6969ul:     // NFS
    case 0x517Bul:     // SMB
    case 0xFF534D42ul: // CIFS
    case 0xFE534D42ul: // SMB2
    case 0x5346414Ful: // AFS
    case 0x00C36400ul: // Ceph
        return false;
    default: return true;
    }
#endif
}
#endif

// Opens a file outside the storage folder that the plugin may read (SourceAccess::may_read). The
// caller has checked the path lexically. "" or the reason it was refused.
std::string open_readable(const SourceAccess& access, const fs::path& path, OpenedSource& out)
{
#ifdef _WIN32
    if (!is_local_drive(path))
        return "files on a network drive are not accepted";
    const fs::path full = written_out(path);
    if (full.empty())
        return k_not_readable;
    // The plugin's own folder, spelled with short names: the strict rules for that folder.
    if (lexical_source_refusal(access.storage_dir, full).empty()) {
        const std::vector<fs::path> all = components(full);
        return open_no_follow(access.storage_dir, {all.begin() + components(access.storage_dir, true).size(), all.end()}, out);
    }
    if (!access.may_read(full) || !open_regular_file(full, out).empty())
        return k_not_readable;
    // Junctions are followed: where the file that is open now really is decides, not the path. What is
    // copied comes from this handle, so nothing that happens to the path later matters.
    const std::wstring actual = final_path_of(out.handle);
    if (actual.empty())
        return "files on a network drive are not accepted";
    if (!is_local_drive(fs::path(actual)))
        return "files on a network drive are not accepted";
    if (!access.may_read(fs::path(actual)) || final_path_of(out.handle) != actual)
        return k_not_readable;
    return {};
#else
    if (!access.may_read(path))
        return k_not_readable;
    out.fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (out.fd < 0 || !check_regular_file(out).empty())
        return k_not_readable;
    if (!on_local_disk(out.fd))
        return "files on a network drive are not accepted";
    // Links in the folders on the way are followed: where the open file really is decides.
    const std::string actual = path_of_open_file(out.fd);
    if (actual.empty() || !access.may_read(fs::path(actual)) || path_of_open_file(out.fd) != actual)
        return k_not_readable;
    return {};
#endif
}

void remove_file_quietly(const fs::path& p)
{
    boost::system::error_code ec;
    fs::remove(p, ec);
}

std::string& stored_install_id()
{
    static std::string id;
    return id;
}

} // namespace

#ifdef _WIN32
std::wstring opened_file_path(void* handle) { return final_path_of(handle); }
bool         on_local_drive(const boost::filesystem::path& path) { return is_local_drive(path); }
#endif

const Limits& limits()
{
    std::lock_guard<std::mutex> lock(settings_mutex());
    return active_limits();
}

void set_limits_for_testing(const Limits* l)
{
    std::lock_guard<std::mutex> lock(settings_mutex());
    active_limits() = l ? *l : Limits{};
}

fs::path imports_root()
{
    {
        std::lock_guard<std::mutex> lock(settings_mutex());
        if (!test_imports_root().empty())
            return test_imports_root();
    }
    // The ZIP work folder is <cache>/EdgeSlicer/Zip (or <data_dir>/Zip as the last resort);
    // imports sit beside it.
    const fs::path zip_root = default_zip_work_root(fs::path(data_dir()));
    if (!zip_root.empty() && zip_root.has_parent_path())
        return zip_root.parent_path() / "PluginImports";
    boost::system::error_code ec;
    const fs::path            tmp = fs::temp_directory_path(ec);
    return ec ? fs::path() : tmp / "EdgeSlicer" / "PluginImports";
}

void set_imports_root_for_testing(const fs::path& root)
{
    std::lock_guard<std::mutex> lock(settings_mutex());
    test_imports_root() = root;
}

fs::path staging_root()
{
    const fs::path root = imports_root();
    return root.empty() ? fs::path() : root / ".staging";
}

fs::path plugin_imports_dir(const std::string& plugin_key)
{
    const fs::path root = imports_root();
    if (root.empty() || !is_valid_plugin_id(plugin_key))
        return {};
    return root / path_of_utf8(plugin_key);
}

std::size_t remove_staging_leftovers()
{
    const fs::path staging = staging_root();
    std::size_t    removed = 0;
    if (staging.empty())
        return 0;
    boost::system::error_code ec;
    const fs::file_status     st = fs::symlink_status(staging, ec);
    if (ec || !fs::exists(st))
        return 0;
    if (!fs::is_directory(st) || ZipWorkCleaner::is_link_or_reparse(staging)) {
        // Not ours to descend into: remove the link or stray file itself.
        remove_no_follow(staging, removed);
        return removed;
    }
    std::vector<fs::path> children;
    for (fs::directory_iterator it(staging, ec), end; !ec && it != end; it.increment(ec))
        children.push_back(it->path());
    for (const fs::path& c : children)
        remove_no_follow(c, removed);
    if (removed > 0)
        BOOST_LOG_TRIVIAL(info) << "plugin imports: removed " << removed << " staging leftover(s)";
    return removed;
}

bool file_kind_from_name(const std::string& file_name, FileKind& kind)
{
    const std::string name = leaf_of(file_name);
    if (!untrusted::has_model_extension(name) || stem_has_program_extension(name))
        return false;
    if (ends_with_ci(name, ".stl"))
        kind = FileKind::Stl;
    else if (ends_with_ci(name, ".3mf"))
        kind = FileKind::ThreeMf;
    else if (ends_with_ci(name, ".step") || ends_with_ci(name, ".stp"))
        kind = FileKind::Step;
    else if (ends_with_ci(name, ".obj"))
        kind = FileKind::Obj;
    else if (ends_with_ci(name, ".zip"))
        kind = FileKind::Zip;
    else
        return false;
    return true;
}

const char* file_kind_label(FileKind kind)
{
    switch (kind) {
    case FileKind::Stl: return "STL";
    case FileKind::ThreeMf: return "3MF";
    case FileKind::Step: return "STEP";
    case FileKind::Obj: return "OBJ";
    case FileKind::Zip: return "ZIP";
    }
    return "";
}

std::string lexical_source_refusal(const fs::path& storage_dir, const fs::path& path)
{
    const std::string s = utf8_of(path);
    if (s.empty())
        return "empty path";
    if (s.find('\0') != std::string::npos)
        return "the path contains a NUL character";
    if (storage_dir.empty())
        return "the plugin has no storage folder";
#ifdef _WIN32
    // UNC shares and device paths (\\server\share, \\?\..., \\.\...) are never a storage folder.
    if (s.size() >= 2 && (s[0] == '\\' || s[0] == '/') && (s[1] == '\\' || s[1] == '/'))
        return "network and device paths are not accepted";
#endif
    if (!path.is_absolute())
        return "the path must be absolute (a file inside orca.host.plugin.storage())";
    const std::vector<fs::path> base = components(storage_dir, true);
    const std::vector<fs::path> cand = components(path);
    for (const fs::path& c : cand) {
        const std::string cs = utf8_of(c);
        if (cs == "." || cs == "..")
            return "the path must not contain \".\" or \"..\"";
    }
    if (cand.size() <= base.size())
        return "the file is not inside the plugin's storage folder";
    for (size_t i = 0; i < base.size(); ++i)
        if (!components_equal(base[i], cand[i]))
            return "the file is not inside the plugin's storage folder";
#ifdef _WIN32
    // Below the storage folder: no drive letters or alternate data streams ("x.stl:evil").
    for (size_t i = base.size(); i < cand.size(); ++i)
        if (utf8_of(cand[i]).find(':') != std::string::npos)
            return "the path must not contain ':'";
#endif
    return {};
}

StageResult stage_files(const std::string& plugin_key, const fs::path& storage_dir, const std::vector<std::string>& paths)
{
    return stage_files(plugin_key, SourceAccess{storage_dir, {}}, paths);
}

StageResult stage_files(const std::string& plugin_key, const SourceAccess& access, const std::vector<std::string>& paths)
{
    const fs::path& storage_dir = access.storage_dir;
    StageResult     r;
    const Limits lim = limits();
    if (!is_valid_plugin_id(plugin_key)) {
        r.error = "invalid plugin key";
        return r;
    }
    if (paths.empty()) {
        r.error = "no files given";
        return r;
    }
    if (paths.size() > lim.max_files) {
        r.error = "too many files: at most " + std::to_string(lim.max_files) + " per call";
        return r;
    }
    if (storage_dir.empty() || !storage_dir.is_absolute()) {
        r.error = "the plugin has no storage folder";
        return r;
    }
    const fs::path root    = imports_root();
    const fs::path staging = staging_root();
    if (root.empty() || staging.empty()) {
        r.error = "no folder for imported files";
        return r;
    }
    boost::system::error_code ec;
    fs::create_directories(staging, ec);
    if (ec || ZipWorkCleaner::is_link_or_reparse(root) || ZipWorkCleaner::is_link_or_reparse(staging) || !fs::is_directory(staging)) {
        r.error = "the imports folder is not usable";
        return r;
    }
    for (int attempt = 0; attempt < 8 && r.batch_dir.empty(); ++attempt) {
        const fs::path dir = staging / random_hex(16);
        if (fs::create_directory(dir, ec) && !ec)
            r.batch_dir = dir;
    }
    if (r.batch_dir.empty()) {
        r.error = "could not create a staging folder";
        return r;
    }

    std::uint64_t total = 0;
    for (const std::string& given : paths) {
        const std::string shown = leaf_of(given);
        auto              skip  = [&](const std::string& reason) { r.skipped.push_back({shown, reason}); };

        const fs::path    path    = path_of_utf8(given);
        std::string       lexical = lexical_source_refusal(storage_dir, path);
        const bool        inside  = lexical.empty();
        if (!inside && access.may_read)
            lexical = plugin_open::path_lexical_refusal(given, path);
        if (!lexical.empty()) {
            skip(lexical);
            continue;
        }

        FileKind kind;
        if (!file_kind_from_name(shown, kind)) {
            skip("not a model file EdgeSlicer accepts from plugins (STL, 3MF, STEP, OBJ or ZIP)");
            continue;
        }
        const std::string clean = untrusted::sanitize_download_filename(shown);
        FileKind          clean_kind;
        if (clean.empty() || !file_kind_from_name(clean, clean_kind) || clean_kind != kind) {
            skip("the file name is not usable");
            continue;
        }

        OpenedSource      src;
        std::string       open_refusal;
        if (inside) {
            const std::vector<fs::path> all = components(path);
            open_refusal = open_no_follow(storage_dir, {all.begin() + components(storage_dir, true).size(), all.end()}, src);
        } else
            open_refusal = open_readable(access, path, src);
        if (!open_refusal.empty()) {
            skip(open_refusal);
            continue;
        }
        if (src.size == 0) {
            skip("the file is empty");
            continue;
        }
        if (src.size > lim.max_file_bytes) {
            skip("the file is larger than " + std::to_string(lim.max_file_bytes / (1024 * 1024)) + " MB");
            continue;
        }
        if (total + src.size > lim.max_total_bytes) {
            skip("the files of this import together are larger than " + std::to_string(lim.max_total_bytes / (1024 * 1024)) + " MB");
            continue;
        }

        std::string staged_name;
        if (!untrusted::find_unused_filename(r.batch_dir, clean, fs::path(), staged_name)) {
            skip("no free name in the staging folder");
            continue;
        }
        const fs::path staged = r.batch_dir / path_of_utf8(staged_name);
        FILE*          out    = untrusted::open_exclusive_write(staged);
        if (out == nullptr) {
            skip("the copy could not be created");
            continue;
        }
        // Copy from the handle that was checked, never by name: a swap after the check cannot
        // change what is copied, and nothing (no ADS, no integrity label) comes along.
        std::unique_ptr<char[]> buf(new char[1 << 20]);
        std::uint64_t           copied = 0;
        std::string             copy_error;
        for (;;) {
            const long long got = src.read(buf.get(), 1 << 20);
            if (got < 0) {
                copy_error = "the file could not be read";
                break;
            }
            if (got == 0)
                break;
            copied += std::uint64_t(got);
            if (copied > lim.max_file_bytes || total + copied > lim.max_total_bytes) {
                copy_error = "the file grew past the size limit while it was copied";
                break;
            }
            if (std::fwrite(buf.get(), 1, size_t(got), out) != size_t(got)) {
                copy_error = "the copy could not be written";
                break;
            }
        }
        if (std::fclose(out) != 0 && copy_error.empty())
            copy_error = "the copy could not be written";
        if (!copy_error.empty()) {
            remove_file_quietly(staged);
            skip(copy_error);
            continue;
        }

        // Content checks on the copy, which only EdgeSlicer can write.
        std::string head;
        {
            boost::nowide::ifstream in(utf8_of(staged), std::ios::binary);
            char                    h[512];
            in.read(h, sizeof(h));
            head.assign(h, size_t(in.gcount()));
        }
        const std::uint64_t copy_size = fs::file_size(staged, ec);
        if (ec || copy_size != copied) {
            remove_file_quietly(staged);
            skip("the copy could not be checked");
            continue;
        }
        std::string why;
        if (!untrusted::content_matches_extension(clean, head, copy_size, &why)) {
            remove_file_quietly(staged);
            skip(why.empty() ? std::string("the content does not match the file type") : why);
            continue;
        }
        total += copy_size;
        StagedFile f;
        f.name        = staged_name;
        f.source_name = shown;
        f.kind        = kind;
        f.size        = copy_size;
        f.staged_path = staged;
        r.files.push_back(std::move(f));
    }
    r.ok = true;
    return r;
}

bool commit_batch(const StageResult&     result,
                  const std::string&     plugin_key,
                  std::vector<fs::path>& out_paths,
                  fs::path&              session_dir,
                  std::string&           error)
{
    out_paths.clear();
    session_dir.clear();
    const fs::path dir = plugin_imports_dir(plugin_key);
    if (dir.empty()) {
        error = "invalid plugin key";
        return false;
    }
    if (!ZipWorkDir::create_session(dir, fs::path("import"), session_dir, error))
        return false;
    // The cleaner only ever removes a session with this install's record (written by EdgeSlicer,
    // in the plugin folder's index, which the plugin cannot reach).
    if (const std::string id = install_id(); !id.empty()) {
        std::string rec_error;
        if (!ZipWorkCleaner::write_session_record(dir, session_dir, id, rec_error))
            BOOST_LOG_TRIVIAL(warning) << "plugin import: no clean-up record for " << session_dir.filename().string() << ": " << rec_error;
    } else {
        BOOST_LOG_TRIVIAL(warning) << "plugin import: no install id, so this import is not cleaned automatically";
    }
    for (const StagedFile& f : result.files) {
        std::string               name = f.name;
        fs::path                  dest;
        boost::system::error_code ec;
        if (!untrusted::place_download_file(f.staged_path, session_dir, name, dest, ec)) {
            error = "could not move " + f.name + " into the imports folder (" + ec.message() + ")";
            for (const fs::path& p : out_paths)
                remove_file_quietly(p);
            out_paths.clear();
            boost::system::error_code ignore;
            fs::remove(session_dir, ignore);
            return false;
        }
        out_paths.push_back(dest);
    }
    discard_batch(result);
    return true;
}

void discard_batch(const StageResult& result)
{
    if (result.batch_dir.empty())
        return;
    // Only a folder directly below the staging root is ever removed here.
    const fs::path staging = staging_root();
    if (staging.empty() || !components_equal(result.batch_dir.parent_path(), staging))
        return;
    std::size_t removed = 0;
    remove_no_follow(result.batch_dir, removed);
}

ImportGate& ImportGate::instance()
{
    static ImportGate gate;
    return gate;
}

bool ImportGate::try_begin(const std::string& plugin_key, std::string& reason, Clock::time_point now)
{
    const Limits                lim = limits();
    std::lock_guard<std::mutex> lock(m_mutex);
    State&                      s = m_state[plugin_key];
    if (s.open) {
        reason = "another import from this plugin is waiting for an answer";
        return false;
    }
    if (s.has_cancel && now - s.cancelled_at < lim.cancel_memory) {
        reason = "the user cancelled an import from this plugin a moment ago";
        return false;
    }
    while (!s.calls.empty() && now - s.calls.front() >= std::chrono::minutes(1))
        s.calls.pop_front();
    if (s.calls.size() >= lim.max_calls_per_minute) {
        reason = "too many imports: at most " + std::to_string(lim.max_calls_per_minute) + " a minute";
        return false;
    }
    s.calls.push_back(now);
    s.open = true;
    return true;
}

void ImportGate::end(const std::string& plugin_key, bool cancelled, Clock::time_point now)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    State&                      s = m_state[plugin_key];
    s.open                        = false;
    if (cancelled) {
        s.has_cancel   = true;
        s.cancelled_at = now;
    }
}

void ImportGate::reset_for_testing()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.clear();
}

void set_install_id(const std::string& id)
{
    std::lock_guard<std::mutex> lock(settings_mutex());
    stored_install_id() = id;
}

std::string install_id()
{
    std::lock_guard<std::mutex> lock(settings_mutex());
    return stored_install_id();
}

CleanResult clean_imports(const CleanOptions& options)
{
    CleanResult    out;
    const fs::path root = imports_root();
    const std::string id = install_id();
    if (root.empty() || id.empty())
        return out;
    boost::system::error_code ec;
    if (!fs::is_directory(fs::symlink_status(root, ec)) || ZipWorkCleaner::is_link_or_reparse(root))
        return out;
    std::vector<fs::path> plugin_dirs;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        if (!is_valid_plugin_id(p.filename().string()) || ZipWorkCleaner::is_link_or_reparse(p) ||
            !fs::is_directory(fs::symlink_status(p, ec)))
            continue;
        plugin_dirs.push_back(p);
    }
    for (const fs::path& dir : plugin_dirs) {
        if (options.cancelled && options.cancelled())
            break;
        ZipWorkCleaner::Options o;
        o.root            = dir;
        o.install_id      = id;
        o.max_age_days    = options.max_age_days;
        o.now             = options.now;
        o.in_use          = options.in_use;
        o.cancelled       = options.cancelled;
        o.max_total_bytes = options.max_bytes_per_plugin > 0 ? options.max_bytes_per_plugin : limits().max_kept_bytes;
        const ZipWorkCleaner::Result r = ZipWorkCleaner::clean(o);
        out.removed += r.removed;
        out.removed_for_size += r.removed_for_size;
        out.kept += r.kept_young + r.kept_in_use;
        out.failed += r.failed;
        out.bytes_freed += r.bytes_freed;
    }
    if (out.removed > 0 || out.failed > 0)
        BOOST_LOG_TRIVIAL(info) << "plugin imports clean-up: removed " << out.removed << " session(s) (" << out.removed_for_size
                                << " for size), " << out.bytes_freed << " bytes; " << out.failed << " failed";
    return out;
}

std::uint64_t folder_bytes(const fs::path& dir, const std::function<bool()>& cancelled)
{
    return ZipWorkCleaner::usage(dir, cancelled).bytes;
}

bool clear_storage(const fs::path& storage_dir, std::size_t& removed, std::string& error)
{
    removed = 0;
    boost::system::error_code ec;
    const fs::file_status     st = fs::symlink_status(storage_dir, ec);
    if (ec || !fs::exists(st))
        return true; // nothing stored yet
    if (!storage_dir.is_absolute() || ZipWorkCleaner::is_link_or_reparse(storage_dir) || !fs::is_directory(st)) {
        error = "the plugin's storage folder is not a plain folder";
        return false;
    }
    std::vector<fs::path> children;
    for (fs::directory_iterator it(storage_dir, ec), end; !ec && it != end; it.increment(ec))
        children.push_back(it->path());
    for (const fs::path& c : children)
        remove_no_follow(c, removed);
    if (!fs::is_empty(storage_dir, ec) || ec) {
        error = "some files could not be removed (in use?)";
        return false;
    }
    return true;
}

bool remove_plugin_imports(const std::string& plugin_key, std::string& error)
{
    const fs::path dir = plugin_imports_dir(plugin_key);
    if (dir.empty()) {
        error = "invalid plugin key";
        return false;
    }
    std::size_t removed = 0;
    remove_no_follow(dir, removed);
    boost::system::error_code ec;
    if (fs::exists(fs::symlink_status(dir, ec))) {
        error = "some imported files could not be removed (in use?)";
        return false;
    }
    return true;
}

}} // namespace Slic3r::plugin_import
