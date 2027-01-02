// Helper side of plugin/PluginUserFiles.hpp (Windows):
//
//   the temp folder    The AppContainer's own temp folder does not exist, so Python's tempfile failed. A
//                      new folder below the plugin's storage takes its place for as long as the helper runs.
//   the user's folders open(), os.open, mkdir, rename, remove, stat, shutil's copies ... for a path in
//                      Downloads, Documents, ... become host calls. EdgeSlicer asks the user, opens the
//                      file itself and passes a handle that reaches this one file.
//   orcaslicer_model   Orca plugins look for the sliced G-code in <temp>/orcaslicer_model, in a folder and
//                      a file named after their own process number. A look there copies the sliced files
//                      of the open project into such a folder below the helper's temp folder.
//   export_3mf_copy()  Its file in the plugin's storage is removed when the helper stops, unless the plugin
//                      changed, moved or replaced it.
//
// Nothing here is trusted: EdgeSlicer checks every call again, and without this shim the sandbox refuses
// the same paths. In an unconfined helper only orcaslicer_model is looked after; files are its own business.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

#include "PluginHostChild.hpp"
#include "PluginIpcProtocol.hpp"
#include "PluginSandbox.hpp"

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/embed.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginJsonPy.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>

#include <libslic3r/Utils.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;
namespace fs = boost::filesystem;

namespace Slic3r::plugin_ipc {

#ifndef _WIN32

void prepare_helper_folders(const SandboxSpec&) {}
void remove_helper_folders() {}
void remove_helper_leftovers(const SandboxSpec&, std::int64_t) {}
bool install_files_shim(const SandboxSpec&, std::string&) { return true; }

#else

namespace {

constexpr std::uint64_t k_max_slice_bytes = std::uint64_t(2048) * 1024 * 1024; // all copies of one look

struct TempFolder
{
    fs::path path;
    HANDLE   held = INVALID_HANDLE_VALUE; // without FILE_SHARE_DELETE: another helper's sweep leaves it alone
};
TempFolder g_temp;

// The copies for one folder name (orcaslicer_model) below the temp folder.
struct SliceCopies
{
    struct Copy
    {
        std::uint64_t size  = 0;
        double        mtime = 0;
    };
    fs::path                              metadata; // .../<day>/<time>#<pid>#edge/Metadata, once there is a file
    std::map<std::string, Copy>           files;    // by EdgeSlicer's name
    std::chrono::steady_clock::time_point looked{};
};
std::mutex                         g_slices_mutex;
std::map<std::string, SliceCopies> g_slices; // under g_slices_mutex

// Copies of the open project the plugin wrote into its storage (orca.host.plater().export_3mf_copy()).
struct ProjectCopy
{
    fs::path                   path;
    BY_HANDLE_FILE_INFORMATION info{};
};
std::mutex               g_copies_mutex;
std::vector<ProjectCopy> g_copies; // under g_copies_mutex
fs::path                 g_storage;
constexpr std::size_t    k_max_project_copies = 1024;

bool file_info(const fs::path& path, DWORD access, HANDLE& h, BY_HANDLE_FILE_INFORMATION& info)
{
    h = ::CreateFileW(path.c_str(), access | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    if (::GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return true;
    ::CloseHandle(h);
    return false;
}

void project_copied(const std::string& path)
{
    const fs::path file = fs::path(boost::nowide::widen(path)).lexically_normal().make_preferred();
    if (g_storage.empty())
        return; // not sandboxed: the plugin's own business
    const std::wstring folder = g_storage.lexically_normal().make_preferred().wstring() + L"\\";
    const std::wstring name   = file.wstring();
    if (name.size() <= folder.size() || ::CompareStringOrdinal(name.c_str(), int(folder.size()), folder.c_str(), int(folder.size()), TRUE) != CSTR_EQUAL)
        return; // a folder the user allowed: the file is the user's
    ProjectCopy copy;
    HANDLE      h = INVALID_HANDLE_VALUE;
    if (!file_info(file, 0, h, copy.info))
        return;
    ::CloseHandle(h);
    copy.path = file;
    std::lock_guard<std::mutex> lock(g_copies_mutex);
    g_copies.erase(std::remove_if(g_copies.begin(), g_copies.end(), [&](const ProjectCopy& c) { return c.path == file; }), g_copies.end());
    if (g_copies.size() >= k_max_project_copies)
        g_copies.erase(g_copies.begin());
    g_copies.push_back(std::move(copy));
}

void remove_project_copies()
{
    std::lock_guard<std::mutex> lock(g_copies_mutex);
    for (const ProjectCopy& c : g_copies) {
        HANDLE                     h = INVALID_HANDLE_VALUE;
        BY_HANDLE_FILE_INFORMATION now{};
        if (!file_info(c.path, DELETE, h, now))
            continue;
        if (now.nFileIndexHigh == c.info.nFileIndexHigh && now.nFileIndexLow == c.info.nFileIndexLow &&
            now.dwVolumeSerialNumber == c.info.dwVolumeSerialNumber && now.nFileSizeHigh == c.info.nFileSizeHigh &&
            now.nFileSizeLow == c.info.nFileSizeLow && ::CompareFileTime(&now.ftLastWriteTime, &c.info.ftLastWriteTime) == 0) {
            FILE_DISPOSITION_INFO gone{TRUE};
            ::SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof(gone));
        }
        ::CloseHandle(h);
    }
    g_copies.clear();
}

std::string random_name()
{
    return fs::unique_path("%%%%%%%%%%%%").string();
}

// Removes a folder of an ended helper. Renamed first: that fails while the other helper still holds it.
void sweep(const fs::path& parent)
{
    boost::system::error_code ec;
    std::vector<fs::path>     found;
    for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec))
        found.push_back(it->path());
    for (const fs::path& entry : found) {
        const DWORD a = ::GetFileAttributesW(entry.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        const fs::path old = parent / ("old-" + random_name());
        if (!::MoveFileExW(entry.c_str(), old.c_str(), 0))
            continue;
        std::size_t removed = 0;
        std::string error;
        if (plugin_import::clear_storage(old, removed, error))
            ::RemoveDirectoryW(old.c_str());
    }
}

// True for a folder that is not a link.
bool plain_folder(const fs::path& path)
{
    const DWORD a = ::GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

std::vector<fs::path> plain_folders_in(const fs::path& parent)
{
    std::vector<fs::path>     found;
    boost::system::error_code ec;
    if (plain_folder(parent))
        for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec))
            if (plain_folder(it->path()))
                found.push_back(it->path());
    return found;
}

fs::path system_temp()
{
    wchar_t     buf[MAX_PATH + 1] = {};
    const DWORD n                 = ::GetTempPathW(MAX_PATH + 1, buf);
    return n == 0 || n > MAX_PATH ? fs::path() : fs::path(buf);
}

nlohmann::json files_call(const char* method, const nlohmann::json& args)
{
    return call_host(method, args);
}

py::object py_call(const std::string& method, const py::object& args)
{
    nlohmann::json value;
    try {
        value = files_call(method.c_str(), py_to_json(args));
    } catch (const std::runtime_error& e) {
        std::string       error   = e.what();
        const std::string refused = plugin_files::k_refused_prefix;
        if (error.rfind("bad ", 0) == 0)
            throw py::value_error(error);
        if (error.compare(0, refused.size(), refused) == 0)
            error.erase(0, refused.size());
        // Also when EdgeSlicer could not be asked: what the plugin catches for a file is an OSError.
        PyErr_SetString(PyExc_PermissionError, ("EdgeSlicer: " + error).c_str());
        throw py::error_already_set();
    }
    return json_to_py(value);
}

HANDLE as_handle(std::uint64_t value) { return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value)); }

// A file descriptor for a handle EdgeSlicer made for this process. In C++, because msvcrt's function
// raises an audit event of its own; the helper and python312.dll share one C runtime.
int adopt(std::uint64_t handle, bool append, bool read_only)
{
    const int flags = _O_BINARY | _O_NOINHERIT | (append ? _O_APPEND : 0) | (read_only ? _O_RDONLY : 0);
    const int fd    = ::_open_osfhandle(std::intptr_t(static_cast<std::uintptr_t>(handle)), flags);
    if (fd < 0) {
        ::CloseHandle(as_handle(handle));
        PyErr_SetString(PyExc_OSError, "EdgeSlicer: too many open files");
        throw py::error_already_set();
    }
    return fd;
}

bool copy_handle(HANDLE from, const fs::path& to, double mtime, std::uint64_t& budget)
{
    const fs::path part = to.parent_path() / ("part-" + random_name());
    HANDLE         out  = ::CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE)
        return false;
    bool              ok = true;
    std::vector<char> buf(1 << 20);
    for (DWORD got = 0, put = 0; ok;) {
        ok = ::ReadFile(from, buf.data(), DWORD(buf.size()), &got, nullptr) != 0;
        if (!ok || got == 0)
            break;
        ok     = got <= budget && ::WriteFile(out, buf.data(), got, &put, nullptr) && put == got;
        budget = ok ? budget - got : budget;
    }
    if (ok) { // plugins take the newest file
        const std::uint64_t ticks = std::uint64_t(mtime * 1e7) + 116444736000000000ULL;
        const FILETIME      t{DWORD(ticks & 0xFFFFFFFFu), DWORD(ticks >> 32)};
        ::SetFileTime(out, nullptr, nullptr, &t);
    }
    ::CloseHandle(out);
    ok = ok && ::MoveFileExW(part.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok)
        ::DeleteFileW(part.c_str());
    return ok;
}

// Brings <temp>/<name> up to date with the sliced files of the open project. Never throws: what cannot
// be had is not there.
void refresh_slices(const std::string& name)
{
    std::unique_lock<std::mutex> lock(g_slices_mutex, std::try_to_lock);
    if (!lock)
        return;
    SliceCopies& s   = g_slices[name];
    const auto   now = std::chrono::steady_clock::now();
    if (s.looked.time_since_epoch().count() != 0 && now - s.looked < std::chrono::seconds(1))
        return;
    s.looked = now;
    try {
        const nlohmann::json list   = files_call(plugin_files::k_method_slice_list, nlohmann::json::object());
        const std::string    prefix = list.value("prefix", std::string());
        const nlohmann::json files  = list.value("files", nlohmann::json::array());
        const std::string    pid    = std::to_string(::GetCurrentProcessId());
        if (prefix.empty() || (files.empty() && s.files.empty()))
            return;
        boost::system::error_code ec;
        if (s.metadata.empty()) {
            const std::time_t t     = std::time(nullptr);
            std::tm           local = {};
            ::localtime_s(&local, &t);
            char day[32] = {}, hour[32] = {};
            std::strftime(day, sizeof(day), "%a_%b_%d", &local);
            std::strftime(hour, sizeof(hour), "%H_%M_%S", &local);
            const fs::path temp = system_temp();
            if (temp.empty())
                return;
            const fs::path metadata = temp / name / day / (std::string(hour) + "#" + pid + "#edge" + random_name()) / "Metadata";
            fs::create_directories(metadata, ec);
            if (ec)
                return;
            s.metadata = metadata;
        }
        const auto copy_path = [&](const std::string& theirs) { return s.metadata / ("." + pid + "." + theirs.substr(prefix.size())); };
        std::map<std::string, SliceCopies::Copy> wanted;
        std::uint64_t                            budget = k_max_slice_bytes;
        for (const auto& f : files) {
            const std::string theirs = f.value("name", std::string());
            if (theirs.size() <= prefix.size() || theirs.compare(0, prefix.size(), prefix) != 0 || theirs.find_first_of("/\\:") != std::string::npos)
                continue;
            const SliceCopies::Copy c{f.value("size", std::uint64_t(0)), f.value("mtime", 0.0)};
            const auto              have = s.files.find(theirs);
            if (have != s.files.end() && have->second.size == c.size && have->second.mtime == c.mtime) {
                wanted[theirs] = c;
                budget -= std::min(budget, c.size);
                continue;
            }
            if (c.size > budget)
                continue;
            const nlohmann::json opened = files_call(plugin_files::k_method_slice_open, {{"name", theirs}});
            if (!opened.contains("handle"))
                continue;
            const HANDLE h  = as_handle(opened["handle"].get<std::uint64_t>());
            const bool   ok = copy_handle(h, copy_path(theirs), c.mtime, budget);
            ::CloseHandle(h);
            if (ok)
                wanted[theirs] = c;
        }
        for (const auto& [theirs, c] : s.files)
            if (wanted.count(theirs) == 0)
                ::DeleteFileW(copy_path(theirs).c_str());
        s.files = std::move(wanted);
    } catch (const std::exception&) {}
}

const char* const k_files_shim_source = R"PYSHIM(
import builtins, errno, io, os, shutil, stat as _st, sys, tempfile
import _edge_files as _host

_ROOTS = []      # the user's folders, as _key() spells them
_KEEP = []       # folders in them that are the helper's own business (a portable copy's data folder)
_TEMPS = []      # the temp folder
_MODEL_DIRS = ("orcaslicer_model", "snapmaker_orca_model")
_orig = {}

_ERRORS = {"not_found": errno.ENOENT, "exists": errno.EEXIST, "other_drive": errno.EXDEV, "full": errno.ENOSPC}

def _text(p):
    try:
        p = os.fspath(p)
        p = os.fsdecode(p)
    except (TypeError, ValueError):
        return None
    if not p or "\0" in p:
        return None
    return p[4:] if p.startswith("\\\\?\\") and p[5:6] == ":" else p

def _key(p):
    return os.path.normcase(os.path.abspath(p)).rstrip("\\")

def _below(key, folders):
    return any(key == f or key.startswith(f + "\\") for f in folders)

def _user(p):
    """The absolute path when p is in one of the user's folders, else None."""
    if not _ROOTS or isinstance(p, int):
        return None
    p = _text(p)
    if p is None:
        return None
    key = _key(p)
    return os.path.abspath(p) if _below(key, _ROOTS) and not _below(key, _KEEP) else None

def _look(p):
    """Brings in the sliced files when a plugin looks at <temp>/orcaslicer_model."""
    if p is None or isinstance(p, int):
        return
    p = _text(p)
    if p is None or "model" not in p.lower():
        return
    key = _key(p)
    for t in _TEMPS:
        if key.startswith(t + "\\"):
            first = key[len(t) + 1:].split("\\", 1)[0]
            if first in _MODEL_DIRS:
                _host.slices(first)

def _ask(method, path, **args):
    """EdgeSlicer's answer, None when the helper reaches the path itself."""
    args["path"] = path
    r = _host.call("host.files." + method, args)
    word = r.get("failed")
    if word:
        code = _ERRORS.get(word, errno.EACCES)
        raise OSError(code, os.strerror(code), path)
    return None if r.get("direct") else r

# ---- opening ---------------------------------------------------------------------------------
def _fd(path, mode, update):
    r = _ask("open", path, mode=mode, update=update)
    return None if r is None else _host.adopt(r["handle"], mode == "a", mode == "r" and not update)

def _open(file, mode="r", buffering=-1, encoding=None, errors=None, newline=None, closefd=True, opener=None):
    path = _user(file) if opener is None and isinstance(mode, str) else None
    kinds = [c for c in mode if c in "rwxa"] if path else []
    if len(kinds) != 1:
        return _orig["open"](file, mode, buffering, encoding, errors, newline, closefd, opener)
    fd = _fd(path, kinds[0], "+" in mode)
    if fd is None:
        return _orig["open"](file, mode, buffering, encoding, errors, newline, closefd, opener)
    try:
        f = _orig["open"](fd, mode.replace("x", "w"), buffering, encoding, errors, newline)
    except BaseException:
        os.close(fd)
        raise
    raw = getattr(f, "buffer", f)
    raw = getattr(raw, "raw", raw)
    try:
        raw.name = file
    except AttributeError:
        pass
    return f

def _os_open(path, flags, mode=0o777, *, dir_fd=None):
    p = _user(path)
    if p is None:
        return _orig["os_open"](path, flags, mode, dir_fd=dir_fd)
    writes = flags & (os.O_WRONLY | os.O_RDWR)
    if flags & os.O_TEMPORARY:
        raise PermissionError(errno.EACCES, "EdgeSlicer: use the temp folder for files that are removed when they are closed", p)
    if not flags & os.O_CREAT:
        kind = "r"
    elif flags & os.O_EXCL:
        kind = "x"
    elif flags & os.O_TRUNC:
        kind = "w"
    elif flags & os.O_APPEND:
        kind = "a"
    else:
        kind = "c"
    fd = _fd(p, kind, bool(writes) if kind == "r" else bool(flags & os.O_RDWR))
    if fd is None:
        return _orig["os_open"](path, flags, mode, dir_fd=dir_fd)
    if kind == "r" and writes and flags & os.O_TRUNC:
        os.ftruncate(fd, 0)
    return fd

# ---- folders, names --------------------------------------------------------------------------
def _mkdir(path, mode=0o777, *, dir_fd=None):
    p = _user(path)
    if p is not None and _ask("make_folder", p) is not None:
        return None
    # Python makes a 0o700 folder (tempfile.mkdtemp) with an access list the sandbox is not on.
    return _orig["mkdir"](path, 0o777 if mode == 0o700 else mode, dir_fd=dir_fd)

def _copy_over(src, dst, replace):
    with _open(src, "rb") as a, _open(dst, "wb" if replace else "xb") as b:
        shutil.copyfileobj(a, b, 1 << 20)

def _renamer(name, replace):
    def rename(src, dst, *, src_dir_fd=None, dst_dir_fd=None):
        s, d = _user(src), _user(dst)
        if s is None and d is None:
            return _orig[name](src, dst, src_dir_fd=src_dir_fd, dst_dir_fd=dst_dir_fd)
        if s is not None and d is not None:
            if _ask("rename", s, to=d, replace=replace) is None:
                return _orig[name](src, dst)
            return None
        if os.path.isdir(src):
            raise PermissionError(errno.EACCES, "EdgeSlicer: a folder cannot be moved into or out of the user's folders", d or s)
        _copy_over(src, dst, replace)
        os.remove(src)
        return None
    return rename

def _remover(name):
    def remove(path, *, dir_fd=None):
        p = _user(path)
        if p is not None and _ask("remove", p) is not None:
            return None
        return _orig[name](path, dir_fd=dir_fd)
    return remove

# ---- looking ---------------------------------------------------------------------------------
def _entry(p):
    """EdgeSlicer's answer about a path in the user's folders; None: look yourself."""
    return _ask("stat", p)

def _stater(name):
    def stat(path, *a, **kw):
        _look(path)
        p = _user(path)
        e = _entry(p) if p is not None else None
        if e is None:
            return _orig[name](path, *a, **kw)
        if not e["exists"]:
            raise FileNotFoundError(errno.ENOENT, os.strerror(errno.ENOENT), p)
        mode = _st.S_IFDIR | 0o777 if e["dir"] else _st.S_IFREG | 0o666
        return os.stat_result((mode, 0, 0, 1, 0, 0, int(e["size"]), int(e["mtime"]), int(e["mtime"]), int(e["ctime"])))
    return stat

def _tester(name, test):
    def check(path):
        _look(path)
        p = _user(path)
        if p is None:
            return _orig[name](path)
        try:
            e = _entry(p)
        except (OSError, ValueError):
            return False
        return _orig[name](path) if e is None else bool(e["exists"] and test(e))
    return check

def _access(path, mode, *, dir_fd=None, effective_ids=False, follow_symlinks=True):
    p = _user(path)
    e = None
    if p is not None:
        try:
            e = _entry(p)
        except (OSError, ValueError):
            return False
    if e is None:
        return _orig["access"](path, mode, dir_fd=dir_fd, effective_ids=effective_ids, follow_symlinks=follow_symlinks)
    return bool(e["exists"])

def _lister(name):
    def listing(path=None):
        _look(path)
        return _orig[name](path) if path is not None else _orig[name]()
    return listing

def _skipper(name):
    # Times and the read-only mark of a file EdgeSlicer opened stay as they are.
    def skip(path, *a, **kw):
        p = _user(path)
        if p is not None and _entry(p) is not None:
            return None
        return _orig[name](path, *a, **kw)
    return skip

# ---- shutil ----------------------------------------------------------------------------------
def _copyfile(src, dst, *, follow_symlinks=True):
    s, d = _user(src), _user(dst)
    if s is None and d is None:
        return _orig["copyfile"](src, dst, follow_symlinks=follow_symlinks)
    if s is not None and d is not None and _key(s) == _key(d):
        raise shutil.SameFileError("%r and %r are the same file" % (src, dst))
    _copy_over(src, dst, True)
    return dst

def _copy2(src, dst, *, follow_symlinks=True):
    if os.path.isdir(dst):
        dst = os.path.join(dst, os.path.basename(src))
    if _user(src) is None and _user(dst) is None:
        return _orig["copy2"](src, dst, follow_symlinks=follow_symlinks)
    return _copyfile(src, dst)

def _copy_marks(name):
    def copy_marks(src, dst, *, follow_symlinks=True):
        if _user(src) is None and _user(dst) is None:
            return _orig[name](src, dst, follow_symlinks=follow_symlinks)
        return None
    return copy_marks

def _put(module, name, new, key=None):
    key = key or name
    _orig[key] = getattr(module, name)
    new.__name__ = name
    setattr(module, name, new)

def _install(roots, keep, temp, unconfined):
    _ROOTS[:] = [] if unconfined else [_key(r) for r in roots]
    _KEEP[:] = [_key(k) for k in keep if k]
    _TEMPS[:] = sorted({_key(t) for t in (temp, tempfile.gettempdir(), os.path.realpath(temp)) if t})
    _put(os, "stat", _stater("stat"))
    _put(os, "lstat", _stater("lstat"))
    _put(os, "scandir", _lister("scandir"))
    _put(os, "listdir", _lister("listdir"))
    _put(os.path, "exists", _tester("exists", lambda e: True))
    _put(os.path, "isfile", _tester("isfile", lambda e: not e["dir"]))
    _put(os.path, "isdir", _tester("isdir", lambda e: e["dir"]))
    if unconfined:
        return
    _put(io, "open", _open)
    builtins.open = _open
    _put(os, "open", _os_open, "os_open")
    _put(os, "mkdir", _mkdir)
    _put(os, "rename", _renamer("rename", False))
    _put(os, "replace", _renamer("replace", True))
    _put(os, "remove", _remover("remove"))
    _put(os, "unlink", _remover("unlink"))
    _put(os, "access", _access)
    _put(os, "utime", _skipper("utime"))
    _put(os, "chmod", _skipper("chmod"))
    _put(shutil, "copyfile", _copyfile)
    _put(shutil, "copymode", _copy_marks("copymode"))
    _put(shutil, "copystat", _copy_marks("copystat"))
    _put(shutil, "copy2", _copy2)
    for f in (shutil.copytree, shutil.move):
        f.__defaults__ = tuple(_copy2 if d is _orig["copy2"] else d for d in f.__defaults__)
)PYSHIM";

} // namespace

void prepare_helper_folders(const SandboxSpec& spec)
{
    if (spec.unconfined)
        return;
    if (!spec.user_home.empty())
        ::_wputenv_s(L"USERPROFILE", boost::nowide::widen(spec.user_home).c_str());
    for (const SandboxPath& p : spec.extra_paths) {
        if (!p.own_storage || !p.write)
            continue;
        g_storage             = fs::path(boost::nowide::widen(p.path));
        const fs::path parent = g_storage / ".edge-tmp";
        ::CreateDirectoryW(parent.c_str(), nullptr);
        const DWORD a = ::GetFileAttributesW(parent.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT))
            return;
        sweep(parent);
        const fs::path temp = parent / random_name();
        if (!::CreateDirectoryW(temp.c_str(), nullptr))
            return;
        g_temp.path = temp;
        g_temp.held = ::CreateFileW(temp.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        for (const wchar_t* name : {L"TEMP", L"TMP", L"TMPDIR"})
            ::_wputenv_s(name, temp.c_str());
        // Plugins that look whether the folder is there before they look into it.
        ::CreateDirectoryW((temp / "orcaslicer_model").c_str(), nullptr);
        return;
    }
}

void remove_helper_folders()
{
    std::size_t removed = 0;
    std::string error;
    remove_project_copies();
    {
        std::lock_guard<std::mutex> lock(g_slices_mutex);
        for (const auto& [name, s] : g_slices) {
            if (s.metadata.empty())
                continue;
            const fs::path session = s.metadata.parent_path();
            if (plugin_import::clear_storage(session, removed, error))
                ::RemoveDirectoryW(session.c_str());
            // The day and orcaslicer_model only when nothing else (a real OrcaSlicer's) is in them.
            ::RemoveDirectoryW(session.parent_path().c_str());
            ::RemoveDirectoryW(session.parent_path().parent_path().c_str());
        }
        g_slices.clear();
    }
    if (g_temp.path.empty())
        return;
    if (g_temp.held != INVALID_HANDLE_VALUE)
        ::CloseHandle(g_temp.held);
    g_temp.held = INVALID_HANDLE_VALUE;
    if (plugin_import::clear_storage(g_temp.path, removed, error))
        ::RemoveDirectoryW(g_temp.path.c_str());
    ::RemoveDirectoryW(g_temp.path.parent_path().c_str()); // only when empty
    g_temp.path.clear();
}

void remove_helper_leftovers(const SandboxSpec& spec, std::int64_t pid)
{
    if (!spec.unconfined) {
        for (const SandboxPath& p : spec.extra_paths) {
            if (!p.own_storage || !p.write)
                continue;
            const fs::path parent = fs::path(boost::nowide::widen(p.path)) / ".edge-tmp";
            // Held open: the folder cannot be exchanged for a link while it is emptied.
            const HANDLE held = ::CreateFileW(parent.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (held == INVALID_HANDLE_VALUE)
                continue;
            if (plain_folder(parent))
                sweep(parent);
            ::CloseHandle(held);
            ::RemoveDirectoryW(parent.c_str()); // only when empty
        }
        return;
    }
    const fs::path temp = system_temp();
    if (temp.empty() || pid <= 0)
        return;
    const std::string mark = "#" + std::to_string(pid) + "#edge";
    for (const char* name : {"orcaslicer_model", "snapmaker_orca_model"}) {
        for (const fs::path& day : plain_folders_in(temp / name)) {
            bool removed_one = false;
            for (const fs::path& session : plain_folders_in(day)) {
                if (session.filename().string().find(mark) == std::string::npos)
                    continue;
                std::size_t removed = 0;
                std::string error;
                if (plugin_import::clear_storage(session, removed, error))
                    removed_one = ::RemoveDirectoryW(session.c_str()) != FALSE || removed_one;
            }
            if (removed_one && ::RemoveDirectoryW(day.c_str())) // only when empty
                ::RemoveDirectoryW((temp / name).c_str());
        }
    }
}

bool install_files_shim(const SandboxSpec& spec, std::string& error)
{
    try {
        py::gil_scoped_acquire   gil;
        std::vector<std::string> keep{data_dir(), resources_dir(), spec.data_dir, spec.python_home, spec.plugin_root, spec.write_root};
        for (const SandboxPath& p : spec.extra_paths)
            if (p.own_storage)
                keep.push_back(p.path);
        py::module_ sys     = py::module_::import("sys");
        py::module_ types   = py::module_::import("types");
        py::object  shim    = types.attr("ModuleType")("_edge_files_shim");
        py::dict    globals = shim.attr("__dict__");
        globals["__builtins__"] = py::module_::import("builtins");
        sys.attr("modules")["_edge_files_shim"] = shim;
        py::exec(k_files_shim_source, globals);
        globals["_install"](spec.user_folders, keep, boost::nowide::narrow(system_temp().wstring()), spec.unconfined);
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

#endif // _WIN32

} // namespace Slic3r::plugin_ipc

#ifdef _WIN32
PYBIND11_EMBEDDED_MODULE(_edge_files, m)
{
    m.doc() = "EdgeSlicer files shim (plugin helper only)";
    m.def("call", &Slic3r::plugin_ipc::py_call, py::arg("method"), py::arg("args"));
    m.def("adopt", &Slic3r::plugin_ipc::adopt, py::arg("handle"), py::arg("append"), py::arg("read_only"));
    m.def("slices", &Slic3r::plugin_ipc::refresh_slices, py::arg("name"));
    m.def("project_copied", &Slic3r::plugin_ipc::project_copied, py::arg("path"));
}
#endif
