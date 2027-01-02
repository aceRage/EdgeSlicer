#!/usr/bin/env python3
"""Start an EdgeSlicer test copy for an agent and talk to its MCP endpoint.

MCP port phase 2 (OrcaSlicer #17819; tests/design_orca_mcp_port.md, sections 4.2, 6 and 11).

What it does, and never more than this:

* starts ``EdgeSlicer.exe --mcp --datadir <scratch>`` on a private Win32 desktop that is never shown, so no window
  of the copy reaches the visible desktop, takes the focus or sees a mouse or a key; the sandboxed Python plugin
  helper gets two rights on that desktop (``let_plugin_helpers_in``): to start there, and to make its hidden window;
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

On macOS (``MacCopy``), which has no private desktop, the copy keeps itself out of sight in agent test mode: it is
never the active app, has no Dock tile, and its windows are see-through and let clicks through. The launcher starts
``<app>/Contents/MacOS/EdgeSlicer`` (``--exe`` may name the ``.app``) as the leader of a process group of its own,
which ends with this script as the job object does on Windows, and reads (``lsappinfo``, the window server's list
of windows, ``lsof``) that the copy never comes to the front, shows no window and reaches no other computer.
Pictures come from the app (``window_screenshot``); nothing posts to a window there.

Other systems have no launcher. The client (``McpClient``) is plain HTTP and works anywhere.

    python edge_mcp.py run --exe C:/Dev/EdgeSlicerTest/<name>/EdgeSlicer.exe --datadir C:/Dev/EdgeSlicerTest/<name>_dd \\
        --out <folder> [--check outbound] [--check dialog --dialog-post "/api/...|form body"] [--shot]
        [--check set]   (widget_set: fields, checkboxes, combo boxes and preset lists take a value, read back from
                         settings_get, app_state and the scratch conf; runs last, as it leaves the presets edited)
    python edge_mcp.py screenshot --datadir <the running copy's scratch folder> --file shot.png [--target canvas]

A session, to drive a copy step by step. ``start`` holds the copy and stays in the foreground (run it in the
background); the copy ends with it, whatever way it ends. Several copies can run at once, each with its own data
folder, or on one data folder when each has a name of its own (``--instance``).

    python edge_mcp.py start --exe <exe> --datadir <scratch> --out <folder> [--arg FILE]... [--seed-send-preset] [--port N]
                             [--window WxH|keep] [--instance NAME]

``--instance NAME`` goes to ``start`` and to every command for that copy: it has its own ``server.json`` (in
``<datadir>/mcp/instance-NAME``) and its own WebView2 folder; everything else in the data folder is shared, as between
two windows of the app, and the copy that ends last writes EdgeSlicer.conf last. A start on a folder where a copy with
the same name, or none, already runs is refused and writes nothing. So is one with ``--seed-*`` or ``--private-hub``
while any copy runs there; the window size in the conf is left alone then.

``start`` and ``run`` set the main window's size in the scratch data folder's EdgeSlicer.conf before the copy starts
(``--window``, default 1700x900; ``keep`` leaves the conf alone): a narrower window has no room for Slice plate, Print
and the tab gear, and a click on a button the window has no room for is refused.

    python edge_mcp.py ready --datadir <scratch> [--timeout S]
    python edge_mcp.py call  --datadir <scratch> TOOL ['{"json": "arguments"}'] [--args-file F] [--file shot.png]
    python edge_mcp.py tools --datadir <scratch> [--brief]
    python edge_mcp.py stop  --datadir <scratch> [--discard]

``ready`` waits for the copy that ``start`` is starting. When a file given with ``--arg`` makes the app ask something
as it opens, ``ready`` returns at once with ``"ready": false``, the code ``dialog_open`` and the dialog's title (exit 1):
read it with ``widget_list``, answer it with ``dialog_answer``, then call ``ready`` again. ``call``, ``tools``, ``ready`` and ``stop`` exit with 0, with 1 when the tool refused (the refusal's code is printed) or the
copy did not end, with 2 for a wrong command line and with 3 when no copy answers for the data folder.
"""

import argparse
import base64
import re
import ctypes
import hashlib
import shutil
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


# ---- loopback only ----------------------------------------------------------------------------

# Every request of this script goes to the copy on this machine. The default opener would send it, token included,
# to a proxy from HTTP_PROXY or the system settings, so this one has none.
LOCAL = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def loopback_url(url):
    """`url` if it is plain http to 127.0.0.1 with a port and nothing else in the address; raises ValueError
    otherwise. A prefix test would pass "http://127.0.0.1:1@other.host/", whose host is other.host."""
    parts = urllib.parse.urlsplit(url)
    try:
        port = parts.port
    except ValueError:
        port = None
    if parts.scheme != "http" or parts.hostname != "127.0.0.1" or not port or parts.username is not None or parts.password is not None:
        raise ValueError("the copy's endpoints are plain http on 127.0.0.1 with a port: %r" % (url,))
    return url


# ---- MCP client -------------------------------------------------------------------------------

class McpError(RuntimeError):
    pass


class McpClient:
    """JSON-RPC over HTTP POST to the endpoint of one test copy."""

    def __init__(self, url, token, timeout=70):
        self.url, self.token, self.timeout = loopback_url(url), token, timeout
        self.version = None
        self._id = 0
        self._lock = threading.Lock()

    @classmethod
    def from_datadir(cls, datadir, instance="", **kw):
        info = json.loads(server_file(datadir, instance).read_text(encoding="utf-8"))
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
            with LOCAL.open(request, timeout=self.timeout) as reply:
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

    def call_with_images(self, name, arguments=None):
        """A tool's reply as (value, [image bytes]); raises McpError when the tool reports an error."""
        result = self.post("tools/call", {"name": name, "arguments": arguments or {}})
        blocks = result.get("content", [])
        text = "\n".join(block.get("text", "") for block in blocks if block.get("type") == "text")
        if result.get("isError"):
            raise McpError(text)
        images = [base64.b64decode(block["data"]) for block in blocks if block.get("type") == "image"]
        try:
            return json.loads(text), images
        except ValueError:
            return text, images

    def screenshot(self, path, target="main", max_dim=None):
        """window_screenshot's picture written to `path` on this side (the app writes no file); returns the reply's
        values with `file` and `png`, the picture's bytes."""
        arguments = {"target": target}
        if max_dim:
            arguments["max_dim"] = int(max_dim)
        info, images = self.call_with_images("window_screenshot", arguments)
        if len(images) != 1 or images[0][:8] != b"\x89PNG\r\n\x1a\n":
            raise McpError("window_screenshot returned no PNG")
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        Path(path).write_bytes(images[0])
        return dict(info, file=str(path), png=images[0])


# ---- Win32 ------------------------------------------------------------------------------------

if IS_WINDOWS:
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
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
    GetUserObjectSecurity = _proto(user32, "GetUserObjectSecurity", wintypes.BOOL, HANDLE, ctypes.POINTER(wintypes.DWORD),
                                   ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD))
    SetUserObjectSecurity = _proto(user32, "SetUserObjectSecurity", wintypes.BOOL, HANDLE, ctypes.POINTER(wintypes.DWORD),
                                   ctypes.c_void_p)
    SecurityToText = _proto(advapi32, "ConvertSecurityDescriptorToStringSecurityDescriptorW", wintypes.BOOL, ctypes.c_void_p,
                            wintypes.DWORD, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p), ctypes.c_void_p)
    TextToSecurity = _proto(advapi32, "ConvertStringSecurityDescriptorToSecurityDescriptorW", wintypes.BOOL, wintypes.LPCWSTR,
                            wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p), ctypes.c_void_p)
    LocalFree = _proto(kernel32, "LocalFree", ctypes.c_void_p, ctypes.c_void_p)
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
    DESKTOP_CREATEWINDOW = 0x0002
    DESKTOP_WRITEOBJECTS = 0x0080
    OWNER_SECURITY_INFORMATION, DACL_SECURITY_INFORMATION, LABEL_SECURITY_INFORMATION = 0x1, 0x4, 0x10


# The capability every sandboxed plugin helper has in its token and no other program uses: k_shared_runtime_capability
# in src/slic3r/plugin/ipc/PluginSandboxWin.cpp.
PLUGIN_HELPER_CAPABILITY = "edgeSlicerPluginRuntime"


def capability_sid(name):
    """The SID Windows derives from a capability's name (DeriveCapabilitySidsFromName): the SHA-256 of the upper-case
    name in UTF-16, as eight numbers."""
    digest = hashlib.sha256(name.upper().encode("utf-16-le")).digest()
    return "S-1-15-3-1024-" + "-".join(str(part) for part in struct.unpack("<8I", digest))


def object_security(handle, information=0x4):
    """A window station's or desktop's security descriptor as text (SDDL); its access list only, unless told more."""
    wanted, size = wintypes.DWORD(information), wintypes.DWORD(0)
    GetUserObjectSecurity(handle, ctypes.byref(wanted), None, 0, ctypes.byref(size))
    buffer, text = ctypes.create_string_buffer(size.value or 1), ctypes.c_void_p()
    if (not GetUserObjectSecurity(handle, ctypes.byref(wanted), buffer, len(buffer), ctypes.byref(size)) or
            not SecurityToText(buffer, 1, information, ctypes.byref(text), None)):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        return ctypes.wstring_at(text)
    finally:
        LocalFree(text)


def let_plugin_helpers_in(desktop):
    """Adds one entry to the access list of `desktop`, the private one made for a copy: DESKTOP_WRITEOBJECTS and
    DESKTOP_CREATEWINDOW for the capability of EdgeSlicer's sandboxed plugin helpers.

    The helper runs in an AppContainer and inherits the copy's desktop. As soon as a process loads user32.dll, Windows
    opens its desktop, and that needs DESKTOP_READOBJECTS and DESKTOP_WRITEOBJECTS. A new desktop already gives every
    AppContainer the first (with ENUMERATE and SWITCHDESKTOP, taken over from the window station), but not the second,
    so the helper ended with 0xC0000142 before its first line. CREATEWINDOW is for the helper's one hidden window, which
    takes model files from the plugin itself (PluginHandoffWindow.hpp); without it the helper runs on without that window.
    The visible desktop gives every AppContainer all rights but SWITCHDESKTOP; here the helper may still not create a menu,
    set a hook, or record or play back input, any other AppContainer gets nothing new, and the helper's own job object keeps
    it from using the copy's windows.

    The window station and the visible desktop are not touched, and the entry goes with the desktop."""
    sid = capability_sid(PLUGIN_HELPER_CAPABILITY)
    current = object_security(desktop)
    if sid in current:
        return
    changed = ctypes.c_void_p()
    if not TextToSecurity("%s(A;;0x%x;;;%s)" % (current, DESKTOP_WRITEOBJECTS | DESKTOP_CREATEWINDOW, sid), 1, ctypes.byref(changed), None):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        if not SetUserObjectSecurity(desktop, ctypes.byref(wintypes.DWORD(DACL_SECURITY_INFORMATION)), changed):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        LocalFree(changed)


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


def read_png(data):
    """(width, height, rgb bytes) of an 8-bit RGB or RGBA PNG that is not interlaced, as the app writes them."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    at, packed, header = 8, b"", None
    while at + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            packed += body
        at += 12 + size
    width, height, depth, colour, _, _, interlace = header
    if depth != 8 or colour not in (2, 6) or interlace:
        raise ValueError("unsupported PNG (depth %d, colour type %d, interlace %d)" % (depth, colour, interlace))
    bpp = 3 if colour == 2 else 4
    raw = zlib.decompress(packed)
    stride = width * bpp
    rows, previous = [], bytearray(stride)
    for y in range(height):
        kind = raw[y * (stride + 1)]
        row = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        if kind == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 255
        elif kind == 2:
            for i in range(stride):
                row[i] = (row[i] + previous[i]) & 255
        elif kind == 3:
            for i in range(stride):
                row[i] = (row[i] + (((row[i - bpp] if i >= bpp else 0) + previous[i]) >> 1)) & 255
        elif kind == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = previous[i]
                c = previous[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[i] = (row[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(row) if bpp == 3 else bytes(b for i, b in enumerate(row) if i % 4 != 3))
        previous = row
    return width, height, b"".join(rows)


def picture_stats(png, box=None):
    """What a picture holds, for telling a drawn one from a blank one: its size, how many colours a grid of sample
    points has, and the share of the samples that differ from the most common colour. `box` (x0, y0, x1, y1 as
    fractions) looks at a part of it."""
    width, height, rgb = read_png(png)
    x0, y0, x1, y1 = box or (0.0, 0.0, 1.0, 1.0)
    counts = {}
    step_x = max(1, int(width * (x1 - x0)) // 160)
    step_y = max(1, int(height * (y1 - y0)) // 120)
    for y in range(int(height * y0), int(height * y1), step_y):
        for x in range(int(width * x0), int(width * x1), step_x):
            at = (y * width + x) * 3
            colour = rgb[at:at + 3]
            counts[colour] = counts.get(colour, 0) + 1
    total = sum(counts.values()) or 1
    return {"width": width, "height": height, "colours": len(counts), "samples": total,
            "off_common": round(1 - max(counts.values(), default=0) / total, 4)}


def picture_difference(png_a, png_b):
    """The share of a grid of sample points whose colour differs between two pictures of the same size; 1.0 when the
    sizes differ."""
    wa, ha, a = read_png(png_a)
    wb, hb, b = read_png(png_b)
    if (wa, ha) != (wb, hb):
        return 1.0
    step_x, step_y = max(1, wa // 200), max(1, ha // 150)
    differ = total = 0
    for y in range(0, ha, step_y):
        for x in range(0, wa, step_x):
            at = (y * wa + x) * 3
            total += 1
            if any(abs(a[at + c] - b[at + c]) > 8 for c in range(3)):
                differ += 1
    return round(differ / (total or 1), 4)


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


# ---- the private phone hub ----------------------------------------------------------------------

# What the app looks for before it runs a phone hub of its own (src/common_func/PrivateHubGuard.hpp): the first line,
# then the folder's own path, so that a copy of the folder does not count.
PRIVATE_HUB_MARKER = "edge_mcp_private_hub.txt"
PRIVATE_HUB_FIRST_LINE = "made by edge_mcp.py start --private-hub"


# ---- several copies on one data folder ---------------------------------------------------------

INSTANCE_PREFIX = "instance-"  # as discovery_path() in src/slic3r/GUI/Mcp/McpToken.cpp names the folder


def parse_instance(text):
    """The value of --instance: what the app's --mcp-instance takes (McpLaunchGuard::instance_name_ok)."""
    if not re.fullmatch("[A-Za-z0-9][A-Za-z0-9_-]{0,31}", text):
        raise ValueError("an instance name is 1 to 32 letters, digits, - and _ and starts with a letter or a digit: %r" % text)
    return text


def instance_folder(datadir, instance=""):
    folder = Path(datadir) / "mcp"
    return folder / (INSTANCE_PREFIX + instance) if instance else folder


def server_file(datadir, instance=""):
    """Where the copy publishes its port and token."""
    return instance_folder(datadir, instance) / "server.json"


def session_file(datadir, instance=""):
    """What `start` writes next to the copy's own server.json while it holds the copy: its pid, the copy's pid and
    the --out folder. It holds no token."""
    return instance_folder(datadir, instance) / "session.json"


def lock_file(path, create):
    """`path` opened and locked for this process, or None when another holder has it (or, without `create`, when there is
    no such file). The system frees the lock when the process ends, whatever way: unlike a pid in a file, it is never
    left behind."""
    try:
        stream = open(path, "a+b" if create else "r+b")
    except FileNotFoundError:
        return None
    try:
        if IS_WINDOWS:
            import msvcrt
            os.lseek(stream.fileno(), 0, os.SEEK_SET)
            msvcrt.locking(stream.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(stream.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        stream.close()
        return None
    return stream


def _json_of(path):
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return value if isinstance(value, dict) else {}


def live_copies(datadir):
    """The copies that run, or are being started, with `datadir`: {instance: {pid, port, out, private_hub}}, with "" for
    the one without a name. A holder of this launcher has holder.lock; one of an older launcher, or a copy that outlived
    its holder, shows by answering at the address in its server.json. Writes nothing."""
    folder = Path(datadir) / "mcp"
    names = [""]
    if folder.is_dir():
        names += sorted(p.name[len(INSTANCE_PREFIX):] for p in folder.iterdir()
                        if p.is_dir() and p.name.startswith(INSTANCE_PREFIX) and len(p.name) > len(INSTANCE_PREFIX))
    found = {}
    for name in names:
        lock = instance_folder(datadir, name) / "holder.lock"
        served, held = _json_of(server_file(datadir, name)), False
        if lock.is_file():
            stream = lock_file(lock, False)
            held = stream is None and lock.is_file()
            if stream is not None:
                stream.close()
        if not held and served:
            try:
                McpClient.from_datadir(datadir, name, timeout=5).initialize()
                held = True
            except (OSError, ValueError, KeyError, McpError):
                pass
        if held:
            session = _json_of(session_file(datadir, name))
            found[name] = {"pid": session.get("pid") or served.get("pid") or 0, "port": served.get("port") or 0,
                           "out": session.get("out") or "", "private_hub": bool(session.get("private_hub"))}
    return found


def refuse_shared_start(datadir, instance, others, port=0, private_hub=False, seeds=False, out=None):
    """Raises ValueError when a copy may not start on `datadir` beside the `others` that live_copies() found there."""
    if not others:
        return
    same = next((name for name in others if name.lower() == instance.lower()), None)
    if same is not None:
        named = " --instance %s" % same if same else ""
        raise ValueError(
            "a copy%s already runs with this data folder (pid %s): %s. Nothing was started or changed. Give this one a name of its own "
            "(--instance NAME) or another --datadir, or end the first: edge_mcp.py stop --datadir <folder>%s"
            % (" named %s" % same if same else "", others[same]["pid"] or "not known yet, it is starting", datadir, named))
    if private_hub or any(copy["private_hub"] for copy in others.values()):
        raise ValueError("--private-hub needs a data folder no other copy uses, and one runs with %s" % datadir)
    if seeds:
        raise ValueError("--seed-send-preset and --seed-printer write into the data folder, and a copy runs with it: %s" % datadir)
    if port and any(copy["port"] == port for copy in others.values()):
        raise ValueError("--port %d is the port of a copy that runs with this data folder; leave it out" % port)
    if out and any(copy["out"] and _key(copy["out"]) == _key(out) for copy in others.values()):
        raise ValueError("--out %s is the folder of a copy that runs with this data folder; name another" % out)


class Claim:
    """This launcher's hold on one instance of a data folder, from before anything is written until its copy has ended.
    Raises ValueError when the folder, or this instance of it, is taken. `others` are the copies already there."""

    def __init__(self, datadir, instance="", port=0, private_hub=False, seeds=False, out=None):
        refuse_shared_start(datadir, instance, live_copies(datadir), port, private_hub, seeds, out)
        folder = instance_folder(datadir, instance)
        folder.mkdir(parents=True, exist_ok=True)
        deadline = time.monotonic() + 2
        self.stream = lock_file(folder / "holder.lock", True)
        while self.stream is None and time.monotonic() < deadline:  # another start may only be looking at the file
            time.sleep(0.1)
            self.stream = lock_file(folder / "holder.lock", True)
        if self.stream is None:
            refuse_shared_start(datadir, instance, {instance: {"pid": 0, "port": 0, "out": "", "private_hub": False}})
        self.session = session_file(datadir, instance)
        self.others = {}
        try:
            self.others = {name: copy for name, copy in live_copies(datadir).items() if name.lower() != instance.lower()}
            refuse_shared_start(datadir, instance, self.others, port, private_hub, seeds, out)  # one that came in between
        except ValueError:
            self.release()
            raise

    def note(self, **held):
        self.session.write_text(json.dumps(dict(held, holder_pid=os.getpid())), encoding="utf-8")

    def release(self):
        try:
            self.session.unlink()
        except OSError:
            pass
        self.stream.close()


def private_hub_folder(datadir, exe):
    """Makes `datadir` a data folder a private hub may live in: a new or empty one gets the marker, one this made
    before is used again. Raises ValueError for any other, and writes nothing then."""
    if not IS_WINDOWS:
        raise ValueError("--private-hub works on Windows only")
    datadir = check_datadir(datadir, exe).resolve()
    marker = datadir / PRIVATE_HUB_MARKER
    if marker.is_file():
        lines = marker.read_text(encoding="utf-8", errors="replace").splitlines()
        if len(lines) >= 2 and lines[0] == PRIVATE_HUB_FIRST_LINE and Path(lines[1]).is_absolute() and _key(lines[1]) == _key(datadir):
            return datadir
        raise ValueError("--private-hub: %s is a copy of another data folder; name a new one" % datadir)
    if datadir.exists() and (not datadir.is_dir() or any(datadir.iterdir())):
        raise ValueError("--private-hub: %s was not made by edge_mcp.py start --private-hub; name a new folder" % datadir)
    datadir.mkdir(parents=True, exist_ok=True)
    marker.write_text("%s\n%s\n" % (PRIVATE_HUB_FIRST_LINE, datadir), encoding="utf-8", newline="\n")
    return datadir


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
        self.private_hub = False
        self.instance = ""

    # -- start --------------------------------------------------------------------------------

    def start(self):
        self.datadir.mkdir(parents=True, exist_ok=True)
        stale = server_file(self.datadir, self.instance)
        if stale.exists():
            stale.unlink()
        name = "EdgeAgent%d" % os.getpid()
        self.desktop = CreateDesktopW(name, None, None, 0, GENERIC_ALL, None)
        if not self.desktop:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            let_plugin_helpers_in(self.desktop)
        except OSError as err:
            self.log("sandboxed plugin helpers will not start in this copy (0xC0000142): %s" % err)
        self.job = CreateJobObjectW(None, None)
        limits = JOBOBJECT_EXTENDED_LIMIT_INFORMATION()
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not self.job or not SetInformationJobObject(self.job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
            raise ctypes.WinError(ctypes.get_last_error())

        command = ['"%s"' % self.exe, "--mcp", "--datadir", '"%s"' % self.datadir, "--no-hub"]
        if self.port:
            command += ["--mcp-port", str(self.port)]
        if self.private_hub:
            command.append("--private-hub")
        if self.instance:
            command += ["--mcp-instance", self.instance]
        command += ['"%s"' % a if " " in a else a for a in self.args]
        env = dict(os.environ)
        env["EDGESLICER_NO_HUB"] = "1"  # also with a private hub: it is the app's --private-hub that allows that one
        if self.private_hub:
            env["EDGE_WORKLIST_NO_DISPATCH"] = "1"  # the hub's own switch: it hands no job to a window to send
        # Its own WebView2 folder in the scratch data folder. Without it this copy uses the copy's folder
        # (WebView2Copies/<install dir>), which the owner's own run of the same install also uses. WebView2 lets
        # a second process into a folder only with the same browser options, and ours differ (the switches
        # below, the theme in the user agent), so whichever started second showed blank web pages (Home, sign-in).
        # A copy with a name has one of its own for the same reason: with the first copy's, all its pages stay blank.
        if self.instance:
            env["WEBVIEW2_USER_DATA_FOLDER"] = str(self.datadir / ("webview2-" + self.instance))
        env.setdefault("WEBVIEW2_USER_DATA_FOLDER", str(self.datadir / "webview2"))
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
        """The endpoint's client once the copy's server.json names this copy's pid. Bounded."""
        path, deadline = server_file(self.datadir, self.instance), time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.exited():
                raise RuntimeError("the copy ended during start, exit code %d%s" % (self.exit_code(),
                                   " (an install older than --instance does not know --mcp-instance)" if self.instance else ""))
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


# ---- macOS ------------------------------------------------------------------------------------

# macOS has no private desktop and no job object. A copy there shares the owner's desktop and keeps out of it by
# itself: under --mcp it is never the active app, has no Dock tile, and every window it shows is see-through and
# lets clicks through (src/slic3r/GUI/Mcp/MacAgentApp.mm). The launcher's part: start the app's executable directly
# (not `open`, which gives no pid and may bring the app forward) as the leader of a process group of its own, which
# stands in for the job object, and end that group, and nothing else, when it is done.

SIGNALS_ENDING_THE_HOLDER = ("SIGTERM", "SIGHUP")


def app_executable(path):
    """The executable to start for --exe: a macOS .app bundle's Contents/MacOS/EdgeSlicer, else `path` as it is."""
    path = Path(path)
    if path.suffix == ".app":
        return path / "Contents" / "MacOS" / "EdgeSlicer"
    return path


def resources_dir(exe):
    """The copy's resources folder: Contents/Resources in a macOS bundle, `resources` next to the exe elsewhere."""
    exe = Path(exe)
    if exe.parent.name == "MacOS" and exe.parent.parent.name == "Contents":
        return exe.parent.parent / "Resources"
    return exe.parent / "resources"


def parse_lsappinfo_front(text):
    """The ASN `lsappinfo front` prints ("ASN:0x0-0x1b31b3:"), or ""."""
    found = re.search(r"ASN:0x[0-9a-fA-F]+-0x[0-9a-fA-F]+:", text or "")
    return found.group(0) if found else ""


def parse_lsappinfo_info(text):
    """{pid, type} from `lsappinfo info` (type: Foreground has a Dock tile and can be the active app; UIElement and
    BackgroundOnly have no tile). A value lsappinfo does not know is None."""
    pid = re.search(r"\bpid\s*=\s*(\d+)", text or "")
    kind = re.search(r'\btype="([^"]*)"', text or "")
    return {"pid": int(pid.group(1)) if pid else None, "type": kind.group(1) if kind else None}


def parse_lsof_tcp(text):
    """{(pid, remote address, remote port)} from `lsof -nP -a -iTCP -p <pids>`: the connections to another computer;
    listeners and loopback are left out."""
    found = set()
    for line in (text or "").splitlines():
        parts = line.split()
        if len(parts) < 9 or parts[0] == "COMMAND" or not parts[1].isdigit():
            continue
        name = " ".join(parts[8:])
        connection = re.match(r"(\S+)->(\S+?)(?:\s+\((\w+)\))?$", name)
        if not connection or connection.group(3) in ("LISTEN", "CLOSED"):
            continue
        remote = connection.group(2)
        address, _, port = remote.rpartition(":")
        address = address.strip("[]")
        if not port.isdigit() or loopback(address):
            continue
        found.add((int(parts[1]), address, int(port)))
    return found


def _run_text(argv, timeout=5):
    """stdout of a read-only system command, or "" when it is missing or fails."""
    import subprocess
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=timeout).stdout
    except (OSError, subprocess.SubprocessError):
        return ""


class _CoreGraphics:
    """CGWindowListCopyWindowInfo through ctypes: each window's owner pid, layer, alpha, on-screen flag and bounds.
    These keys need no permission (a window's name would need Screen Recording, which is never asked for); no
    pixel is read."""

    def __init__(self):
        vp = ctypes.c_void_p
        self.cg = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
        self.cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")

        class Rect(ctypes.Structure):
            _fields_ = [("x", ctypes.c_double), ("y", ctypes.c_double), ("w", ctypes.c_double), ("h", ctypes.c_double)]
        self.Rect = Rect
        for dll, name, restype, argtypes in (
                (self.cg, "CGWindowListCopyWindowInfo", vp, [ctypes.c_uint32, ctypes.c_uint32]),
                (self.cg, "CGRectMakeWithDictionaryRepresentation", ctypes.c_bool, [vp, ctypes.POINTER(Rect)]),
                (self.cf, "CFArrayGetCount", ctypes.c_long, [vp]),
                (self.cf, "CFArrayGetValueAtIndex", vp, [vp, ctypes.c_long]),
                (self.cf, "CFDictionaryGetValue", vp, [vp, vp]),
                (self.cf, "CFNumberGetValue", ctypes.c_bool, [vp, ctypes.c_int, vp]),
                (self.cf, "CFBooleanGetValue", ctypes.c_bool, [vp]),
                (self.cf, "CFRelease", None, [vp])):
            fn = getattr(dll, name)
            fn.restype, fn.argtypes = restype, argtypes
        self.keys = {name: vp.in_dll(self.cg, "kCGWindow" + name).value
                     for name in ("OwnerPID", "Layer", "Alpha", "IsOnscreen", "Bounds", "Number")}

    def _number(self, entry, key):
        value, out = self.cf.CFDictionaryGetValue(entry, self.keys[key]), ctypes.c_double(0)
        return out.value if value and self.cf.CFNumberGetValue(value, 13, ctypes.byref(out)) else None  # kCFNumberDoubleType

    def windows(self, pids):
        """The windows of the processes `pids`: [{number, pid, layer, alpha, onscreen, rect: [x0, y0, x1, y1]}]."""
        listing = self.cg.CGWindowListCopyWindowInfo(0, 0)  # kCGWindowListOptionAll, every window of every Space
        if not listing:
            return []
        found = []
        try:
            for i in range(self.cf.CFArrayGetCount(listing)):
                entry = self.cf.CFArrayGetValueAtIndex(listing, i)
                pid = int(self._number(entry, "OwnerPID") or 0)
                if pid not in pids:
                    continue
                onscreen = self.cf.CFDictionaryGetValue(entry, self.keys["IsOnscreen"])
                rect, bounds = self.Rect(), self.cf.CFDictionaryGetValue(entry, self.keys["Bounds"])
                if bounds:
                    self.cg.CGRectMakeWithDictionaryRepresentation(bounds, ctypes.byref(rect))
                alpha = self._number(entry, "Alpha")
                found.append({"number": int(self._number(entry, "Number") or 0), "pid": pid,
                              "layer": int(self._number(entry, "Layer") or 0), "alpha": 1.0 if alpha is None else round(alpha, 3),
                              "onscreen": bool(onscreen and self.cf.CFBooleanGetValue(onscreen)),
                              "rect": [int(rect.x), int(rect.y), int(rect.x + rect.w), int(rect.y + rect.h)]})
        finally:
            self.cf.CFRelease(listing)
        return found


def shown_windows(windows):
    """The windows of a copy a person could see: on screen, not see-through, and larger than a sliver."""
    return [w for w in windows if w["onscreen"] and w["alpha"] > 0.01 and
            w["rect"][2] - w["rect"][0] > 2 and w["rect"][3] - w["rect"][1] > 2]


class CopyInterrupted(KeyboardInterrupt):
    """The holder was asked to end (SIGTERM, SIGHUP): it unwinds as an interrupt does, and its copy is ended."""


class MacCopy:
    """One EdgeSlicer test copy on macOS, the leader of a process group of its own that ends with this script.

    Started as `<app>/Contents/MacOS/EdgeSlicer --mcp ...`, a direct child in a new session (start_new_session), so
    its pid is known and its process group holds the copy and whatever it starts. Ended by app_quit, then SIGTERM to
    the group, then SIGKILL; SIGTERM and SIGHUP to this script and its exit (atexit) end it the same way. Only that
    group is ever signalled: its id is the child's own pid. The process handling is POSIX; `prefix` starts a
    stand-in in place of the app (the launcher's tests)."""

    def __init__(self, exe, datadir, args=(), port=0, log=print, copy_log=None, prefix=None, interval=0.5):
        self.exe = Path(app_executable(exe)).absolute()
        self.datadir = check_datadir(datadir, self.exe)
        self.args, self.port, self.log, self.copy_log = list(args), port, log, copy_log
        self.prefix = list(prefix) if prefix else [str(self.exe)]
        self.interval = interval
        self.process = None
        self.pid = self.pgid = 0
        self.ended_by_job = False  # ended by force (SIGKILL), as the job object ends a copy on Windows
        self.ended_by = ""
        self.client = None
        self._code = None
        self._sampling = False
        self._remote, self._images = {}, {}
        self.instance = ""
        self._seen = {"samples": 0, "front_was_copy": [], "windows_shown": [], "types": set()}
        self._graphics = None
        self._old_handlers = {}
        self._atexit = None

    # -- start --------------------------------------------------------------------------------

    def start(self):
        import atexit
        import signal
        import subprocess
        self.datadir.mkdir(parents=True, exist_ok=True)
        stale = server_file(self.datadir, self.instance)
        if stale.exists():
            stale.unlink()
            self.log("removed a server.json left by a copy that was ended")
        command = self.prefix + ["--mcp", "--datadir", str(self.datadir), "--no-hub"]
        if self.port:
            command += ["--mcp-port", str(self.port)]
        if self.instance:
            command += ["--mcp-instance", self.instance]
        command += self.args
        env = dict(os.environ, EDGESLICER_NO_HUB="1")
        output = open(self.copy_log, "ab") if self.copy_log else subprocess.DEVNULL
        try:
            self.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                            env=env, cwd=str(self.datadir), start_new_session=True, close_fds=True)
        finally:
            if output is not subprocess.DEVNULL:
                output.close()
        self.pid = self.process.pid
        self.pgid = self.pid  # start_new_session: the child leads a new session and a process group of its own id
        # Ended with this script, whatever way it ends short of SIGKILL.
        self._atexit = lambda: self.stop(10, self.client) if self.process is not None else None
        atexit.register(self._atexit)
        if threading.current_thread() is threading.main_thread():
            for name in SIGNALS_ENDING_THE_HOLDER:
                if hasattr(signal, name):
                    self._old_handlers[name] = signal.signal(getattr(signal, name), self._on_signal)
        self.log("started pid %d, the leader of process group %d (a session of its own); in agent test mode it is never "
                 "the active app and its windows are see-through" % (self.pid, self.pgid))
        return self

    def _on_signal(self, number, frame):
        raise CopyInterrupted("signal %d" % number)

    def exited(self):
        return self.process is None or self.process.poll() is not None

    def exit_code(self):
        return self._code if self.process is None else self.process.poll()

    def wait_server(self, timeout=180):
        """The endpoint's client once <datadir>/mcp/server.json names this copy's pid and answers initialize."""
        self.client = TestCopy.wait_server(self, timeout)  # the same wait as on Windows: it reads only the data folder
        return self.client

    def instance_api(self, timeout=60):
        return TestCopy.instance_api(self, timeout)

    def pids(self):
        """The processes of the copy's group now, the copy first (just the copy where `ps` gives nothing)."""
        if not self.pid:
            return []
        found = set()
        for line in _run_text(["ps", "-A", "-o", "pid=,pgid="]).splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0].isdigit() and parts[1] == str(self.pgid):
                found.add(int(parts[0]))
        if not found:
            return [] if self.exited() else [self.pid]
        return ([self.pid] if self.pid in found else []) + sorted(found - {self.pid})

    # -- what the owner can see, read only ------------------------------------------------------

    def windows(self, visible_only=True, pids=None):
        """The group's windows from the window server (no names, no pixels): [{number, pid, layer, alpha, onscreen,
        rect}]. visible_only keeps those a person could see."""
        try:
            if self._graphics is None:
                self._graphics = _CoreGraphics()
            found = self._graphics.windows(set(self.pids() if pids is None else pids))
        except (OSError, AttributeError, ValueError):
            return []
        return shown_windows(found) if visible_only else found

    def app_type(self):
        """lsappinfo's type of the copy: Foreground (a Dock tile, can be the active app), UIElement, BackgroundOnly,
        or None while it has not checked in."""
        return parse_lsappinfo_info(_run_text(["lsappinfo", "info", "-only", "pid,ApplicationType", str(self.pid)])).get("type")

    def visible_desktop(self):
        """Read only: the app in front (lsappinfo), whether it is the copy, and the copy's windows a person could
        see. The pointer is not read on macOS."""
        front = parse_lsappinfo_front(_run_text(["lsappinfo", "front"]))
        info = parse_lsappinfo_info(_run_text(["lsappinfo", "info", "-only", "pid", front])) if front else {"pid": None}
        pids = self.pids()
        return {"foreground": front, "foreground_pid": info["pid"], "foreground_is_copy": info["pid"] in pids,
                "pointer": None, "copy_windows_shown": self.windows(True, pids)}

    def screenshot(self, hwnd, path):
        raise RuntimeError("not possible on macOS from outside the app: use window_screenshot (--check screenshot)")

    def close_window(self, hwnd):
        raise RuntimeError("not possible on macOS without sending events: use dialog_answer")

    # -- sampling: outbound connections and what the owner could see, all run long ---------------

    def tcp_remote(self):
        pids = self.pids()
        if not pids:
            return set()
        return parse_lsof_tcp(_run_text(["lsof", "-nP", "-a", "-iTCP", "-p", ",".join(str(p) for p in pids)]))

    def sample_outbound(self, interval=1.0):
        """Samples the group's TCP connections (lsof, every `interval` s) and what the owner could see (lsappinfo
        and the window server, every self.interval s) on threads until stop()."""
        self._sampling = True

        def outbound():
            while self._sampling and not self.exited():
                for item in self.tcp_remote():
                    self._remote.setdefault(item, time.strftime("%H:%M:%S"))
                time.sleep(interval)

        def seen():
            while self._sampling and not self.exited():
                desk = self.visible_desktop()
                self._seen["samples"] += 1
                if desk["foreground_is_copy"]:
                    self._seen["front_was_copy"].append(time.strftime("%H:%M:%S"))
                    self.log("WARNING: the copy is the app in front (%s)" % desk["foreground"])
                if desk["copy_windows_shown"]:
                    self._seen["windows_shown"].append({"at": time.strftime("%H:%M:%S"), "windows": desk["copy_windows_shown"]})
                if self._seen["samples"] % 4 == 1:
                    kind = self.app_type()
                    if kind:
                        self._seen["types"].add(kind)
                time.sleep(self.interval)
        for fn in (outbound, seen):
            threading.Thread(target=fn, daemon=True).start()

    def outbound_seen(self):
        return [{"pid": pid, "main": pid == self.pid, "image": "", "address": address, "port": port, "first_seen": at}
                for (pid, address, port), at in sorted(self._remote.items())]

    def visibility_seen(self):
        """What the samples saw: how many, when the copy was in front, its windows a person could have seen, and
        the types lsappinfo gave it. `hidden` is True when none was in front or shown."""
        seen = dict(self._seen, types=sorted(self._seen["types"]))
        seen["windows_shown"] = seen["windows_shown"][:20]
        seen["hidden"] = not self._seen["front_was_copy"] and not self._seen["windows_shown"] and \
            "Foreground" not in self._seen["types"]
        return seen

    # -- end ----------------------------------------------------------------------------------

    def _group_alive(self):
        """Whether a process of the copy's group is still there. While one is, the group's id cannot be reused, so a
        signal to the group reaches only processes started here."""
        if not self.pgid or not hasattr(os, "killpg"):
            return False
        listed = _run_text(["ps", "-A", "-o", "pgid="])
        return str(self.pgid) in listed.split()

    def _signal_group(self, name):
        import signal
        if hasattr(os, "killpg") and self.pgid:
            try:
                os.killpg(self.pgid, getattr(signal, name))
            except (ProcessLookupError, PermissionError):
                pass
        elif self.process is not None and self.process.poll() is None:
            (self.process.terminate if name == "SIGTERM" else self.process.kill)()

    def _wait(self, seconds):
        import subprocess
        try:
            self.process.wait(seconds)
            return True
        except subprocess.TimeoutExpired:
            return False

    def stop(self, timeout=30, client=None):
        """Asks the copy to quit (app_quit); if it has not ended in `timeout` s, SIGTERM to its process group, then
        SIGKILL after 10 s. Then any process left in the group (one the copy started) gets the same."""
        import signal
        self._sampling = False
        if self.process is None:
            return None
        # A second SIGTERM while the copy is being ended must not cut the ending short.
        for name in self._old_handlers:
            signal.signal(getattr(signal, name), lambda number, frame: None)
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
                if self._wait(timeout):
                    self.ended_by = "app_quit"
                else:
                    self.log("still running %d s after app_quit" % timeout)
            except Exception as err:
                self.log("app_quit: %s" % str(err)[:300])
        if not self.exited():
            self.log("SIGTERM to process group %d (only the copy started here)" % self.pgid)
            self._signal_group("SIGTERM")
            if self._wait(10):
                self.ended_by = "SIGTERM"
            else:
                self.log("still running 10 s after SIGTERM: SIGKILL to process group %d" % self.pgid)
                self._signal_group("SIGKILL")
                self._wait(10)
                self.ended_by, self.ended_by_job = "SIGKILL", True
        code = self.process.poll()
        if self._group_alive():  # what the copy started and left behind
            self.log("processes left in group %d: SIGTERM" % self.pgid)
            self._signal_group("SIGTERM")
            for _ in range(20):
                if not self._group_alive():
                    break
                time.sleep(0.25)
            else:
                self.log("SIGKILL to what is left of group %d" % self.pgid)
                self._signal_group("SIGKILL")
        self._code, self.process = code, None
        for name, handler in self._old_handlers.items():
            signal.signal(getattr(signal, name), handler)
        self._old_handlers = {}
        if self._atexit is not None:
            import atexit
            atexit.unregister(self._atexit)
            self._atexit = None
        self.log("ended, exit code %s%s" % (code, " (by SIGKILL)" if self.ended_by_job else ""))
        return code

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.stop(10, self.client)


def make_copy(exe, datadir, args=(), port=0, log=print, out=None):
    """The test copy for this system, behind one interface (start, exited, wait_server, instance_api, windows,
    visible_desktop, sample_outbound, outbound_seen, screenshot, close_window, stop): TestCopy on Windows (a
    private desktop and a job object), MacCopy on macOS (a process group; the app keeps itself out of sight)."""
    if IS_WINDOWS:
        return TestCopy(exe, datadir, args, port, log)
    if sys.platform == "darwin":
        return MacCopy(exe, datadir, args, port, log, copy_log=str(Path(out) / "copy.log") if out else None)
    raise RuntimeError("the launcher runs on Windows and macOS; on other systems start the copy yourself and use McpClient")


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
        request = urllib.request.Request(loopback_url(base + route), data=form.encode("utf-8"), method="POST",
                                         headers={"Content-Type": "application/x-www-form-urlencoded"})
        started = time.monotonic()
        try:
            with LOCAL.open(request, timeout=120) as reply:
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
    volatile = {"agent_test_mode", "jobs", "memory", "notifications", "notifications_left_out"}  # notifications fade
    changed = sorted(key for key in set(before) | set(after) if before.get(key) != after.get(key))
    text = tree.get("tree", "")
    result = {"nodes": tree.get("nodes"), "omitted": tree.get("omitted", 0), "menu_items": menu_items.get("nodes"),
              "buttons": buttons.get("nodes"), "windows": windows, "app_state_changed_keys": changed,
              "bad_target_refused": bad_target_refused, "dialog_target_without_dialog_refused": no_dialog_refused,
              "visible_desktop_before": desk_before, "visible_desktop_after": desk_after,
              "has_preferences_menu_item": "Preferences" in menu_items.get("tree", ""),
              "has_canvas": "] canvas" in text, "fields_with_withheld_value": text.count("value withheld")}
    # The title bar's buttons are listed apart from the menus, controls a person could not see are marked, and
    # window_list holds the popups widget_list lists for the target popup (none open here: both empty).
    popup_lines = [l for l in client.call("widget_list", {"target": "popup"}).get("tree", "").splitlines() if re.match(r"[[]\w+[]] popup", l)]
    result.update(toolbar_buttons=[l.strip() for l in text.splitlines() if "] tool " in l],
                  off_screen=text.count("[off-screen]"), scrolled_out=text.count("[scrolled out]"),
                  popups_listed=len(popup_lines), popup_windows=len([w for w in windows if w.get("kind") == "popup"]))
    result["has_file_toolbar_button"] = any('] tool "File"' in l for l in result["toolbar_buttons"])
    # macOS has the system's menu bar and no title bar of the app's own, so no File button there.
    result["file_button_expected"] = sys.platform != "darwin"
    ok = (result["nodes"] and result["nodes"] > 20 and result["menu_items"] and result["menu_items"] > 20 and
          (result["has_file_toolbar_button"] or not result["file_button_expected"]) and
          result["popups_listed"] == result["popup_windows"] and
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
    waits without being drawn: app_state lists it among the dialogs with what it asks for, it refuses a network path and
    is gone once cancelled. A disabled element and a stale ref are refused, and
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
    picker = after["dialogs"][-1].get("picker", {}) if after["dialogs"] else {}
    try:
        client.call("dialog_answer", {"path": "//192.0.2.1/share/cube.stl"})
        result["network_path_refused"] = False
    except McpError as e:
        result["network_path_refused"] = "network_path" in str(e) or "another machine" in str(e)
    if picker:
        client.call("dialog_answer", {"button": "cancel"})
        client.call("app_wait", {"for": "no_dialog", "timeout_s": 10})
    result["dialogs_at_end"] = client.call("app_state")["dialogs"]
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
    # A title bar button is listed and not clicked yet: unsupported, never a click that did nothing.
    tool, result["toolbar_button"] = _ref_of(client, "tool", '] tool "File"', "main")
    if tool is not None:
        try:
            client.call("widget_click", {"ref": tool})
            refusals["toolbar_button"] = False
        except McpError as err:
            refusals["toolbar_button"] = "unsupported" in str(err)
    # A button the window has no room for is marked, and a click on it is refused.
    hidden, result["off_screen_button"] = _ref_of(client, "button", "[off-screen]", "main")
    if hidden is not None and "[disabled]" not in result["off_screen_button"]:
        try:
            client.call("widget_click", {"ref": hidden})
            refusals["off_screen_button"] = False
        except McpError as err:
            refusals["off_screen_button"] = "not_shown" in str(err)
    # A popup a click opens (the tab gear's, where the window has room for the gear) is in window_list, the same
    # one widget_list lists for the target popup, and has a picture of its own; a second click closes it.
    gear, gear_line = _ref_of(client, "button", "Show or hide tabs", "main")
    if gear is not None and "[off-screen]" not in gear_line:
        popup = {"gear": gear_line, "click": client.call("widget_click", {"ref": gear})}
        time.sleep(2)
        listed = [w for w in client.call("window_list")["windows"] if w.get("kind") == "popup"]
        lines = [l for l in client.call("widget_list", {"target": "popup"}).get("tree", "").splitlines() if re.match(r"[[]\w+[]] popup", l)]
        popup.update(windows=listed, popup_lines=lines)
        try:
            popup["picture"] = client.call("window_screenshot", {"target": listed[0]["ref"] if listed else "w0"})
        except McpError as err:
            popup["picture"] = {"error": str(err)}
        gear, _ = _ref_of(client, "button", "Show or hide tabs", "main")
        client.call("widget_click", {"ref": gear})
        time.sleep(2)
        popup["left_open"] = len([w for w in client.call("window_list")["windows"] if w.get("kind") == "popup"])
        result["popup"] = popup
        refusals["popup_listed"] = (len(listed) >= 1 and len(listed) == len(lines) and bool(listed[0].get("ref")) and
                                    listed[0].get("width", 0) > 0 and popup["left_open"] == 0)
        refusals["popup_pictured"] = bool(listed) and popup["picture"].get("width") == listed[0].get("width")
    result["refusals"] = refusals
    result["visible_desktop_before"] = desk_before
    result["visible_desktop_after"] = copy.visible_desktop()
    # `refused` counts everything the test mode cut since the start, so it moves on its own: reported, not judged.
    ok = (result["click_reply"].get("queued") and picker.get("mode") == "open" and result["network_path_refused"] and
          not result["dialogs_at_end"] and all(refusals.values()) and
          not result["visible_desktop_after"]["foreground_is_copy"])
    result["ok"] = bool(ok)
    report["click"] = result
    return bool(ok)


def _wait_for(read, good, timeout=10):
    """Reads until `good(value)` or the time is up; returns the last value read."""
    end = time.time() + timeout
    value = read()
    while not good(value) and time.time() < end:
        time.sleep(0.3)
        value = read()
    return value


def check_set(copy, client, report, datadir):
    """widget_set gives a control a value the way an edit by hand does, and each step is read back from somewhere
    the control does not own: settings_get (the value and the preset's modified list), app_state (the preset in use)
    and the scratch data folder's conf (a Preferences choice). Steps: a process setting's text field, a checkbox
    scrolled out of the sidebar, a setting's combo box, the process preset list, a value the field refuses (the call
    returns and the app's question is listed as a dialog), a combo box of Preferences; then what is refused."""
    keys = ["layer_height", "initial_layer_print_height", "only_one_wall_top", "seam_position"]
    result = {"steps": {}, "refusals": {}}
    steps, refusals = result["steps"], result["refusals"]
    desk_before = copy.visible_desktop()

    def settings():
        return client.call("settings_get", {"keys": keys})

    def ref_of(query, text, target="main"):
        return _ref_of(client, query, text, target)

    def timed(arguments):
        start = time.time()
        reply = client.call("widget_set", arguments)
        return reply, round(time.time() - start, 2)

    before = settings()
    result["before"] = before

    # 1. A text field of the process settings: the value arrives and the preset is marked modified.
    #    The field of a setting the preset does not hold modified yet (an earlier check may have set layer_height).
    key, label = next(((k, l) for k, l in (("layer_height", "Layer height"), ("initial_layer_print_height", "First layer height"))
                       if k not in before["modified"]), ("layer_height", "Layer height"))
    ref, line = ref_of(key, 'text "%s"' % label)
    want = "0.24" if before["values"].get(key) != "0.24" else "0.2"
    step = {"line": line, "option": key, "modified_before": before["modified"]}
    if ref:
        step["reply"], step["seconds"] = timed({"ref": ref, "value": want})
        got = _wait_for(settings, lambda s: s["values"].get(key) == want)
        step.update(value=got["values"].get(key), modified=got["modified"],
                    ok=got["values"].get(key) == want and key in got["modified"] and key not in before["modified"])
    steps["text_field_marks_preset_modified"] = step

    # 2. A checkbox, scrolled out of the sidebar at the start: scrolled into view, then toggled; asked again, nothing.
    ref, line = ref_of("only_one_wall_top", "] checkbox")
    step = {"line": line}
    if ref:
        was = before["values"].get("only_one_wall_top") == "1"
        step["reply"], step["seconds"] = timed({"ref": ref, "value": not was})
        got = _wait_for(settings, lambda s: (s["values"].get("only_one_wall_top") == "1") != was)
        ref, step["line_after"] = ref_of("only_one_wall_top", "] checkbox")
        step["again"] = client.call("widget_set", {"ref": ref, "value": not was}) if ref else {}
        step.update(value=got["values"].get("only_one_wall_top"),
                    ok=(got["values"].get("only_one_wall_top") == "1") != was and step["again"].get("changed") is False and
                    ("[checked]" in step["line_after"]) != was)
    steps["checkbox_toggles"] = step

    # 3. A combo box of the settings, by a row's label.
    ref, line = ref_of("seam_position", "] combo")
    step = {"line": line}
    if ref:
        label, value = ("Back", "back") if before["values"].get("seam_position") != "back" else ("Random", "random")
        step["reply"], step["seconds"] = timed({"ref": ref, "value": label})
        got = _wait_for(settings, lambda s: s["values"].get("seam_position") == value)
        step.update(value=got["values"].get("seam_position"), ok=got["values"].get("seam_position") == value and "options: " in line)
    steps["setting_combo_picks_a_row"] = step

    # 4. The process preset list: the pick switches the preset (read from app_state, not from the list).
    ref, line = ref_of("TabPresetComboBox", "] combo")
    step = {"line": line[:200]}
    if ref:
        now = client.call("app_state")["presets"]["process"]
        names = [p["name"] for p in client.call("preset_list", {"type": "process"})["presets"]]
        other = next((n for n in names if n != now), None)
        step.update(preset_before=now, picked=other)
        try:
            client.call("widget_set", {"ref": ref, "value": 0})
            step["heading_refused"] = False
        except McpError as err:
            step["heading_refused"] = "invalid_arguments" in str(err)
        if other:
            step["reply"], step["seconds"] = timed({"ref": ref, "value": other})
            state = _wait_for(lambda: client.call("app_state"), lambda s: s["presets"]["process"] == other or s["dialogs"])
            step["dialogs"] = [d.get("title") for d in state["dialogs"]]
            step["preset_after"] = state["presets"]["process"]
            step["ok"] = state["presets"]["process"] == other and step["heading_refused"]
    steps["preset_combo_switches_preset"] = step

    # 4b. A filament list of the sidebar: the first filament becomes another preset (Generic PETG, or the printer's
    # own first PETG where its list has no generic one, as a system printer's has not).
    first = (client.call("app_state")["presets"].get("filaments") or [""])[0]
    ref, line = None, ""
    for shown in dict.fromkeys(("Generic PLA", first, first.split(" @")[0])):  # the list shows a name without "@..."
        if shown and ref is None:
            ref, line = ref_of("PlaterPresetComboBox", '= "%s"' % shown)
    step = {"line": line[:160]}
    if ref:
        step["filaments_before"] = client.call("app_state")["presets"]["filaments"]
        options = re.search(r"\[options: ([^]]*)\]", line)
        options = [o.strip() for o in options.group(1).split(" | ")] if options else []
        petg = "Generic PETG" if "Generic PETG" in options or not options else \
            next((o for o in options if "PETG" in o and not o.startswith("-")), "Generic PETG")
        step["picked"] = petg
        try:
            step["reply"], step["seconds"] = timed({"ref": ref, "value": petg})
        except McpError as err:
            step["error"] = str(err)[:300]
        state = _wait_for(lambda: client.call("app_state"),
                          lambda s: s["presets"]["filaments"] != step["filaments_before"] or s["dialogs"])
        step["dialogs"] = [d.get("title") for d in state["dialogs"]]
        step["filaments_after"] = state["presets"]["filaments"]
        step["ok"] = "PETG" in " ".join(state["presets"]["filaments"]) and not state["dialogs"]
    steps["filament_combo_switches_filament"] = step

    # 5. A value the field refuses: the app asks in a modal dialog. The call has returned by then, and the dialog
    #    is listed and answered like any other.
    ref, line = ref_of("layer_height", 'text "Layer height"')
    step = {"line": line}
    if ref:
        step["reply"], step["seconds"] = timed({"ref": ref, "value": "5"})
        dialogs = _wait_dialogs(client, True)
        step["dialogs"] = [{"title": d.get("title"), "buttons": [b.get("label") for b in d.get("buttons", [])]} for d in dialogs]
        step["window_list"] = [w.get("title") for w in client.call("window_list")["windows"] if w.get("modal")]
        behind = None
        if dialogs:
            try:  # the main window's field, behind the dialog
                client.call("widget_set", {"ref": ref, "value": "0.2"})
                behind = False
            except McpError as err:
                behind = "dialog_open" in str(err)
            labels = [b.get("label") for b in dialogs[-1].get("buttons", [])]
            client.call("dialog_answer", {"button": "Adjust" if "Adjust" in labels else "cancel"})
        refusals["behind_a_dialog"] = behind
        step["dialogs_left"] = len(_wait_dialogs(client, False))
        step["value_after"] = settings()["values"].get("layer_height")
        step["ok"] = bool(dialogs) and bool(step["window_list"]) and step["seconds"] < 5 and step["dialogs_left"] == 0 and behind is True
    steps["dialog_from_a_set_does_not_hold_the_call"] = step

    # 6. A combo box of Preferences (a modal dialog): the choice is stored in the scratch data folder's conf.
    def stored_page():
        try:
            body = Path(datadir, "EdgeSlicer.conf").read_text(encoding="utf-8", errors="replace")
            body = body[:body.rindex("}") + 1]
            return json.loads(body).get("app", {}).get("default_page")
        except (OSError, ValueError):
            return None

    step = {"stored_before": stored_page()}
    item, _ = _ref_of(client, "menu_item", '"Preferences"')
    if item:
        client.call("widget_click", {"ref": item})
        opened = _wait_dialogs(client, True)
        ref, step["line"] = _ref_of(client, "Default Page", "] combo", "dialog")
        if opened and ref:
            index = 0 if "= \"Prepare\"" in step["line"] else 1
            step["reply"], step["seconds"] = timed({"ref": ref, "value": ("Home", "Prepare")[index]})
            time.sleep(1)
            _, step["line_after"] = _ref_of(client, "Default Page", "] combo", "dialog")
            try:
                client.call("widget_set", {"ref": ref, "value": "Nowhere"})
                refusals["no_such_row"] = False
            except McpError as err:
                refusals["no_such_row"] = "invalid_arguments" in str(err) and "Prepare" in str(err)
        if opened:
            client.call("dialog_answer", {"button": "close"})
            _wait_dialogs(client, False)
        if opened and ref:
            step["stored_after"] = _wait_for(stored_page, lambda v: v == str(index), 20)
            step["ok"] = step["stored_after"] == str(index) and step["stored_before"] != str(index)
    steps["preferences_combo_is_stored"] = step

    # What is refused, each with its code.
    def refused(name, arguments, *needles):
        try:
            client.call("widget_set", arguments)
            refusals[name] = False
        except McpError as err:
            refusals[name] = all(n in str(err) for n in needles)

    refused("stale_ref", {"ref": "w99999999", "value": "1"}, "stale_ref")
    ref, _ = ref_of("button", "] button")
    if ref:
        refused("a_button", {"ref": ref, "value": "1"}, "unsupported", "class")
    ref, result["disabled_line"] = ref_of("Bed type", "[disabled]")
    if ref:
        refused("disabled", {"ref": ref, "value": 0}, "disabled")
    ref, _ = ref_of("only_one_wall_top", "] checkbox")
    if ref:
        refused("not_true_or_false", {"ref": ref, "value": "maybe"}, "invalid_arguments")
    ref, _ = ref_of("layer_height", 'text "Layer height"')
    if ref:
        refused("bad_commit", {"ref": ref, "value": "0.2", "commit": "tab"}, "commit")
    ref, _ = _ref_of(client, "menu_item", '"Preferences"')
    if ref:
        refused("a_menu_item", {"ref": ref, "value": "1"}, "unsupported")

    result["after"] = settings()
    result["visible_desktop_before"] = desk_before
    # 7. The printer list, last: a heading is no choice, and another printer's row switches the printer. A data
    #    folder with one printer only has no such row, and the step is left out.
    printer = client.call("app_state")["presets"]["printer"]
    #    It is the first preset list of the sidebar. A system printer's row is its model ("Snapmaker J1") where
    #    app_state gives the preset ("Snapmaker J1 (0.4 nozzle)"), so the row in use is read from the line.
    ref, line = ref_of("PlaterPresetComboBox", "] combo")
    shown = line.split('= "', 1)[1].split('"', 1)[0] if '= "' in line else ""
    rows = [r.strip() for r in line.split("[options: ", 1)[1].split("]", 1)[0].split(" | ")] if "[options: " in line else []
    other = next((r for r in rows if not r.startswith("---") and "more)" not in r and r != shown), None)
    if ref and other:
        step = {"line": line[:260], "printer_before": printer, "picked": other}
        heading = next((i for i, r in enumerate(rows) if r.startswith("---")), None)
        if heading is not None:
            refused("a_heading_row", {"ref": ref, "value": heading}, "invalid_arguments")
        step["reply"], step["seconds"] = timed({"ref": ref, "value": other})
        state = _wait_for(lambda: client.call("app_state"), lambda s: s["presets"]["printer"] != printer or s["dialogs"])
        step["dialogs"] = [d.get("title") for d in state["dialogs"]]
        step["printer_after"] = state["presets"]["printer"]
        step["ok"] = state["presets"]["printer"].startswith(other) and state["presets"]["printer"] != printer and not state["dialogs"]
        steps["printer_combo_switches_printer"] = step

    result["visible_desktop_after"] = copy.visible_desktop()
    result["failed"] = [name for name, step in steps.items() if not step.get("ok")] + \
                       ["refusal " + name for name, good in refusals.items() if good is not True]
    ok = not result["failed"] and len(refusals) >= 8 and not result["visible_desktop_after"]["foreground_is_copy"]
    result["ok"] = bool(ok)
    report["set"] = result
    return bool(ok)


def _wait_dialogs(client, want, timeout=15):
    """Waits until app_state lists a dialog (want True) or none (want False); returns the dialogs."""
    end = time.time() + timeout
    dialogs = client.call("app_state")["dialogs"]
    while bool(dialogs) != want and time.time() < end:
        time.sleep(0.3)
        dialogs = client.call("app_state")["dialogs"]
    return dialogs


# How the app pictures one of its windows: PrintWindow on Windows, the window drawing itself on macOS.
WINDOW_SOURCE = "cache_display" if sys.platform == "darwin" else "print_window"


def check_screenshot(copy, client, report, out):
    """window_screenshot gives pictures of the copy's own windows, made inside the app, and saves nothing itself:

    * canvas: the 3D view at its own size, drawn (many colours), and different after the View menu's Top;
    * main: the main window, with the 3D view filled in where it sits;
    * dialog: Preferences, opened with widget_click, by the target `dialog` and by its ref from window_list;
    * main with the Home tab's web page showing;
    * the size limit (max_dim) and the refusals (stale ref, no dialog, an out-of-range max_dim);
    * no picture file under the data folder, and the visible desktop's foreground window and pointer unchanged.

    The pictures go to `out` for a person, or the agent, to look at: this check cannot tell a right picture from a
    wrong one that is merely colourful."""
    out = Path(out)
    result, ok = {"files": {}}, True
    desk_before = copy.visible_desktop()

    def shoot(name, target, **kw):
        info = client.screenshot(out / (name + ".png"), target, **kw)
        png = info.pop("png")
        info["stats"] = picture_stats(png)
        result["files"][name] = info
        return info, png

    def need(name, passed):
        nonlocal ok
        result.setdefault("asserts", {})[name] = bool(passed)
        ok = ok and bool(passed)

    need("tool_listed", "window_screenshot" in [tool["name"] for tool in client.tools()])

    # The 3D view. max_dim 2000 so the picture is the capture itself unless the canvas is larger than that.
    canvas_a, png_a = shoot("canvas_default", "canvas", max_dim=2000)
    need("canvas_source", canvas_a.get("source") == "framebuffer")
    need("canvas_size", canvas_a["width"] >= 300 and canvas_a["height"] >= 200 and
         (canvas_a["width"], canvas_a["height"]) != (512, 512))
    need("canvas_drawn", canvas_a["stats"]["colours"] >= 40 and canvas_a["stats"]["off_common"] >= 0.2)
    # The same view twice is the same picture, or close to it: the capture is stable enough to compare.
    _, png_again = shoot("canvas_default_again", "canvas", max_dim=2000)
    result["same_view_difference"] = picture_difference(png_a, png_again)
    need("canvas_stable", result["same_view_difference"] <= 0.02)
    ref, line = _ref_of(client, "menu_item", "] menu_item \"Top")
    result["view_item"] = line
    if ref is None:
        need("view_item_listed", False)
    else:
        result["view_click"] = client.call("widget_click", {"ref": ref})
        time.sleep(1.5)
        canvas_b, png_b = shoot("canvas_top", "canvas", max_dim=2000)
        result["view_change_difference"] = picture_difference(png_a, png_b)
        need("canvas_changes_with_view", result["view_change_difference"] >= 0.05)
        need("canvas_top_drawn", canvas_b["stats"]["colours"] >= 20)

    # The main window, with the 3D view in it.
    windows = client.call("window_list")["windows"]
    main_entry = next((w for w in windows if w.get("kind") == "main"), {})
    main, png_main = shoot("main", "main", max_dim=2000)
    result["main_window"] = {key: main_entry.get(key) for key in ("width", "height", "state")}
    need("main_source", main.get("source") == WINDOW_SOURCE)
    need("main_size", main["width"] >= 600 and abs(main["width"] - (main_entry.get("width") or 0)) <= 40)
    need("main_drawn", main["stats"]["colours"] >= 60)
    need("main_canvas_filled", not main.get("approximate"))
    # The middle of the right half is the 3D view: it must not be the blank area PrintWindow alone leaves.
    result["main_canvas_area"] = picture_stats(png_main, (0.45, 0.3, 0.95, 0.8))
    need("main_canvas_area_drawn", result["main_canvas_area"]["colours"] >= 20)
    # The size limit: the default is 1280 on the long edge, and 256 is the least.
    small, _ = shoot("main_256", "main", max_dim=256)
    need("max_dim_256", max(small["image_width"], small["image_height"]) == 256 and small["stats"]["width"] == small["image_width"])
    default, _ = shoot("main_default", "main")
    need("max_dim_default", max(default["image_width"], default["image_height"]) <= 1280)

    # Refusals.
    refusals = {}
    for name, arguments, code in (("stale_ref", {"target": "w99999999"}, "stale_ref"), ("no_dialog", {"target": "dialog"}, "no_dialog"),
                                  ("max_dim_low", {"target": "main", "max_dim": 10}, ""),
                                  ("max_dim_high", {"target": "main", "max_dim": 100000}, ""),
                                  ("save_path", {"target": "main", "save_path": str(out / "never.png")}, "")):
        try:
            client.call("window_screenshot", arguments)
            refusals[name] = False
        except McpError as err:
            refusals[name] = code in str(err)
    result["refusals"] = refusals
    need("refusals", all(refusals.values()))
    need("no_caller_path_written", not (out / "never.png").exists())

    # A wx dialog: Preferences, opened by a click inside the app.
    ref, line = _ref_of(client, "menu_item", "Preferences")
    result["preferences_item"] = line
    if ref is None:
        need("preferences_listed", False)
    else:
        client.call("widget_click", {"ref": ref})
        dialogs = _wait_dialogs(client, True)
        result["dialogs_open"] = dialogs
        need("preferences_open", bool(dialogs))
        if dialogs:
            dialog, _ = shoot("dialog_preferences", "dialog", max_dim=2000)
            need("dialog_source", dialog.get("source") == WINDOW_SOURCE)
            need("dialog_drawn", dialog["stats"]["colours"] >= 15 and dialog["width"] >= 200 and dialog["height"] >= 150)
            listed = [w for w in client.call("window_list")["windows"] if w.get("modal") and w.get("ref")]
            result["dialog_window"] = listed[-1] if listed else None
            if listed:
                by_ref, _ = shoot("dialog_by_ref", listed[-1]["ref"], max_dim=2000)
                need("named_window", (by_ref["width"], by_ref["height"]) == (dialog["width"], dialog["height"]))
                need("dialog_matches_window_list", abs(dialog["width"] - listed[-1]["width"]) <= 40)
            else:
                need("named_window", False)
            # The main window is still pictured while a dialog is open: the tool only reads.
            behind, _ = shoot("main_behind_dialog", "main")
            need("main_behind_dialog", behind["stats"]["colours"] >= 60)
            try:
                client.call("dialog_answer", {"button": "close"})
            except McpError as err:
                result["dialog_close_error"] = str(err)[:300]
            need("dialog_closed", not _wait_dialogs(client, False))

    # A web page: the Home tab is a web view. The picture is for looking at; the check is only that the tab's area
    # is not one flat colour.
    tabs = [l.strip() for l in client.call("widget_list", {"query": "tab", "target": "main", "max_nodes": 2000}).get("tree", "").splitlines()
            if "] tab " in l]
    result["tabs"] = tabs[:16]
    # The Home tab shows an icon and no text: it is the main notebook's first tab, before Prepare.
    ref, line = _ref_of(client, "tab", "\"Home\"", "main")
    prepare = next((i for i, l in enumerate(tabs) if "Prepare\"" in l), -1)
    if ref is None and prepare > 0:
        line = tabs[prepare - 1]
        ref = line[1:line.index("]")]
    result["home_tab"] = line
    if ref is None:
        result["home_tab_note"] = "no Home tab listed; the web page check did not run"
    else:
        client.call("widget_click", {"ref": ref})
        time.sleep(4)
        home, png_home = shoot("main_home", "main", max_dim=2000)
        result["home_area"] = picture_stats(png_home, (0.1, 0.2, 0.9, 0.9))
        need("home_page_drawn", result["home_area"]["colours"] >= 15)
        try:
            client.call("window_screenshot", {"target": "canvas"})
            result["canvas_on_home"] = "pictured"
        except McpError as err:
            result["canvas_on_home"] = str(err)[:200]
        need("canvas_refused_off_tab", "not_shown" in result["canvas_on_home"])

    # The app wrote no picture: nothing but the caller's side saved one.
    mcp_dir = Path(copy.datadir) / "mcp"
    result["mcp_dir"] = sorted(p.name for p in mcp_dir.iterdir()) if mcp_dir.is_dir() else []
    need("app_saved_no_picture", not [name for name in result["mcp_dir"] if name.lower().endswith((".png", ".jpg", ".bmp"))])
    result["visible_desktop_before"] = desk_before
    result["visible_desktop_after"] = copy.visible_desktop()
    need("visible_desktop_untouched", not result["visible_desktop_after"]["foreground_is_copy"] and
         result["visible_desktop_after"]["foreground"] == desk_before["foreground"])
    result["ok"] = ok
    report["screenshot"] = result
    return ok


SEND_PRESET = "MCP test J1"
SEND_MODEL_PRESET = "Snapmaker J1 (0.4 nozzle)"
# TEST-NET-1 (RFC 5737): an address reserved for documentation, never a real device. The cut must refuse it before
# any connection is tried, so nothing is sent there either way.
SEND_HOST = "192.0.2.1"

# Tools whose names say they move files or jobs out (export, send, print, upload). None may exist, except the ones the
# owner allowed by name: export_gcode (D1, 2026-12-18) writes .gcode / .gcode.3mf into <datadir>/mcp/out only. Sending
# to a printer stays forbidden.
OUTBOUND_TOOL_PATTERN = re.compile(r"export|send|print|upload", re.IGNORECASE)
# The others here reach no printer: a pretend one in the copy's own window, and the copy's private hub.
ALLOWED_OUTBOUND_TOOLS = frozenset({"export_gcode", "pretend_printer_load", "pretend_printer_report", "pretend_printer_state",
                                    "pretend_printer_remove", "private_hub_printers"})


def outbound_tools(names):
    """The tool names that look like an export, send, print or upload and are not allowed by name."""
    return [n for n in names if OUTBOUND_TOOL_PATTERN.search(n) and n not in ALLOWED_OUTBOUND_TOOLS]


def _code(err):
    """The refusal's code from a tool error's text, or ''."""
    found = re.search(r'"code"\s*:\s*"([a-z_]+)"', str(err))
    return found.group(1) if found else ""


def _job(client, name, arguments=None, answers=("yes", "ok", "close"), wait_s=900, seen=None):
    """A command that may outlast its reply or be held up by a dialog: waits for the job, and answers each dialog
    the app opens meanwhile with the first of `answers` it has. `seen` collects what was met on the way."""
    reply = client.call(name, arguments or {})
    end = time.time() + wait_s
    while isinstance(reply, dict) and reply.get("status") in ("running", "blocked_by_dialog") and "job" in reply:
        if time.time() > end:
            raise McpError("%s did not end in %d s" % (name, wait_s))
        if reply["status"] == "blocked_by_dialog":
            dialogs = reply.get("dialogs") or client.call("app_state")["dialogs"]
            if seen is not None:
                seen.append({"tool": name, "blocked_by_dialog": [{k: d.get(k) for k in ("title", "class", "native", "buttons")} for d in dialogs]})
            top = dialogs[-1] if dialogs else {}
            labels = [str(b.get("label", "")).lower().replace("&", "") for b in top.get("buttons", [])]
            pick = next((a for a in answers if a in labels), None) or (answers[0] if answers else "ok")
            client.call("dialog_answer", {"button": pick})
            time.sleep(0.5)
        reply = client.call("app_wait", {"for": "job", "job": reply["job"], "timeout_s": 40})
    return reply


def _sha(path):
    import hashlib
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def _plant_setting(source, target, key, value):
    """Copies the project `source` to `target` with `key` set to `value` in its project settings. True if the
    settings entry was found and rewritten."""
    import zipfile
    planted = False
    with zipfile.ZipFile(source) as src, zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as dst:
        for item in src.infolist():
            data = src.read(item.filename)
            if item.filename == "Metadata/project_settings.config":
                settings = json.loads(data.decode("utf-8"))
                settings[key] = value
                data, planted = json.dumps(settings, indent=4).encode("utf-8"), True
            dst.writestr(item.filename, data)
    return planted


def check_commands(copy, client, report, out, with_printer=False):
    """Phase 5: the project, object, plate, preset and settings commands, as one loop on a scratch data folder.

    * project_import a Benchy from the copy's own resources, object_list, object_select (seen in a canvas picture);
    * settings_set a process value and read it back with settings_get;
    * plate_slice, wait for done, view_set preview, a canvas picture of the Preview;
    * project_save into <datadir>/mcp/out, project_new, project_open of the saved file;
    * the file rules: a path on another machine, an address, a sliced file, a relative path, an .svg and a .zip are refused
      before anything is opened; a save takes a name only; a file opened from outside the data folder is not written
      by the app's own File > Save;
    * settings_set refuses the keys of a printer's address, a program and a file; a dialog met inside a command
      comes back as blocked_by_dialog and dialog_answer ends it;
    * with_printer (the preset of --seed-send-preset): preset_select the test printer, whose address is a reserved
      test address, slice, and leave the outbound check to show nothing reached out.

    Pictures and the sliced G-code go to `out`."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    result, ok, met = {"files": {}, "steps": {}}, True, []
    report["commands"] = result
    result["dialogs_met"] = met

    def need(name, passed):
        nonlocal ok
        result.setdefault("asserts", {})[name] = bool(passed)
        ok = ok and bool(passed)

    def shoot(name):
        info = client.screenshot(out / (name + ".png"), "canvas", max_dim=2000)
        png = info.pop("png")
        info["stats"] = picture_stats(png)
        result["files"][name] = info
        return info, png

    def refused(name, arguments, code):
        try:
            reply = _job(client, name, arguments, seen=met)
            return False, {"reply": reply}
        except McpError as err:
            return _code(err) == code, {"error": str(err)[:300]}

    datadir = Path(copy.datadir).resolve()
    benchy = resources_dir(copy.exe) / "handy_models" / "3DBenchy.3mf"
    names = [tool["name"] for tool in client.tools()]
    wanted = ["project_new", "project_open", "project_import", "project_save", "project_list", "project_select", "project_close",
              "object_list", "object_select", "plate_list", "plate_select",
              "plate_slice", "job_cancel", "view_set", "window_set", "vendor_list", "preset_add_system",
              "preset_list", "preset_select", "settings_get", "settings_set",
              "get_layer_height_profile", "set_layer_height_profile", "object_menu", "object_menu_click"]
    need("tools_listed", all(name in names for name in wanted))
    need("no_export_or_send_tool", not outbound_tools(names))
    need("benchy_there", benchy.is_file())

    # ---- refusals that touch nothing --------------------------------------------------------------
    unc = "\\\\" + SEND_HOST + "\\share\\cube.3mf"
    refusals = {}
    for label, name, arguments, code in (
            ("open_unc", "project_open", {"path": unc}, "network_path"),
            ("open_unc_slashes", "project_open", {"path": "//" + SEND_HOST + "/share/cube.3mf"}, "network_path"),
            ("open_device_path", "project_open", {"path": "\\\\?\\" + str(benchy)}, "network_path"),
            ("open_url", "project_open", {"path": "https://example.com/cube.3mf"}, "url"),
            ("open_file_url", "project_open", {"path": "file:///" + str(benchy).replace("\\", "/")}, "url"),
            ("open_relative", "project_open", {"path": "cube.3mf"}, "relative_path"),
            ("open_missing_sliced", "project_open", {"path": str(out / "no_such_file.gcode.3mf")}, "no_such_file"),
            ("import_sliced", "project_import", {"path": str(out / "plate_1.gcode.3mf")}, "unsupported_type"),
            ("open_missing_gcode", "project_open", {"path": str(out / "no_such_file.gcode")}, "no_such_file"),
            ("open_gcode_unc", "project_open", {"path": unc.replace(".3mf", ".gcode")}, "network_path"),
            ("layer_command_unshown", "layer_command", {"action": "add", "layer": 2, "type": "pause"}, "not_shown"),
            ("gcode_text_unsliced", "get_gcode_text", {}, "not_sliced"),
            ("layer_shape_no_object", "get_layer_shape", {"object": 0, "layer": 1}, "no_such_object"),
            ("notification_gone", "widget_click", {"ref": "n999999999.close"}, "stale_ref"),
            ("open_stl_as_project", "project_open", {"path": str(out / "cube.stl")}, "unsupported_type"),
            ("open_missing", "project_open", {"path": str(out / "no_such_file.3mf")}, "no_such_file"),
            ("import_unc", "project_import", {"path": unc.replace(".3mf", ".stl")}, "network_path"),
            ("import_svg", "project_import", {"path": str(out / "cube.svg")}, "unsupported_type"),
            ("import_zip", "project_import", {"path": str(out / "cube.zip")}, "unsupported_type"),
            ("save_path", "project_save", {"name": str(out / "never.3mf")}, "invalid_name"),
            ("save_up", "project_save", {"name": "..\\never"}, "invalid_name"),
            ("save_empty_project", "project_save", {"name": "empty"}, "empty_project"),
            ("export_path", "export_gcode", {"name": str(out / "never.gcode")}, "invalid_name"),
            ("export_up", "export_gcode", {"name": "..\\never"}, "invalid_name"),
            ("export_device", "export_gcode", {"name": "nul"}, "invalid_name"),
            ("export_empty_project", "export_gcode", {"name": "empty"}, "empty_project"),
            ("slice_empty", "plate_slice", {}, "plate_empty"),
            ("slice_negative", "plate_slice", {"plates": -1}, "no_such_plate"),
            ("slice_huge", "plate_slice", {"plates": 4000000000}, "no_such_plate"),
            ("slice_fraction", "plate_slice", {"plates": 1.5}, "invalid_argument"),
            ("slice_list", "plate_slice", {"plates": [0]}, "invalid_argument"),
            ("preview_unsliced", "view_set", {"tab": "preview"}, "not_sliced"),
            ("set_print_host", "settings_set", {"scope": "printer", "values": {"print_host": SEND_HOST}}, "refused_key"),
            ("set_host_type", "settings_set", {"scope": "printer", "values": {"host_type": "octoprint"}}, "refused_key"),
            ("set_apikey", "settings_set", {"scope": "printer", "values": {"printhost_apikey": "x"}}, "refused_key"),
            ("set_post_process", "settings_set", {"values": {"post_process": "calc.exe"}}, "refused_key"),
            ("set_bed_model", "settings_set", {"scope": "printer", "values": {"bed_custom_model": unc}}, "refused_key"),
            ("set_unknown", "settings_set", {"values": {"no_such_setting": "1"}}, "unknown_key"),
            ("set_preference", "settings_set", {"values": {"auto_generate_gradients": "true"}}, "unknown_key"),
            ("set_bad_value", "settings_set", {"values": {"wall_loops": "many"}}, "invalid_value"),
            ("select_missing", "preset_select", {"type": "printer", "name": "No such printer"}, "no_such_preset"),
            ("vendor_up", "preset_add_system", {"vendor": "../../resources/profiles/BBL"}, "no_such_vendor"),
            ("vendor_case", "preset_add_system", {"vendor": "bbl"}, "no_such_vendor"),
            ("object_missing", "object_select", {"objects": [99]}, "no_such_object"),
            ("plate_missing", "plate_select", {"plate": 99}, "no_such_plate")):
        passed, detail = refused(name, arguments, code)
        refusals[label] = dict(detail, passed=passed)
    result["refusals"] = refusals
    need("refusals", all(item["passed"] for item in refusals.values()))
    need("nothing_written_outside", not (out / "never.3mf").exists() and not (out.parent / "never.3mf").exists())
    need("still_empty", client.call("app_state")["objects"] == 0)

    # ---- a real printer: a scratch data folder starts on "Default Printer", which cannot slice ----
    printers = client.call("preset_list", {"type": "printer"})
    result["steps"]["printers"] = {"names": [p["name"] for p in printers["presets"]][:20], "selection": printers["selection"]}
    processes_before = [p["name"] for p in client.call("preset_list", {"type": "process", "limit": 2000})["presets"]]
    system = next((p["name"] for p in printers["presets"] if p["system"] and p["name"] == SEND_MODEL_PRESET), None)
    need("system_printer_listed", system is not None)
    if system:
        picked = _job(client, "preset_select", {"type": "printer", "name": system}, seen=met)
        result["steps"]["printer_select"] = picked
        need("system_printer_selected", picked.get("selection", {}).get("printer") == system)
        time.sleep(3.0)
        client.call("app_wait", {"for": "idle", "timeout_s": 40})
        # A process the selector offered for the printer before and does not offer for this one is refused, as the
        # selector would not let it be picked; one it does offer is selected.
        processes_now = client.call("preset_list", {"type": "process", "limit": 2000})
        offered = [p["name"] for p in processes_now["presets"]]
        unfit = next((name for name in processes_before if name not in offered), None)
        step = {"offered": len(offered), "unfit": unfit}
        if unfit:
            passed, detail = refused("preset_select", {"type": "process", "name": unfit, "unsaved": "discard"}, "incompatible")
            step["refusal"] = dict(detail, passed=passed)
            need("unfit_process_refused", passed)
            need("unfit_process_not_selected", client.call("preset_list", {"type": "process", "limit": 1})["selection"].get("process") ==
                 processes_now["selection"].get("process"))
        else:
            step["note"] = "every process offered before fits this printer too: nothing to refuse"
        result["steps"]["process_incompatible"] = step

    # ---- import, list, select ---------------------------------------------------------------------
    imported = _job(client, "project_import", {"path": str(benchy)}, seen=met)
    result["steps"]["import"] = imported
    need("imported", isinstance(imported, dict) and len(imported.get("added", [])) >= 1)
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    objects = client.call("object_list")["objects"]
    result["steps"]["objects"] = objects
    need("object_listed", len(objects) >= 1 and objects[0]["plate"] == 0 and objects[0]["size_mm"] and objects[0]["size_mm"][2] > 10)
    client.call("object_select", {"objects": []})
    time.sleep(1.0)
    _, png_plain = shoot("prepare_unselected")
    selected = _job(client, "object_select", {"objects": [0]})
    result["steps"]["select"] = selected
    need("selected", selected.get("selected") == [0])
    time.sleep(1.0)
    _, png_selected = shoot("prepare_selected")
    result["selection_difference"] = picture_difference(png_plain, png_selected)
    need("selection_shows", result["selection_difference"] >= 0.002)
    need("list_says_selected", client.call("object_list")["objects"][0]["selected"] is True)
    plates = client.call("plate_list")
    result["steps"]["plates_before"] = plates
    need("plate_listed", plates["plates"][0]["printable"] and not plates["plates"][0]["sliced"])

    # ---- settings -----------------------------------------------------------------------------------
    before = client.call("settings_get", {"keys": ["layer_height", "wall_loops"]})
    target = "0.28" if before["values"].get("layer_height") != "0.28" else "0.24"
    changed = _job(client, "settings_set", {"values": {"layer_height": target}}, seen=met)
    after = client.call("settings_get", {"keys": ["layer_height"]})
    modified = client.call("settings_get")
    result["steps"]["settings"] = {"before": before, "set": changed, "after": after, "modified": modified}
    need("setting_read_back", after["values"].get("layer_height") == target and "layer_height" in after["modified"])
    need("setting_listed_modified", modified["values"].get("layer_height") == target)
    presets = client.call("preset_list", {"type": "process", "limit": 50})
    result["steps"]["preset_list"] = {"count": len(presets["presets"]), "omitted": presets["omitted"], "selection": presets["selection"]}
    need("presets_listed", len(presets["presets"]) >= 1 and presets["selection"]["dirty"]["process"] is True)

    # ---- a dialog met inside a command --------------------------------------------------------------
    raw = client.call("settings_set", {"values": {"spiral_mode": "1"}})
    dialog_step = {"reply_status": raw.get("status") if isinstance(raw, dict) else None}
    if isinstance(raw, dict) and raw.get("status") == "blocked_by_dialog":
        dialog_step["dialogs"] = [{k: d.get(k) for k in ("title", "class", "native", "buttons")} for d in raw.get("dialogs", [])]
        dialog_step["note"] = raw.get("note")
        dialog_step["state_dialogs"] = _wait_dialogs(client, True, 5)
        dialog_step["windows"] = client.call("window_list")["windows"]
        # A change behind the dialog is refused, the dialog is answered inside the app, and the job then ends.
        try:
            client.call("plate_select", {"plate": 0})
            dialog_step["mutate_refused"] = False
        except McpError as err:
            dialog_step["mutate_refused"] = True
            dialog_step["mutate_error"] = str(err)[:200]
        client.call("dialog_answer", {"button": "no"})
        dialog_step["job_result"] = _job(client, "app_wait", {"for": "job", "job": raw["job"], "timeout_s": 40}, answers=("no", "ok"), seen=met)
        dialog_step["dialogs_after"] = _wait_dialogs(client, False)
        need("dialog_names_itself", bool(dialog_step["dialogs"]) and dialog_step["mutate_refused"] and not dialog_step["dialogs_after"])
    else:
        dialog_step["note"] = "no dialog opened for spiral_mode: blocked_by_dialog was not exercised in this run"
        dialog_step["reply"] = raw
    result["steps"]["dialog_in_command"] = dialog_step
    spiral = client.call("settings_get", {"keys": ["spiral_mode"]})["values"].get("spiral_mode")
    result["steps"]["spiral_after"] = spiral
    if spiral == "1":
        _job(client, "settings_set", {"values": {"spiral_mode": "0"}}, answers=("yes", "ok"), seen=met)
    client.call("app_wait", {"for": "idle", "timeout_s": 40})

    # ---- a slice stopped by job_cancel ---------------------------------------------------------------
    stopped = {}

    def slice_to_stop():
        try:
            stopped["reply"] = client.call("plate_slice", {"plates": "current"})
        except McpError as err:
            stopped["error"] = str(err)[:300]

    need("cancel_refuses_idle_job", refused("job_cancel", {"job": "j0"}, "not_running")[0])
    # A click on a main-window element is let through while nothing runs and refused while the slice holds the
    # project. The element is the Prepare tab, which is the one shown: a click that got through would change nothing.
    tab_ref, tab_line = _ref_of(client, "tab", "Prepare\"", "main")
    click = {"element": tab_line}
    if tab_ref:
        try:
            click["idle"] = client.call("widget_click", {"ref": tab_ref})
        except McpError as err:
            click["idle_error"] = str(err)[:300]
    worker = threading.Thread(target=slice_to_stop, daemon=True)
    worker.start()
    for _ in range(100):
        if client.call("plate_list").get("slicing") or not worker.is_alive():
            break
        time.sleep(0.1)
    if tab_ref:
        try:
            click["during_slice"] = client.call("widget_click", {"ref": tab_ref})
        except McpError as err:
            click["during_slice_error"] = str(err)[:300]
        click["still_slicing"] = worker.is_alive()
    result["steps"]["click_during_slice"] = click
    need("click_passes_when_idle", "idle" in click)
    need("click_refused_during_slice", click.get("still_slicing") is True and "Busy" in click.get("during_slice_error", ""))
    stopped["was_slicing"] = worker.is_alive()
    stopped["cancel"] = client.call("job_cancel")
    worker.join(60)
    stopped["call_ended"] = not worker.is_alive()
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    stopped["plate_after"] = client.call("plate_list")
    result["steps"]["slice_stopped"] = stopped
    reply = stopped.get("reply") if isinstance(stopped.get("reply"), dict) else {}
    need("cancel_met_a_running_slice", stopped["was_slicing"] and stopped["cancel"].get("was_running") is True)
    need("cancelled_call_ended", stopped["call_ended"] and (reply.get("cancelled") is True or "cancelled" in stopped.get("error", "")))
    need("cancelled_slice_stopped", stopped["plate_after"].get("slicing") is False and stopped["plate_after"]["plates"][0].get("sliced") is False)

    # ---- slice, preview -----------------------------------------------------------------------------
    started = time.time()
    sliced = _job(client, "plate_slice", {"plates": "current"}, seen=met)
    result["steps"]["slice"] = dict(sliced, seconds=round(time.time() - started, 1)) if isinstance(sliced, dict) else sliced
    plate = (sliced.get("plates") or [{}])[0] if isinstance(sliced, dict) else {}
    need("sliced", isinstance(sliced, dict) and sliced.get("status") == "done" and sliced.get("ok") is True and plate.get("outcome") == "ok")
    need("slice_stats", plate.get("time_s", 0) > 60 and plate.get("filament_g", 0) > 1)
    listed = client.call("plate_list")["plates"][0]
    result["steps"]["plate_after"] = listed
    need("plate_says_sliced", listed["sliced"] is True)
    gcode = Path(listed.get("gcode_file") or "")
    if gcode.is_file():
        shutil.copyfile(gcode, out / "gui_plate.gcode")
        result["files"]["gui_plate.gcode"] = {"bytes": gcode.stat().st_size}
    need("gcode_readable", gcode.is_file() and gcode.stat().st_size > 100000)
    _, png_prepare = shoot("prepare_after_slice")
    result["steps"]["view"] = _job(client, "view_set", {"tab": "preview"})
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    time.sleep(3.0)
    preview, png_preview = shoot("preview")
    # Against the Prepare picture from before the slice: the app may show the Preview by itself once a slice ends.
    result["preview_difference"] = picture_difference(png_selected, png_preview)
    need("preview_drawn", preview["stats"]["colours"] >= 40)
    need("preview_differs_from_prepare", result["preview_difference"] >= 0.03)
    need("preview_kept_the_slice", client.call("plate_list")["plates"][0]["sliced"] is True)
    _job(client, "view_set", {"tab": "prepare"})
    client.call("app_wait", {"for": "idle", "timeout_s": 40})

    # ---- save, new, open ----------------------------------------------------------------------------
    saved = _job(client, "project_save", {"name": "mcp_loop", "overwrite": True}, seen=met)
    result["steps"]["save"] = saved
    saved_path = Path(saved.get("project", "")) if isinstance(saved, dict) else Path("")
    need("saved_under_datadir", saved_path.is_file() and saved_path.resolve().parent == (datadir / "mcp" / "out").resolve() and saved_path.stat().st_size > 10000)
    passed, detail = refused("project_save", {"name": "mcp_loop"}, "exists")  # the project's own file: allowed
    result["steps"]["save_again"] = detail
    passed, detail = refused("project_new", {}, "unsaved_changes")
    result["steps"]["new_refused"] = detail
    need("new_refuses_unsaved", passed)
    fresh = _job(client, "project_new", {"discard": True}, seen=met)
    result["steps"]["new"] = fresh
    need("new_is_empty", fresh.get("objects") == 0)
    opened = _job(client, "project_open", {"path": str(saved_path), "discard": True}, seen=met)
    result["steps"]["open"] = opened
    opened_path = Path(opened.get("project", "")) if isinstance(opened, dict) else Path("")
    need("reopened", isinstance(opened, dict) and opened.get("objects", 0) >= 1)
    need("opened_a_copy", opened_path.is_file() and (datadir / "mcp" / "in").resolve() in opened_path.resolve().parents)
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    reread = client.call("settings_get", {"keys": ["layer_height"]})
    result["steps"]["setting_after_reopen"] = reread
    need("project_kept_the_setting", reread["values"].get("layer_height") == target)

    # ---- a project that carries a script: removed on open, and nobody is asked ----------------------
    scripted = out / "scripted" / "scripted.3mf"
    scripted.parent.mkdir(parents=True, exist_ok=True)
    planted = _plant_setting(saved_path, scripted, "post_process", ["no_such_program_for_this_test --flag"])
    step = {"planted": planted}
    if planted:
        step["open"] = _job(client, "project_open", {"path": str(scripted), "discard": True}, seen=met)
        client.call("app_wait", {"for": "idle", "timeout_s": 40})
        step["dialogs"] = client.call("app_state")["dialogs"]
        step["value"] = client.call("settings_get", {"keys": ["post_process"]})["values"].get("post_process")
    result["steps"]["scripted_project"] = step
    need("script_planted", planted)
    need("script_project_opened", isinstance(step.get("open"), dict) and step["open"].get("objects", 0) >= 1)
    need("script_not_asked_about", step.get("dialogs") == [])
    need("script_removed", planted and step.get("value") in ("", [], None))

    # ---- a file from outside the data folder is never written ---------------------------------------
    outside = out / "outside" / "outside_benchy.3mf"
    outside.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(saved_path, outside)
    digest, stamp = _sha(outside), outside.stat().st_mtime_ns
    opened2 = _job(client, "project_open", {"path": str(outside), "discard": True}, seen=met)
    copy_path = Path(opened2.get("project", ""))
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    _job(client, "project_import", {"path": str(benchy)}, seen=met)  # an edit, so there is something to save
    _job(client, "settings_set", {"values": {"wall_loops": "4"}}, seen=met)
    client.call("app_wait", {"for": "idle", "timeout_s": 40})
    copy_stamp = copy_path.stat().st_mtime_ns if copy_path.is_file() else 0
    pickers_before = client.call("app_state")["agent_test_mode"]["refused"]
    ref, line = _ref_of(client, "menu_item", "Save Project")
    step = {"source": str(outside), "project": str(copy_path), "menu_item": line, "dirty_before": client.call("app_state").get("project", {})}
    if ref:
        step["click"] = client.call("widget_click", {"ref": ref})
        time.sleep(3.0)
        step["dialogs"] = client.call("app_state")["dialogs"]
        for _ in step["dialogs"]:
            client.call("dialog_answer", {"button": "ok"})
            time.sleep(0.5)
    step["source_unchanged"] = _sha(outside) == digest and outside.stat().st_mtime_ns == stamp
    step["copy_written"] = copy_path.is_file() and copy_path.stat().st_mtime_ns != copy_stamp
    step["folder"] = sorted(p.name for p in outside.parent.iterdir())
    step["refused_delta"] = client.call("app_state")["agent_test_mode"]["refused"] - pickers_before
    result["steps"]["outside_file"] = step
    need("outside_copy_opened", copy_path.is_file() and (datadir / "mcp" / "in").resolve() in copy_path.resolve().parents)
    need("save_item_found", bool(ref))
    need("outside_file_untouched", step["source_unchanged"] and step["folder"] == ["outside_benchy.3mf"])
    need("app_save_went_to_the_copy", step["copy_written"])

    # ---- a printer preset with an address: selected and sliced, nothing reaches out -----------------
    if with_printer:
        printer = {}
        printer["new"] = _job(client, "project_new", {"discard": True}, seen=met)
        printer["listed"] = [p["name"] for p in client.call("preset_list", {"type": "printer", "query": "MCP"})["presets"]]
        printer["refuse"] = refused("preset_select", {"type": "printer", "name": SEND_PRESET}, "unsaved_changes")[1] \
            if client.call("preset_list", {"type": "printer", "limit": 1})["selection"]["dirty"]["process"] else None
        printer["select"] = _job(client, "preset_select", {"type": "printer", "name": SEND_PRESET, "unsaved": "discard"}, seen=met)
        time.sleep(4.0)
        client.call("app_wait", {"for": "idle", "timeout_s": 40})
        printer["host"] = client.call("settings_get", {"scope": "printer", "keys": ["print_host", "printhost_apikey"]})
        printer["import"] = _job(client, "project_import", {"path": str(benchy)}, seen=met)
        client.call("app_wait", {"for": "idle", "timeout_s": 40})
        printer["slice"] = _job(client, "plate_slice", {}, seen=met)
        time.sleep(3.0)
        printer["log_refusals"] = [l.split("]:", 1)[-1] for l in client.call("app_log", {"lines": 400, "level": "warning"})["lines"]
                                   if "Refused in agent test mode" in l][-12:]
        result["steps"]["printer"] = printer
        need("printer_selected", printer["select"].get("selection", {}).get("printer") == SEND_PRESET)
        need("printer_host_is_test_address", printer["host"]["values"].get("print_host") == SEND_HOST and
             printer["host"].get("refused") == ["printhost_apikey"])
        need("printer_plate_sliced", isinstance(printer["slice"], dict) and printer["slice"].get("status") == "done")

    # ---- what is under <datadir>/mcp, and the visible desktop ---------------------------------------
    result["mcp_folder"] = sorted(str(p.relative_to(datadir / "mcp")).replace("\\", "/") for p in (datadir / "mcp").rglob("*") if p.is_file())
    result["agent_test_mode"] = client.call("app_state")["agent_test_mode"]
    result["asserts_failed"] = [name for name, good in result["asserts"].items() if not good]
    return ok


# ---- the main window's size -------------------------------------------------------------------

# A copy starts with the main window as large as its data folder's EdgeSlicer.conf says, 1200x800 when it says
# nothing. That has no room for Slice plate, Print and the tab gear, which widget_click then refuses (not_shown), so
# start and run set a size with room for them unless told to keep what is there.
WINDOW_DEFAULT = "1700x900"


def parse_window(text):
    """--window: (width, height) for "WxH", None for "keep". Raises ValueError for anything else."""
    if text == "keep":
        return None
    found = re.fullmatch(r"(\d{3,5})x(\d{3,5})", text)
    if not found:
        raise ValueError("--window takes WxH (for example %s) or keep" % WINDOW_DEFAULT)
    width, height = int(found.group(1)), int(found.group(2))
    if not (640 <= width <= 16000 and 480 <= height <= 16000):
        raise ValueError("--window: a width from 640 to 16000 and a height from 480 to 16000")
    return width, height


def conf_checksum(body):
    """The checksum line's digits for a conf body, as the app writes them: the MD5 of the text up to its last brace,
    read as text (line ends as LF)."""
    return hashlib.md5(body.replace(b"\r\n", b"\n")).hexdigest().upper().encode("ascii")


def set_window(datadir, exe, size):
    """Sets the main window's size in the scratch data folder's EdgeSlicer.conf before the copy starts: only the
    `window_mainframe` value, every other byte kept (the checksum line follows the edit when it was right before).
    A folder without a conf gets one that holds this key alone. `size` None (keep) changes nothing. Returns what it
    did, for the log. Only a file under datadir, and never a folder with real profiles."""
    datadir = check_datadir(datadir, exe)  # before the first write
    if size is None:
        return "kept"
    value = ("40; 40; %d; %d; 0" % size).encode("ascii")  # x; y; width; height; maximized
    conf = datadir / "EdgeSlicer.conf"
    if not conf.is_file():
        datadir.mkdir(parents=True, exist_ok=True)
        conf.write_bytes(b'{\n    "app": {\n        "window_mainframe": "' + value + b'"\n    }\n}\n')
        return "%dx%d (conf created)" % size
    raw = conf.read_bytes()
    end = raw.rfind(b"}") + 1
    body, tail = raw[:end], raw[end:]
    line_end = b"\r\n" if b"\r\n" in body else b"\n"
    key = re.compile(rb'("window_mainframe"\s*:\s*")[^"]*(")')
    app = re.search(rb'"app"\s*:\s*\{', body)
    if key.search(body):
        edited, did = key.sub(lambda m: m.group(1) + value + m.group(2), body, count=1), "size changed"
    elif app:
        empty = body[app.end():].lstrip().startswith(b"}")
        added = line_end + b'        "window_mainframe": "' + value + b'"' + (line_end + b"    " if empty else b",")
        edited, did = body[:app.end()] + added + body[app.end():], "size added"
    else:
        start = body.find(b"{") + 1
        empty = body[start:].lstrip().startswith(b"}")
        added = line_end + b'    "app": {"window_mainframe": "' + value + b'"}' + (line_end if empty else b",")
        edited, did = body[:start] + added + body[start:], "size added"
    try:
        ok = json.loads(edited.decode("utf-8"))["app"]["window_mainframe"] == value.decode("ascii")
    except (ValueError, KeyError, TypeError):
        ok = False
    if not ok:
        raise ValueError("--window: %s is not a conf this can set the window size in; use --window keep" % conf)
    if edited == body:
        return "%dx%d (already set)" % size
    stamp = re.search(rb"# MD5 checksum ([0-9A-Fa-f]{32})", tail)
    if stamp and stamp.group(1).upper() == conf_checksum(body):
        tail = tail[:stamp.start(1)] + conf_checksum(edited) + tail[stamp.end(1):]
    conf.write_bytes(edited + tail)
    return "%dx%d (%s)" % (size + (did,))


def seed_send_preset(datadir, exe):
    """Writes a test printer preset into a scratch data folder that has been started once: a Snapmaker J1 (a printer
    that takes the plain print-host queue, not the U1's web page) whose host is SEND_HOST. Only files under datadir."""
    datadir = str(check_datadir(datadir, exe))  # before the first write: never a folder with real profiles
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


def seed_test_printer(datadir, exe):
    """Selects the Snapmaker J1 system printer in a scratch data folder before the start: its model goes into the
    conf's models (so the system preset is installed) and the preset becomes the selected printer. A real printer
    has limits, so `check set` sees the app refuse a layer height over the nozzle's (step 5); the scratch "Default
    Printer" has none. No print host is set. Only the conf under datadir; a folder without a conf gets one."""
    datadir = check_datadir(datadir, exe)  # before the first write: never a folder with real profiles
    conf = datadir / "EdgeSlicer.conf"
    data = {}
    if conf.is_file():
        raw = conf.read_text(encoding="utf-8")
        try:
            data = json.loads(raw[: raw.rfind("}") + 1])  # a checksum comment may follow the object
        except ValueError:
            raise ValueError("--seed-printer: %s is not a conf this can select a printer in" % conf)
    models = data.setdefault("models", [])
    if not any(m.get("model") == "Snapmaker J1" for m in models):
        models.append({"model": "Snapmaker J1", "nozzle_diameter": "0.4", "vendor": "Snapmaker"})
    data.setdefault("presets", {})["machine"] = SEND_MODEL_PRESET
    datadir.mkdir(parents=True, exist_ok=True)
    with open(conf, "w", encoding="utf-8", newline="\n") as out:
        out.write(json.dumps(data, indent=4))
    return SEND_MODEL_PRESET


# macOS: the web view has no proxy cut yet (tests/design_orca_mcp_port.md, the send-path test), so a copy there gets
# no printer preset with a host.
NO_SEND_PRESET_ON_MAC = ("--seed-send-preset is not for macOS yet: its web view has no proxy cut, and a printer preset "
                         "with a host must wait for one (tests/design_orca_mcp_port.md); --seed-printer selects a printer "
                         "with no host")


def window_warning(client, size):
    """A warning when the main window is not the size --window asked for: the system fits a window to the display,
    and a smaller one may have no room for Slice plate, Print and the tab gear. None when it is, or for keep."""
    if size is None:
        return None
    try:
        main = next((w for w in client.call("window_list")["windows"] if w.get("kind") == "main"), {})
    except (McpError, OSError, ValueError, KeyError):
        return None
    width, height = main.get("width"), main.get("height")
    if not width or not height or (abs(width - size[0]) <= 40 and abs(height - size[1]) <= 40):
        return None
    return ("WARNING: --window asked for %dx%d, the main window is %dx%d (the display is smaller): what has no room is "
            "marked [off-screen] and a click on it is refused" % (size[0], size[1], width, height))


# widget_click refuses a button the window has no room for.
NARROW_WINDOW = ("the main window has no room for Slice plate / Print (widget_list marks them [off-screen]): start the copy "
                 "with a wider window (--window, default %s)" % WINDOW_DEFAULT)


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
        request = urllib.request.Request(loopback_url(base + path), data=b"" if method == "POST" else None, method=method)
        with LOCAL.open(request, timeout=60) as reply:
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
    if "[off-screen]" in line:
        result.update(ok=False, why=NARROW_WINDOW, line=line)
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
    if "[off-screen]" in line:
        result.update(ok=False, why=NARROW_WINDOW, line=line)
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
    try:
        claim = Claim(args.datadir)
        if claim.others:  # the checks write the conf, and judge the folder as their own
            claim.release()
            raise ValueError("run needs a data folder no other copy uses, and one runs with %s" % args.datadir)
    except ValueError as err:
        log("FAILED: %s" % err)
        return EXIT_USAGE
    try:
        return _run_claimed(args, out, lines, log, report, ok)
    finally:
        claim.release()


def _run_claimed(args, out, lines, log, report, ok):
    if getattr(args, "seed_send_preset", False):
        seed_send_preset(args.datadir, args.exe)
    try:
        log("window: %s" % set_window(args.datadir, args.exe, args.window))
        if getattr(args, "seed_printer", False):
            log("printer: %s" % seed_test_printer(args.datadir, args.exe))
    except ValueError as err:
        log("FAILED: %s" % err)
        return EXIT_USAGE
    copy = make_copy(args.exe, args.datadir, args.arg or [], args.port, log, out)
    client = None
    try:
        copy.start()
        copy.sample_outbound()
        client = copy.wait_server(args.start_timeout)
        report["tools"] = [tool["name"] for tool in client.tools()]
        ready, asked = wait_ready(client, max(50, args.start_timeout))
        if not ready and asked:
            raise RuntimeError("the start waits for an answer to %s: use start, dialog_answer and call" % ", ".join(asked))
        state = client.call("app_state")
        report["ready"], report["app_state"] = ready, state
        log("ready: %s, tools: %s" % (json.dumps(ready), ", ".join(report["tools"])))
        warning = window_warning(client, args.window)
        if warning:
            report["window_warning"] = warning
            log(warning)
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
        if "screenshot" in args.check:
            passed = check_screenshot(copy, client, report, out)
            log("check screenshot: %s (%s)" % ("pass" if passed else "FAIL", ", ".join(
                name for name, good in report["screenshot"].get("asserts", {}).items() if not good) or "all asserts hold"))
            report["checks"]["screenshot"] = passed
            ok = ok and passed
        if "commands" in args.check:
            passed = check_commands(copy, client, report, out, with_printer=getattr(args, "seed_send_preset", False))
            log("check commands: %s (%s)" % ("pass" if passed else "FAIL", ", ".join(report["commands"].get("asserts_failed", [])) or "all asserts hold"))
            report["checks"]["commands"] = passed
            ok = ok and passed
        if "dialog" in args.check:
            passed = check_dialog(copy, client, args.dialog_post, report, not args.close_dialogs_by_message)
            log("check dialog: %s" % ("pass" if passed else "FAIL"))
            report["checks"]["dialog"] = passed
            ok = ok and passed
        if "set" in args.check:
            # Last of the checks that act: it leaves the presets edited and switched, which the others do not expect.
            passed = check_set(copy, client, report, args.datadir)
            log("check set: %s (%s)" % ("pass" if passed else "FAIL", ", ".join(report["set"]["failed"]) or "all steps hold"))
            report["checks"]["set"] = passed
            ok = ok and passed
        if args.shot and not isinstance(copy, TestCopy):
            log("--shot: not on macOS, where nothing outside the app pictures its windows; --check screenshot does")
        elif args.shot:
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
            if hasattr(copy, "visibility_seen"):
                # macOS: the copy was never the app in front, showed no window a person could see, and had no Dock tile.
                report["visibility"] = seen = copy.visibility_seen()
                report["app_type"] = sorted(seen["types"])
                log("check hidden: %s (%d samples, in front %d times, windows shown %d times, types %s)" %
                    ("pass" if seen["hidden"] else "FAIL", seen["samples"], len(seen["front_was_copy"]),
                     len(seen["windows_shown"]), ", ".join(seen["types"]) or "-"))
                report["checks"]["hidden"] = seen["hidden"]
                ok = ok and seen["hidden"]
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


# ---- a session: one copy held by `start`, driven by `call`, ended by `stop` --------------------

# Exit codes of start, call, tools, ready and stop.
EXIT_OK, EXIT_REFUSED, EXIT_USAGE, EXIT_NO_COPY = 0, 1, 2, 3


class NoCopy(RuntimeError):
    """No running copy answers for this data folder."""


def connect(datadir, timeout=70, instance=""):
    """The client of the copy that runs with `datadir`, the one named `instance`; raises NoCopy when there is none."""
    path = server_file(datadir, instance)
    try:
        client = McpClient.from_datadir(datadir, instance, timeout=timeout)
    except (OSError, ValueError, KeyError) as err:
        others = ["--instance " + name if name else "one without --instance" for name in live_copies(datadir) if name != instance]
        raise NoCopy("no running copy%s for %s (%s: %s)%s" % (" named " + instance if instance else "", datadir, path, type(err).__name__,
                     "; running there: " + ", ".join(others) if others else ""))
    try:
        client.initialize()
    except (OSError, ValueError, McpError) as err:  # URLError is an OSError: nothing listens on the port any more
        raise NoCopy("the copy of %s does not answer: %s" % (datadir, str(err)[:200]))
    return client


def tool_arguments(text, args_file):
    """The arguments of `call` as a dict: the JSON given on the command line or the JSON in a file, not both.
    Raises ValueError with what is wrong."""
    if text and args_file:
        raise ValueError("give the arguments as JSON or with --args-file, not both")
    if args_file:
        try:
            text = Path(args_file).read_text(encoding="utf-8-sig")
        except OSError as err:
            raise ValueError("--args-file: %s" % err)
    if not text or not text.strip():
        return {}
    try:
        value = json.loads(text)
    except ValueError as err:
        raise ValueError("the arguments are not JSON: %s" % err)
    if not isinstance(value, dict):
        raise ValueError('the arguments are a JSON object, like {"plates": "all"}')
    return value


def brief_schema(tool):
    """One line for a tool: name(argument: type, optional?: type = default)."""
    schema = tool.get("inputSchema") or {}
    required = set(schema.get("required") or [])
    parts = []
    for name, spec in (schema.get("properties") or {}).items():
        kind = spec.get("type", "any")
        if isinstance(kind, list):
            kind = "|".join(kind)
        if "enum" in spec:
            kind = "|".join(json.dumps(v) for v in spec["enum"])
        text = "%s%s: %s" % (name, "" if name in required else "?", kind)
        if "default" in spec:
            text += " = %s" % json.dumps(spec["default"])
        parts.append(text)
    return "%s(%s)" % (tool.get("name", "?"), ", ".join(parts))


def utf8_output():
    """What this script prints is UTF-8 whatever the console's code page is: a widget tree holds characters a
    Windows code page cannot encode, and printing them must not fail."""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError, OSError):
            pass  # not a text stream of the interpreter's own (a test's buffer)


def _emit(value):
    print(value if isinstance(value, str) else json.dumps(value), flush=True)


def _refusal(err):
    """What a refused call prints: the refusal's code first, then its text. A tool the copy does not have is a
    protocol error without a code of the app's: it gets one here."""
    code = _code(err)
    if not code and "Unknown tool" in str(err):
        code = "unknown_tool"
    return {"refused": True, "code": code, "error": str(err)}


def wait_ready(client, timeout):
    """(ready, titles of the open dialogs) of a copy that answers. Returns early when the start waits for an answer: a file
    given on the command line made the app ask something, and nothing goes on before it is answered. A dialog that opens
    once the copy has started (the offer to restore unsaved work) does not hold it up. Bounded."""
    deadline = time.monotonic() + timeout
    while True:
        ready, dialogs = False, []
        try:
            reply = client.call("app_wait", {"for": "ready", "timeout_s": max(1, min(2, int(deadline - time.monotonic())))})
            ready = bool(isinstance(reply, dict) and reply.get("satisfied"))
            state = client.call("app_state")
            state = state if isinstance(state, dict) else {}
            dialogs = [d.get("title", "") for d in state.get("dialogs", [])]
            if ready or (dialogs and state.get("starting")):
                return ready, dialogs
        except McpError:  # the load keeps the UI thread busy
            if ready:
                return ready, dialogs
        if time.monotonic() >= deadline:
            return ready, dialogs
        time.sleep(0.3)


def command_ready(args):
    """Waits until the copy of the data folder answers and has finished starting. 0: ready. 1: it waits for an answer to a
    dialog the file it was started with opened. 3: not in time."""
    deadline = time.monotonic() + args.timeout
    last = "no copy yet"
    while True:
        try:
            client = connect(args.datadir, 60, args.instance)
            # A dialog can be open already (the offer to restore what a copy that was ended had not saved).
            ready, dialogs = wait_ready(client, max(1, deadline - time.monotonic()))
            if ready or dialogs:
                info = json.loads(server_file(args.datadir, args.instance).read_text(encoding="utf-8"))
                reply = {"ready": ready, "pid": info.get("pid"), "port": info.get("port"), "dialogs": dialogs}
                if args.instance:
                    reply["instance"] = args.instance
                if not ready:
                    reply.update(code="dialog_open", error="the start waits for an answer to this dialog: read it with widget_list "
                                                           "{\"target\": \"dialog\"}, answer it with dialog_answer, then call ready again")
                _emit(reply)
                return EXIT_OK if ready else EXIT_REFUSED
            last = "the copy answers but has not finished starting"
        except (NoCopy, McpError, OSError, ValueError) as err:
            last = str(err)[:300]
        if time.monotonic() >= deadline:
            _emit({"ready": False, "code": "no_copy", "error": last})
            return EXIT_NO_COPY
        time.sleep(1)


def command_call(args):
    arguments = tool_arguments(args.json, args.args_file)
    # A wait the tool was asked for must not be cut short by this side's own time limit.
    asked = arguments.get("timeout_s")
    timeout = max(args.timeout, (asked if isinstance(asked, (int, float)) and not isinstance(asked, bool) else 0) + 30)
    try:
        client = connect(args.datadir, timeout, args.instance)
        value, images = client.call_with_images(args.tool, arguments)
    except NoCopy as err:
        _emit({"refused": False, "code": "no_copy", "error": str(err)})
        return EXIT_NO_COPY
    except McpError as err:
        _emit(_refusal(err))
        return EXIT_REFUSED
    except OSError as err:  # the copy ended, or did not answer in time, during the call
        _emit({"refused": False, "code": "no_reply", "error": str(err)[:300]})
        return EXIT_NO_COPY
    if images:
        if not args.file:
            note = {"images": len(images), "note": "give --file to save the picture"}
            value = dict(value, **note) if isinstance(value, dict) else {"result": value, **note}
        else:
            target = Path(args.file)
            target.parent.mkdir(parents=True, exist_ok=True)
            files = []
            for index, data in enumerate(images):
                path = target if index == 0 else target.with_name("%s_%d%s" % (target.stem, index + 1, target.suffix))
                path.write_bytes(data)
                files.append(str(path))
            more = {"file": files[0]} if len(files) == 1 else {"file": files[0], "files": files}
            value = dict(value, **more) if isinstance(value, dict) else {"result": value, **more}
    _emit(value)
    return EXIT_OK


def command_tools(args):
    try:
        tools = connect(args.datadir, instance=args.instance).tools()
    except NoCopy as err:
        _emit({"refused": False, "code": "no_copy", "error": str(err)})
        return EXIT_NO_COPY
    if args.brief:
        for tool in tools:
            print(brief_schema(tool))
    else:
        print(json.dumps([{"name": t.get("name"), "description": t.get("description", ""), "inputSchema": t.get("inputSchema", {})}
                          for t in tools], indent=1))
    return EXIT_OK


def copy_gone(client):
    """True when nothing listens any more where the copy served: the connection is refused. A copy that is slow
    to answer, or answers with an error, has not ended."""
    try:
        client.post("ping")
    except urllib.error.URLError as err:
        return isinstance(err.reason, ConnectionRefusedError)
    except ConnectionRefusedError:
        return True
    except (McpError, OSError, ValueError):
        return False
    return False


def command_stop(args):
    """Asks the copy to quit. 0: it ended. 1: it refused (unsaved changes without --discard, a dialog in the way)
    or did not end in --timeout seconds. 3: there was no copy to ask."""
    try:
        client = connect(args.datadir, instance=args.instance)
    except NoCopy as err:
        _emit({"ended": True, "code": "no_copy", "error": str(err)})
        return EXIT_NO_COPY
    deadline = time.monotonic() + args.timeout
    reply = None
    while reply is None:
        try:
            reply = client.call("app_quit", {"discard": True} if args.discard else {})
        except McpError as err:
            if _code(err) == "starting" and time.monotonic() < deadline:  # it still opens the file it was started with
                time.sleep(1)
                continue
            _emit(dict(_refusal(err), ended=False))
            return EXIT_REFUSED
        except OSError as err:
            reply = {"note": "no reply to app_quit: %s" % str(err)[:200]}
    client.timeout = 5
    ended = copy_gone(client)
    while not ended and time.monotonic() < deadline:
        time.sleep(0.5)
        ended = copy_gone(client)
    # The holder (`start`) removes its file once the copy's whole process tree is gone.
    holder_done = not session_file(args.datadir, args.instance).exists()
    while ended and not holder_done and time.monotonic() < deadline + 10:
        time.sleep(0.5)
        holder_done = not session_file(args.datadir, args.instance).exists()
    _emit({"ended": ended, "holder_ended": holder_done, "app_quit": reply})
    return EXIT_OK if ended else EXIT_REFUSED


def command_start(args):
    """Starts a copy as `run` does and holds it: returns when the copy has ended. The copy's job object belongs to
    this process, so the copy ends with it whatever way this process ends."""
    out = Path(args.out).resolve()
    wants = dict(port=args.port, private_hub=args.private_hub, seeds=args.seed_send_preset or args.seed_printer, out=out)
    try:  # before anything is written, --out included: that may be inside the data folder
        refuse_shared_start(args.datadir, args.instance, live_copies(args.datadir), **wants)
        if args.private_hub:
            private_hub_folder(args.datadir, args.exe)
        claim = Claim(args.datadir, args.instance, **wants)
    except ValueError as err:
        print("FAILED: %s" % err, flush=True)
        return EXIT_USAGE
    try:
        return _start_claimed(args, out, claim)
    finally:
        claim.release()


def _start_claimed(args, out, claim):
    out.mkdir(parents=True, exist_ok=True)
    log_path = out / "run.log"
    log_path.write_text("", encoding="utf-8")

    def log(text):
        with open(log_path, "a", encoding="utf-8") as stream:  # line by line: the holder may be ended from outside
            stream.write("%s %s\n" % (time.strftime("%H:%M:%S"), text))
        print(text, flush=True)

    claim.note(pid=0, out=str(out), private_hub=args.private_hub)
    if args.seed_send_preset:
        seed_send_preset(args.datadir, args.exe)
    try:
        if claim.others:
            log("window: EdgeSlicer.conf left alone, another copy uses the data folder")
        else:
            log("window: %s" % set_window(args.datadir, args.exe, args.window))
        if getattr(args, "seed_printer", False):
            log("printer: %s" % seed_test_printer(args.datadir, args.exe))
    except ValueError as err:
        log("FAILED: %s" % err)
        return EXIT_USAGE
    try:
        copy = make_copy(args.exe, args.datadir, args.arg or [], args.port, log, out)
    except RuntimeError as err:
        log("FAILED: %s" % err)
        return EXIT_USAGE
    copy.private_hub = args.private_hub
    copy.instance = args.instance
    client, code, failed = None, None, False
    try:
        began = time.monotonic()
        copy.start()
        held = {"pid": copy.pid, "out": str(out), "private_hub": args.private_hub}
        if getattr(copy, "pgid", 0):
            held["pgid"] = copy.pgid  # macOS: the process group that holds the copy and what it starts
        claim.note(**held)
        copy.sample_outbound()
        client = copy.wait_server(args.start_timeout)
        ready, dialogs = wait_ready(client, max(50, args.start_timeout - (time.monotonic() - began)))
        info = json.loads(server_file(copy.datadir, copy.instance).read_text(encoding="utf-8"))
        warning = window_warning(client, args.window)
        if warning:
            log(warning)
        # The one line a caller waits for. No token: `call` reads it from server.json. "ready": false with a dialog: the
        # copy serves, and goes on starting once the dialog is answered (see `ready`).
        line = {"pid": copy.pid, "port": info.get("port"), "datadir": str(copy.datadir), "ready": ready,
                "tools": len(client.tools()), "dialogs": dialogs}
        if copy.instance:
            line["instance"] = copy.instance
        log("READY " + json.dumps(line))
        while not copy.exited():
            time.sleep(0.5)
        log("the copy ended")
    except KeyboardInterrupt:
        log("interrupted: ending the copy")
    except Exception as err:
        failed = True
        log("FAILED: %r" % err)
    finally:
        try:
            main_process = [item for item in copy.outbound_seen() if item["main"]]
            log("outbound connections seen from the copy's main process: %d" % len(main_process))
            if hasattr(copy, "visibility_seen"):
                seen = copy.visibility_seen()
                log("seen by the owner: %s (%d samples, in front %d times, windows shown %d times, types %s)" %
                    ("nothing" if seen["hidden"] else "SOMETHING", seen["samples"], len(seen["front_was_copy"]),
                     len(seen["windows_shown"]), ", ".join(seen["types"]) or "-"))
            if copy.process is not None:
                code = copy.stop(args.stop_timeout, client)
                log("ended by %s" % (copy.ended_by or "?"))
        except Exception as err:
            log("stop: %r" % err)
    return EXIT_REFUSED if failed or code != 0 else EXIT_OK


def add_instance(parser, text="the name given to `start --instance`; leave it out for the copy started without one"):
    parser.add_argument("--instance", type=parse_instance, metavar="NAME", help=text)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    b = sub.add_parser("start", help="start a test copy and hold it until it ends (run this in the background); "
                                     "prints one READY line when its MCP endpoint answers")
    b.add_argument("--exe", required=True)
    b.add_argument("--datadir", required=True, help="scratch data folder; never the default one")
    b.add_argument("--out", required=True, help="folder for run.log")
    b.add_argument("--port", type=int, default=0, help="MCP port; 0 lets the system pick, so several copies can run")
    b.add_argument("--arg", action="append", help="another argument for EdgeSlicer (a file to open)")
    b.add_argument("--seed-send-preset", action="store_true",
                   help="before the start, write the test printer preset into the scratch data folder (it must have "
                        "been started once)")
    b.add_argument("--seed-printer", action="store_true",
                   help="before the start, select the Snapmaker J1 system printer in the scratch data folder (a printer "
                        "with limits, no host)")
    b.add_argument("--private-hub", action="store_true",
                   help="give the copy a phone hub of its own, inside its process and on 127.0.0.1 only, so the Work "
                        "List can be changed (private_hub_state, private_hub_printers, private_hub_request). --datadir "
                        "must not exist yet, be empty, or have been made this way. Windows only")
    add_instance(b, "a name for this copy, so that several run on one data folder; give the same --instance to call, "
                    "tools, ready, stop and screenshot. Letters, digits, - and _, at most 32")
    b.add_argument("--start-timeout", type=int, default=180)
    b.add_argument("--window", type=parse_window, default=WINDOW_DEFAULT, metavar="WxH",
                   help="the main window's size, set in the scratch data folder's EdgeSlicer.conf before the start "
                        "(default %s: room for Slice plate, Print and the tab gear, which a click cannot reach in a "
                        "narrower window); keep leaves the conf alone" % WINDOW_DEFAULT)
    b.add_argument("--stop-timeout", type=int, default=30)
    c = sub.add_parser("call", help="one tool call to a running copy; prints the reply as JSON. Exit 1 with the "
                                    "refusal's code when the tool refuses, 3 when no copy answers")
    c.add_argument("--datadir", required=True, help="the running copy's scratch data folder (its mcp/server.json)")
    add_instance(c)
    c.add_argument("tool")
    c.add_argument("json", nargs="?", default="", help="the tool's arguments as a JSON object")
    c.add_argument("--args-file", help="a file with the arguments as a JSON object (no shell quoting)")
    c.add_argument("--file", help="where to write the picture a tool returns (window_screenshot)")
    c.add_argument("--timeout", type=float, default=70, help="seconds to wait for the reply")
    t = sub.add_parser("tools", help="the running copy's tools with their argument schemas (tools/list)")
    t.add_argument("--datadir", required=True)
    add_instance(t)
    t.add_argument("--brief", action="store_true", help="one line per tool: name(argument: type, optional?: type)")
    w = sub.add_parser("ready", help="wait until the copy `start` is starting answers and is ready. Exit 0 when it "
                                     "is, 1 when the start waits for an answer to a dialog, 3 when it is not in "
                                     "--timeout seconds")
    w.add_argument("--datadir", required=True)
    add_instance(w)
    w.add_argument("--timeout", type=float, default=180, help="seconds to wait")
    e = sub.add_parser("stop", help="ask a running copy to quit (app_quit). Exit 0 when it ended, 1 when it refused "
                                    "or did not end, 3 when there was no copy")
    e.add_argument("--datadir", required=True)
    add_instance(e)
    e.add_argument("--discard", action="store_true", help="drop unsaved changes of the scratch copy")
    e.add_argument("--timeout", type=float, default=30, help="seconds to wait for the copy to end")
    r = sub.add_parser("run", help="start a test copy, run checks against its MCP endpoint, end it")
    r.add_argument("--exe", required=True)
    r.add_argument("--datadir", required=True, help="scratch data folder; never the default one")
    r.add_argument("--out", required=True, help="folder for report.json, run.log and pictures")
    r.add_argument("--port", type=int, default=0, help="MCP port; 0 lets the system pick")
    r.add_argument("--window", type=parse_window, default=WINDOW_DEFAULT, metavar="WxH",
                   help="the main window's size, set in the scratch data folder's EdgeSlicer.conf before the start "
                        "(default %s: room for Slice plate, Print and the tab gear, which a click cannot reach in a "
                        "narrower window); keep leaves the conf alone" % WINDOW_DEFAULT)
    r.add_argument("--arg", action="append", help="another argument for EdgeSlicer (a file to open)")
    r.add_argument("--check", action="append", default=[], choices=["outbound", "dialog", "inspect", "click", "set", "sendpath", "screenshot", "commands"])
    r.add_argument("--seed-send-preset", action="store_true",
                   help="before the start, write the test printer preset the sendpath check uses into the scratch "
                                 "data folder (a Snapmaker J1 whose host is the documentation address 192.0.2.1)")
    r.add_argument("--seed-printer", action="store_true",
                   help="before the start, select the Snapmaker J1 system printer in the scratch data folder: a printer "
                        "with limits, so check set's refused value raises the app's dialog; no host is set")
    r.add_argument("--close-dialogs-by-message", action="store_true",
                   help="close the dialog check's dialogs by WM_CLOSE as before dialog_answer existed")
    r.add_argument("--no-quit-tool", action="store_true", help="end by WM_CLOSE as before app_quit existed")
    r.add_argument("--dialog-post", default="", help="'/api/route|form body': an instance-API request that opens a dialog")
    r.add_argument("--settle", type=float, default=0, help="seconds to keep the copy running before the checks")
    r.add_argument("--shot", action="store_true", help="picture the copy's windows with PrintWindow")
    r.add_argument("--start-timeout", type=int, default=180)
    r.add_argument("--stop-timeout", type=int, default=30)
    s = sub.add_parser("screenshot", help="save a picture of a running test copy's window (window_screenshot)")
    s.add_argument("--datadir", required=True, help="the running copy's scratch data folder (its mcp/server.json)")
    add_instance(s)
    s.add_argument("--file", required=True, help="the .png to write, on this side; the app writes no file")
    s.add_argument("--target", default="main", help="main, canvas, dialog, or a window's ref from window_list")
    s.add_argument("--max-dim", type=int, default=0, help="long edge in pixels, 256 to 2000; default 1280")
    args = parser.parse_args(argv)
    args.instance = getattr(args, "instance", None) or ""
    utf8_output()
    if args.command == "call":
        try:
            return command_call(args)
        except ValueError as err:
            parser.error(str(err))
    if args.command == "tools":
        return command_tools(args)
    if args.command == "stop":
        return command_stop(args)
    if args.command == "ready":
        return command_ready(args)
    if args.command == "screenshot":
        try:
            info = connect(args.datadir, instance=args.instance).screenshot(args.file, args.target, args.max_dim or None)
        except NoCopy as err:
            _emit({"refused": False, "code": "no_copy", "error": str(err)})
            return EXIT_NO_COPY
        except McpError as err:
            _emit(_refusal(err))
            return EXIT_REFUSED
        info.pop("png")
        _emit(info)
        return EXIT_OK
    args.exe = str(app_executable(args.exe))  # macOS: the .app's executable
    try:
        check_datadir(args.datadir, args.exe)
    except ValueError as err:
        parser.error(str(err))
    if sys.platform == "darwin" and args.seed_send_preset:
        parser.error(NO_SEND_PRESET_ON_MAC)
    if sys.platform == "darwin" and getattr(args, "close_dialogs_by_message", False):
        parser.error("--close-dialogs-by-message is Windows only: on macOS nothing posts to a window, dialog_answer closes it")
    if args.command == "start":
        return command_start(args)
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
