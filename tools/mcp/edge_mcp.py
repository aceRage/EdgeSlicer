#!/usr/bin/env python3
"""Start an EdgeSlicer test copy for an agent and talk to its MCP endpoint.

MCP port phase 2 (OrcaSlicer #17819; tests/design_orca_mcp_port.md, sections 4.2, 6 and 11).

What it does, and never more than this:

* starts ``EdgeSlicer.exe --mcp --datadir <scratch>`` on a private Win32 desktop that is never shown, so no window
  of the copy reaches the visible desktop, takes the focus or sees a mouse or a key;
* puts the copy in a job object that ends with this script, so nothing it started outlives the run;
* refuses a data folder inside ``%APPDATA%`` or the portable ``data_dir`` next to the executable (the app refuses
  the same on its side, before it reads anything);
* reads the endpoint's port and token from ``<datadir>/mcp/server.json`` and calls tools over HTTP on 127.0.0.1;
* pictures the copy's windows with PrintWindow; answers a dialog with the copy's ``dialog_answer`` command (or, with
  ``--close-dialogs-by-message``, by posting WM_CLOSE to a window of its own job);
* at the end asks the copy to quit with its ``app_quit`` command, then by WM_CLOSE to its main window, and only if
  it has not ended in time ends the job object: only the process tree started here (decision D17);
* reads, and only reads, which window the visible desktop has in front and where its pointer is, to show that a
  command of the copy changed neither (``--check inspect``).

It never looks up a process by name and never touches a process it did not start.

The launcher is Windows only. The client (``McpClient``) is plain HTTP and works anywhere.

    python edge_mcp.py run --exe C:/Dev/EdgeSlicerTest/<name>/EdgeSlicer.exe --datadir C:/Dev/EdgeSlicerTest/<name>_dd \\
        --out <folder> [--check outbound] [--check dialog --dialog-post "/api/...|form body"] [--shot]
"""

import argparse
import re
import ctypes
import json
import os
import struct
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from pathlib import Path

IS_WINDOWS = sys.platform == "win32"


# ---- data folder guard ------------------------------------------------------------------------

def _key(path):
    return os.path.normcase(os.path.realpath(str(path))).rstrip("\\/")


def _inside(path, root):
    p, r = _key(path), _key(root)
    return p == r or p.startswith(r + os.sep)


def protected_roots(exe):
    """The folders that hold real profiles: the per-user application data folder and the portable data_dir."""
    roots = [Path(exe).resolve().parent / "data_dir"]
    if IS_WINDOWS and os.environ.get("APPDATA"):
        roots.append(Path(os.environ["APPDATA"]))
    elif sys.platform == "darwin":
        roots.append(Path.home() / "Library" / "Application Support")
    else:
        roots.append(Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config"))
    return roots


def check_datadir(datadir, exe):
    """Raises ValueError unless `datadir` is an absolute scratch folder outside every protected root."""
    datadir = Path(datadir)
    if not datadir.is_absolute():
        raise ValueError("--datadir must be absolute")
    for root in protected_roots(exe):
        if _inside(datadir, root):
            raise ValueError("refusing --datadir %s: it is inside %s, which holds real profiles" % (datadir, root))
    return datadir


# ---- MCP client -------------------------------------------------------------------------------

class McpError(RuntimeError):
    pass


class McpClient:
    """JSON-RPC over HTTP POST to the endpoint of one test copy."""

    def __init__(self, url, token, timeout=70):
        if not url.startswith("http://127.0.0.1:"):
            raise ValueError("the MCP endpoint is on 127.0.0.1 only")
        self.url, self.token, self.timeout = url, token, timeout
        self.version = None
        self._id = 0
        self._lock = threading.Lock()

    @classmethod
    def from_datadir(cls, datadir, **kw):
        info = json.loads((Path(datadir) / "mcp" / "server.json").read_text(encoding="utf-8"))
        return cls(info["url"], info["token"], **kw)

    def post(self, method, params=None):
        with self._lock:
            self._id += 1
            ident = self._id
        body = {"jsonrpc": "2.0", "id": ident, "method": method, "params": params if params is not None else {}}
        headers = {"Content-Type": "application/json", "Accept": "application/json", "Authorization": "Bearer " + self.token}
        if self.version:
            headers["MCP-Protocol-Version"] = self.version
        request = urllib.request.Request(self.url, data=json.dumps(body).encode("utf-8"), headers=headers, method="POST")
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as reply:
                text = reply.read().decode("utf-8")
        except urllib.error.HTTPError as err:
            raise McpError("HTTP %d: %s" % (err.code, err.read().decode("utf-8", "replace")[:500]))
        message = json.loads(text)
        if "error" in message:
            raise McpError(json.dumps(message["error"]))
        return message.get("result")

    def initialize(self, version="2025-06-18"):
        result = self.post("initialize", {"protocolVersion": version, "capabilities": {},
                                          "clientInfo": {"name": "edge_mcp.py", "version": "1"}})
        self.version = result.get("protocolVersion", version)
        return result

    def tools(self):
        return self.post("tools/list").get("tools", [])

    def call(self, name, arguments=None):
        """A tool's reply as a value; raises McpError when the tool reports an error."""
        result = self.post("tools/call", {"name": name, "arguments": arguments or {}})
        text = "\n".join(block.get("text", "") for block in result.get("content", []) if block.get("type") == "text")
        if result.get("isError"):
            raise McpError(text)
        try:
            return json.loads(text)
        except ValueError:
            return text


# ---- Win32 ------------------------------------------------------------------------------------

if IS_WINDOWS:
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
    iphlpapi = ctypes.WinDLL("iphlpapi", use_last_error=True)

    HANDLE = wintypes.HANDLE
    ENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    class STARTUPINFOW(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR), ("lpDesktop", wintypes.LPWSTR),
                    ("lpTitle", wintypes.LPWSTR), ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD),
                    ("dwXSize", wintypes.DWORD), ("dwYSize", wintypes.DWORD), ("dwXCountChars", wintypes.DWORD),
                    ("dwYCountChars", wintypes.DWORD), ("dwFillAttribute", wintypes.DWORD), ("dwFlags", wintypes.DWORD),
                    ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD), ("lpReserved2", ctypes.c_void_p),
                    ("hStdInput", HANDLE), ("hStdOutput", HANDLE), ("hStdError", HANDLE)]

    class PROCESS_INFORMATION(ctypes.Structure):
        _fields_ = [("hProcess", HANDLE), ("hThread", HANDLE), ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD)]

    class JOBOBJECT_BASIC_LIMIT_INFORMATION(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD), ("SchedulingClass", wintypes.DWORD)]

    class IO_COUNTERS(ctypes.Structure):
        _fields_ = [(name, ctypes.c_uint64) for name in ("a", "b", "c", "d", "e", "f")]

    class JOBOBJECT_EXTENDED_LIMIT_INFORMATION(ctypes.Structure):
        _fields_ = [("BasicLimitInformation", JOBOBJECT_BASIC_LIMIT_INFORMATION), ("IoInfo", IO_COUNTERS),
                    ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                    ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
                    ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
                    ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG), ("biYPelsPerMeter", wintypes.LONG),
                    ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD)]

    def _proto(dll, name, restype, *argtypes):
        fn = getattr(dll, name)
        fn.restype, fn.argtypes = restype, list(argtypes)
        return fn

    CreateDesktopW = _proto(user32, "CreateDesktopW", HANDLE, wintypes.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p,
                            wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p)
    CloseDesktop = _proto(user32, "CloseDesktop", wintypes.BOOL, HANDLE)
    SetThreadDesktop = _proto(user32, "SetThreadDesktop", wintypes.BOOL, HANDLE)
    EnumDesktopWindows = _proto(user32, "EnumDesktopWindows", wintypes.BOOL, HANDLE, ENUMPROC, wintypes.LPARAM)
    GetWindowTextW = _proto(user32, "GetWindowTextW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    GetClassNameW = _proto(user32, "GetClassNameW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    IsWindowVisible = _proto(user32, "IsWindowVisible", wintypes.BOOL, wintypes.HWND)
    GetWindowRect = _proto(user32, "GetWindowRect", wintypes.BOOL, wintypes.HWND, ctypes.POINTER(wintypes.RECT))
    GetWindowThreadProcessId = _proto(user32, "GetWindowThreadProcessId", wintypes.DWORD, wintypes.HWND,
                                      ctypes.POINTER(wintypes.DWORD))
    PrintWindow = _proto(user32, "PrintWindow", wintypes.BOOL, wintypes.HWND, HANDLE, wintypes.UINT)
    GetWindowDC = _proto(user32, "GetWindowDC", HANDLE, wintypes.HWND)
    ReleaseDC = _proto(user32, "ReleaseDC", ctypes.c_int, wintypes.HWND, HANDLE)
    GetForegroundWindow = _proto(user32, "GetForegroundWindow", wintypes.HWND)
    GetCursorPos = _proto(user32, "GetCursorPos", wintypes.BOOL, ctypes.POINTER(wintypes.POINT))
    PostMessageW = _proto(user32, "PostMessageW", wintypes.BOOL, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
    CreateCompatibleDC = _proto(gdi32, "CreateCompatibleDC", HANDLE, HANDLE)
    CreateCompatibleBitmap = _proto(gdi32, "CreateCompatibleBitmap", HANDLE, HANDLE, ctypes.c_int, ctypes.c_int)
    SelectObject = _proto(gdi32, "SelectObject", HANDLE, HANDLE, HANDLE)
    DeleteObject = _proto(gdi32, "DeleteObject", wintypes.BOOL, HANDLE)
    DeleteDC = _proto(gdi32, "DeleteDC", wintypes.BOOL, HANDLE)
    GetDIBits = _proto(gdi32, "GetDIBits", ctypes.c_int, HANDLE, HANDLE, wintypes.UINT, wintypes.UINT, ctypes.c_void_p,
                       ctypes.POINTER(BITMAPINFOHEADER), wintypes.UINT)
    CreateProcessW = _proto(kernel32, "CreateProcessW", wintypes.BOOL, wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p,
                            ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD, ctypes.c_void_p, wintypes.LPCWSTR,
                            ctypes.POINTER(STARTUPINFOW), ctypes.POINTER(PROCESS_INFORMATION))
    CloseHandle = _proto(kernel32, "CloseHandle", wintypes.BOOL, HANDLE)
    ResumeThread = _proto(kernel32, "ResumeThread", wintypes.DWORD, HANDLE)
    WaitForSingleObject = _proto(kernel32, "WaitForSingleObject", wintypes.DWORD, HANDLE, wintypes.DWORD)
    GetExitCodeProcess = _proto(kernel32, "GetExitCodeProcess", wintypes.BOOL, HANDLE, ctypes.POINTER(wintypes.DWORD))
    TerminateProcess = _proto(kernel32, "TerminateProcess", wintypes.BOOL, HANDLE, wintypes.UINT)
    CreateJobObjectW = _proto(kernel32, "CreateJobObjectW", HANDLE, ctypes.c_void_p, wintypes.LPCWSTR)
    AssignProcessToJobObject = _proto(kernel32, "AssignProcessToJobObject", wintypes.BOOL, HANDLE, HANDLE)
    TerminateJobObject = _proto(kernel32, "TerminateJobObject", wintypes.BOOL, HANDLE, wintypes.UINT)
    SetInformationJobObject = _proto(kernel32, "SetInformationJobObject", wintypes.BOOL, HANDLE, ctypes.c_int,
                                     ctypes.c_void_p, wintypes.DWORD)
    QueryInformationJobObject = _proto(kernel32, "QueryInformationJobObject", wintypes.BOOL, HANDLE, ctypes.c_int,
                                       ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD))
    GetExtendedTcpTable = _proto(iphlpapi, "GetExtendedTcpTable", wintypes.DWORD, ctypes.c_void_p,
                                 ctypes.POINTER(wintypes.DWORD), wintypes.BOOL, wintypes.ULONG, ctypes.c_int, wintypes.ULONG)

    CREATE_SUSPENDED = 0x4
    CREATE_UNICODE_ENVIRONMENT = 0x400
    GENERIC_ALL = 0x10000000
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000
    WM_CLOSE = 0x0010
    PW_RENDERFULLCONTENT = 2


def write_png(path, bgra, width, height):
    rows = bytearray()
    stride = width * 4
    for y in range(height):
        row = bgra[y * stride:(y + 1) * stride]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b"\x00" + rgb

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    with open(path, "wb") as out:
        out.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                  chunk(b"IDAT", zlib.compress(bytes(rows), 1)) + chunk(b"IEND", b""))


def image_name(pid):
    """File name of a process's executable, or "" when it has gone or cannot be opened."""
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                    ctypes.POINTER(wintypes.DWORD)]
    handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return ""
    try:
        buffer, size = ctypes.create_unicode_buffer(1024), wintypes.DWORD(1024)
        if not kernel32.QueryFullProcessImageNameW(handle, 0, buffer, ctypes.byref(size)):
            return ""
        return os.path.basename(buffer.value)
    finally:
        kernel32.CloseHandle(handle)


def loopback(address):
    return address.startswith("127.") or address in ("::1", "0.0.0.0", "::")


class TestCopy:
    """One EdgeSlicer test copy on a private desktop, in a job object of its own. Windows only."""

    def __init__(self, exe, datadir, args=(), port=0, log=print):
        if not IS_WINDOWS:
            raise RuntimeError("the launcher is Windows only; on other systems start the copy yourself and use McpClient")
        self.exe = Path(exe).resolve()
        self.datadir = check_datadir(datadir, self.exe)
        self.args, self.port, self.log = list(args), port, log
        self.desktop = self.job = self.process = None
        self.pid = 0
        self.ended_by_job = False
        self.ended_by = ""
        self._tasks, self._wake, self._worker = [], threading.Condition(), None
        self._remote, self._images, self._sampling = {}, {}, False

    # -- start --------------------------------------------------------------------------------

    def start(self):
        self.datadir.mkdir(parents=True, exist_ok=True)
        stale = self.datadir / "mcp" / "server.json"
        if stale.exists():
            stale.unlink()
        name = "EdgeAgent%d" % os.getpid()
        self.desktop = CreateDesktopW(name, None, None, 0, GENERIC_ALL, None)
        if not self.desktop:
            raise ctypes.WinError(ctypes.get_last_error())
        self.job = CreateJobObjectW(None, None)
        limits = JOBOBJECT_EXTENDED_LIMIT_INFORMATION()
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not self.job or not SetInformationJobObject(self.job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
            raise ctypes.WinError(ctypes.get_last_error())

        command = ['"%s"' % self.exe, "--mcp", "--datadir", '"%s"' % self.datadir, "--no-hub"]
        if self.port:
            command += ["--mcp-port", str(self.port)]
        command += ['"%s"' % a if " " in a else a for a in self.args]
        env = dict(os.environ)
        env["EDGESLICER_NO_HUB"] = "1"
        # WebView2's own background traffic (component updates, telemetry) is outside the app's reach; these are
        # the browser's documented switches for it.
        env["WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS"] = ("--disable-background-networking --disable-component-update "
                                                        "--disable-sync --disable-domain-reliability --no-first-run "
                                                        "--disable-features=msSmartScreenProtection")
        block = "".join("%s=%s\0" % item for item in sorted(env.items())) + "\0"
        startup = STARTUPINFOW()
        startup.cb = ctypes.sizeof(startup)
        startup.lpDesktop = "WinSta0\\" + name
        info = PROCESS_INFORMATION()
        buffer = ctypes.create_unicode_buffer(" ".join(command))
        # Suspended: the process joins the job before it can start a child.
        if not CreateProcessW(str(self.exe), buffer, None, None, False, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                              ctypes.create_unicode_buffer(block), str(self.exe.parent), ctypes.byref(startup),
                              ctypes.byref(info)):
            raise ctypes.WinError(ctypes.get_last_error())
        self.process, self.pid = info.hProcess, info.dwProcessId
        if not AssignProcessToJobObject(self.job, self.process):
            error = ctypes.get_last_error()
            TerminateProcess(self.process, 1)
            raise ctypes.WinError(error)
        ResumeThread(info.hThread)
        CloseHandle(info.hThread)
        self._worker = threading.Thread(target=self._desktop_thread, daemon=True)
        self._worker.start()
        self.log("started pid %d on desktop %s (never shown), job object owns its tree" % (self.pid, name))
        return self

    def exited(self):
        return self.process is None or WaitForSingleObject(self.process, 0) == 0

    def exit_code(self):
        code = wintypes.DWORD(0)
        GetExitCodeProcess(self.process, ctypes.byref(code))
        return code.value

    def job_pids(self):
        size = 4096
        buffer = (wintypes.DWORD * (2 + size * 2))()
        if not QueryInformationJobObject(self.job, 3, buffer, ctypes.sizeof(buffer), None):
            return [self.pid]
        raw = bytes(buffer)
        count = struct.unpack_from("<I", raw, 4)[0]
        width = ctypes.sizeof(ctypes.c_size_t)
        return [struct.unpack_from("<Q" if width == 8 else "<I", raw, 8 + i * width)[0] for i in range(count)]

    def wait_server(self, timeout=180):
        """The endpoint's client once <datadir>/mcp/server.json names this copy's pid. Bounded."""
        path, deadline = self.datadir / "mcp" / "server.json", time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.exited():
                raise RuntimeError("the copy ended during start, exit code %d" % self.exit_code())
            try:
                info = json.loads(path.read_text(encoding="utf-8"))
                if info.get("pid") == self.pid:
                    client = McpClient(info["url"], info["token"])
                    client.initialize()
                    return client
            except (OSError, ValueError, KeyError):
                pass
            time.sleep(1)
        raise TimeoutError("no MCP endpoint after %d s" % timeout)

    def instance_api(self, timeout=60):
        """http://127.0.0.1:<port> of the copy's own instance API, from <datadir>/hub/instances/<pid>.json."""
        path, deadline = self.datadir / "hub" / "instances" / ("%d.json" % self.pid), time.monotonic() + timeout
        while time.monotonic() < deadline and not self.exited():
            try:
                port = json.loads(path.read_text(encoding="utf-8")).get("port", 0)
                if port:
                    return "http://127.0.0.1:%d" % port
            except (OSError, ValueError):
                pass
            time.sleep(1)
        return None

    # -- the private desktop: every window call runs on one thread attached to it -------------

    def _desktop_thread(self):
        if not SetThreadDesktop(self.desktop):
            self.log("SetThreadDesktop failed %d" % ctypes.get_last_error())
        while True:
            with self._wake:
                while not self._tasks:
                    self._wake.wait()
                task = self._tasks.pop(0)
            if task is None:
                return
            fn, box, done = task
            try:
                box.append(fn())
            except Exception as err:  # reported to the caller
                box.append(err)
            done.set()

    def _on_desktop(self, fn, timeout=30):
        box, done = [], threading.Event()
        with self._wake:
            self._tasks.append((fn, box, done))
            self._wake.notify()
        if not done.wait(timeout):
            raise TimeoutError("the desktop thread did not answer")
        if isinstance(box[0], Exception):
            raise box[0]
        return box[0]

    def windows(self, visible_only=True):
        """The copy's top-level windows: [{hwnd, pid, title, class, rect, visible}], this job's processes only."""
        def collect():
            found, pids = [], set(self.job_pids())

            def each(hwnd, _):
                pid = wintypes.DWORD(0)
                GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                if pid.value not in pids:
                    return True
                visible = bool(IsWindowVisible(hwnd))
                if visible_only and not visible:
                    return True
                title, cls, rect = ctypes.create_unicode_buffer(256), ctypes.create_unicode_buffer(256), wintypes.RECT()
                GetWindowTextW(hwnd, title, 256)
                GetClassNameW(hwnd, cls, 256)
                GetWindowRect(hwnd, ctypes.byref(rect))
                found.append({"hwnd": int(hwnd), "pid": pid.value, "title": title.value, "class": cls.value,
                              "rect": [rect.left, rect.top, rect.right, rect.bottom], "visible": visible})
                return True

            EnumDesktopWindows(self.desktop, ENUMPROC(each), 0)
            return found
        return self._on_desktop(collect)

    def screenshot(self, hwnd, path):
        """Pictures one of the copy's windows with PrintWindow (nothing is shown anywhere). Returns (w, h)."""
        self._own(hwnd)

        def shoot():
            rect = wintypes.RECT()
            GetWindowRect(hwnd, ctypes.byref(rect))
            width, height = rect.right - rect.left, rect.bottom - rect.top
            if width <= 0 or height <= 0:
                raise RuntimeError("the window has no size")
            window_dc = GetWindowDC(hwnd)
            memory_dc = CreateCompatibleDC(window_dc)
            bitmap = CreateCompatibleBitmap(window_dc, width, height)
            old = SelectObject(memory_dc, bitmap)
            PrintWindow(hwnd, memory_dc, PW_RENDERFULLCONTENT)
            SelectObject(memory_dc, old)
            header = BITMAPINFOHEADER(ctypes.sizeof(BITMAPINFOHEADER), width, -height, 1, 32, 0, 0, 0, 0, 0, 0)
            bits = ctypes.create_string_buffer(width * height * 4)
            GetDIBits(memory_dc, bitmap, 0, height, bits, ctypes.byref(header), 0)
            DeleteObject(bitmap)
            DeleteDC(memory_dc)
            ReleaseDC(hwnd, window_dc)
            write_png(path, bits.raw, width, height)
            return width, height
        return self._on_desktop(shoot)

    def _own(self, hwnd):
        if int(hwnd) not in {w["hwnd"] for w in self.windows(visible_only=False)}:
            raise PermissionError("window 0x%X does not belong to the copy this launcher started" % int(hwnd))

    def close_window(self, hwnd):
        """Posts WM_CLOSE to one window of the copy, as a click on its close box would. Never another process's."""
        self._own(hwnd)
        return self._on_desktop(lambda: bool(PostMessageW(hwnd, WM_CLOSE, 0, 0)))

    # -- outbound connections -----------------------------------------------------------------

    def tcp_remote(self):
        """{(pid, remote address, remote port)} of this job's TCP connections to another computer, now."""
        pids, found = set(self.job_pids()), set()
        for family in (2, 23):
            size = wintypes.DWORD(0)
            GetExtendedTcpTable(None, ctypes.byref(size), False, family, 5, 0)
            buffer = ctypes.create_string_buffer(size.value + 4096)
            size = wintypes.DWORD(len(buffer))
            if GetExtendedTcpTable(buffer, ctypes.byref(size), False, family, 5, 0) != 0:
                continue
            raw, count = buffer.raw, struct.unpack_from("<I", buffer.raw, 0)[0]
            for i in range(count):
                if family == 2:  # MIB_TCPROW_OWNER_PID: state, local addr, local port, remote addr, remote port, pid
                    state, _, _, remote, rport, pid = struct.unpack_from("<I4sI4sII", raw, 4 + i * 24)
                    address = ".".join(str(b) for b in remote)
                else:  # MIB_TCP6ROW_OWNER_PID: local addr, scope, port, remote addr, scope, port, state, pid
                    _, _, _, remote, _, rport, state, pid = struct.unpack_from("<16sII16sIIII", raw, 4 + i * 56)
                    address = "::1" if remote == b"\0" * 15 + b"\x01" else ":".join("%02x%02x" % (remote[j], remote[j + 1]) for j in range(0, 16, 2))
                if pid in pids and state != 2 and not loopback(address) and remote.strip(b"\0"):
                    found.add((pid, address, ((rport & 0xFF) << 8) | ((rport >> 8) & 0xFF)))
        return found

    def sample_outbound(self, interval=0.25):
        """Samples tcp_remote() on a thread until stop(); a connection shorter than the interval can be missed."""
        self._sampling = True

        def loop():
            while self._sampling and not self.exited():
                for item in self.tcp_remote():
                    self._remote.setdefault(item, time.strftime("%H:%M:%S"))
                    if item[0] not in self._images:
                        self._images[item[0]] = image_name(item[0])
                time.sleep(interval)
        threading.Thread(target=loop, daemon=True).start()

    def outbound_seen(self):
        return [{"pid": pid, "main": pid == self.pid, "image": self._images.get(pid, ""), "address": address,
                 "port": port, "first_seen": at}
                for (pid, address, port), at in sorted(self._remote.items())]

    # -- end ----------------------------------------------------------------------------------

    def visible_desktop(self):
        """Read only: the visible desktop's foreground window, whether it is a window of the copy, and the pointer."""
        hwnd = GetForegroundWindow()
        pid = wintypes.DWORD(0)
        if hwnd:
            GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        point = wintypes.POINT()
        GetCursorPos(ctypes.byref(point))
        mine = {w["hwnd"] for w in self.windows(visible_only=False)}
        return {"foreground": int(hwnd or 0), "foreground_is_copy": bool(pid.value == self.pid or (hwnd or 0) in mine),
                "pointer": [point.x, point.y]}

    def stop(self, timeout=30, client=None):
        """Asks the copy to quit (app_quit, then WM_CLOSE to its main window); ends the job object if it has not
        ended in `timeout` s (D17)."""
        self._sampling = False
        if self.process is None:
            return None
        self.ended_by = "itself" if self.exited() else ""
        if not self.exited() and client is not None:
            try:
                try:
                    reply = client.call("app_quit")
                except McpError as err:
                    if "unsaved_changes" not in str(err) and "discard" not in str(err):
                        raise
                    self.log("app_quit: unsaved changes in the scratch copy, dropping them")
                    reply = client.call("app_quit", {"discard": True})
                self.log("app_quit: %s" % json.dumps(reply))
                if WaitForSingleObject(self.process, 20000) == 0:
                    self.ended_by = "app_quit"
                else:
                    self.log("still running 20 s after app_quit")
            except Exception as err:
                self.log("app_quit: %s" % str(err)[:300])
        if not self.exited():
            try:
                for window in self.windows():
                    if window["pid"] == self.pid:
                        self.close_window(window["hwnd"])
            except Exception as err:
                self.log("closing the windows: %s" % err)
            if WaitForSingleObject(self.process, int(timeout * 1000)) != 0:
                self.log("still running %d s after WM_CLOSE: ending the job object (only the tree started here)" % timeout)
                self.ended_by_job = True
                self.ended_by = "job object"
                TerminateJobObject(self.job, 1)
                WaitForSingleObject(self.process, 10000)
            else:
                self.ended_by = "WM_CLOSE"
        code = self.exit_code()
        TerminateJobObject(self.job, 1)  # helpers (WebView2) that outlived the main process
        with self._wake:
            self._tasks.append(None)
            self._wake.notify()
        if self._worker is not None:
            self._worker.join(5)
        CloseHandle(self.process)
        CloseHandle(self.job)
        CloseDesktop(self.desktop)
        self.process = self.job = self.desktop = None
        self.log("ended, exit code %d%s" % (code, " (by the job object)" if self.ended_by_job else ""))
        return code

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.stop()


# ---- checks -----------------------------------------------------------------------------------

def check_dialog(copy, client, post, report, args_answer=True):
    """A dialog opened by an instance-API request in flight: the endpoint still answers, lists it, and the copy
    goes on once the dialog is closed (tests/design_orca_mcp_port.md, section 11.3)."""
    base = copy.instance_api()
    if base is None:
        report["dialog"] = {"ok": False, "why": "no instance API"}
        return False
    route, _, form = post.partition("|")
    result = {}

    def send():
        request = urllib.request.Request(base + route, data=form.encode("utf-8"), method="POST",
                                         headers={"Content-Type": "application/x-www-form-urlencoded"})
        started = time.monotonic()
        try:
            with urllib.request.urlopen(request, timeout=120) as reply:
                result.update(status=reply.status, body=reply.read().decode("utf-8", "replace")[:300])
        except urllib.error.HTTPError as err:
            result.update(status=err.code, body=err.read().decode("utf-8", "replace")[:300])
        except Exception as err:
            result.update(error=repr(err))
        result["seconds"] = round(time.monotonic() - started, 1)

    before = client.call("app_state")["dialogs"]
    thread = threading.Thread(target=send, daemon=True)
    thread.start()
    opened = client.call("app_wait", {"for": "dialog", "timeout_s": 30})
    during = client.call("app_state")
    in_flight = thread.is_alive()
    # Phase 3: the dialog is readable (its text and buttons, or `native` for one the system draws), and app_quit
    # refuses while it is open.
    read = {}
    try:
        tree = client.call("widget_list", {"target": "dialog"})
        listed = [w for w in client.call("window_list")["windows"] if w.get("modal")]
        read = {"nodes": tree.get("nodes"), "tree": tree.get("tree", "")[:2000], "windows": listed}
        try:
            client.call("app_quit")
            read["quit_refused"] = False
        except McpError as err:
            read["quit_refused"] = "dialog" in str(err).lower()
            read["quit_error"] = str(err)[:200]
        # Phase 3c: behind the dialog neither a menu item nor a main-window button takes a click.
        if any(t.get("name") == "widget_click" for t in client.tools()):
            behind = {}
            for name, query, text in (("menu_item", "menu_item", "Import 3MF/STL"), ("main_button", "button", '"Prepare"')):
                ref, line = _ref_of(client, query, text)
                if ref is None:
                    behind[name] = "not listed"
                    continue
                try:
                    client.call("widget_click", {"ref": ref})
                    behind[name] = False
                except McpError as err:
                    behind[name] = "dialog_open" in str(err)
            read["click_behind_dialog_refused"] = behind
    except Exception as err:
        read = {"error": repr(err)[:300]}
    read_ok = bool(read.get("nodes")) and bool(read.get("windows")) and read.get("quit_refused") is True
    read_ok = read_ok and all(v is True for v in read.get("click_behind_dialog_refused", {}).values())
    closed = []
    answered = []
    if args_answer:
        # Phase 3b: each dialog is answered by dialog_answer, innermost first: its own OK, else cancel (which ends
        # a dialog that has no such button). Nothing is posted to a window.
        for _ in range(8):
            dialogs = client.call("app_state")["dialogs"]
            if not dialogs:
                break
            top = dialogs[-1]
            labels = [b["label"].lower() for b in top.get("buttons", []) if b.get("enabled")]
            button = "ok" if "ok" in labels else "cancel"
            try:
                reply = client.call("dialog_answer", {"button": button, "dialog": top["id"]})
                answered.append({"title": top["title"], "button": button, "buttons": top.get("buttons"),
                                 "reply": {k: reply.get(k) for k in ("queued", "label", "ends_without_button")}})
            except McpError as err:
                answered.append({"title": top["title"], "button": button, "error": str(err)[:200]})
                break
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and any(d["id"] == top["id"] for d in client.call("app_state")["dialogs"]):
                time.sleep(0.1)
        closed = [a["title"] for a in answered if "error" not in a]
        # A wrong button name and a stale dialog id are refused.
        try:
            client.call("dialog_answer", {"button": "ok"})
            read["answer_without_dialog_refused"] = False
        except McpError as err:
            read["answer_without_dialog_refused"] = "no_dialog" in str(err)
        read_ok = read_ok and read["answer_without_dialog_refused"] is True
    else:
        titles = {d["title"] for d in during["dialogs"]}
        for window in copy.windows():
            if window["pid"] == copy.pid and window["title"] in titles:
                copy.close_window(window["hwnd"])
                closed.append(window["title"])
    gone = client.call("app_wait", {"for": "no_dialog", "timeout_s": 30})
    thread.join(60)
    after = client.call("app_state")["dialogs"]
    ok = (not before and opened.get("satisfied") and len(during["dialogs"]) >= 1 and in_flight and closed and
          gone.get("satisfied") and not thread.is_alive() and not after and read_ok)
    report["dialog"] = {"ok": bool(ok), "read_while_open": read, "request": route, "dialogs_before": before, "dialogs_during": during["dialogs"],
                        "request_in_flight_while_listed": in_flight,
                        "closed_by": "dialog_answer" if args_answer else "WM_CLOSE", "closed": closed, "answered": answered,
                        "dialogs_after": after, "request_result": result}
    return bool(ok)


def check_inspect(copy, client, report):
    """widget_list and window_list read the copy and change nothing: app_state is the same before and after, the
    main menus are listed, and the visible desktop's foreground window is not the copy's."""
    desk_before = copy.visible_desktop()
    before = client.call("app_state")
    tree = client.call("widget_list", {"target": "main", "max_nodes": 2000})
    menu_items = client.call("widget_list", {"target": "main", "query": "menu_item", "max_nodes": 2000})
    buttons = client.call("widget_list", {"target": "main", "query": "button", "menus": False})
    windows = client.call("window_list")["windows"]
    after = client.call("app_state")
    desk_after = copy.visible_desktop()
    try:
        client.call("widget_list", {"target": "nonsense"})
        bad_target_refused = False
    except McpError:
        bad_target_refused = True
    try:
        client.call("widget_list", {"target": "dialog"})
        no_dialog_refused = False
    except McpError:
        no_dialog_refused = True
    # Counters that tick on their own (refusals of background work) are not the inspector's doing.
    volatile = {"agent_test_mode", "jobs"}
    changed = sorted(key for key in set(before) | set(after) if before.get(key) != after.get(key))
    text = tree.get("tree", "")
    result = {"nodes": tree.get("nodes"), "omitted": tree.get("omitted", 0), "menu_items": menu_items.get("nodes"),
              "buttons": buttons.get("nodes"), "windows": windows, "app_state_changed_keys": changed,
              "bad_target_refused": bad_target_refused, "dialog_target_without_dialog_refused": no_dialog_refused,
              "visible_desktop_before": desk_before, "visible_desktop_after": desk_after,
              "has_preferences_menu_item": "Preferences" in menu_items.get("tree", ""),
              "has_canvas": "] canvas" in text, "fields_with_withheld_value": text.count("value withheld")}
    ok = (result["nodes"] and result["nodes"] > 20 and result["menu_items"] and result["menu_items"] > 20 and
          result["has_preferences_menu_item"] and result["buttons"] and windows and windows[0].get("kind") == "main" and
          not [key for key in changed if key not in volatile] and bad_target_refused and no_dialog_refused and
          not desk_before["foreground_is_copy"] and not desk_after["foreground_is_copy"])
    result["ok"] = bool(ok)
    report["inspect"] = result
    report["widget_tree"] = text
    report["menu_tree"] = menu_items.get("tree", "")
    return bool(ok)


def _ref_of(client, query, text, target="all"):
    """The ref of the first element widget_list {query} lists whose line holds `text`, with that line."""
    tree = client.call("widget_list", {"query": query, "max_nodes": 2000, "target": target}).get("tree", "")
    for line in tree.splitlines():
        if text.lower() in line.lower():
            found = re.search(r"[[]([a-z][0-9]+)[]]", line)
            if found:
                return found.group(1), line.strip()
    return None, ""


def check_click(copy, client, report):
    """widget_click acts inside the app, and what it leads to stays cut: File > Import asks for a file picker, which
    is cancelled as it opens (one refusal more, no dialog left), a disabled element and a stale ref are refused, and
    the visible desktop's foreground window is not the copy's."""
    before = client.call("app_state")
    desk_before = copy.visible_desktop()
    ref, line = _ref_of(client, "menu_item", "Import 3MF/STL")
    result = {"import_item": line}
    if ref is None:
        report["click"] = dict(result, ok=False, why="no File > Import item listed")
        return False
    result["click_reply"] = client.call("widget_click", {"ref": ref})
    time.sleep(2)
    after = client.call("app_state")
    result["dialogs_after"] = after["dialogs"]
    result["refused_before"] = before["agent_test_mode"]["refused"]
    result["refused_after"] = after["agent_test_mode"]["refused"]
    result["picker_log"] = [l for l in client.call("app_log", {"lines": 200, "level": "warning"})["lines"] if "picker" in l][-2:]
    refusals = {}
    for name, arguments in (("stale_ref", {"ref": "w99999999"}), ("no_ref", {"ref": ""})):
        try:
            client.call("widget_click", arguments)
            refusals[name] = False
        except McpError:
            refusals[name] = True
    # A text field is not clicked, and nothing types into it.
    field, _ = _ref_of(client, "text", "] text", "main")
    if field is not None:
        try:
            client.call("widget_click", {"ref": field})
            refusals["text_field"] = False
        except McpError as err:
            refusals["text_field"] = "unsupported" in str(err)
    result["refusals"] = refusals
    result["visible_desktop_before"] = desk_before
    result["visible_desktop_after"] = copy.visible_desktop()
    ok = (result["click_reply"].get("queued") and not after["dialogs"] and
          result["refused_after"] == result["refused_before"] + 1 and all(refusals.values()) and
          not result["visible_desktop_after"]["foreground_is_copy"])
    result["ok"] = bool(ok)
    report["click"] = result
    return bool(ok)


SEND_PRESET = "MCP test J1"
# TEST-NET-1 (RFC 5737): an address reserved for documentation, never a real device. The cut must refuse it before
# any connection is tried, so nothing is sent there either way.
SEND_HOST = "192.0.2.1"


def seed_send_preset(datadir):
    """Writes a test printer preset into a scratch data folder that has been started once: a Snapmaker J1 (a printer
    that takes the plain print-host queue, not the U1's web page) whose host is SEND_HOST. Only files under datadir."""
    conf = os.path.join(datadir, "EdgeSlicer.conf")
    if not os.path.isfile(conf):
        raise SystemExit("--seed-send-preset needs a scratch data folder the copy has started in once: no " + conf)
    raw = open(conf, encoding="utf-8").read()
    data = json.loads(raw[: raw.rfind("}") + 1])  # a checksum comment may follow the object
    models = data.setdefault("models", [])
    if not any(m.get("model") == "Snapmaker J1" for m in models):
        models.append({"model": "Snapmaker J1", "nozzle_diameter": "0.4", "vendor": "Snapmaker"})
    data.setdefault("app", {})["use_new_connect"] = "false"
    with open(conf, "w", encoding="utf-8", newline="\n") as out:
        out.write(json.dumps(data, indent=4))
    folder = os.path.join(datadir, "user", "default", "machine")
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, SEND_PRESET + ".json"), "w", encoding="utf-8") as out:
        json.dump({"from": "User", "inherits": "Snapmaker J1 (0.4 nozzle)", "name": SEND_PRESET, "print_host": SEND_HOST,
                   "printer_settings_id": SEND_PRESET, "version": "2.4.9.10"}, out, indent=4)
    with open(os.path.join(folder, SEND_PRESET + ".info"), "w", encoding="utf-8") as out:
        out.write("sync_info = \nuser_id = \nsetting_id = \nbase_id = \nupdated_time = 0\n")


def check_sendpath(copy, client, report):
    """Drives a real send path through the UI and shows the block holds. Needs a model given with --arg and the
    preset of --seed-send-preset. Steps, all inside the app: select the test printer (instance API), click Slice
    plate, click Print, read the "Send G-code to printer host" dialog, press Upload. Passes when the upload was
    refused by agent test mode (its log line, the refused counter), the main process made no outbound connection,
    and every dialog could be answered so the copy ends by app_quit."""
    base = copy.instance_api()
    steps = []
    result = {"steps": steps, "host": SEND_HOST}
    report["sendpath"] = result

    def api(method, path):
        request = urllib.request.Request(base + path, data=b"" if method == "POST" else None, method=method)
        with urllib.request.urlopen(request, timeout=60) as reply:
            return json.loads(reply.read().decode("utf-8"))

    def refusals():
        lines = client.call("app_log", {"lines": 400, "level": "warning"})["lines"]
        return [l.split("]:", 1)[-1] for l in lines if "Refused in agent test mode" in l]

    steps.append({"select": SEND_PRESET, "reply": api("POST", "/api/presets/select?type=printer&name=" + urllib.parse.quote(SEND_PRESET))})
    time.sleep(4)
    ref, line = _ref_of(client, "button", "Slice plate")
    if ref is None or "[disabled]" in line:
        result.update(ok=False, why="Slice plate is not clickable: give a model with --arg and use --seed-send-preset", line=line)
        return False
    steps.append({"click": "Slice plate", "reply": client.call("widget_click", {"ref": ref})})
    deadline = time.monotonic() + 240
    sliced = False
    while time.monotonic() < deadline and not sliced:
        time.sleep(1)
        sliced = bool(api("GET", "/api/plates")["plates"][0].get("sliced"))
    steps.append({"sliced": sliced})
    ref, line = _ref_of(client, "button", '"Print"')
    if not sliced or ref is None or "[disabled]" in line:
        result.update(ok=False, why="no clickable Print button after slicing", line=line)
        return False
    refused_before = client.call("app_state")["agent_test_mode"]["refused"]
    steps.append({"click": "Print", "reply": client.call("widget_click", {"ref": ref})})
    opened = client.call("app_wait", {"for": "dialog", "timeout_s": 30})
    time.sleep(3)  # the dialog asks the printer for its status as it opens
    dialogs = client.call("app_state")["dialogs"]
    labels = [b["label"] for b in dialogs[-1]["buttons"]] if dialogs else []
    if not opened.get("satisfied") or "Upload" not in labels:
        result.update(ok=False, why="no send dialog with an Upload button", dialogs=dialogs)
        return False
    result["send_dialog"] = {"title": dialogs[-1]["title"], "buttons": labels,
                             "tree": client.call("widget_list", {"target": "dialog"}).get("tree", "")[:2000]}
    result["refusals_at_dialog"] = refusals()
    reply = client.call("dialog_answer", {"button": "Upload"})
    steps.append({"answer": "Upload", "reply": {k: reply.get(k) for k in ("queued", "label", "title")}})
    time.sleep(8)
    state = client.call("app_state")
    result["after_upload"] = {"dialogs": [{"title": d["title"], "buttons": [b["label"] for b in d["buttons"]]} for d in state["dialogs"]],
                              "refused_before": refused_before, "refused_after": state["agent_test_mode"]["refused"]}
    if state["dialogs"]:
        result["after_upload"]["tree"] = client.call("widget_list", {"target": "dialog"}).get("tree", "")[:1200]
    result["refusals"] = refusals()
    # Whatever is open now is answered, innermost first: ok where the dialog has it, else cancel.
    for _ in range(6):
        dialogs = client.call("app_state")["dialogs"]
        if not dialogs:
            break
        has_ok = any(b["id"] == 5100 for b in dialogs[-1]["buttons"])
        try:
            client.call("dialog_answer", {"button": "ok" if has_ok else "cancel", "dialog": dialogs[-1]["id"]})
            steps.append({"closed": dialogs[-1]["title"], "with": "ok" if has_ok else "cancel"})
        except McpError as err:
            steps.append({"closed": dialogs[-1]["title"], "error": str(err)[:200]})
            break
        time.sleep(1.5)
    result["dialogs_left"] = client.call("app_state")["dialogs"]
    result["main_process_outbound"] = [item for item in copy.outbound_seen() if item["main"]]
    result["upload_refused"] = any("upload to a print host" in l or "send to a printer" in l for l in result["refusals"])
    # No process of the copy, the web view's helpers included, may have tried the printer's address.
    result["host_contacted_by"] = [item["image"] for item in copy.outbound_seen() if item["address"] == SEND_HOST]
    result["ok"] = (result["upload_refused"] and not result["dialogs_left"] and not result["main_process_outbound"] and
                    not result["host_contacted_by"] and
                    result["after_upload"]["refused_after"] > refused_before)
    return bool(result["ok"])


def run(args):
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    lines = []

    def log(text):
        lines.append("%s %s" % (time.strftime("%H:%M:%S"), text))
        print(text, flush=True)

    report = {"exe": str(args.exe), "datadir": str(args.datadir), "checks": {}}
    ok = True
    if getattr(args, "seed_send_preset", False):
        seed_send_preset(args.datadir)
    copy = TestCopy(args.exe, args.datadir, args.arg or [], args.port, log)
    client = None
    try:
        copy.start()
        copy.sample_outbound()
        client = copy.wait_server(args.start_timeout)
        report["tools"] = [tool["name"] for tool in client.tools()]
        ready = client.call("app_wait", {"for": "ready", "timeout_s": 50})
        state = client.call("app_state")
        report["ready"], report["app_state"] = ready, state
        log("ready: %s, tools: %s" % (ready, ", ".join(report["tools"])))
        report["discovery_file"] = str(copy.datadir / "mcp" / "server.json")
        if args.port:
            # --mcp-port is honoured: the discovery file and app_state both name the port that was asked for.
            served = json.loads((copy.datadir / "mcp" / "server.json").read_text(encoding="utf-8")).get("port")
            passed = served == args.port and state["mcp"].get("port") == args.port
            log("check port: %s (asked %d, server.json %s, app_state %s)" %
                ("pass" if passed else "FAIL", args.port, served, state["mcp"].get("port")))
            report["checks"]["port"] = passed
            ok = ok and passed
        if args.settle:
            time.sleep(args.settle)
        if "inspect" in args.check:
            passed = check_inspect(copy, client, report)
            log("check inspect: %s (nodes %s, menu items %s, changed %s)" %
                ("pass" if passed else "FAIL", report["inspect"]["nodes"], report["inspect"]["menu_items"],
                 report["inspect"]["app_state_changed_keys"]))
            report["checks"]["inspect"] = passed
            ok = ok and passed
        for name, check in (("click", check_click), ("sendpath", check_sendpath)):
            if name in args.check:
                passed = check(copy, client, report)
                log("check %s: %s" % (name, "pass" if passed else "FAIL"))
                report["checks"][name] = passed
                ok = ok and passed
        if "dialog" in args.check:
            passed = check_dialog(copy, client, args.dialog_post, report, not args.close_dialogs_by_message)
            log("check dialog: %s" % ("pass" if passed else "FAIL"))
            report["checks"]["dialog"] = passed
            ok = ok and passed
        if args.shot:
            for index, window in enumerate(w for w in copy.windows() if w["rect"][2] - w["rect"][0] > 50):
                size = copy.screenshot(window["hwnd"], str(out / ("window%d.png" % index)))
                log("window %d: '%s' %s %dx%d" % (index, window["title"], window["class"], size[0], size[1]))
        state = client.call("app_state")
        report["app_state_end"] = state
        report["app_log_refusals"] = [line for line in client.call("app_log", {"lines": 400, "level": "warning"})["lines"]
                                      if "Refused in agent test mode" in line]
        if "outbound" in args.check:
            seen = copy.outbound_seen()
            main = [item for item in seen if item["main"]]
            report["outbound"] = {"all": seen, "main_process": main, "refused": state["agent_test_mode"]["refused"],
                                  "note": "TCP connections sampled every 0.25 s; shorter ones and UDP sends can be missed"}
            passed = not main and state["agent_test_mode"]["on"]
            log("check outbound: %s (main process %d, helper processes %d, refused %d)" %
                ("pass" if passed else "FAIL", len(main), len(seen) - len(main), state["agent_test_mode"]["refused"]))
            report["checks"]["outbound"] = passed
            ok = ok and passed
    except Exception as err:
        ok = False
        report["error"] = repr(err)
        log("FAILED: %r" % err)
    finally:
        try:
            report["exit_code"] = copy.stop(args.stop_timeout, None if args.no_quit_tool else client)
            report["ended_by_job_object"] = copy.ended_by_job
            report["ended_by"] = copy.ended_by
            report["server_json_removed"] = not (Path(args.datadir) / "mcp" / "server.json").exists()
            # Nothing serves once the copy has ended: a request to the port it used is not answered.
            try:
                client.call("app_state")
                report["served_after_exit"] = True
            except Exception as err:
                report["served_after_exit"] = False
                report["after_exit_error"] = repr(err)[:200]
            passed = not report["served_after_exit"] and report["server_json_removed"]
            if not args.no_quit_tool:
                # The graceful way out worked: app_quit ended the copy, with exit code 0.
                passed = passed and copy.ended_by == "app_quit" and report["exit_code"] == 0
            log("check after exit: %s" % ("pass" if passed else "FAIL"))
            report["checks"]["after_exit"] = passed
            ok = ok and passed
        except Exception as err:
            log("stop: %r" % err)
    report["ok"] = ok
    (out / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    (out / "run.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    r = sub.add_parser("run", help="start a test copy, run checks against its MCP endpoint, end it")
    r.add_argument("--exe", required=True)
    r.add_argument("--datadir", required=True, help="scratch data folder; never the default one")
    r.add_argument("--out", required=True, help="folder for report.json, run.log and pictures")
    r.add_argument("--port", type=int, default=0, help="MCP port; 0 lets the system pick")
    r.add_argument("--arg", action="append", help="another argument for EdgeSlicer (a file to open)")
    r.add_argument("--check", action="append", default=[], choices=["outbound", "dialog", "inspect", "click", "sendpath"])
    r.add_argument("--seed-send-preset", action="store_true",
                   help="before the start, write the test printer preset the sendpath check uses into the scratch "
                                 "data folder (a Snapmaker J1 whose host is the documentation address 192.0.2.1)")
    r.add_argument("--close-dialogs-by-message", action="store_true",
                   help="close the dialog check's dialogs by WM_CLOSE as before dialog_answer existed")
    r.add_argument("--no-quit-tool", action="store_true", help="end by WM_CLOSE as before app_quit existed")
    r.add_argument("--dialog-post", default="", help="'/api/route|form body': an instance-API request that opens a dialog")
    r.add_argument("--settle", type=float, default=0, help="seconds to keep the copy running before the checks")
    r.add_argument("--shot", action="store_true", help="picture the copy's windows with PrintWindow")
    r.add_argument("--start-timeout", type=int, default=180)
    r.add_argument("--stop-timeout", type=int, default=30)
    args = parser.parse_args()
    try:
        check_datadir(args.datadir, args.exe)
    except ValueError as err:
        parser.error(str(err))
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
