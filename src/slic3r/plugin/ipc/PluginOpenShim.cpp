// Helper side of the open shim (owner go 2026-12-03, plugin/PluginOpenApi.hpp). In edge-plugin-host
// the sandbox does not let a plugin start a process, so the usual ways Orca plugins open a web
// page, a report or a folder are turned into host calls EdgeSlicer checks and performs:
//
//   webbrowser.open / open_new / open_new_tab (and webbrowser.get().open)   -> link or file
//   os.startfile(x) ("open" / "explore")                                     -> link, file or folder
//   subprocess (Popen, run, call, check_*) and os.system with the commands
//     explorer x, explorer /select,x, cmd /c start "" x, open x, open -R x,
//     xdg-open x, gio open x                                                 -> link, file, folder, reveal
//     the slicer itself with files, open -a <the slicer> files               -> import_files
//
// Anything else goes to the original function untouched, so the sandbox and the audit hook refuse
// it exactly as before. In an unconfined helper (the user's choice) only the slicer-with-model-files
// case is routed; everything else goes to the OS directly. Nothing here is trusted: EdgeSlicer checks every call again. Installed by
// the helper itself after the sandbox (no sitecustomize, nothing on disk).

#include "PluginHostChild.hpp"
#include "PluginIpcProtocol.hpp"

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/embed.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginJsonPy.hpp>
#include <slic3r/plugin/PluginOpenApi.hpp>

#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;

namespace Slic3r::plugin_ipc {
namespace {

py::object host_open(const std::string& method, const nlohmann::json& args)
{
    nlohmann::json value;
    try {
        value = call_host(method, args);
    } catch (const std::runtime_error& e) {
        const std::string error    = e.what();
        const std::string refused  = plugin_open::k_refused_prefix;
        if (error.compare(0, refused.size(), refused) == 0) {
            PyErr_SetString(PyExc_PermissionError, ("EdgeSlicer: " + error.substr(refused.size())).c_str());
            throw py::error_already_set();
        }
        if (error.rfind("bad ", 0) == 0)
            throw py::value_error(error);
        throw;
    }
    return json_to_py(value);
}

py::object open_url(const std::string& url) { return host_open(plugin_open::k_method_open_url, {{"url", url}}); }
py::object open_path(const std::string& path) { return host_open(plugin_open::k_method_open_path, {{"path", path}}); }
py::object reveal_path(const std::string& path) { return host_open(plugin_open::k_method_reveal_path, {{"path", path}}); }

py::object import_files(const std::vector<std::string>& paths)
{
    nlohmann::json args = {{"paths", paths}};
    nlohmann::json value;
    try {
        value = call_host(plugin_import::k_method_import_files, args);
    } catch (const std::runtime_error& e) {
        const std::string error   = e.what();
        const std::string refused = plugin_import::k_refused_prefix;
        if (error.compare(0, refused.size(), refused) == 0) {
            PyErr_SetString(PyExc_PermissionError, ("EdgeSlicer: " + error.substr(refused.size())).c_str());
            throw py::error_already_set();
        }
        throw;
    }
    return json_to_py(value);
}

const char* const k_open_shim_source = R"PYSHIM(
import os, sys, shlex, subprocess, threading, webbrowser
import _edge_open as _host

_SLICER_NAMES = {"edgeslicer", "edge-slicer", "orca-slicer", "orcaslicer", "orca_slicer",
                 "snapmaker_orca", "snapmaker-orca", "bambu-studio", "bambustudio", "bambu_studio"}

def _text(x):
    if isinstance(x, os.PathLike):
        x = os.fspath(x)
    if isinstance(x, bytes):
        x = os.fsdecode(x)
    if not isinstance(x, str):
        raise TypeError("expected a str, bytes or os.PathLike, not %s" % type(x).__name__)
    return x

def _is_web(s):
    l = s[:8].lower()
    return l.startswith("http://") or l.startswith("https://")

def _file_url_path(s):
    from urllib.parse import urlsplit, unquote
    from urllib.request import url2pathname
    parts = urlsplit(s)
    if parts.netloc not in ("", "localhost"):
        raise PermissionError("EdgeSlicer: network file links are not opened")
    return url2pathname(unquote(parts.path)) if os.name == "nt" else unquote(parts.path)

def _open_any(target):
    """A link, a file:// link or a path: what EdgeSlicer did (a dict) or PermissionError."""
    t = _text(target).strip()
    if _is_web(t):
        return _host.open_url(t)
    if t[:5].lower() == "file:":
        return _host.open_path(_file_url_path(t))
    head = t.split(":", 1)[0]
    if ":" in t and len(head) > 1 and head.replace("+", "").replace("-", "").replace(".", "").isalnum():
        raise PermissionError("EdgeSlicer opens only http and https links for plugins")
    return _host.open_path(t)

def _opened(r):
    return bool(r and r.get("opened"))

# ---- webbrowser ------------------------------------------------------------------------------
def _wb_open(url, new=0, autoraise=True):
    try:
        return _opened(_open_any(url))
    except Exception as e:
        print("EdgeSlicer: webbrowser.open: %s" % e, file=sys.stderr)
        return False

class _EdgeBrowser(webbrowser.BaseBrowser):
    def open(self, url, new=0, autoraise=True):
        return _wb_open(url, new, autoraise)

def _wb_get(using=None):
    return _EdgeBrowser("edgeslicer")

def _install_webbrowser():
    webbrowser.open = _wb_open
    webbrowser.open_new = lambda url: _wb_open(url, 1)
    webbrowser.open_new_tab = lambda url: _wb_open(url, 2)
    try:
        webbrowser.register("edgeslicer", None, _EdgeBrowser("edgeslicer"), preferred=True)
    except Exception:
        pass
    webbrowser.get = _wb_get

# ---- os.startfile ----------------------------------------------------------------------------
def _startfile(filepath, operation=None, arguments="", cwd=None, show_cmd=1):
    op = (operation or "open").lower()
    if arguments:
        raise PermissionError("EdgeSlicer: plugins cannot pass arguments to os.startfile")
    if op == "open":
        _open_any(filepath)
    elif op == "explore":
        _host.open_path(_text(filepath))
    else:
        raise PermissionError("EdgeSlicer: os.startfile can only open (not %r) for plugins" % op)
    return None

# ---- command lines ---------------------------------------------------------------------------
def _argv(args, shell):
    if isinstance(args, (str, bytes, os.PathLike)):
        s = _text(args)
        if not shell and os.name != "nt":
            return [s]
        try:
            parts = shlex.split(s, posix=(os.name != "nt"))
        except ValueError:
            return None
        if os.name == "nt":
            parts = [p[1:-1] if len(p) >= 2 and p[0] == p[-1] == '"' else p for p in parts]
        return parts
    try:
        return [_text(a) for a in args]
    except TypeError:
        return None

def _prog(a):
    b = os.path.basename(a.replace("\\", "/")).lower()
    for ext in (".exe", ".com", ".cmd", ".bat"):
        if b.endswith(ext):
            return b[: -len(ext)]
    return b

_MODEL_EXTS = (".stl", ".3mf", ".step", ".stp", ".obj", ".zip")

def _model_files(args):
    files = [x for x in args if not x.startswith("-")]
    return files if files and all(f.lower().endswith(_MODEL_EXTS) for f in files) else None

def _is_slicer(a):
    if not a:
        return False
    try:
        if os.path.normcase(os.path.abspath(a)) == os.path.normcase(os.path.abspath(sys.executable)):
            return True
    except Exception:
        pass
    p = _prog(a)
    return p in _SLICER_NAMES or p.endswith(".app") and p[:-4] in _SLICER_NAMES

# Unconfined helper (the user's choice, design 2.5): only the slicer-with-model-files case is
# routed (import), so the plugin does not start a second EdgeSlicer; every other command, link and
# file goes to the OS directly.
_MODE = {"slicer_only": False}

def _plan(argv):
    p = _plan_any(argv)
    if p is not None and _MODE["slicer_only"] and p[0] != "import":
        return None
    return p

def _plan_any(argv):
    """(kind, value) for a command the shim handles, or None. kind: open, reveal, import."""
    if not argv:
        return None
    a = list(argv)
    if _prog(a[0]) == "cmd" and len(a) >= 3 and a[1].lower() in ("/c", "/k", "/s/c"):
        a = a[2:]
    p = _prog(a[0])
    rest = a[1:]
    if p == "start":
        rest = [x for x in rest if not x.startswith("/")]
        if len(rest) == 2:
            rest = rest[1:]  # start "title" target
        return ("open", rest[0]) if len(rest) == 1 else None
    if p == "explorer":
        if len(rest) >= 1 and rest[0].lower().startswith("/select,"):
            target = rest[0][8:] or (rest[1] if len(rest) > 1 else "")
            return ("reveal", target) if target else None
        if len(rest) == 2 and rest[0].lower() == "/select,":
            return ("reveal", rest[1])
        return ("open", rest[0]) if len(rest) == 1 else None
    if p in ("xdg-open", "kde-open", "kde-open5", "gnome-open"):
        return ("open", rest[0]) if len(rest) == 1 else None
    if p == "gio" and len(rest) == 2 and rest[0] == "open":
        return ("open", rest[1])
    if p == "open":
        if len(rest) == 2 and rest[0] == "-R":
            return ("reveal", rest[1])
        if len(rest) >= 3 and rest[0] == "-a" and _is_slicer(rest[1]):
            files = _model_files(rest[2:])
            return ("import", files) if files else None
        return ("open", rest[0]) if len(rest) == 1 and not rest[0].startswith("-") else None
    if _is_slicer(a[0]):
        files = _model_files(rest)  # model files only: anything else is a real program run
        return ("import", files) if files else None
    return None

def _do(plan):
    kind, value = plan
    if kind == "reveal":
        return _opened(_host.reveal_path(value))
    if kind == "import":
        r = _host.import_files(list(value))
        return bool(r and r.get("imported"))
    return _opened(_open_any(value))

_orig_popen_init = subprocess.Popen.__init__

def _popen_init(self, args, *a, **kw):
    shell = kw.get("shell", a[7] if len(a) > 7 else False)
    executable = kw.get("executable", a[1] if len(a) > 1 else None)
    plan = None if executable else _plan(_argv(args, shell))
    if plan is None:
        return _orig_popen_init(self, args, *a, **kw)
    ok = _do(plan)
    # A finished process with nothing to read: run(), call(), communicate() and wait() all work.
    self.args = args
    self.stdin = self.stdout = self.stderr = None
    self.pid = 0
    self.returncode = 0 if ok else 1
    self.text_mode = False
    self.encoding = self.errors = None
    self._child_created = False
    self._communication_started = False
    self._sigint_wait_secs = 0.25
    self._closed_child_pipe_fds = True
    self._input = None
    self._waitpid_lock = threading.Lock()
    self._edge_shim = True

_orig_system = os.system
def _system(command):
    plan = _plan(_argv(command, True))
    if plan is None:
        return _orig_system(command)
    return 0 if _do(plan) else 1

def _install(slicer_only, apply=True):
    """Patches what the mode routes; returns the names it patches (apply=False: names only, tests)."""
    _MODE["slicer_only"] = bool(slicer_only)
    names = []
    if not slicer_only:
        names += ["webbrowser.open", "webbrowser.open_new", "webbrowser.open_new_tab", "webbrowser.get"]
        if hasattr(os, "startfile"):
            names.append("os.startfile")
    names += ["subprocess.Popen", "os.system"]
    if apply:
        if not slicer_only:
            _install_webbrowser()
            if hasattr(os, "startfile"):
                os.startfile = _startfile
        subprocess.Popen.__init__ = _popen_init
        os.system = _system
    return names
)PYSHIM";

} // namespace

// Helper side: called once, after the sandbox is applied and before any plugin is imported.
bool install_open_shim(std::string& error, bool slicer_only)
{
    try {
        py::gil_scoped_acquire gil;
        py::module_            sys     = py::module_::import("sys");
        py::module_            types   = py::module_::import("types");
        py::object             shim    = types.attr("ModuleType")("_edge_open_shim");
        py::dict               globals = shim.attr("__dict__");
        globals["__builtins__"]        = py::module_::import("builtins");
        sys.attr("modules")["_edge_open_shim"] = shim;
        py::exec(k_open_shim_source, globals);
        globals["_install"](slicer_only);
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

bool open_shim_plan_for_testing(const std::vector<std::string>& argv, bool slicer_only, std::string& kind,
                                std::vector<std::string>& patched, std::string& error)
{
    try {
        py::gil_scoped_acquire gil;
        py::module_            types   = py::module_::import("types");
        py::object             shim    = types.attr("ModuleType")("_edge_open_shim_test");
        py::dict               globals = shim.attr("__dict__");
        globals["__builtins__"]        = py::module_::import("builtins");
        py::exec(k_open_shim_source, globals);
        patched          = globals["_install"](slicer_only, false).cast<std::vector<std::string>>();
        py::object plan  = globals["_plan"](argv);
        kind             = plan.is_none() ? std::string("none") : plan.cast<py::tuple>()[0].cast<std::string>();
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

} // namespace Slic3r::plugin_ipc

PYBIND11_EMBEDDED_MODULE(_edge_open, m)
{
    m.doc() = "EdgeSlicer open shim (plugin helper only)";
    m.def("open_url", &Slic3r::plugin_ipc::open_url, py::arg("url"));
    m.def("open_path", &Slic3r::plugin_ipc::open_path, py::arg("path"));
    m.def("reveal_path", &Slic3r::plugin_ipc::reveal_path, py::arg("path"));
    m.def("import_files", &Slic3r::plugin_ipc::import_files, py::arg("paths"));
}
