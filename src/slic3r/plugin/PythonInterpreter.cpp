#include "PythonInterpreter.hpp"
#include "GeneratedConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "PluginAuditManager.hpp"
#include "PythonPluginBridge.hpp"
#include "slic3r/Utils/Http.hpp"
#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <clocale>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <cstdlib>
#include <memory>
#include <exception>
#include <pytypedefs.h>
#include "PluginFsUtils.hpp"
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include "slic3r/plugin/ipc/PluginIpcProtocol.hpp"
#include <pybind11/pybind11.h>

#include <pybind11/embed.h>

#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/system/error_code.hpp>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <utility>
#include <string>
#include <vector>
#include <pybind11/cast.h>
#include <pybind11/pytypes.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Slic3r {

#ifdef _WIN32
static const auto s_dll_shutdown_in_progress = reinterpret_cast<BOOLEAN(NTAPI*)()>(
    ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
#endif

thread_local PythonInterpreter* PythonRuntimeLease::s_owner = nullptr;
thread_local unsigned int      PythonRuntimeLease::s_depth = 0;

PythonRuntimeLease::PythonRuntimeLease(PythonInterpreter& interpreter)
{
    // Statics destroyed before the interpreter can still ask for a lease to release their Python objects.
    if (PythonInterpreter::process_exiting())
        return;

    if (s_owner == &interpreter) {
        m_interpreter = &interpreter;
        ++s_depth;
        return;
    }

    m_lock = std::shared_lock<std::shared_timed_mutex>(interpreter.m_runtime_mutex);
    if (!interpreter.m_initialized.load(std::memory_order_acquire)) {
        m_lock.unlock();
        return;
    }

    m_interpreter = &interpreter;
    s_owner       = &interpreter;
    s_depth       = 1;
}

PythonRuntimeLease::PythonRuntimeLease(PythonRuntimeLease&& other) noexcept
    : m_interpreter(other.m_interpreter), m_lock(std::move(other.m_lock))
{
    other.m_interpreter = nullptr;
}

PythonRuntimeLease& PythonRuntimeLease::operator=(PythonRuntimeLease&& other) noexcept
{
    if (this != &other) {
        release();
        m_lock         = std::move(other.m_lock);
        m_interpreter  = other.m_interpreter;
        other.m_interpreter = nullptr;
    }
    return *this;
}

void PythonRuntimeLease::release()
{
    if (!m_interpreter)
        return;

    if (s_owner == m_interpreter && s_depth > 0) {
        --s_depth;
        if (s_depth == 0)
            s_owner = nullptr;
    }
    m_interpreter = nullptr;
}

PythonRuntimeLease::~PythonRuntimeLease()
{
    release();
}

void log_python_exception_keep(pybind11::error_already_set& err)
{
    // The GIL may already be released here: the macro's gil_scoped_acquire is a
    // local destroyed by stack unwinding before this catch runs. Touching Python
    // state below needs the GIL. PyGILState_Ensure is reentrant — harmless if held.
    PythonGILState gil;
    if (!gil)
        return;

    // Traceback output is host-owned work.  In particular, the stderr tee opens the Python log
    // file on every write.  Keep that open outside the plugin audit context, otherwise an ordinary
    // exception raised by a plugin can recursively trigger the filesystem permission dialog while
    // its original exception is being reported.
    ScopedPluginAuditContext audit_suppression("");

    // Non-destructive: print the traceback to sys.stderr (tee'd to the session log)
    // WITHOUT consuming err, so the caller can rethrow it intact. For example, downstream C++
    // catchers can still read err.what() for the user-facing dialog. We must NOT use
    // restore()+PyErr_Print() here as those empty err.
    try {
        namespace py    = pybind11;
        py::module_ tb  = py::module_::import("traceback");
        py::module_ sys = py::module_::import("sys");
        tb.attr("print_exception")(err.type(), err.value(), err.trace(), py::none(), sys.attr("stderr"));
    } catch (...) {
        // Fallback: at least get the formatted message out. err.what() includes the
        // traceback in recent pybind11 and does not consume err.
        try {
            pybind11::module_::import("sys").attr("stderr").attr("write")(std::string(err.what()) + "\n");
        } catch (...) {
        }
    }
}

namespace {

std::string format_python_error(PyObject* ptype, PyObject* pvalue, PyObject* ptraceback)
{
    std::string result;

    if (ptype) {
        PyObject* type_name = PyObject_GetAttrString(ptype, "__name__");
        if (type_name) {
            const char* s = PyUnicode_AsUTF8(type_name);
            if (s) result += s;
            Py_DECREF(type_name);
        } else {
            PyErr_Clear();
        }
    }

    if (pvalue) {
        if (!result.empty()) result += ": ";
        PyObject* s = PyObject_Str(pvalue);
        if (s) {
            const char* cstr = PyUnicode_AsUTF8(s);
            if (cstr) result += cstr;
            Py_DECREF(s);
        } else {
            PyErr_Clear();
            PyObject* repr = PyObject_Repr(pvalue);
            if (repr) {
                const char* cstr = PyUnicode_AsUTF8(repr);
                if (cstr) result += cstr;
                Py_DECREF(repr);
            } else {
                PyErr_Clear();
            }
        }
    }

    if (ptraceback) {
        result += "\nTraceback (most recent call last):";
        PyTracebackObject* tb = reinterpret_cast<PyTracebackObject*>(ptraceback);
        while (tb) {
            PyFrameObject* frame = tb->tb_frame;
            int line = PyFrame_GetLineNumber(frame);
            PyCodeObject* code = PyFrame_GetCode(frame); // returns a NEW strong reference; must be released
            const char* filename = code ? PyUnicode_AsUTF8(code->co_filename) : nullptr;
            const char* funcname = code ? PyUnicode_AsUTF8(code->co_name) : nullptr;
            result += "\n  File \"" + std::string(filename ? filename : "?") +
                      "\", line " + std::to_string(line) +
                      ", in " + std::string(funcname ? funcname : "?");
            Py_XDECREF(code);
            tb = tb->tb_next;
        }
    }

    if (result.empty())
        result = "unknown Python exception";
    return result;
}

std::string consume_import_error()
{
    PyObject *ptype = nullptr, *pvalue = nullptr, *ptraceback = nullptr;
    PyErr_Fetch(&ptype, &pvalue, &ptraceback);
    PyErr_NormalizeException(&ptype, &pvalue, &ptraceback);
    std::string detail = format_python_error(ptype, pvalue, ptraceback);
    Py_XDECREF(ptype);
    Py_XDECREF(pvalue);
    Py_XDECREF(ptraceback);
    return detail;
}

#ifdef _WIN32
constexpr const char* PYTHON_DLL       = "python312.dll";
constexpr const char* PYTHON_DEBUG_DLL = "python312_d.dll";
#else
constexpr const char* PYTHON_STDLIB_DIR = "python3.12";
constexpr const char* PYTHON_EXECUTABLE = "python3.12";
#endif

std::string executable_name(const char* base)
{
#ifdef _WIN32
    return std::string(base) + ".exe";
#else
    return base;
#endif
}

#ifndef _WIN32
// Bundled OpenSSL's OPENSSLDIR is the deps prefix, so cert.pem / certs there do not
// exist. CPython's ssl.create_default_context() then has zero CAs unless SSL_CERT_FILE
// names a real bundle. Leave a user-set SSL_CERT_FILE alone (even if the path is empty
// or missing); fall back only when the variable is unset. Windows CPython loads the
// system store, so it is not at risk of a zero-CA default context.
void ensure_system_ssl_cert_file()
{
    const std::string bundle = Http::ensure_ssl_cert_file_if_unset();
    if (!bundle.empty())
        BOOST_LOG_TRIVIAL(info) << "Python: using system CA bundle " << bundle;
    else if (boost::nowide::getenv("SSL_CERT_FILE") == nullptr)
        BOOST_LOG_TRIVIAL(warning) << "Python: no system CA bundle found; ssl.create_default_context() may have no CAs";
}
#endif

void pyconfig_child_log(const std::string& msg)
{
    BOOST_LOG_TRIVIAL(info) << msg;
    if (plugin_ipc::in_child_process()) {
        std::fprintf(stderr, "edge-plugin-host: %s\n", msg.c_str());
        std::fflush(stderr);
    }
}

bool pyconfig_append_search_path(PyConfig& config, const std::string& path)
{
    if (path.empty())
        return true;
#ifdef _WIN32
    const std::wstring w  = boost::nowide::widen(path);
    const PyStatus     st = PyWideStringList_Append(&config.module_search_paths, w.c_str());
#else
    wchar_t* w = Py_DecodeLocale(path.c_str(), nullptr);
    if (w == nullptr)
        return false;
    const PyStatus st = PyWideStringList_Append(&config.module_search_paths, w);
    PyMem_RawFree(w);
#endif
    return !PyStatus_Exception(st);
}

bool add_sys_path_entry(const boost::filesystem::path& path, std::string& error, bool* inserted = nullptr,
                        bool append = false)
{
    if (inserted)
        *inserted = false;

    PyObject* sys_path = PySys_GetObject("path");
    if (!sys_path || !PyList_Check(sys_path)) {
        error = "Python sys.path is not available";
        return false;
    }

    const std::string path_str = path.string();
    PyObjectPtr py_path(PyUnicode_DecodeFSDefault(path_str.c_str()));
    if (!py_path) {
        error = "Failed to decode path for Python sys.path: " + path_str;
        PyErr_Clear();
        return false;
    }

    const int contains = PySequence_Contains(sys_path, py_path.get());
    if (contains == 1)
        return true;
    if (contains < 0)
        PyErr_Clear();

    const int rc = append ? PyList_Append(sys_path, py_path.get()) : PyList_Insert(sys_path, 0, py_path.get());
    if (rc != 0) {
        error = "Failed to add path to Python sys.path: " + path_str;
        PyErr_Clear();
        return false;
    }

    if (inserted)
        *inserted = true;

    return true;
}

void log_python_stream(PyObject* sys, const char* name)
{
    PyObject* stream = PyObject_GetAttrString(sys, name);
    if (!stream) {
        PyErr_Clear();
        BOOST_LOG_TRIVIAL(info) << "Python shutdown: sys." << name << " is not set";
        return;
    }

    PyObject* original        = nullptr;
    std::string original_name = std::string("__") + name + "__";
    original                  = PyObject_GetAttrString(sys, original_name.c_str());
    if (!original)
        PyErr_Clear();

    BOOST_LOG_TRIVIAL(info) << "Python shutdown: sys." << name << " type=" << Py_TYPE(stream)->tp_name << " ptr=" << stream
                            << " original_ptr=" << original << " is_original=" << (stream == original);

    Py_XDECREF(original);
    Py_DECREF(stream);
}

void restore_python_stream(PyObject* sys, const char* name)
{
    std::string original_name = std::string("__") + name + "__";
    PyObject* original        = PyObject_GetAttrString(sys, original_name.c_str());
    if (!original) {
        PyErr_Clear();
        original = Py_NewRef(Py_None);
    }

    if (PyObject_SetAttrString(sys, name, original) < 0) {
        PyErr_Clear();
        BOOST_LOG_TRIVIAL(warning) << "Python shutdown: failed to restore sys." << name;
    } else {
        BOOST_LOG_TRIVIAL(info) << "Python shutdown: restored sys." << name << " to type=" << Py_TYPE(original)->tp_name
                                << " ptr=" << original;
    }

    Py_DECREF(original);
}

// Tee Python sys.stderr to <data_dir>/log/python_*.log so plugin errors are
// persisted. Uncaught exceptions in plugin-spawned threads never cross the
// pybind11 boundary back into C++ — CPython's default threading.excepthook
// prints them to sys.stderr and lets the thread die — so capturing stderr is
// the one place all of them can be observed.
void install_python_stderr_redirect()
{
    // Mirror the session filename convention from GUI_App: python_<weekday>_<mon>_<day>_<HH>_<MM>_<SS>_<pid>.log
    std::time_t t = std::time(nullptr);
    std::tm* now  = std::localtime(&t);
    std::ostringstream name;
    name << std::put_time(now, "python_%a_%b_%d_%H_%M_%S_") << get_current_pid() << ".log";
    const std::string log_path = (boost::filesystem::path(data_dir()) / "log" / name.str()).generic_string();

    const std::string redirect_script =
        "import io, os, sys, threading\n"
        "_ORCA_PYTHON_LOG = \"" + log_path + "\"\n"
        + std::string(R"REDIRECT_SCRIPT(
class _OrcaTeeStderr(io.TextIOBase):
    def __init__(self, original, path):
        self._original = original
        self._path = path
        self._lock = threading.Lock()
    def writable(self):
        return True
    def write(self, s):
        try:
            if self._original is not None:
                self._original.write(s)
        except Exception:
            pass
        try:
            with self._lock, open(self._path, "a", encoding="utf-8", errors="replace") as f:
                f.write(s)
        except Exception:
            pass
        return len(s)
    def flush(self):
        try:
            if self._original is not None:
                self._original.flush()
        except Exception:
            pass

os.makedirs(os.path.dirname(_ORCA_PYTHON_LOG), exist_ok=True)
sys.stderr = _OrcaTeeStderr(sys.__stderr__, _ORCA_PYTHON_LOG)
del _OrcaTeeStderr
)REDIRECT_SCRIPT");

    if (PyRun_SimpleString(redirect_script.c_str()) != 0) {
        PyErr_Clear();
        BOOST_LOG_TRIVIAL(warning) << "Failed to install Python stderr redirect to " << log_path;
    } else {
        BOOST_LOG_TRIVIAL(info) << "Python stderr redirected to " << log_path;
    }
}

void log_and_restore_python_stdio()
{
    PyObject* sys = PyImport_ImportModule("sys");
    if (!sys) {
        PyErr_Clear();
        BOOST_LOG_TRIVIAL(warning) << "Python shutdown: failed to import sys for stdio diagnostics";
        return;
    }

    log_python_stream(sys, "stdout");
    log_python_stream(sys, "stderr");
    restore_python_stream(sys, "stdout");
    restore_python_stream(sys, "stderr");

    Py_DECREF(sys);
}

bool valid_python_home(const boost::filesystem::path& candidate)
{
#ifdef _WIN32
    return boost::filesystem::exists(candidate / "Lib" / "encodings") &&
           (boost::filesystem::exists(candidate / PYTHON_DLL) || boost::filesystem::exists(candidate / PYTHON_DEBUG_DLL));
#else
    return boost::filesystem::exists(candidate / "lib" / PYTHON_STDLIB_DIR / "encodings");
#endif
}

boost::filesystem::path find_bundled_python_home()
{
    namespace fs = boost::filesystem;

    const fs::path exe_dir = boost::dll::program_location().parent_path();

#ifdef __APPLE__
    fs::path bundle_python = fs::path(resources_dir()).parent_path() / "MacOS" / "python";
    if (valid_python_home(bundle_python))
        return bundle_python;
#elif !defined(_WIN32)
    // AppImage: $APPDIR/lib/python (resources live at $APPDIR/resources).
    fs::path linux_python = fs::path(resources_dir()).parent_path() / "lib" / "python";
    if (valid_python_home(linux_python))
        return linux_python;
    // FHS / Flatpak cmake --install: $prefix/libpython next to $prefix/bin.
    fs::path fhs_python = exe_dir.parent_path() / "libpython";
    if (valid_python_home(fhs_python))
        return fhs_python;
    // Non-FHS cmake --install: $prefix/python with the binary in $prefix/bin.
    fs::path prefix_python = exe_dir.parent_path() / "python";
    if (valid_python_home(prefix_python))
        return prefix_python;
#endif

    // Next to the executable: the Windows install layout, the macOS Contents/MacOS/python
    // cmake --install layout, and the runtime copied beside every platform's unit-test
    // binary (tests/slic3rutils/CMakeLists.txt). The CI test runner only receives the
    // build/tests tree, so the candidates below -- all of which point into the deps or
    // install trees -- never resolve there.
    fs::path exe_python = exe_dir / "python";
    if (valid_python_home(exe_python))
        return exe_python;

    fs::path configured_python = ORCA_BUNDLED_PYTHON_ROOT;
    if (!configured_python.empty() && valid_python_home(configured_python))
        return configured_python;

    const char* prefix_path = std::getenv("CMAKE_PREFIX_PATH");
    if (prefix_path && std::strlen(prefix_path) > 0) {
        fs::path libpython = fs::path(prefix_path) / "libpython";
        if (valid_python_home(libpython))
            return libpython;
    }

    fs::path res_python = fs::path(resources_dir()) / "python";
    if (valid_python_home(res_python))
        return res_python;

#ifndef _WIN32
    fs::path data_python = fs::path(data_dir()) / "python";
    if (valid_python_home(data_python))
        return data_python;
#endif

    return {};
}

boost::filesystem::path find_python_executable(const boost::filesystem::path& python_home)
{
    namespace fs = boost::filesystem;

#ifdef _WIN32
    const std::vector<fs::path> candidates = {
        python_home / "python.exe",
        python_home / "python_d.exe",
    };
#else
    const std::vector<fs::path> candidates = {
        python_home / "bin" / PYTHON_EXECUTABLE,
        python_home / "bin" / "python3",
        python_home / "bin" / "python",
    };
#endif

    for (const fs::path& candidate : candidates) {
        if (fs::exists(candidate) && fs::is_regular_file(candidate))
            return candidate;
    }

    return {};
}

} // namespace

std::string PythonInterpreter::python_abi_tag()
{
    return std::string("cp") + std::to_string(PY_MAJOR_VERSION) + std::to_string(PY_MINOR_VERSION);
}

PythonInterpreter& PythonInterpreter::instance()
{
    static PythonInterpreter inst;
    return inst;
}

std::string PythonInterpreter::shared_packages_dir()
{
    return (boost::filesystem::path(data_dir()) / "python" / "packages" / PythonInterpreter::python_abi_tag()).string();
}

std::string PythonInterpreter::ca_dir() { return (boost::filesystem::path(data_dir()) / "python" / "ca").string(); }

std::vector<std::string> PythonInterpreter::find_startup_hook_files(const std::string& dir)
{
    namespace fs = boost::filesystem;
    std::vector<std::string> found;
    boost::system::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec))
        return found;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name  = it->path().filename().string();
        std::string       lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        const std::string stem = lower.substr(0, lower.find('.'));
        const bool        pth  = lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".pth") == 0;
        if (pth || stem == "sitecustomize" || stem == "usercustomize")
            found.push_back(name);
    }
    std::sort(found.begin(), found.end());
    return found;
}

bool PythonInterpreter::add_shared_packages_with_gil(std::string& error)
{
    namespace fs = boost::filesystem;
    if (!plugin_ipc::in_child_process()) {
        error = "EdgeSlicer itself does not import from the shared packages";
        return false;
    }
    if (m_shared_packages_added.load(std::memory_order_acquire))
        return true;
    if (m_private_packages_only.load(std::memory_order_acquire)) {
        error = "this helper runs without the sandbox and does not use the shared packages";
        return false;
    }
    const fs::path shared_packages = shared_packages_dir();
    boost::system::error_code ec;
    fs::create_directories(shared_packages, ec);
    if (ec) {
        error = "Failed to create Python shared package directory: " + shared_packages.string() + ": " + ec.message();
        return false;
    }
    for (const std::string& name : find_startup_hook_files(shared_packages.string()))
        BOOST_LOG_TRIVIAL(warning) << "Python shared packages hold a start-up hook file that is never run: " << name;
    if (!add_sys_path_entry(shared_packages, error, nullptr, /*append=*/true))
        return false;
    m_shared_packages_added.store(true, std::memory_order_release);
    BOOST_LOG_TRIVIAL(info) << "Added Python shared package directory to sys.path: " << shared_packages.string();
    return true;
}

bool PythonInterpreter::add_shared_packages_to_sys_path(std::string& error)
{
    if (m_shared_packages_added.load(std::memory_order_acquire))
        return true;
    if (!is_initialized()) {
        error = "Python interpreter not initialized";
        return false;
    }
    std::shared_lock<std::shared_timed_mutex> runtime_lock(m_runtime_mutex);
    const PyGILState_STATE gil = PyGILState_Ensure();
    const bool             ok  = add_shared_packages_with_gil(error);
    PyGILState_Release(gil);
    return ok;
}

bool PythonInterpreter::use_private_packages(const std::string& dir, std::string& error)
{
    if (m_shared_packages_added.load(std::memory_order_acquire)) {
        error = "the shared packages are already on the Python path";
        return false;
    }
    m_private_packages_only.store(true, std::memory_order_release);
    if (dir.empty())
        return true;
    if (!is_initialized()) {
        error = "Python interpreter not initialized";
        return false;
    }
    std::shared_lock<std::shared_timed_mutex> runtime_lock(m_runtime_mutex);
    const PyGILState_STATE                    gil = PyGILState_Ensure();
    const bool                                ok  = add_sys_path_entry(boost::filesystem::path(dir), error, nullptr, /*append=*/true);
    PyGILState_Release(gil);
    return ok;
}

std::string PythonInterpreter::bundled_python_home()
{
    return find_bundled_python_home().string();
}

std::string PythonInterpreter::bundled_python_executable()
{
    const boost::filesystem::path python_home = find_bundled_python_home();
    if (python_home.empty())
        return {};

    const boost::filesystem::path executable = find_python_executable(python_home);
    return executable.empty() ? std::string{} : executable.string();
}

std::string PythonInterpreter::bundled_uv_path()
{
    namespace fs = boost::filesystem;

    // The error_code overloads treat an uninspectable path (e.g. an unrecognized Windows volume) as absent.
    boost::system::error_code ec;

    // The copy that ships with this build first. <binary dir>/tools/uv covers the macOS bundle
    // (Contents/MacOS/tools/uv) and build-tree runs; <resources>/tools/uv covers the install() and
    // AppImage layouts. The path configured at build time comes last (unit tests, whose resources
    // folder is the source tree's): an installed package must never prefer a build machine's path
    // such as C:/Dev/tools/... that another account on the user's PC could create.
    const std::string uv_exe               = executable_name("uv");
    const std::vector<fs::path> candidates = {
        fs::path(resources_dir()) / "tools" / "uv" / uv_exe,
        boost::dll::program_location().parent_path() / "tools" / "uv" / uv_exe,
    };

    for (const fs::path& candidate : candidates) {
        if (fs::is_regular_file(candidate, ec))
            return candidate.string();
    }

    const fs::path configured_uv = ORCA_BUNDLED_UV_EXECUTABLE;
    if (!configured_uv.empty() && fs::is_regular_file(configured_uv, ec))
        return configured_uv.string();

    return {};
}

bool PythonInterpreter::initialize()
{
    std::unique_lock<std::shared_timed_mutex> runtime_lock(m_runtime_mutex);
    if (m_initialized.load(std::memory_order_acquire)) {
        return true;
    }

    m_last_error.clear();
    m_plugin_path_users.clear();
    m_plugin_path_owned.clear();
    m_plugin_module_users.clear();
    m_plugin_module_owned.clear();

#ifndef _WIN32
    ensure_system_ssl_cert_file();
#endif

    try {
        // Set Python home to the bundled Python installation
        // This is critical for finding the standard library (encodings module, etc.)

        namespace fs = boost::filesystem;
        const std::string python_home = find_bundled_python_home().string();

        if (python_home.empty()) {
            m_last_error = "Could not locate bundled Python installation";
            BOOST_LOG_TRIVIAL(error) << "Could not locate bundled Python installation";
            BOOST_LOG_TRIVIAL(error) << "Configured bundled Python root: " << ORCA_BUNDLED_PYTHON_ROOT;
#ifdef _WIN32
            BOOST_LOG_TRIVIAL(error) << "Searched next to executable: "
                                     << (boost::dll::program_location().parent_path() / "python").string();
#endif
            BOOST_LOG_TRIVIAL(error) << "Searched in resources_dir: " << resources_dir();
#ifndef _WIN32
            BOOST_LOG_TRIVIAL(error) << "Searched in data_dir: " << data_dir();
#endif
            BOOST_LOG_TRIVIAL(error) << "CMAKE_PREFIX_PATH: "
                                     << (std::getenv("CMAKE_PREFIX_PATH") ? std::getenv("CMAKE_PREFIX_PATH") : "not set");
            return false;
        }

        BOOST_LOG_TRIVIAL(info) << "Found bundled Python home: " << python_home;

// Verify Python standard library directory exists
#ifdef _WIN32
        fs::path python_lib = fs::path(python_home) / "Lib";
#else
        fs::path python_lib = fs::path(python_home) / "lib" / PYTHON_STDLIB_DIR;
#endif
        if (!fs::exists(python_lib)) {
            m_last_error = "Python standard library directory not found at: " + python_lib.string();
            BOOST_LOG_TRIVIAL(error) << "Python standard library directory not found at: " << python_lib.string();
            BOOST_LOG_TRIVIAL(error) << "Please build Python dependencies or check installation";
            return false;
        }

        BOOST_LOG_TRIVIAL(info) << "Python standard library found at: " << python_lib.string();

#ifdef _WIN32
        fs::path python_dll = fs::exists(fs::path(python_home) / PYTHON_DLL) ? fs::path(python_home) / PYTHON_DLL :
                                                                               fs::path(python_home) / PYTHON_DEBUG_DLL;
        if (!fs::exists(python_dll)) {
            m_last_error = "Python DLL not found in: " + python_home;
            BOOST_LOG_TRIVIAL(error) << "Python DLL not found in: " << python_home;
            return false;
        }
        BOOST_LOG_TRIVIAL(info) << "Python DLL found at: " << python_dll.string();
        if (!fs::exists(fs::path(python_home) / "DLLs")) {
            BOOST_LOG_TRIVIAL(warning) << "Python DLLs directory not found at: " << (fs::path(python_home) / "DLLs").string();
        }
#endif

        // Log the exact paths being used for debugging
        BOOST_LOG_TRIVIAL(info) << "Setting Python home to: " << python_home;
        BOOST_LOG_TRIVIAL(info) << "Python 3.12 stdlib path: " << python_lib.string();

        // Verify encodings module exists
        fs::path encodings_path = python_lib / "encodings";
        if (fs::exists(encodings_path)) {
            BOOST_LOG_TRIVIAL(info) << "Encodings module found at: " << encodings_path.string();
        } else {
            BOOST_LOG_TRIVIAL(warning) << "Encodings module NOT found at: " << encodings_path.string();
        }

        pyconfig_child_log("Using Python 3.12 PyConfig initialization API");
        pyconfig_child_log(std::string("Py init start home=") + python_home + " lib=" + python_lib.string());

        // Isolated config in the helper: AppContainer cannot probe %APPDATA%, the registry, or
        // the user site. Explicit module_search_paths so encodings is found without those probes.
        const bool in_helper = plugin_ipc::in_child_process();
        // The first PyConfig_Set*String call pre-initializes Python, and the non-isolated config
        // pre-initializes with configure_locale=1: the process's LC_CTYPE becomes the user locale.
        // That changes isalnum() & co. for all of EdgeSlicer's C++ (URL encoding passed non-ASCII
        // bytes through raw). Put the app's LC_CTYPE back once Python is up, or on any failure.
        struct CtypeGuard
        {
            std::string saved;
            CtypeGuard()
            {
                if (const char* now = std::setlocale(LC_CTYPE, nullptr))
                    saved = now;
            }
            void restore()
            {
                if (!saved.empty())
                    std::setlocale(LC_CTYPE, saved.c_str());
            }
            ~CtypeGuard() { restore(); }
        } ctype_guard;
        PyConfig   config;
        if (in_helper)
            PyConfig_InitIsolatedConfig(&config);
        else
            PyConfig_InitPythonConfig(&config);
        config.use_environment     = 0;
        config.user_site_directory = 0;
        config.write_bytecode      = 0;
        // H1: no `site` at start-up, in the app and in the helper. site imports sitecustomize /
        // usercustomize and reads *.pth from the path, which would run code a dependency planted
        // before the audit hook (and, in the helper, before the OS sandbox).
        config.site_import         = 0;
        if (in_helper) {
            config.safe_path    = 1;
            config.faulthandler = 1;
        }

        BOOST_LOG_TRIVIAL(debug) << "Calling PyConfig_SetBytesString with home=" << python_home;
        PyStatus status = PyConfig_SetBytesString(&config, &config.home, python_home.c_str());
        if (PyStatus_Exception(status)) {
            m_last_error = status.err_msg ? status.err_msg : "Failed to set Python home";
            BOOST_LOG_TRIVIAL(error) << "Failed to set Python home to: " << python_home << ": " << m_last_error;
            PyConfig_Clear(&config);
            return false;
        }
        BOOST_LOG_TRIVIAL(debug) << "Python home set successfully";

        status = PyConfig_SetBytesString(&config, &config.program_name, in_helper ? "edge-plugin-host" : "EdgeSlicer");
        if (PyStatus_Exception(status)) {
            m_last_error = status.err_msg ? status.err_msg : "Failed to set program name";
            BOOST_LOG_TRIVIAL(error) << "Failed to set program name: " << m_last_error;
            PyConfig_Clear(&config);
            return false;
        }
        BOOST_LOG_TRIVIAL(debug) << "Program name set successfully";

        {
            std::vector<std::string> search;
#ifdef _WIN32
            search.push_back((fs::path(python_home) / "python312.zip").string());
            search.push_back((fs::path(python_home) / "DLLs").string());
            search.push_back(python_lib.string());
            search.push_back(python_home);
#else
            search.push_back(python_lib.string());
            search.push_back((python_lib / "lib-dynload").string());
            search.push_back(python_home);
#endif
            // The shared packages are NOT a start-up search path (H1): the sandboxed helper appends them
            // to sys.path later, after the OS sandbox; EdgeSlicer's own process never does.
            bool paths_ok = true;
            for (const std::string& p : search) {
                boost::system::error_code ec;
                if (!fs::exists(p, ec) || ec)
                    continue;
                if (!pyconfig_append_search_path(config, p)) {
                    paths_ok = false;
                    break;
                }
            }
            if (paths_ok && config.module_search_paths.length > 0)
                config.module_search_paths_set = 1;
        }

        // Keep bytecode out of the Python home. Skip in the helper: the pycache dir is not
        // granted inside AppContainer, and write_bytecode is already off.
        if (!in_helper) {
            const std::string pycache_prefix = data_dir() + "/python/pycache";
#ifdef _WIN32
            status = PyConfig_SetString(&config, &config.pycache_prefix, boost::nowide::widen(pycache_prefix).c_str());
#else
            status = PyConfig_SetBytesString(&config, &config.pycache_prefix, pycache_prefix.c_str());
#endif
            if (PyStatus_Exception(status))
                BOOST_LOG_TRIVIAL(warning) << "Failed to set the Python bytecode cache to " << pycache_prefix << ": "
                                           << (status.err_msg ? status.err_msg : "unknown error");
        }

        // Looked up before the interpreter exists: a throw after scoped_interpreter is created would
        // leave it running and make the next initialize() attempt fail with "already running".
        const std::string uv_path = bundled_uv_path();
        if (!uv_path.empty())
            BOOST_LOG_TRIVIAL(info) << "Bundled uv executable found at: " << uv_path;
        else
            BOOST_LOG_TRIVIAL(info) << "Bundled uv executable not found";

        // Use pybind11's scoped_interpreter which properly initializes
        // pybind11 internals for multi-threaded use — raw Py_InitializeFromConfig
        // does not set up thread state tracking that pybind11 requires.
        BOOST_LOG_TRIVIAL(debug) << "Creating py::scoped_interpreter with PyConfig...";
        try {
            m_interpreter = std::make_unique<pybind11::scoped_interpreter>(&config);
        } catch (const std::exception& ex) {
            m_last_error = std::string("Python initialization failed: ") + ex.what();
            BOOST_LOG_TRIVIAL(error) << m_last_error;
            PyConfig_Clear(&config);
            return false;
        }
        ctype_guard.restore();
        // PyConfig is cleared by pybind11's initialize_interpreter() internally.
        BOOST_LOG_TRIVIAL(debug) << "py::scoped_interpreter initialized successfully";
        pyconfig_child_log(std::string("Py init end home=") + python_home);

        if (!Py_IsInitialized()) {
            m_last_error = "Python interpreter not initialized";
            BOOST_LOG_TRIVIAL(error) << "Python interpreter not initialized";
            return false;
        }

        // Log Python paths for debugging
        PyObject* sys = PyImport_ImportModule("sys");
        if (sys) {
            PyObject* path = PyObject_GetAttrString(sys, "path");
            if (path) {
                PyObject* path_str = PyObject_Str(path);
                if (path_str) {
                    const char* path_cstr = PyUnicode_AsUTF8(path_str);
                    if (path_cstr) {
                        BOOST_LOG_TRIVIAL(debug) << "Python sys.path: " << path_cstr;
                    }
                    Py_DECREF(path_str);
                }
                Py_DECREF(path);
            }
            Py_DECREF(sys);
        }

        PySys_SetObject("dont_write_bytecode", Py_True);

        BOOST_LOG_TRIVIAL(info) << "Python " << Py_GetVersion() << " initialized successfully";

        PluginAuditManager::instance().install_hook();

        // Capture the selector loop class before any plugin can patch asyncio.new_event_loop or
        // the event-loop policy, and before shared_packages is on sys.path (a plugin-installed
        // asyncio must not shadow the stdlib class). Script runs construct loops from this class.
        try {
            pybind11::object loop_cls;
            try {
                loop_cls = pybind11::module_::import("asyncio.unix_events").attr("_UnixSelectorEventLoop");
            } catch (pybind11::error_already_set& err) {
                err.restore();
                PyErr_Clear();
                loop_cls = pybind11::module_::import("asyncio").attr("SelectorEventLoop");
            }
            m_event_loop_class = loop_cls.release().ptr();
        } catch (pybind11::error_already_set& err) {
            err.restore();
            PyErr_Clear();
            BOOST_LOG_TRIVIAL(warning) << "Failed to capture asyncio event loop class at interpreter init";
        }

        // No packages folder here. The sandboxed helper adds the shared one once run_child() has
        // applied the OS sandbox (H1). EdgeSlicer's own process never does: any plugin's requirement
        // can put a module there, and it would run with the user's rights. A plugin imported in this
        // process brings its packages in a folder of its own (plugin_loader::load).
        m_shared_packages_added.store(false, std::memory_order_release);

        // Persist Python stderr (plugin tracebacks, including uncaught
        // background-thread exceptions) to <data_dir>/log/python_*.log.
        // The helper already redirected fd 2 / faulthandler to --host-log.
        if (!in_helper)
            install_python_stderr_redirect();

        // Attribute plugin-spawned Python threads to the plugin/capability that created them.
        // Must run while the GIL is still held here, after the audit hook is in place and
        // before the GIL is released below.
        install_python_thread_audit_shim();

        // Release the GIL so other threads can acquire it via PyGILState_Ensure.
        // Without this, calls from background threads will block trying to acquire the GIL.
        m_main_thread_state = PyEval_SaveThread();
        m_initialized.store(true, std::memory_order_release);
        BOOST_LOG_TRIVIAL(debug) << "Main thread released Python GIL after initialization";
        return true;

    } catch (const std::exception& ex) {
        m_last_error = std::string("Exception initializing Python: ") + ex.what();
        BOOST_LOG_TRIVIAL(error) << "Exception initializing Python: " << ex.what();
        return false;
    }
}

PythonInterpreter::~PythonInterpreter()
{
    if (process_exiting())
        abandon();
    else
        shutdown();
}

bool PythonInterpreter::process_exiting()
{
#ifdef _WIN32
    return s_dll_shutdown_in_progress != nullptr && s_dll_shutdown_in_progress();
#else
    return false;
#endif
}

bool PythonInterpreter::shutdown_would_restore_thread_state() const
{
    if (!m_main_thread_state)
        return false;
    return !(Py_IsInitialized() && PyGILState_Check());
}

void PythonInterpreter::shutdown()
{
    // Checked before waiting for the lock too, so a second call after abandon() returns at once.
    if (!m_initialized.load(std::memory_order_acquire))
        return;

    // A plugin call that never returns keeps its runtime lease, and Py_Finalize joins every
    // non-daemon thread, so either would keep a closing app alive. Both are waited for briefly.
    constexpr auto wait = std::chrono::seconds(3);

    std::unique_lock<std::shared_timed_mutex> runtime_lock(m_runtime_mutex, std::defer_lock);
    if (!runtime_lock.try_lock_for(wait)) {
        // The GIL is not taken back here: the stuck call may be holding it, and nothing on this
        // thread runs Python after this point.
        BOOST_LOG_TRIVIAL(warning) << "Python interpreter left unfinalized: a plugin call is still running";
        abandon();
        return;
    }
    if (!m_initialized.load(std::memory_order_acquire))
        return;

    BOOST_LOG_TRIVIAL(info) << "Python interpreter shutdown enter";

    // Reacquire the GIL using the saved thread state before finalizing. Catch's fatal handler
    // (and any other caller that already holds the GIL) must not RestoreThread: that deadlocks
    // against the thread state this thread already owns.
    if (m_main_thread_state) {
        if (Py_IsInitialized() && PyGILState_Check()) {
            BOOST_LOG_TRIVIAL(warning)
                << "Python interpreter shutdown skipped RestoreThread: this thread already holds the GIL";
            m_main_thread_state = nullptr;
        } else {
            BOOST_LOG_TRIVIAL(debug) << "Restoring Python main thread state before shutdown";
            PyEval_RestoreThread(m_main_thread_state);
            m_main_thread_state = nullptr;
        }
    }

    // Before the stdio tee is torn down, so tracebacks from threads still ending reach the log.
    if (const int running = join_non_daemon_threads(wait); running > 0) {
        // The GIL stays with this thread, so anything released during process exit still holds it.
        BOOST_LOG_TRIVIAL(warning) << "Python interpreter left unfinalized: " << running << " non-daemon thread(s) still running";
        abandon();
        return;
    }

    log_and_restore_python_stdio();

    BOOST_LOG_TRIVIAL(info) << "Finalizing Python interpreter";
    Py_CLEAR(m_event_loop_class);
    m_interpreter.reset();
    BOOST_LOG_TRIVIAL(info) << "Python interpreter finalized";

    m_plugin_path_users.clear();
    m_plugin_path_owned.clear();
    m_plugin_module_users.clear();
    m_plugin_module_owned.clear();
    m_initialized.store(false, std::memory_order_release);
}

void PythonInterpreter::abandon()
{
    // New leases fail from here on. Releasing the scoped_interpreter without destroying it skips
    // Py_Finalize, here and in the static destructor; the process exit ends the interpreter.
    m_initialized.store(false, std::memory_order_release);
    m_event_loop_class = nullptr;
    static_cast<void>(m_interpreter.release());
}

int PythonInterpreter::join_non_daemon_threads(std::chrono::milliseconds timeout)
{
    try {
        const pybind11::module_ threading   = pybind11::module_::import("threading");
        const pybind11::object  main_thread = threading.attr("main_thread")();
        const auto              deadline    = std::chrono::steady_clock::now() + timeout;
        const auto              seconds_left = [deadline] {
            return std::chrono::duration<double>(
                       std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero()))
                .count();
        };

        // An idle concurrent.futures worker only ends once the hooks registered with
        // threading._register_atexit() tell it to, which Py_Finalize does before it joins the
        // threads. They run first here, on a daemon thread: a hook joins its workers without a
        // timeout, so one stuck in a task would block the hook, and Py_Finalize, for good.
        pybind11::object hooks;
        if (pybind11::hasattr(threading, "_threading_atexits")) {
            hooks = threading.attr("Thread")(pybind11::arg("target") = pybind11::cpp_function([threading] {
                                                 const pybind11::list calls = threading.attr("_threading_atexits");
                                                 for (pybind11::ssize_t i = calls.size(); i-- > 0;)
                                                     calls[i]();
                                             }),
                                             pybind11::arg("name") = "orca-threading-atexit", pybind11::arg("daemon") = true);
            hooks.attr("start")();
            hooks.attr("join")(seconds_left());
        }

        // Enumerated again after each pass: a thread being joined may start another one.
        for (;;) {
            int seen    = 0;
            int running = 0;
            for (const pybind11::handle thread : threading.attr("enumerate")()) {
                // Threads Python did not start (C++ threads that entered Python) are dummy threads,
                // which are daemon and cannot be joined.
                if (thread.is(main_thread) || thread.attr("daemon").cast<bool>())
                    continue;
                ++seen;
                thread.attr("join")(seconds_left());
                if (thread.attr("is_alive")().cast<bool>())
                    ++running;
            }
            if (seen == 0 || std::chrono::steady_clock::now() >= deadline) {
                // A hook still running would be run again, and waited for, by Py_Finalize.
                if (hooks && hooks.attr("is_alive")().cast<bool>())
                    running = std::max(running, 1);
                return running;
            }
        }
    } catch (const std::exception& ex) {
        BOOST_LOG_TRIVIAL(warning) << "Could not wait for Python threads: " << ex.what();
        return 0;
    }
}

bool PythonInterpreter::add_plugin_sys_path(const std::string& path, std::string& error, bool append)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        error = "Python interpreter not initialized";
        return false;
    }

    PythonGILState gil;
    if (!gil) {
        error = "Python interpreter is shutting down";
        return false;
    }

    return add_plugin_sys_path_locked(path, error, append);
}

bool PythonInterpreter::add_plugin_sys_path_locked(const std::string& path, std::string& error, bool append)
{
    bool inserted = false;
    if (!add_sys_path_entry(boost::filesystem::path(path), error, &inserted, append))
        return false;

    auto users = m_plugin_path_users.find(path);
    if (users == m_plugin_path_users.end()) {
        m_plugin_path_owned[path] = inserted;
        m_plugin_path_users.emplace(path, 1);
    } else {
        ++users->second;
    }

    return true;
}

void PythonInterpreter::remove_plugin_sys_paths_locked(const std::vector<std::string>& paths)
{
    PyObject* sys_path = PySys_GetObject("path");
    if (!sys_path || !PyList_Check(sys_path)) {
        PyErr_Clear();
        return;
    }

    for (const std::string& path : paths) {
        auto users = m_plugin_path_users.find(path);
        if (users == m_plugin_path_users.end())
            continue;

        if (--users->second != 0)
            continue;

        const bool owned = m_plugin_path_owned[path];
        m_plugin_path_users.erase(users);
        m_plugin_path_owned.erase(path);
        if (!owned)
            continue;

        PyObjectPtr py_path(PyUnicode_DecodeFSDefault(path.c_str()));
        if (!py_path) {
            PyErr_Clear();
            continue;
        }

        for (Py_ssize_t index = PyList_Size(sys_path) - 1; index >= 0; --index) {
            PyObject* entry = PyList_GetItem(sys_path, index); // borrowed reference
            int         equal = entry ? PyObject_RichCompareBool(entry, py_path.get(), Py_EQ) : 0;
            if (equal == 1 && PySequence_DelItem(sys_path, index) != 0)
                PyErr_Clear();
            else if (equal < 0)
                PyErr_Clear();
        }
    }
}

void PythonInterpreter::record_plugin_modules_locked(const std::string& module_name,
                                                      const std::vector<std::string>& plugin_paths,
                                                      std::vector<std::string>* plugin_modules)
{
    if (!plugin_modules)
        return;

    PyObject* modules = PyImport_GetModuleDict();
    if (!modules)
        return;

    PyObjectPtr names(PyDict_Keys(modules));
    if (!names) {
        PyErr_Clear();
        return;
    }

    const std::string prefix = module_name + ".";
    const auto        path_matches = [](const std::string& file, const std::string& root) {
        namespace fs = boost::filesystem;

        boost::system::error_code ec;
        fs::path                  file_path = fs::weakly_canonical(fs::path(file), ec);
        if (ec) {
            ec.clear();
            file_path = fs::absolute(fs::path(file), ec);
        }
        if (ec)
            return false;

        ec.clear();
        fs::path root_path = fs::weakly_canonical(fs::path(root), ec);
        if (ec) {
            ec.clear();
            root_path = fs::absolute(fs::path(root), ec);
        }
        if (ec)
            return false;

        const std::string file_string = file_path.generic_string();
        std::string       root_string = root_path.generic_string();
        if (root_string.empty())
            return false;
        if (root_string.back() != '/')
            root_string.push_back('/');
        return file_string.compare(0, root_string.size(), root_string) == 0;
    };

    const Py_ssize_t count = PyList_Size(names.get());
    for (Py_ssize_t index = 0; index < count; ++index) {
        PyObject* name_obj = PyList_GetItem(names.get(), index); // borrowed reference
        if (!name_obj || !PyUnicode_Check(name_obj))
            continue;

        const char* name_utf8 = PyUnicode_AsUTF8(name_obj);
        if (!name_utf8) {
            PyErr_Clear();
            continue;
        }

        const std::string name(name_utf8);
        const bool        is_plugin_namespace = name == module_name || name.compare(0, prefix.size(), prefix) == 0;
        bool              is_plugin_path_module = false;
        if (!is_plugin_namespace) {
            PyObject* module = PyDict_GetItem(modules, name_obj); // borrowed reference
            if (!module)
                continue;

            PyObjectPtr file(PyObject_GetAttrString(module, "__file__"));
            if (file && PyUnicode_Check(file.get())) {
                const char* file_utf8 = PyUnicode_AsUTF8(file.get());
                if (file_utf8) {
                    for (const std::string& path : plugin_paths) {
                        if (path_matches(file_utf8, path)) {
                            is_plugin_path_module = true;
                            break;
                        }
                    }
                } else {
                    PyErr_Clear();
                }
            } else {
                PyErr_Clear();
            }

            if (!is_plugin_path_module) {
                PyObjectPtr package_path(PyObject_GetAttrString(module, "__path__"));
                if (package_path) {
                    const Py_ssize_t path_count = PySequence_Size(package_path.get());
                    if (path_count < 0) {
                        PyErr_Clear();
                    } else {
                        for (Py_ssize_t path_index = 0; path_index < path_count && !is_plugin_path_module; ++path_index) {
                            PyObjectPtr path_entry(PySequence_GetItem(package_path.get(), path_index));
                            if (!path_entry) {
                                PyErr_Clear();
                                continue;
                            }
                            if (!PyUnicode_Check(path_entry.get()))
                                continue;
                            const char* path_utf8 = PyUnicode_AsUTF8(path_entry.get());
                            if (!path_utf8) {
                                PyErr_Clear();
                                continue;
                            }
                            for (const std::string& path : plugin_paths) {
                                if (path_matches(path_utf8, path)) {
                                    is_plugin_path_module = true;
                                    break;
                                }
                            }
                        }
                    }
                } else {
                    PyErr_Clear();
                }
            }
        }

        if (!is_plugin_namespace && !is_plugin_path_module)
            continue;

        auto users = m_plugin_module_users.find(name);
        if (users == m_plugin_module_users.end()) {
            m_plugin_module_owned[name] = true;
            m_plugin_module_users.emplace(name, 1);
        } else {
            ++users->second;
        }
        plugin_modules->push_back(name);
    }
}

void PythonInterpreter::remove_plugin_modules_locked(const std::vector<std::string>& plugin_modules)
{
    PyObject* modules = PyImport_GetModuleDict();
    if (!modules)
        return;

    for (const std::string& name : plugin_modules) {
        auto users = m_plugin_module_users.find(name);
        if (users == m_plugin_module_users.end())
            continue;

        if (--users->second != 0)
            continue;

        const bool owned = m_plugin_module_owned[name];
        m_plugin_module_users.erase(users);
        m_plugin_module_owned.erase(name);
        if (owned && PyDict_DelItemString(modules, name.c_str()) != 0)
            PyErr_Clear();
    }
}

void PythonInterpreter::remove_module_tree_locked(const std::string& module_name)
{
    if (module_name.empty())
        return;

    PyObject* modules = PyImport_GetModuleDict();
    if (!modules)
        return;

    PyObjectPtr names(PyDict_Keys(modules));
    if (!names) {
        PyErr_Clear();
        return;
    }

    const std::string prefix = module_name + ".";
    const Py_ssize_t count  = PyList_Size(names.get());
    for (Py_ssize_t index = 0; index < count; ++index) {
        PyObject* name_obj = PyList_GetItem(names.get(), index); // borrowed reference
        if (!name_obj || !PyUnicode_Check(name_obj))
            continue;

        const char* name_utf8 = PyUnicode_AsUTF8(name_obj);
        if (!name_utf8) {
            PyErr_Clear();
            continue;
        }

        const std::string name(name_utf8);
        if (name != module_name && name.compare(0, prefix.size(), prefix) != 0)
            continue;

        if (PyDict_DelItem(modules, name_obj) != 0)
            PyErr_Clear();
    }
}

void PythonInterpreter::unload_module(PyObject*                      module,
                                      const std::string&              module_name,
                                      const std::vector<std::string>& plugin_paths,
                                      const std::vector<std::string>& plugin_modules)
{
    if (!module && plugin_paths.empty() && plugin_modules.empty())
        return;

    if (!m_initialized.load(std::memory_order_acquire))
        return;

    PythonGILState gil;
    if (!gil)
        return;

    remove_plugin_modules_locked(plugin_modules);
    if (plugin_modules.empty())
        remove_module_tree_locked(module_name);
    remove_plugin_sys_paths_locked(plugin_paths);
    Py_XDECREF(module);
}

void PythonInterpreter::invalidate_plugin_bytecode_caches(const std::string& plugin_root)
{
    if (plugin_root.empty() || !m_initialized.load(std::memory_order_acquire))
        return;

    namespace fs = boost::filesystem;
    std::vector<fs::path> py_files;
    std::vector<fs::path> dirs{fs::path(plugin_root)};
    boost::system::error_code ec;
    while (!dirs.empty()) {
        const fs::path dir = dirs.back();
        dirs.pop_back();
        fs::directory_iterator it(dir, ec);
        if (ec)
            continue;
        const fs::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec)
                break;
            const fs::path    path = it->path();
            const std::string name = path.filename().string();
            if (name == "__pycache__")
                continue;
            ec.clear();
            const fs::file_status st = fs::symlink_status(path, ec);
            if (ec)
                continue;
            if (fs::is_directory(st) && !fs::is_symlink(st)) {
                dirs.push_back(path);
                continue;
            }
            if (fs::is_regular_file(st) && path.extension() == ".py")
                py_files.push_back(path);
        }
    }

    PythonGILState gil;
    if (!gil)
        return;

    PyObject* util = PyImport_ImportModule("importlib.util");
    if (!util) {
        PyErr_Clear();
        return;
    }

    for (const fs::path& py : py_files) {
        PyObject* source = PyUnicode_DecodeFSDefault(py.string().c_str());
        if (!source) {
            PyErr_Clear();
            continue;
        }
        PyObject* cached = PyObject_CallMethod(util, "cache_from_source", "O", source);
        Py_DECREF(source);
        if (!cached) {
            PyErr_Clear();
            continue;
        }
        if (const char* cached_path = PyUnicode_AsUTF8(cached)) {
            boost::system::error_code remove_ec;
            fs::remove(fs::path(cached_path), remove_ec);
        } else {
            PyErr_Clear();
        }
        Py_DECREF(cached);
    }
    Py_DECREF(util);

    if (PyObject* importlib = PyImport_ImportModule("importlib")) {
        PyObject* ignored = PyObject_CallMethod(importlib, "invalidate_caches", nullptr);
        if (ignored)
            Py_DECREF(ignored);
        else
            PyErr_Clear();
        Py_DECREF(importlib);
    } else {
        PyErr_Clear();
    }
}

PyObject* PythonInterpreter::load_module_from_file(const std::string&       file_path,
                                                   std::string&              error,
                                                   std::vector<std::string>* plugin_paths,
                                                   std::vector<std::string>* plugin_modules)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        error = "Python interpreter not initialized";
        return nullptr;
    }

    namespace fs = boost::filesystem;
    fs::path path(file_path);

    if (!fs::exists(path)) {
        error = "File does not exist: " + file_path;
        return nullptr;
    }

    PythonGILState gil;
    if (!gil) {
        error = "Python interpreter is shutting down";
        return nullptr;
    }

    // Add the directory to sys.path
    fs::path dir_path       = path.parent_path();
    std::string module_name = path.stem().string();

    const std::string dir = dir_path.string();
    if (!add_plugin_sys_path_locked(dir, error))
        return nullptr;
    if (plugin_paths)
        plugin_paths->push_back(dir);

    // Ensure module is re-imported fresh by removing any cached instance.
    remove_module_tree_locked(module_name);

    // Import the module
    PyObject* module = PyImport_ImportModule(module_name.c_str());
    if (!module) {
        // Fetch before record_plugin_modules_locked: that helper PyErr_Clears on a failed
        // dict walk, which would leave "Failed to import module: " with no exception text.
        error = "Failed to import module: " + consume_import_error();
        return nullptr;
    }
    record_plugin_modules_locked(module_name, plugin_paths ? *plugin_paths : std::vector<std::string>{}, plugin_modules);

    return module;
}

PyObject* PythonInterpreter::load_module_from_directory(const std::string& dir_path,
                                                        const std::string& pkg_name,
                                                        std::string&       error,
                                                        std::vector<std::string>* plugin_paths,
                                                        std::vector<std::string>* plugin_modules)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        error = "Python interpreter not initialized";
        return nullptr;
    }

    namespace fs = boost::filesystem;
    fs::path dir(dir_path);

    if (!fs::exists(dir) || !fs::is_directory(dir)) {
        error = "Directory does not exist: " + dir_path;
        return nullptr;
    }

    PythonGILState gil;
    if (!gil) {
        error = "Python interpreter is shutting down";
        return nullptr;
    }

    const std::string directory = dir.string();
    if (!add_plugin_sys_path_locked(directory, error))
        return nullptr;
    if (plugin_paths)
        plugin_paths->push_back(directory);

    remove_module_tree_locked(pkg_name);

    PyObject* module = PyImport_ImportModule(pkg_name.c_str());
    if (!module) {
        error = "Failed to import module: " + consume_import_error();
        return nullptr;
    }
    record_plugin_modules_locked(pkg_name, plugin_paths ? *plugin_paths : std::vector<std::string>{}, plugin_modules);

    return module;
}

PyObject* PythonInterpreter::load_module_from_whl(const std::string& file_path,
                                                  const std::string& pkg_name,
                                                  std::string&       error,
                                                  std::vector<std::string>* plugin_paths,
                                                  std::vector<std::string>* plugin_modules,
                                                  const std::string& extract_root)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        error = "Python interpreter not initialized";
        return nullptr;
    }

    namespace fs = boost::filesystem;

    fs::path whl_path(file_path);

    if (!fs::exists(whl_path)) {
        error = "File does not exist: " + file_path;
        return nullptr;
    }

    // plugin_root is Landlock/AppContainer read-only. Extract where PluginLoader extracts the
    // dependency wheels (wheel_extract_root).
    fs::path extract_dir = (extract_root.empty() ? whl_path.parent_path() : fs::path(extract_root)) /
                           "__whl_extracted__" / pkg_name;

    boost::system::error_code ec;
    fs::remove_all(extract_dir, ec);
    if (boost::system::error_code left_ec; fs::symlink_status(extract_dir, left_ec).type() != fs::file_not_found) {
        error = "Files left over from an earlier run of the plugin could not be deleted: " + extract_dir.string();
        return nullptr;
    }
    if (!extract_zip_to_directory(whl_path, extract_dir, error))
        return nullptr;
    invalidate_plugin_bytecode_caches(extract_dir.string());

    return load_module_from_directory(extract_dir.string(), pkg_name, error, plugin_paths, plugin_modules);
}

} // namespace Slic3r
