#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#endif

#include "PluginUserFiles.hpp"

#include "PluginAuditManager.hpp"
#include "PluginImportStaging.hpp"
#include "PluginManager.hpp"
#include "PluginOpenApi.hpp"
#include "ipc/PluginHostProcess.hpp"

#include <libslic3r/Utils.hpp>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdlib.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>

namespace fs = boost::filesystem;

namespace Slic3r { namespace plugin_files {

namespace {

constexpr std::size_t k_max_questions_per_minute = 6;
constexpr unsigned    k_max_refusals             = 3;    // then no more questions in this run
constexpr std::size_t k_max_saved_files          = 4096; // remembered per helper
constexpr std::size_t k_max_slice_files          = 32;
// EdgeSlicer's window stands still while a project is copied: so many in a minute, and no new one when
// those of the last minute took this long together.
constexpr std::size_t  k_max_copies_per_minute = 20;
constexpr auto         k_max_copy_time         = std::chrono::seconds(30);
constexpr std::uint64_t k_max_copy_bytes       = std::uint64_t(2048) * 1024 * 1024;

// One text for every refusal that would say something about the disk.
const char* const k_not_here = "this plugin may not save there. Plugins save in their own folder, orca.host.plugin.storage(), and in folders "
                               "like Downloads or Documents after the user allows it";

std::mutex  g_mutex;
FilesUi*    g_test_ui = nullptr;
std::vector<std::string> g_test_folders;
std::uint64_t            g_test_copy_limit = 0;

struct SavedFile
{
    std::wstring  path; // where it really is, lower case
    std::uint32_t volume = 0;
    std::uint64_t id     = 0;
};

struct Session
{
    std::vector<std::wstring>                         once;
    std::vector<std::wstring>                         refused;
    unsigned                                          refusals = 0;
    std::deque<std::chrono::steady_clock::time_point> asked;
    bool                                              open = false;
    std::vector<SavedFile>                            saved;
    // Copies of the project.
    struct Copy
    {
        std::chrono::steady_clock::time_point end;
        std::chrono::steady_clock::duration   took{};
    };
    bool             project_once    = false;
    bool             project_refused = false;
    bool             copying         = false;
    std::deque<Copy> copies;
};
std::map<std::string, Session> g_sessions; // under g_mutex

// A copy of the project in a plugin's storage folder.
struct StoredCopy
{
    std::wstring              storage; // the plugin's storage folder
    std::vector<std::wstring> rest;    // the parts below it
    std::uint32_t             volume = 0;
    std::uint64_t             id = 0, size = 0;
    double                    mtime = 0;
};
constexpr std::size_t                          k_max_stored_copies = 1024; // per helper
std::map<std::string, std::vector<StoredCopy>> g_stored_copies;            // under g_mutex

FilesOutcome refused(const std::string& why)
{
    FilesOutcome o;
    o.error = std::string(k_refused_prefix) + why;
    return o;
}
FilesOutcome failed(const char* word)
{
    FilesOutcome o;
    o.ok    = true;
    o.value = {{"failed", word}};
    return o;
}
FilesOutcome done(nlohmann::json value)
{
    FilesOutcome o;
    o.ok    = true;
    o.value = std::move(value);
    return o;
}
FilesOutcome bad(const std::string& why)
{
    FilesOutcome o;
    o.error = "bad call: " + why;
    return o;
}

FilesUi& ui()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_test_ui != nullptr)
            return *g_test_ui;
    }
    return gui_files_ui();
}

} // namespace

bool is_files_method(const std::string& method) { return method.rfind("host.files.", 0) == 0; }

bool may_ask(const std::string& method)
{
    return method == k_method_open || method == k_method_folder || method == k_method_rename || method == k_method_project;
}

void set_project_copy_limit_for_testing(std::uint64_t bytes)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_test_copy_limit = bytes;
}

void set_files_ui_for_testing(FilesUi* test_ui)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_test_ui = test_ui;
    if (test_ui)
        g_sessions.clear();
}

void set_user_folders_for_testing(const std::vector<std::string>& folders)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_test_folders = folders;
}

void begin_run(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto                  it = g_sessions.find(plugin_key);
    if (it == g_sessions.end())
        return;
    it->second.once.clear();
    it->second.refused.clear();
    it->second.refusals        = 0;
    it->second.project_once    = false;
    it->second.project_refused = false;
}

void forget(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto                  it = g_sessions.find(plugin_key);
    if (it == g_sessions.end())
        return;
    // The questions of the last minute still count: a plugin that makes its helper stop gets no new ones.
    Session fresh;
    fresh.asked = it->second.asked;
    fresh.open  = it->second.open;
    // The same for the copies of the project.
    fresh.copying = it->second.copying;
    fresh.copies  = it->second.copies;
    it->second    = std::move(fresh);
}

void report_left_out(const std::string& plugin_key, const std::vector<std::string>& folders)
{
    PluginDescriptor descriptor;
    const bool       known = PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) && !descriptor.name.empty();
    ui().report_left_out(known ? descriptor.name : plugin_key, folders);
}

bool take_slice_targets(const fs::path& storage_dir, std::vector<std::string>& targets)
{
#ifdef _WIN32
    const auto lower_slashes = [](const std::string& s) {
        std::wstring w = boost::nowide::widen(s);
        for (wchar_t& c : w)
            if (c == L'/')
                c = L'\\';
        ::CharLowerBuffW(w.data(), DWORD(w.size()));
        while (!w.empty() && w.back() == L'\\')
            w.pop_back();
        return w;
    };
    std::vector<std::wstring> below{lower_slashes(boost::nowide::narrow(storage_dir.wstring()))};
    wchar_t                   temp[MAX_PATH + 1] = {};
    if (const DWORD n = ::GetTempPathW(MAX_PATH + 1, temp); n > 0 && n <= MAX_PATH) {
        below.push_back(lower_slashes(boost::nowide::narrow(temp)));
        wchar_t full[MAX_PATH + 1] = {};
        if (const DWORD m = ::GetLongPathNameW(temp, full, MAX_PATH + 1); m > 0 && m <= MAX_PATH)
            below.push_back(lower_slashes(boost::nowide::narrow(full)));
    }
    const auto is_slice_target = [&](const std::string& target) {
        const std::wstring t = lower_slashes(target) + L"\\";
        if (t.find(L"\\..\\") != std::wstring::npos)
            return false;
        for (const wchar_t* name : {L"\\orcaslicer_model\\", L"\\snapmaker_orca_model\\"}) {
            const std::size_t at = t.find(name);
            if (at == std::wstring::npos)
                continue;
            for (const std::wstring& base : below)
                if (!base.empty() && at >= base.size() && t.compare(0, base.size() + 1, base + L"\\") == 0)
                    return true;
        }
        return false;
    };
    const std::size_t before = targets.size();
    targets.erase(std::remove_if(targets.begin(), targets.end(), is_slice_target), targets.end());
    return targets.size() != before;
#else
    (void) storage_dir;
    (void) targets;
    return false;
#endif
}

#ifndef _WIN32

UserFolders user_folders() { return {}; }
std::string save_folder_refusal(const std::string&, const std::string&, std::string&) { return "only on Windows"; }
bool        saved_by_plugin(const std::string&, const fs::path&) { return false; }
void        remove_project_copies(const std::string&) {}
FilesOutcome run_files_call(const FilesCall& call)
{
    // No way yet to hand one open file to a sandboxed helper here.
    return refused(call.method == k_method_project ? "copies of the project are handed to plugins on Windows only" : k_not_here);
}

#else

namespace {

std::string utf8(const std::wstring& w) { return boost::nowide::narrow(w); }

std::wstring lower(std::wstring s)
{
    if (!s.empty())
        ::CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

// Both lower case. Inside or the same.
bool inside(const std::wstring& path, const std::wstring& folder)
{
    if (folder.empty() || path.size() < folder.size() || path.compare(0, folder.size(), folder) != 0)
        return false;
    return path.size() == folder.size() || folder.back() == L'\\' || path[folder.size()] == L'\\';
}

class Handle
{
public:
    Handle() = default;
    explicit Handle(HANDLE h) : m_h(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(Handle&& o) noexcept : m_h(o.m_h) { o.m_h = nullptr; }
    Handle& operator=(Handle&& o) noexcept
    {
        std::swap(m_h, o.m_h);
        return *this;
    }
    ~Handle()
    {
        if (m_h)
            ::CloseHandle(m_h);
    }
    HANDLE get() const { return m_h; }
    explicit operator bool() const { return m_h != nullptr; }

private:
    HANDLE m_h = nullptr;
};

using NtCreateFileFn         = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG,
                                       ULONG, PVOID, ULONG);
using NtSetInformationFileFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
using NtStatusToDosErrorFn   = ULONG(NTAPI*)(NTSTATUS);

template<typename Fn> Fn ntdll_function(const char* name)
{
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), name)));
}

DWORD dos_error(NTSTATUS status)
{
    static const auto fn = ntdll_function<NtStatusToDosErrorFn>("RtlNtStatusToDosError");
    return fn ? fn(status) : ERROR_GEN_FAILURE;
}

// Opens or creates `name`, one path part, inside the open folder `dir`: nothing that happens to the
// folder's path meanwhile leads anywhere else, and a link named `name` is opened itself.
Handle open_in(HANDLE dir, const std::wstring& name, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options, DWORD& error,
               bool* created = nullptr)
{
    static const auto fn = ntdll_function<NtCreateFileFn>("NtCreateFile");
    if (!fn) {
        error = ERROR_PROC_NOT_FOUND;
        return {};
    }
    UNICODE_STRING n{};
    n.Buffer = const_cast<wchar_t*>(name.c_str());
    n.Length = n.MaximumLength = USHORT(name.size() * sizeof(wchar_t));
    OBJECT_ATTRIBUTES oa{};
    oa.Length        = sizeof(oa);
    oa.RootDirectory = dir;
    oa.ObjectName    = &n;
    oa.Attributes    = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK io{};
    HANDLE          h      = nullptr;
    const NTSTATUS  status = fn(&h, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share, disposition,
                               options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (status < 0) {
        error = dos_error(status);
        return {};
    }
    error = ERROR_SUCCESS;
    if (created)
        *created = io.Information == FILE_CREATED;
    return Handle(h);
}

struct EntryInfo
{
    bool          ok = false;
    bool          dir = false;
    bool          link = false;   // leads somewhere else
    bool          reparse = false; // a link, or a cloud drive's file that may not be on this disk yet
    bool          special = false; // hidden, system or a device
    bool          read_only = false;
    DWORD         links = 0;
    std::uint32_t volume = 0;
    std::uint64_t id = 0, size = 0;
    double        mtime = 0, ctime = 0;
};

double unix_time(const FILETIME& t)
{
    const std::uint64_t ticks = (std::uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    return double(std::int64_t(ticks) - 116444736000000000LL) / 1e7;
}

EntryInfo entry_info(HANDLE h)
{
    EntryInfo                  e;
    BY_HANDLE_FILE_INFORMATION b{};
    FILE_ATTRIBUTE_TAG_INFO    t{};
    if (::GetFileType(h) != FILE_TYPE_DISK || !::GetFileInformationByHandle(h, &b) ||
        !::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof(t)))
        return e;
    e.ok        = true;
    e.dir       = (b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    e.reparse   = (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    e.link      = e.reparse && IsReparseTagNameSurrogate(t.ReparseTag);
    e.special   = (b.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DEVICE)) != 0;
    e.read_only = (b.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    e.links     = b.nNumberOfLinks;
    e.volume    = b.dwVolumeSerialNumber;
    e.id        = (std::uint64_t(b.nFileIndexHigh) << 32) | b.nFileIndexLow;
    e.size      = (std::uint64_t(b.nFileSizeHigh) << 32) | b.nFileSizeLow;
    e.mtime     = unix_time(b.ftLastWriteTime);
    e.ctime     = unix_time(b.ftCreationTime);
    return e;
}

// The folder itself, links followed (Windows lets a user move Documents elsewhere with one).
Handle open_root(const std::wstring& folder)
{
    return Handle(::CreateFileW(folder.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
}

std::wstring real_folder(const std::wstring& folder)
{
    const Handle h = open_root(folder);
    return h ? plugin_import::opened_file_path(h.get()) : std::wstring();
}

std::wstring known_folder(REFKNOWNFOLDERID id)
{
    PWSTR        buf = nullptr;
    std::wstring out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &buf)) && buf != nullptr)
        out = buf;
    ::CoTaskMemFree(buf);
    return out;
}

// "C:\a\b" split into parts after the drive; both kinds of slash.
std::vector<std::wstring> parts_of(const std::wstring& path)
{
    std::vector<std::wstring> out;
    std::wstring              cur;
    for (const wchar_t c : path) {
        if (c == L'\\' || c == L'/') {
            if (!cur.empty())
                out.push_back(std::move(cur));
            cur.clear();
        } else
            cur.push_back(c);
    }
    if (!cur.empty())
        out.push_back(std::move(cur));
    return out;
}

std::vector<std::string> test_folders()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_test_folders;
}

// Where programs, settings and start-up entries are, whatever folder they were reached through.
const std::vector<std::wstring>& system_places()
{
    static const std::vector<std::wstring> k = [] {
        std::vector<std::wstring> out;
        for (const KNOWNFOLDERID& id :
             {FOLDERID_Windows, FOLDERID_ProgramFiles, FOLDERID_ProgramFilesX86, FOLDERID_ProgramData, FOLDERID_RoamingAppData,
              FOLDERID_LocalAppData, FOLDERID_LocalAppDataLow, FOLDERID_StartMenu, FOLDERID_CommonStartMenu, FOLDERID_Startup,
              FOLDERID_CommonStartup, FOLDERID_SendTo, FOLDERID_QuickLaunch}) {
            const std::wstring named = known_folder(id);
            if (named.empty())
                continue;
            out.push_back(lower(named));
            if (const std::wstring real = lower(real_folder(named)); !real.empty() && real != out.back())
                out.push_back(real);
        }
        return out;
    }();
    return k;
}

// Never a place for a plugin's files, also with the user's yes. `real`: from an open handle.
bool refused_place(const std::string& plugin_key, const std::wstring& real, const std::wstring& root_real)
{
    const std::wstring path = lower(real);
    const std::wstring root = lower(root_real);
    if (path.size() < 4 || root.size() < 4 || path[1] != L':' || !plugin_import::on_local_drive(fs::path(real)))
        return true; // a whole drive, or another computer
    const std::wstring home = lower(real_folder(known_folder(FOLDERID_Profile)));
    if (!home.empty() && (inside(home, path) || inside(home, root)))
        return true; // the profile folder itself, or what holds it
    const bool testing = !test_folders().empty();
    for (const std::wstring& place : system_places())
        if (inside(path, place) && !(testing && inside(root, place)))
            return true;
    std::vector<std::wstring> own{boost::nowide::widen(data_dir()), boost::nowide::widen(resources_dir()),
                                  plugin_ipc::helper_path().parent_path().wstring()};
    for (const std::wstring& place : own)
        if (!place.empty() && inside(path, lower(real_folder(place))))
            return true;
    // Scripts PowerShell runs at every start and modules it loads by name.
    const std::vector<std::wstring> below = parts_of(path.substr(std::min(root.size(), path.size())));
    if (!below.empty() && (below[0] == L"windowspowershell" || below[0] == L"powershell"))
        return true;
    const fs::path p(real);
    return PluginAuditManager::instance().is_denied_path(p) ||
           PluginAuditManager::plugin_folder_reach(p, plugin_key) != PluginAuditManager::PluginFolderReach::Any;
}

// A name a plugin may give a file or folder. Programs, scripts, shortcuts and what Windows or a program
// reads on its own stay out (a plugin's .stl never needs them).
bool name_ok(const std::wstring& name, bool file)
{
    if (name.empty() || name.size() > 255 || name.back() == L'.' || name.back() == L' ')
        return false;
    for (const wchar_t c : name)
        if (c < 0x20 || c == 0x7f || std::wcschr(L"<>:\"/\\|?*", c) != nullptr)
            return false;
    // Characters that turn the rest of the name around or are not seen.
    for (const wchar_t c : name)
        if ((c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x2069) || c == 0xFEFF)
            return false;
    if (!file)
        return true;
    const std::string n = utf8(lower(name));
    if (plugin_open::is_executable_name(n) || n == "desktop.ini" || n == "autorun.inf" || n == "folder.htt")
        return false;
    static const std::set<std::string> more = {"ahk", "iso", "img", "vhd",  "vhdx",  "docm", "dotm",      "xlsm",          "xltm",
                                               "xlam", "xlsb", "pptm", "potm", "ppam", "ppsm", "theme", "themepack", "deskthemepack", "one",
                                               "rdp",  "slk",  "iqy",  "msh",  "mht",  "mhtml"};
    const std::size_t dot = n.rfind('.');
    return dot == std::string::npos || more.count(n.substr(dot + 1)) == 0;
}

// ---- finding the place ---------------------------------------------------------------------------

struct Target
{
    std::wstring              root; // the user folder (or left-out folder) the path starts with
    std::vector<std::wstring> rest; // the parts below it
};

std::optional<Target> find_target(const FilesCall& call, const std::string& path)
{
    const fs::path p(boost::nowide::widen(path));
    if (!plugin_open::path_lexical_refusal(path, p).empty() || path.size() < 3 || path[1] != ':')
        return std::nullopt;
    const std::vector<std::wstring> given = parts_of(p.wstring());
    std::vector<std::string>        roots = user_folders().folders;
    roots.insert(roots.end(), call.left_out.begin(), call.left_out.end());
    std::optional<Target> best;
    std::size_t           best_size = 0;
    for (const std::string& root : roots) {
        const std::wstring              w = boost::nowide::widen(root);
        const std::vector<std::wstring> r = parts_of(w);
        if (r.empty() || r.size() > given.size() || r.size() <= best_size)
            continue;
        bool same = true;
        for (std::size_t i = 0; i < r.size() && same; ++i)
            same = lower(r[i]) == lower(given[i]);
        if (!same)
            continue;
        best      = Target{w, {given.begin() + std::ptrdiff_t(r.size()), given.end()}};
        best_size = r.size();
    }
    return best;
}

struct Folder
{
    Handle       handle;
    std::wstring real;      // where the open folder is
    std::wstring root_real; // where its user folder is
    bool         missing = false; // a part is not there
};

// Opens root and the first `count` parts below it, one by one and never through a link. Hidden and
// system folders are not entered.
Folder open_folder(const Target& target, std::size_t count)
{
    Folder f;
    f.handle = open_root(target.root);
    if (!f.handle)
        return {};
    f.root_real = f.real = plugin_import::opened_file_path(f.handle.get());
    for (std::size_t i = 0; i < count && !f.real.empty(); ++i) {
        if (!name_ok(target.rest[i], false))
            return {};
        DWORD  error = 0;
        Handle next  = open_in(f.handle.get(), target.rest[i], FILE_LIST_DIRECTORY | FILE_TRAVERSE, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                               FILE_DIRECTORY_FILE, error);
        if (!next) {
            Folder none;
            none.missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
            return none;
        }
        const EntryInfo e = entry_info(next.get());
        if (!e.ok || !e.dir || e.link || e.special)
            return {};
        f.handle = std::move(next);
        f.real   = plugin_import::opened_file_path(f.handle.get());
    }
    if (f.real.empty())
        return {};
    return f;
}

std::wstring joined(const std::wstring& folder, const std::wstring& name)
{
    return folder.empty() || folder.back() == L'\\' ? folder + name : folder + L"\\" + name;
}

// The entry `name` of the open folder, without opening its contents.
std::optional<EntryInfo> look(const Folder& folder, const std::wstring& name, std::wstring* real = nullptr)
{
    DWORD        error = 0;
    const Handle h     = open_in(folder.handle.get(), name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, 0, error);
    if (!h)
        return std::nullopt;
    if (real)
        *real = plugin_import::opened_file_path(h.get());
    return entry_info(h.get());
}

// ---- permissions ---------------------------------------------------------------------------------

PluginPermissions permissions_of(const std::string& plugin_key)
{
    PluginInstallState state;
    return PluginManager::instance().get_install_state(plugin_key, state) ? state.permissions : PluginPermissions{};
}

bool in_left_out(const FilesCall& call, const std::wstring& real)
{
    for (const std::string& folder : call.left_out)
        if (const std::wstring place = lower(real_folder(boost::nowide::widen(folder))); !place.empty() && inside(lower(real), place))
            return true;
    return false;
}

// The helper reaches the path itself: the plugin has a read-and-write (or read) permission for it.
bool helper_reaches(const FilesCall& call, const std::string& path, bool is_write)
{
    const fs::path p(boost::nowide::widen(path));
    for (const std::string& folder : call.left_out)
        if (inside(lower(p.lexically_normal().wstring()), lower(boost::nowide::widen(folder))))
            return false;
    return PluginAuditManager::instance().saved_grant_covers_path(p, is_write);
}

bool folder_allowed(const FilesCall& call, const std::wstring& real)
{
    const std::wstring      path  = lower(real);
    const PluginPermissions perms = permissions_of(call.plugin_key);
    if (perms.full_access)
        return true;
    for (const std::string& folder : perms.fs_save)
        if (inside(path, lower(boost::nowide::widen(folder))))
            return true;
    if (in_left_out(call, real) && PluginAuditManager::instance().saved_grant_covers_path(fs::path(real), /*is_write=*/true))
        return true;
    std::lock_guard<std::mutex> lock(g_mutex);
    const Session&              s = g_sessions[call.plugin_key];
    return std::any_of(s.once.begin(), s.once.end(), [&](const std::wstring& folder) { return inside(path, folder); });
}

void take_answer(const std::string& plugin_key, const std::wstring& folder, FolderAnswer answer, bool once)
{
    if (answer == FolderAnswer::Always) {
        PluginPermissionMutation add;
        add.add.push_back({PluginPermissionCategory::FsSave, utf8(folder)});
        if (PluginManager::instance().mutate_plugin_permissions(plugin_key, add)) {
            post_permission_changed_notification(plugin_key);
            return;
        }
        answer = FolderAnswer::Once; // could not be stored: it holds for this run
        once   = true;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Session&                    s = g_sessions[plugin_key];
    if (answer == FolderAnswer::Once) {
        if (once)
            s.once.push_back(lower(folder));
    } else {
        s.refused.push_back(lower(folder));
        ++s.refusals;
    }
}

// What every question of a plugin goes through: one at a time, a few in a minute, and none after a few
// refusals. "" when it may be asked now; then the question counts as open until CloseQuestion ends it.
std::string open_question(const std::string& plugin_key, const std::function<bool(const Session&)>& was_refused, const char* refused_text)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Session&                    s = g_sessions[plugin_key];
    if (was_refused(s) || s.refusals >= k_max_refusals)
        return refused_text;
    if (s.open)
        return "another question of this plugin is open";
    const auto now = std::chrono::steady_clock::now();
    while (!s.asked.empty() && now - s.asked.front() > std::chrono::minutes(1))
        s.asked.pop_front();
    if (s.asked.size() >= k_max_questions_per_minute)
        return "too many questions in a short time; try again in a minute";
    s.asked.push_back(now);
    s.open = true;
    return {};
}

struct CloseQuestion
{
    std::string key;
    bool        armed = true;
    ~CloseQuestion()
    {
        if (!armed)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_sessions[key].open = false;
    }
};

// Asks for `folder` (a real place that is not refused). "" for yes, else the reason for the plugin.
std::string ask_for(const FilesCall& call, const std::wstring& folder, const std::wstring& file, bool new_folder, bool replaces)
{
    const std::wstring key = lower(folder);
    if (call.during_load)
        return "a plugin cannot save in the user's folders while it is being loaded";
    const auto was_refused = [&](const Session& s) {
        return std::any_of(s.refused.begin(), s.refused.end(), [&](const std::wstring& r) { return inside(key, r); });
    };
    if (const std::string why = open_question(call.plugin_key, was_refused, "the user did not allow saving there"); !why.empty())
        return why;
    CloseQuestion closed{call.plugin_key};

    FilesUi& asker = ui();
    if (!asker.can_ask())
        return "EdgeSlicer's window is not open, so the user cannot be asked";
    FolderQuestion q;
    q.plugin_key  = call.plugin_key;
    q.plugin_name = call.plugin_name.empty() ? call.plugin_key : call.plugin_name;
    q.folder      = utf8(folder);
    q.file        = utf8(file);
    q.new_folder  = new_folder;
    q.replaces    = replaces;
    q.once        = call.may_block_on_ui;
    BOOST_LOG_TRIVIAL(info) << "[AUDIT PROMPT] plugin=" << call.plugin_key << " wants to save in a user folder";
    if (!call.may_block_on_ui) {
        // A slicing step: the UI may be waiting for it. The answer counts from the next time on.
        closed.armed = false;
        asker.ask_later(q, [plugin_key = call.plugin_key, folder](FolderAnswer answer) {
            take_answer(plugin_key, folder, answer, /*once=*/false);
            std::lock_guard<std::mutex> lock(g_mutex);
            g_sessions[plugin_key].open = false;
        });
        return "EdgeSlicer is asking the user for this folder; try again after the answer";
    }
    const FolderAnswer answer = asker.ask(q);
    take_answer(call.plugin_key, folder, answer, /*once=*/true);
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << call.plugin_key << " saving in a user folder: "
                            << (answer == FolderAnswer::Deny ? "refused" : answer == FolderAnswer::Once ? "allowed for this run" : "allowed");
    return answer == FolderAnswer::Deny ? "the user did not allow saving there" : "";
}

// ---- files the plugin saved ----------------------------------------------------------------------

bool is_own(const std::string& plugin_key, const std::wstring& real, const EntryInfo& e)
{
    const std::wstring          path = lower(real);
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto                  it = g_sessions.find(plugin_key);
    if (it == g_sessions.end() || !e.ok || e.dir || e.link || e.links != 1)
        return false;
    return std::any_of(it->second.saved.begin(), it->second.saved.end(),
                       [&](const SavedFile& f) { return f.id == e.id && f.volume == e.volume && f.path == path; });
}

void forget_file(const std::string& plugin_key, const std::wstring& real)
{
    const std::wstring          path = lower(real);
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<SavedFile>&     saved = g_sessions[plugin_key].saved;
    saved.erase(std::remove_if(saved.begin(), saved.end(), [&](const SavedFile& f) { return f.path == path; }), saved.end());
}

void remember_file(const std::string& plugin_key, const std::wstring& real, const EntryInfo& e)
{
    forget_file(plugin_key, real);
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<SavedFile>&     saved = g_sessions[plugin_key].saved;
    if (saved.size() >= k_max_saved_files)
        saved.erase(saved.begin());
    saved.push_back({lower(real), e.volume, e.id});
}

// ---- the calls -----------------------------------------------------------------------------------

// The folder a file or new folder goes into, allowed by the user (asked when needed). `folder` is open
// afterwards and is the one that was asked for; an outcome is the refusal or the failure.
std::optional<FilesOutcome> allowed_folder(const FilesCall& call, const Target& target, Folder& folder)
{
    const std::size_t   count = target.rest.size() - 1;
    const std::wstring& name  = target.rest.back();
    const bool          make  = call.method == k_method_folder;
    if (!name_ok(name, !make))
        return refused("plugins cannot save a file or folder of that name or type in the user's folders");
    folder = open_folder(target, count);
    if (!folder.handle) {
        // Says that a folder is missing only to a plugin that may save there.
        if (folder.missing) {
            std::wstring would = real_folder(target.root);
            const std::wstring root = would;
            for (std::size_t i = 0; i < count; ++i)
                would = joined(would, target.rest[i]);
            if (!root.empty() && !refused_place(call.plugin_key, would, root) && folder_allowed(call, would))
                return failed("not_found");
        }
        return refused(k_not_here);
    }
    if (PluginAuditManager::instance().is_denied_path(fs::path(joined(folder.real, name))))
        return refused(k_not_here);
    std::wstring                   there_real;
    const std::optional<EntryInfo> there = look(folder, name, &there_real);
    // A new folder is asked for itself, a file by the folder it goes into.
    const std::wstring wanted = !make ? folder.real : there && !there_real.empty() ? there_real : joined(folder.real, name);
    if (refused_place(call.plugin_key, wanted, folder.root_real) ||
        (make && there && (!there->ok || there->link || there->special)))
        return refused(k_not_here);
    if (folder_allowed(call, wanted))
        return std::nullopt;
    if (const std::string why = ask_for(call, wanted, make ? std::wstring() : name, make && !there, !make && there.has_value()); !why.empty())
        return refused(why);
    // The question may have been open for long: everything is looked at again.
    const std::wstring asked_in = folder.real;
    folder                      = Folder{};
    folder                      = open_folder(target, count);
    if (!folder.handle || lower(folder.real) != lower(asked_in) || refused_place(call.plugin_key, folder.real, folder.root_real))
        return refused(k_not_here);
    return std::nullopt;
}

FilesOutcome failed_with(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return failed("not_found");
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return failed("exists");
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_USER_MAPPED_FILE: return failed("in_use");
    case ERROR_NOT_SAME_DEVICE: return failed("other_drive");
    case ERROR_DISK_FULL: return failed("full");
    default: return failed("denied");
    }
}

bool give_handle(const FilesCall& call, HANDLE h, ACCESS_MASK access, nlohmann::json& value)
{
    HANDLE theirs = nullptr;
    if (call.helper_process == nullptr ||
        !::DuplicateHandle(::GetCurrentProcess(), h, call.helper_process, &theirs, access, FALSE, 0))
        return false;
    value["handle"] = std::uint64_t(reinterpret_cast<std::uintptr_t>(theirs));
    return true;
}

FilesOutcome open_file(const FilesCall& call, const Target& target, const std::string& mode, bool update)
{
    Folder folder;
    if (mode == "r") {
        // Only what the plugin saved itself; a yes for a folder is a yes for saving.
        folder = open_folder(target, target.rest.size() - 1);
        if (!folder.handle)
            return refused(k_not_here);
    } else if (auto stop = allowed_folder(call, target, folder))
        return *stop;

    // Without the right to delete, to change attributes or to read the permissions: with what is handed
    // over, the file cannot be renamed, linked under another name or marked as a program.
    const ACCESS_MASK append = FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    const ACCESS_MASK write  = append | FILE_WRITE_DATA;
    const bool        reads  = mode == "r";
    const ACCESS_MASK open   = reads && !update ? FILE_READ_DATA : FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA;
    const ULONG       how    = reads ? FILE_OPEN : mode == "x" ? FILE_CREATE : FILE_OPEN_IF;
    DWORD             error  = 0;
    bool              created = false;
    Handle h = open_in(folder.handle.get(), target.rest.back(), open, FILE_SHARE_READ | FILE_SHARE_WRITE, how, FILE_NON_DIRECTORY_FILE, error,
                       &created);
    if (!h)
        return reads && !folder_allowed(call, folder.real) ? refused(k_not_here) : failed_with(error);
    const EntryInfo    e    = entry_info(h.get());
    const std::wstring real = plugin_import::opened_file_path(h.get());
    bool               own  = created || is_own(call.plugin_key, real, e);
    if (!created) {
        // Opened by exactly this name: no short 8.3 name of something else, no second name elsewhere.
        if (reads && !own)
            return refused("a plugin can read only the files it saved itself in the user's folders");
        if (!e.ok || e.dir || e.link || e.special || e.read_only || e.links != 1 ||
            lower(real) != lower(joined(folder.real, target.rest.back())))
            return refused("the file that is there cannot be replaced by a plugin");
        if ((mode == "c" || (mode == "a" && update)) && !own)
            return refused("a plugin can change only the files it saved itself in the user's folders; it may replace a file or add to its end");
    }
    if (PluginAuditManager::instance().is_denied_path(fs::path(real)))
        return refused(k_not_here);
    if (e.reparse) { // the same file again, as its cloud drive gives it out
        h = Handle(::ReOpenFile(h.get(), open | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0));
        if (!h)
            return failed_with(::GetLastError());
    }
    if (mode == "w" && !created) {
        FILE_END_OF_FILE_INFO eof{};
        if (!::SetFileInformationByHandle(h.get(), FileEndOfFileInfo, &eof, sizeof(eof)))
            return failed_with(::GetLastError());
        own = true;
    }
    if (own)
        remember_file(call.plugin_key, real, e);
    const ACCESS_MASK read_too = FILE_READ_DATA;
    const ACCESS_MASK given    = reads ? (update ? write | read_too : read_too | FILE_READ_ATTRIBUTES | SYNCHRONIZE) :
                                 mode == "a" ? (own ? append | read_too : append) :
                                               write | read_too; // created or emptied just now, or its own
    nlohmann::json value = {{"created", created}};
    if (!give_handle(call, h.get(), given, value))
        return failed("denied");
    return done(std::move(value));
}

FilesOutcome make_folder(const FilesCall& call, const Target& target)
{
    Folder folder;
    if (auto stop = allowed_folder(call, target, folder))
        return *stop;
    DWORD        error = 0;
    const Handle h     = open_in(folder.handle.get(), target.rest.back(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE,
                                 FILE_DIRECTORY_FILE, error);
    return h ? done({{"created", true}}) : failed_with(error);
}

// Opens a file the plugin saved itself, to rename or remove it.
Handle open_own(const FilesCall& call, const Target& target, std::wstring& real, EntryInfo& e)
{
    const Folder folder = open_folder(target, target.rest.size() - 1);
    if (!folder.handle)
        return {};
    DWORD  error = 0;
    Handle h = open_in(folder.handle.get(), target.rest.back(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                       FILE_NON_DIRECTORY_FILE, error);
    if (!h)
        return {};
    e    = entry_info(h.get());
    real = plugin_import::opened_file_path(h.get());
    return is_own(call.plugin_key, real, e) ? std::move(h) : Handle{};
}

const char* const k_only_own = "a plugin can rename or remove only the files it saved itself in the user's folders";

FilesOutcome remove_file(const FilesCall& call, const Target& target)
{
    std::wstring real;
    EntryInfo    e;
    const Handle h = open_own(call, target, real, e);
    if (!h)
        return refused(k_only_own);
    FILE_DISPOSITION_INFO gone{TRUE};
    if (!::SetFileInformationByHandle(h.get(), FileDispositionInfo, &gone, sizeof(gone)))
        return failed_with(::GetLastError());
    forget_file(call.plugin_key, real);
    return done({{"removed", true}});
}

FilesOutcome rename_file(const FilesCall& call, const Target& from, const Target& to, bool replace)
{
    std::wstring real;
    EntryInfo    e;
    {
        const Handle h = open_own(call, from, real, e);
        if (!h)
            return refused(k_only_own);
    }
    Folder folder;
    if (auto stop = allowed_folder(call, to, folder))
        return *stop;
    std::wstring there_real;
    if (const auto there = look(folder, to.rest.back(), &there_real)) {
        if (!replace && lower(there_real) != lower(real))
            return failed("exists");
        if (!there->ok || there->dir || there->link || there->special || there->read_only || there->links != 1 ||
            lower(there_real) != lower(joined(folder.real, to.rest.back())))
            return refused("the file that is there cannot be replaced by a plugin");
    }
    // Opened again: a question may have been open in between.
    std::wstring real_now;
    EntryInfo    e_now;
    const Handle h = open_own(call, from, real_now, e_now);
    if (!h || real_now != real)
        return refused(k_only_own);
    static const auto fn = ntdll_function<NtSetInformationFileFn>("NtSetInformationFile");
    if (!fn)
        return failed("denied");
    const std::wstring&                 name = to.rest.back();
    std::vector<unsigned long long>     buf((sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t)) / sizeof(unsigned long long) + 2);
    auto*                               info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    info->ReplaceIfExists                    = replace ? TRUE : FALSE;
    info->RootDirectory                      = folder.handle.get();
    info->FileNameLength                     = DWORD(name.size() * sizeof(wchar_t));
    std::copy(name.begin(), name.end(), info->FileName);
    IO_STATUS_BLOCK io{};
    const NTSTATUS  status = fn(h.get(), &io, info, ULONG(buf.size() * sizeof(buf[0])), 10 /* FileRenameInformation */);
    if (status < 0)
        return failed_with(dos_error(status));
    forget_file(call.plugin_key, real);
    remember_file(call.plugin_key, joined(folder.real, name), e_now);
    return done({{"renamed", true}});
}

FilesOutcome stat_entry(const FilesCall& call, const Target& target)
{
    const auto answer = [](const EntryInfo& e) {
        return done({{"exists", true}, {"dir", e.dir}, {"size", e.dir ? 0 : e.size}, {"mtime", e.mtime}, {"ctime", e.ctime}});
    };
    if (target.rest.empty()) { // Downloads itself: every plugin may know that there is one
        const Handle h = open_root(target.root);
        return h ? answer(entry_info(h.get())) : done({{"exists", false}});
    }
    const Folder folder = open_folder(target, target.rest.size() - 1);
    if (!folder.handle)
        return done({{"exists", false}, {"hidden", true}});
    std::wstring real;
    const auto   e       = look(folder, target.rest.back(), &real);
    const bool   visible = folder_allowed(call, folder.real) || (e && !real.empty() && (folder_allowed(call, real) || is_own(call.plugin_key, real, *e)));
    if (!visible || refused_place(call.plugin_key, real.empty() ? joined(folder.real, target.rest.back()) : real, folder.root_real))
        return done({{"exists", false}, {"hidden", true}});
    return e && e->ok && !e->link ? answer(*e) : done({{"exists", false}});
}

// ---- the sliced files ----------------------------------------------------------------------------

bool may_see_slices(const FilesCall& call)
{
    if (call.unconfined)
        return true;
    const PluginPermissions p = permissions_of(call.plugin_key);
    return p.slice_files || p.full_access;
}

// ".<this EdgeSlicer's process number>.<number>....gcode" or ".3mf" (PartPlate.cpp).
bool is_slice_name(const std::string& name)
{
    const std::string head = "." + std::to_string(::GetCurrentProcessId()) + ".";
    if (name.size() > 200 || name.size() <= head.size() || name.compare(0, head.size(), head) != 0 || name[head.size()] < '0' ||
        name[head.size()] > '9')
        return false;
    for (const char c : name)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-'))
            return false;
    const auto ends = [&](const std::string& s) { return name.size() > s.size() && name.compare(name.size() - s.size(), s.size(), s) == 0; };
    return ends(".gcode") || ends(".3mf");
}

Handle open_slice(const fs::path& folder, const std::string& name, EntryInfo& e)
{
    Handle h(::CreateFileW((folder / boost::nowide::widen(name)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!h)
        return {};
    e = entry_info(h.get());
    return e.ok && !e.dir && !e.link ? std::move(h) : Handle{};
}

// Only the folder of the project that is open now, asked for anew every time. In a slicing step the UI
// cannot be asked where it is; a post-processing plugin gets its file another way.
fs::path slice_folder(const FilesCall& call)
{
    if (!call.may_block_on_ui || !may_see_slices(call))
        return {};
    return fs::path(boost::nowide::widen(ui().slice_folder()));
}

FilesOutcome list_slices(const FilesCall& call)
{
    nlohmann::json files  = nlohmann::json::array();
    const fs::path folder = slice_folder(call);
    if (!folder.empty()) {
        struct Found
        {
            std::string name;
            EntryInfo   e;
        };
        std::vector<Found>        found;
        boost::system::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = utf8(it->path().filename().wstring());
            EntryInfo         e;
            if (is_slice_name(name) && open_slice(folder, name, e))
                found.push_back({name, e});
        }
        std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.e.mtime > b.e.mtime; });
        if (found.size() > k_max_slice_files)
            found.resize(k_max_slice_files);
        for (const Found& f : found)
            files.push_back({{"name", f.name}, {"size", f.e.size}, {"mtime", f.e.mtime}});
    }
    return done({{"files", std::move(files)}, {"prefix", "." + std::to_string(::GetCurrentProcessId()) + "."}});
}

FilesOutcome open_slice_file(const FilesCall& call, const std::string& name)
{
    if (!may_see_slices(call))
        return refused("the user has not allowed this plugin to read the sliced files");
    const fs::path folder = slice_folder(call);
    if (folder.empty() || !is_slice_name(name))
        return failed("not_found");
    EntryInfo    e;
    const Handle h = open_slice(folder, name, e);
    if (!h)
        return failed("not_found");
    nlohmann::json value = nlohmann::json::object();
    return give_handle(call, h.get(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, value) ? done(std::move(value)) : failed("denied");
}

// ---- a copy of the project -----------------------------------------------------------------------

// "" when the plugin may have it, else why not.
std::string ask_for_project(const FilesCall& call)
{
    const char* const no = "the user did not allow this plugin to copy the project";
    if (call.unconfined)
        return {};
    const PluginPermissions perms = permissions_of(call.plugin_key);
    if (perms.project_copy || perms.full_access)
        return {};
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_sessions[call.plugin_key].project_once)
            return {};
    }
    if (const std::string why = open_question(call.plugin_key, [](const Session& s) { return s.project_refused; }, no); !why.empty())
        return why;
    const CloseQuestion closed{call.plugin_key};

    FilesUi& asker = ui();
    if (!asker.can_ask())
        return "EdgeSlicer's window is not open, so the user cannot be asked";
    BOOST_LOG_TRIVIAL(info) << "[AUDIT PROMPT] plugin=" << call.plugin_key << " wants a copy of the project";
    FolderAnswer answer = asker.ask_project({call.plugin_key, call.plugin_name.empty() ? call.plugin_key : call.plugin_name});
    if (answer == FolderAnswer::Always) {
        PluginPermissionMutation allow;
        allow.project_copy = true;
        if (PluginManager::instance().mutate_plugin_permissions(call.plugin_key, allow))
            post_permission_changed_notification(call.plugin_key);
        else
            answer = FolderAnswer::Once; // could not be stored: it holds for this run
    }
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << call.plugin_key << " copy of the project: "
                            << (answer == FolderAnswer::Deny ? "refused" : answer == FolderAnswer::Once ? "allowed for this run" : "allowed");
    std::lock_guard<std::mutex> lock(g_mutex);
    Session&                    s = g_sessions[call.plugin_key];
    if (answer == FolderAnswer::Deny) {
        s.project_refused = true;
        ++s.refusals;
        return no;
    }
    s.project_once = s.project_once || answer == FolderAnswer::Once;
    return {};
}

FilesOutcome copy_project(const FilesCall& call)
{
    using Clock = std::chrono::steady_clock;
    if (call.during_load)
        return refused("a plugin cannot copy the project while it is being loaded");
    if (!call.may_block_on_ui)
        return refused("a plugin cannot copy the project in a slicing step");
    const auto limited = [&]() -> const char* { // under g_mutex
        Session&   s   = g_sessions[call.plugin_key];
        const auto now = Clock::now();
        while (!s.copies.empty() && now - s.copies.front().end > std::chrono::minutes(1))
            s.copies.pop_front();
        Clock::duration took{};
        for (const Session::Copy& c : s.copies)
            took += c.took;
        return s.copying                                                          ? "another copy for this plugin is being made" :
               s.copies.size() >= k_max_copies_per_minute || took > k_max_copy_time ? "too many copies of the project in a short time; try again in a minute" :
                                                                                     nullptr;
    };
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const char* why = limited())
            return refused(why);
    }
    if (const std::string why = ask_for_project(call); !why.empty())
        return refused(why);

    std::uint64_t most = k_max_copy_bytes;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const char* why = limited())
            return refused(why);
        Session& s = g_sessions[call.plugin_key];
        s.copying  = true;
        if (g_test_copy_limit != 0)
            most = g_test_copy_limit;
    }
    struct Finished
    {
        std::string       key;
        Clock::time_point start;
        ~Finished()
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            Session&                    s   = g_sessions[key];
            const auto                  now = Clock::now();
            s.copying                       = false;
            s.copies.push_back({now, now - start});
        }
    } finished{call.plugin_key, Clock::now()};

    const auto failure = [](const std::string& why) {
        FilesOutcome o;
        o.error = why;
        return o;
    };
    // EdgeSlicer's folder: no helper reaches it, and what a crash leaves there goes at the next start.
    const fs::path            staging = plugin_import::staging_root();
    boost::system::error_code ec;
    if (!staging.empty())
        fs::create_directories(staging, ec);
    if (staging.empty() || ec)
        return failure("EdgeSlicer has no folder for it");
    const std::wstring name = L"copy-" + fs::unique_path(L"%%%%%%%%%%%%%%%%").wstring();
    const fs::path     file = staging / (name + L".3mf");
    std::string        why;
    const bool         written = ui().write_project_copy(utf8(file.wstring()), utf8((staging / (name + L".work")).wstring()), why);
    // Opened also after a failure, so that whatever is there goes with the handle.
    const Handle h(::CreateFileW(file.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    if (!h)
        fs::remove(file, ec);
    if (!written)
        return failure(why);
    const EntryInfo e = h ? entry_info(h.get()) : EntryInfo{};
    if (!e.ok || e.dir || e.link)
        return failure("the 3MF could not be opened");
    if (e.size > most)
        return failure("the project is too large to hand over");
    nlohmann::json value = {{"size", e.size}};
    if (!give_handle(call, h.get(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, value))
        return failure("the 3MF could not be handed over");
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << call.plugin_key << " got a copy of the project, " << e.size << " bytes";
    return done(std::move(value));
}

// The helper names the file. Nothing is opened before the name is one below the plugin's own storage
// folder (not a network path or a device), and then part by part, never through a link.
FilesOutcome remember_project_copy(const FilesCall& call, const std::string& path)
{
    const FilesOutcome seen = done(nlohmann::json::object()); // the plugin is not told what was remembered
    const fs::path     p(boost::nowide::widen(path));
    if (call.unconfined || path.size() < 3 || path[1] != ':' || !plugin_open::path_lexical_refusal(path, p).empty())
        return seen;
    std::wstring storage;
    try {
        storage = fs::path(PluginManager::instance().get_storage_dir(call.plugin_key)).wstring();
    } catch (const std::exception&) {
        return seen;
    }
    const std::vector<std::wstring> given = parts_of(p.wstring());
    std::size_t                     below = 0;
    for (const std::wstring& root : {storage, real_folder(storage)}) {
        const std::vector<std::wstring> r = parts_of(root);
        if (!r.empty() && r.size() < given.size() &&
            std::equal(r.begin(), r.end(), given.begin(), [](const std::wstring& a, const std::wstring& b) { return lower(a) == lower(b); }))
            below = r.size();
    }
    if (below == 0)
        return seen;
    const Target target{storage, {given.begin() + std::ptrdiff_t(below), given.end()}};
    const Folder folder = open_folder(target, target.rest.size() - 1);
    if (!folder.handle || !name_ok(target.rest.back(), true))
        return seen;
    const std::optional<EntryInfo> e = look(folder, target.rest.back());
    if (!e || !e->ok || e->dir || e->reparse)
        return seen;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<StoredCopy>&    copies = g_stored_copies[call.plugin_key];
    copies.erase(std::remove_if(copies.begin(), copies.end(), [&](const StoredCopy& c) { return c.id == e->id && c.volume == e->volume; }),
                 copies.end());
    if (copies.size() >= k_max_stored_copies)
        copies.erase(copies.begin());
    copies.push_back({target.root, target.rest, e->volume, e->id, e->size, e->mtime});
    return seen;
}

} // namespace

void remove_project_copies(const std::string& plugin_key)
{
    std::vector<StoredCopy> copies;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto                  it = g_stored_copies.find(plugin_key);
        if (it == g_stored_copies.end())
            return;
        copies = std::move(it->second);
        g_stored_copies.erase(it);
    }
    for (const StoredCopy& c : copies) {
        const Folder folder = open_folder({c.storage, c.rest}, c.rest.size() - 1);
        if (!folder.handle)
            continue;
        DWORD        error = 0;
        const Handle h     = open_in(folder.handle.get(), c.rest.back(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                     FILE_NON_DIRECTORY_FILE, error);
        if (!h)
            continue;
        // The same file, as it was written.
        const EntryInfo e = entry_info(h.get());
        if (!e.ok || e.dir || e.reparse || e.volume != c.volume || e.id != c.id || e.size != c.size || e.mtime != c.mtime)
            continue;
        FILE_DISPOSITION_INFO gone{TRUE};
        if (!::SetFileInformationByHandle(h.get(), FileDispositionInfo, &gone, sizeof(gone)))
            BOOST_LOG_TRIVIAL(warning) << "plugin " << plugin_key << ": a copy of the project was not removed, error " << ::GetLastError();
    }
}

UserFolders user_folders()
{
    UserFolders out;
    if (const std::vector<std::string> test = test_folders(); !test.empty()) {
        out.folders = test;
        out.home    = utf8(fs::path(boost::nowide::widen(test.front())).parent_path().wstring());
        return out;
    }
    static const UserFolders k = [] {
        UserFolders        u;
        const std::wstring home = known_folder(FOLDERID_Profile);
        u.home                  = utf8(home);
        const auto add          = [&u](const std::wstring& folder) {
            const DWORD a = folder.empty() ? INVALID_FILE_ATTRIBUTES : ::GetFileAttributesW(folder.c_str());
            if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || folder.compare(0, 2, L"\\\\") == 0)
                return;
            for (const std::string& have : u.folders)
                if (lower(boost::nowide::widen(have)) == lower(folder))
                    return;
            u.folders.push_back(utf8(folder));
        };
        const std::pair<KNOWNFOLDERID, const wchar_t*> places[] = {
            {FOLDERID_Downloads, L"Downloads"}, {FOLDERID_Documents, L"Documents"}, {FOLDERID_Desktop, L"Desktop"},
            {FOLDERID_Pictures, L"Pictures"},   {FOLDERID_Music, L"Music"},         {FOLDERID_Videos, L"Videos"},
        };
        for (const auto& [id, name] : places) {
            add(known_folder(id));
            if (!home.empty()) // where a plugin that builds the path itself looks
                add(joined(home, name));
        }
        return u;
    }();
    return k;
}

std::string save_folder_refusal(const std::string& plugin_key, const std::string& folder, std::string& stored)
{
    FilesCall call;
    call.plugin_key = plugin_key;
    std::string plain = folder;
    if (plain.size() > 2 && (plain.compare(plain.size() - 2, 2, "/*") == 0 || plain.compare(plain.size() - 2, 2, "\\*") == 0))
        plain.resize(plain.size() - 2);
    while (plain.size() > 3 && (plain.back() == '/' || plain.back() == '\\'))
        plain.pop_back();
    const auto target = find_target(call, plain);
    if (!target)
        return "not one of the user's folders";
    const Folder f = open_folder(*target, target->rest.size());
    if (!f.handle)
        return "the folder is missing or behind a link";
    if (refused_place(plugin_key, f.real, f.root_real))
        return "not a place for a plugin's files";
    stored = utf8(f.real);
    return {};
}

bool saved_by_plugin(const std::string& plugin_key, const fs::path& path)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto                  it = g_sessions.find(plugin_key);
        if (it == g_sessions.end() || it->second.saved.empty())
            return false;
    }
    const Handle h(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return h && is_own(plugin_key, plugin_import::opened_file_path(h.get()), entry_info(h.get()));
}

FilesOutcome run_files_call(const FilesCall& call)
{
    const auto text = [&](const char* key) {
        const auto it = call.args.find(key);
        return it != call.args.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    const auto flag = [&](const char* key) {
        const auto it = call.args.find(key);
        return it != call.args.end() && it->is_boolean() && it->get<bool>();
    };
    if (!call.args.is_object())
        return bad("arguments");
    if (call.method == k_method_slice_list)
        return list_slices(call);
    if (call.method == k_method_slice_open)
        return open_slice_file(call, text("name"));
    if (call.method == k_method_project)
        return copy_project(call);
    if (call.method == k_method_copied)
        return remember_project_copy(call, text("path"));
    if (call.unconfined)
        return done({{"direct", true}});

    const std::string path = text("path"), to = text("to"), mode = text("mode");
    const bool        renames = call.method == k_method_rename;
    const bool        opens   = call.method == k_method_open;
    if (path.empty() || (renames && to.empty()))
        return bad("no path");
    if (opens && mode != "r" && mode != "w" && mode != "x" && mode != "a" && mode != "c")
        return bad("mode");
    const bool update   = flag("update");
    const bool is_write = !(opens && mode == "r" && !update) && call.method != k_method_stat;
    if ((helper_reaches(call, path, is_write) || (call.method == k_method_stat && helper_reaches(call, path, true))) &&
        (!renames || helper_reaches(call, to, true)))
        return done({{"direct", true}});

    const auto target = find_target(call, path);
    if (!target)
        return refused(k_not_here);
    if (call.method == k_method_stat)
        return stat_entry(call, *target);
    if (target->rest.empty())
        return call.method == k_method_folder ? failed("exists") : refused("that is a folder");
    if (opens)
        return open_file(call, *target, mode, update);
    if (call.method == k_method_folder)
        return make_folder(call, *target);
    if (call.method == k_method_remove)
        return remove_file(call, *target);
    if (renames) {
        const auto dst = find_target(call, to);
        if (!dst || dst->rest.empty())
            return refused(k_not_here);
        return rename_file(call, *target, *dst, flag("replace"));
    }
    return bad("method");
}

#endif // _WIN32

}} // namespace Slic3r::plugin_files
