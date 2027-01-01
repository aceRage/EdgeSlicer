#!/usr/bin/env python3
"""Tests of edge_mcp.py that need no EdgeSlicer: the data folder guard, the loopback rule, no proxy, and on Windows
who may use the private desktop.

    python -I tools/mcp/test_edge_mcp.py

The "real profile" folder of these tests is a temporary folder that APPDATA (or its counterpart) is pointed at for
the length of a test; nothing outside the temporary folder is read or written. The private desktop's test starts
whoami.exe in an AppContainer: it registers an AppContainer profile of its own for that and deletes it again."""

import ctypes
import json
import os
import re
import sys
import tempfile
import unittest
import urllib.request
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import edge_mcp  # noqa: E402


class FakeProfileRoot:
    """Points the per-user application data folder at a temporary folder that holds a profile."""

    def __enter__(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.exe = root / "install" / "EdgeSlicer.exe"
        self.exe.parent.mkdir()
        self.exe.write_bytes(b"")
        # macOS: the profile root is ~/Library/Application Support, so the home folder is pointed here instead.
        self.appdata = root / "home" / "Library" / "Application Support" if sys.platform == "darwin" else root / "appdata"
        self.profile = self.appdata / "EdgeSlicer"
        self.profile.mkdir(parents=True)
        self.conf = self.profile / "EdgeSlicer.conf"
        self.conf.write_text('{"app": {"real": "1"}}\n# MD5 checksum 0123\n', encoding="utf-8")
        self.scratch = root / "scratch"
        self.scratch.mkdir()
        self.saved = {name: os.environ.get(name) for name in ("APPDATA", "XDG_CONFIG_HOME", "HOME")}
        os.environ["APPDATA"] = str(self.appdata)
        os.environ["XDG_CONFIG_HOME"] = str(self.appdata)
        if sys.platform == "darwin":
            os.environ["HOME"] = str(root / "home")
        return self

    def __exit__(self, *exc):
        for name, value in self.saved.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value
        self.tmp.cleanup()


class SeedGuard(unittest.TestCase):
    def test_seed_refuses_a_profile_folder_before_writing(self):
        with FakeProfileRoot() as fake:
            before = fake.conf.read_bytes()
            with self.assertRaises(ValueError):
                edge_mcp.seed_send_preset(str(fake.profile), str(fake.exe))
            self.assertEqual(fake.conf.read_bytes(), before)
            self.assertEqual(sorted(p.name for p in fake.profile.iterdir()), ["EdgeSlicer.conf"])

    def test_seed_refuses_the_portable_data_dir_and_a_relative_folder(self):
        with FakeProfileRoot() as fake:
            portable = fake.exe.parent / "data_dir"
            portable.mkdir()
            (portable / "EdgeSlicer.conf").write_text("{}", encoding="utf-8")
            with self.assertRaises(ValueError):
                edge_mcp.seed_send_preset(str(portable), str(fake.exe))
            self.assertEqual((portable / "EdgeSlicer.conf").read_text(encoding="utf-8"), "{}")
            with self.assertRaises(ValueError):
                edge_mcp.seed_send_preset("scratch", str(fake.exe))

    def test_seed_writes_into_a_scratch_folder(self):
        with FakeProfileRoot() as fake:
            (fake.scratch / "EdgeSlicer.conf").write_text('{"app": {}}', encoding="utf-8")
            edge_mcp.seed_send_preset(str(fake.scratch), str(fake.exe))
            preset = fake.scratch / "user" / "default" / "machine" / (edge_mcp.SEND_PRESET + ".json")
            self.assertEqual(json.loads(preset.read_text(encoding="utf-8"))["print_host"], edge_mcp.SEND_HOST)
            self.assertEqual(fake.conf.read_text(encoding="utf-8"), '{"app": {"real": "1"}}\n# MD5 checksum 0123\n')

    def test_the_command_line_refuses_before_seeding(self):
        with FakeProfileRoot() as fake:
            before = fake.conf.read_bytes()
            argv = ["run", "--exe", str(fake.exe), "--datadir", str(fake.profile), "--out", str(fake.scratch / "out"), "--seed-send-preset"]
            with self.assertRaises(SystemExit), open(os.devnull, "w") as quiet:
                stderr, sys.stderr = sys.stderr, quiet
                try:
                    edge_mcp.main(argv)
                finally:
                    sys.stderr = stderr
            self.assertEqual(fake.conf.read_bytes(), before)
            self.assertFalse((fake.profile / "user").exists())


class Loopback(unittest.TestCase):
    def test_a_loopback_address_passes(self):
        for url in ("http://127.0.0.1:8080/mcp", "http://127.0.0.1:1", "http://127.0.0.1:65535/api/x?y=1"):
            self.assertEqual(edge_mcp.loopback_url(url), url)

    def test_anything_else_is_refused(self):
        for url in ("http://127.0.0.1:1@other.host/", "http://user@127.0.0.1:80/", "http://user:pw@127.0.0.1:80/",
                    "http://127.0.0.1.other.host:80/", "http://127.0.0.1/", "https://127.0.0.1:80/", "http://localhost:80/",
                    "http://other.host:80/", "http://[::1]:80/", "http://127.0.0.1:x/", "http://127.0.0.1:0/", "file:///C:/x", ""):
            with self.assertRaises(ValueError, msg=url):
                edge_mcp.loopback_url(url)

    def test_the_client_takes_only_a_loopback_endpoint(self):
        with self.assertRaises(ValueError):
            edge_mcp.McpClient("http://127.0.0.1:1@other.host/mcp", "t")
        self.assertEqual(edge_mcp.McpClient("http://127.0.0.1:9/mcp", "t").url, "http://127.0.0.1:9/mcp")


class NoProxy(unittest.TestCase):
    def test_the_opener_has_no_proxy_whatever_the_environment_says(self):
        saved = {name: os.environ.get(name) for name in ("HTTP_PROXY", "http_proxy", "ALL_PROXY")}
        os.environ["HTTP_PROXY"] = os.environ["http_proxy"] = os.environ["ALL_PROXY"] = "http://192.0.2.1:9"
        try:
            opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            for candidate in (opener, edge_mcp.LOCAL):
                proxies = [h for h in candidate.handlers if isinstance(h, urllib.request.ProxyHandler)]
                self.assertTrue(all(not getattr(h, "proxies", {}) for h in proxies))
        finally:
            for name, value in saved.items():
                if value is None:
                    os.environ.pop(name, None)
                else:
                    os.environ[name] = value

    def test_no_request_site_uses_the_default_opener(self):
        source = Path(edge_mcp.__file__).read_text(encoding="utf-8")
        self.assertNotIn("urlopen", source)
        self.assertGreaterEqual(source.count("LOCAL.open("), 3)


class AppContainer:
    """Starts a small program in an AppContainer, as EdgeSlicer starts its plugin helper, under a profile that exists
    only for the length of the `with` block. Windows only."""

    WHOAMI = os.path.join(os.environ.get("SystemRoot", "C:\\Windows"), "System32", "whoami.exe")  # loads user32.dll

    def __enter__(self):
        self.name = "EdgeAgentTest.%d" % os.getpid()  # not EdgeSlicer.*: those are the app's own to clean up
        self.userenv = ctypes.WinDLL("userenv")
        self.package = ctypes.c_void_p()
        self.userenv.CreateAppContainerProfile.argtypes = ([ctypes.c_wchar_p] * 3 + [ctypes.c_void_p, ctypes.c_uint32,
                                                                                    ctypes.POINTER(ctypes.c_void_p)])
        self.userenv.DeleteAppContainerProfile.argtypes = [ctypes.c_wchar_p]
        result = self.userenv.CreateAppContainerProfile(self.name, self.name, self.name, None, 0, ctypes.byref(self.package))
        if result != 0:
            raise OSError("CreateAppContainerProfile: 0x%08X" % (result & 0xFFFFFFFF))
        return self

    def __exit__(self, *exc):
        self.userenv.DeleteAppContainerProfile(self.name)
        edge_mcp.advapi32.FreeSid.argtypes = [ctypes.c_void_p]
        edge_mcp.advapi32.FreeSid(self.package)

    def run(self, desktop, capability=None):
        """The exit code of whoami.exe on the desktop of that name, with one capability SID (text) in its token."""
        kernel32, advapi32, pointer = edge_mcp.kernel32, edge_mcp.advapi32, ctypes.c_void_p

        class SidAndAttributes(ctypes.Structure):
            _fields_ = [("sid", pointer), ("attributes", ctypes.c_uint32)]

        class SecurityCapabilities(ctypes.Structure):
            _fields_ = [("package", pointer), ("capabilities", ctypes.POINTER(SidAndAttributes)),
                        ("count", ctypes.c_uint32), ("reserved", ctypes.c_uint32)]

        class StartupInfoEx(ctypes.Structure):
            _fields_ = [("info", edge_mcp.STARTUPINFOW), ("attributes", pointer)]

        kernel32.InitializeProcThreadAttributeList.argtypes = [pointer, ctypes.c_uint32, ctypes.c_uint32, pointer]
        kernel32.UpdateProcThreadAttribute.argtypes = [pointer, ctypes.c_uint32, ctypes.c_size_t, pointer,
                                                       ctypes.c_size_t, pointer, pointer]
        advapi32.ConvertStringSidToSidW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(pointer)]
        sid = pointer()
        if capability and not advapi32.ConvertStringSidToSidW(capability, ctypes.byref(sid)):
            raise ctypes.WinError(ctypes.get_last_error())
        granted = SidAndAttributes(sid.value, 4)  # SE_GROUP_ENABLED
        security = SecurityCapabilities(self.package.value, ctypes.pointer(granted) if capability else None,
                                        1 if capability else 0, 0)
        size = ctypes.c_size_t(0)
        kernel32.InitializeProcThreadAttributeList(None, 1, 0, ctypes.byref(size))
        attributes = ctypes.create_string_buffer(size.value)
        startup, info = StartupInfoEx(), edge_mcp.PROCESS_INFORMATION()
        startup.info.cb = ctypes.sizeof(startup)
        startup.info.lpDesktop = "WinSta0\\" + desktop
        startup.attributes = ctypes.cast(attributes, pointer)
        try:
            # 0x20009 = PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES; EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW
            if (not kernel32.InitializeProcThreadAttributeList(attributes, 1, 0, ctypes.byref(size)) or
                    not kernel32.UpdateProcThreadAttribute(attributes, 0, 0x20009, ctypes.byref(security),
                                                           ctypes.sizeof(security), None, None) or
                    not edge_mcp.CreateProcessW(self.WHOAMI, None, None, None, False, 0x80000 | 0x8000000, None, None,
                                                ctypes.cast(ctypes.byref(startup), ctypes.POINTER(edge_mcp.STARTUPINFOW)),
                                                ctypes.byref(info))):
                raise ctypes.WinError(ctypes.get_last_error())
        finally:
            edge_mcp.LocalFree(sid)
        try:
            if edge_mcp.WaitForSingleObject(info.hProcess, 30000) != 0:
                edge_mcp.TerminateProcess(info.hProcess, 1)
                raise TimeoutError("whoami.exe did not end")
            code = ctypes.c_uint32(0)
            edge_mcp.GetExitCodeProcess(info.hProcess, ctypes.byref(code))
            return code.value
        finally:
            edge_mcp.CloseHandle(info.hThread)
            edge_mcp.CloseHandle(info.hProcess)


@unittest.skipUnless(edge_mcp.IS_WINDOWS, "only Windows has private desktops")
class DesktopAccess(unittest.TestCase):
    """Who may use the private desktop: what Windows gives a new one, and one right for the plugin helper."""

    DLL_INIT_FAILED = 0xC0000142
    EVERYTHING = 0x1 | 0x4 | 0x10  # owner, access list, integrity label

    def desktop(self, number=0):
        name = "EdgeAgentTest%d_%d" % (os.getpid(), number)
        handle = edge_mcp.CreateDesktopW(name, None, None, 0, edge_mcp.GENERIC_ALL, None)
        self.assertTrue(handle)
        self.addCleanup(edge_mcp.CloseDesktop, handle)
        return name, handle

    @staticmethod
    def entries(text):
        return re.findall(r"\([^)]*\)", text)

    def test_the_helper_gets_two_rights_and_nothing_else_changes(self):
        _, handle = self.desktop()
        before = edge_mcp.object_security(handle, self.EVERYTHING)
        edge_mcp.let_plugin_helpers_in(handle)
        after = edge_mcp.object_security(handle, self.EVERYTHING)
        added = "(A;;DCLO;;;%s)" % edge_mcp.capability_sid(edge_mcp.PLUGIN_HELPER_CAPABILITY)  # DC = 0x2, LO = 0x80
        self.assertEqual(edge_mcp.DESKTOP_CREATEWINDOW, 0x2)
        self.assertEqual(edge_mcp.DESKTOP_WRITEOBJECTS, 0x80)
        self.assertEqual(self.entries(after), self.entries(before) + [added])
        self.assertEqual(re.sub(r"\([^)]*\)", "", after), re.sub(r"\([^)]*\)", "", before))
        edge_mcp.let_plugin_helpers_in(handle)
        self.assertEqual(edge_mcp.object_security(handle, self.EVERYTHING), after)

    def test_the_window_station_and_the_threads_own_desktop_stay_as_they_are(self):
        user32, kernel32 = edge_mcp.user32, edge_mcp.kernel32
        user32.GetProcessWindowStation.restype = user32.GetThreadDesktop.restype = ctypes.c_void_p
        shared = [user32.GetProcessWindowStation(), user32.GetThreadDesktop(kernel32.GetCurrentThreadId())]
        before = [edge_mcp.object_security(handle, self.EVERYTHING) for handle in shared]
        _, handle = self.desktop()
        edge_mcp.let_plugin_helpers_in(handle)
        self.assertEqual([edge_mcp.object_security(handle, self.EVERYTHING) for handle in shared], before)

    def test_the_capability_is_the_one_edgeslicer_gives_its_helpers(self):
        source = Path(__file__).resolve().parents[2] / "src" / "slic3r" / "plugin" / "ipc" / "PluginSandboxWin.cpp"
        self.assertIn('k_shared_runtime_capability = L"%s";' % edge_mcp.PLUGIN_HELPER_CAPABILITY,
                      source.read_text(encoding="utf-8"))

    def test_the_sid_is_the_one_windows_derives(self):
        derive, pointer = ctypes.WinDLL("kernelbase").DeriveCapabilitySidsFromName, ctypes.POINTER(ctypes.c_void_p)
        derive.argtypes = [ctypes.c_wchar_p] + [ctypes.POINTER(pointer), ctypes.POINTER(ctypes.c_uint32)] * 2
        groups, sids, group_count, count = pointer(), pointer(), ctypes.c_uint32(), ctypes.c_uint32()
        self.assertTrue(derive(edge_mcp.PLUGIN_HELPER_CAPABILITY, ctypes.byref(groups), ctypes.byref(group_count),
                               ctypes.byref(sids), ctypes.byref(count)))
        text = ctypes.c_wchar_p()
        edge_mcp.advapi32.ConvertSidToStringSidW.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_wchar_p)]
        self.assertTrue(edge_mcp.advapi32.ConvertSidToStringSidW(sids[0], ctypes.byref(text)))
        self.assertEqual(edge_mcp.capability_sid(edge_mcp.PLUGIN_HELPER_CAPABILITY), text.value)

    def test_a_helper_starts_there_and_another_appcontainer_does_not(self):
        helper = edge_mcp.capability_sid(edge_mcp.PLUGIN_HELPER_CAPABILITY)
        untouched, _ = self.desktop(1)
        opened, handle = self.desktop(2)
        edge_mcp.let_plugin_helpers_in(handle)
        with AppContainer() as container:
            self.assertEqual(container.run(opened, helper), 0)
            self.assertEqual(container.run(opened), self.DLL_INIT_FAILED)
            self.assertEqual(container.run(opened, edge_mcp.capability_sid("someOtherCapability")), self.DLL_INIT_FAILED)
            self.assertEqual(container.run(untouched, helper), self.DLL_INIT_FAILED)

    def test_a_copys_desktop_has_the_entry(self):
        with tempfile.TemporaryDirectory() as scratch:
            lines = []
            copy = edge_mcp.TestCopy(AppContainer.WHOAMI, os.path.join(scratch, "dd"), log=lines.append)  # ends at once
            copy.start()
            try:
                self.assertIn("(A;;DCLO;;;%s)" % edge_mcp.capability_sid(edge_mcp.PLUGIN_HELPER_CAPABILITY),
                              self.entries(edge_mcp.object_security(copy.desktop)))
            finally:
                copy.stop(5)
            self.assertFalse([line for line in lines if "plugin helpers" in line])


class FakeCopy:
    """A stand-in for a running copy: an MCP endpoint on 127.0.0.1 with three tools, and the mcp/server.json a
    copy writes into its data folder. `app_quit` stops it, as the app's own does. `question`: the copy still opens the
    file it was started with, which asks something; dialog_answer ends that."""

    PNG = b"\x89PNG\r\n\x1a\n" + b"picture"

    def __init__(self, quits=True, unsaved=False, datadir=None, instance="", question=None, pid=1):
        self.quits, self.unsaved, self.calls = quits, unsaved, []
        self.datadir, self.instance, self.question, self.pid = datadir, instance, question, pid

    def __enter__(self):
        import base64
        import http.server
        import threading
        fake = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])).decode("utf-8"))
                if self.headers.get("Authorization") != "Bearer secret":
                    self.send_error(401)
                    return
                method, params, stop = body["method"], body.get("params", {}), False
                if method == "initialize":
                    result = {"protocolVersion": params["protocolVersion"]}
                elif method == "tools/list":
                    result = {"tools": [
                        {"name": "plate_slice", "description": "Slice.", "inputSchema": {"type": "object", "properties": {
                            "plates": {"type": ["string", "integer"], "default": "current"}}}},
                        {"name": "preset_select", "description": "Select.", "inputSchema": {"type": "object", "required": ["type", "name"], "properties": {
                            "type": {"type": "string", "enum": ["printer", "process"]}, "name": {"type": "string"}, "slot": {"type": "integer"}}}}]}
                elif method == "tools/call":
                    name, arguments = params["name"], params.get("arguments", {})
                    fake.calls.append((name, arguments))
                    text, error, blocks = "", False, []
                    if name == "app_quit" and fake.question == "":
                        fake.question = None  # the load ends while the caller waits
                        text, error = 'Still opening the file\n{"code":"starting"}', True
                    elif name == "app_wait" and fake.question:
                        text = json.dumps({"satisfied": False})
                    elif name == "app_state" and fake.question:
                        text = json.dumps({"ready": False, "starting": True, "dialogs": [{"id": 1, "title": fake.question}]})
                    elif name == "dialog_answer":
                        fake.question, text = None, json.dumps({"queued": True})
                    elif name == "plate_slice" and arguments.get("plates") == 99:
                        text, error = 'plates is "all", "current" or the index of a plate\n{"code":"no_such_plate"}', True
                    elif name == "app_quit" and fake.unsaved and not arguments.get("discard"):
                        text, error = 'The project has unsaved changes\n{"code":"unsaved_changes"}', True
                    elif name == "app_quit":
                        text, stop = json.dumps({"quitting": True, "discarded_changes": bool(arguments.get("discard"))}), fake.quits
                    elif name == "window_screenshot" and arguments.get("target") == "w9":
                        text, error = 'That element is no window\n{"code":"unsupported"}', True
                    elif name == "window_screenshot":
                        text = json.dumps({"width": 2, "height": 1})
                        blocks = [{"type": "image", "mimeType": "image/png", "data": base64.b64encode(fake.PNG).decode("ascii")}]
                    elif name == "app_wait":
                        text = json.dumps({"satisfied": True})
                    elif name == "app_state" and not arguments:
                        text = json.dumps({"tool": name, "arguments": {}, "dialogs": [{"id": 1, "title": "Restore"}]})
                    else:
                        text = json.dumps({"tool": name, "arguments": arguments})
                    result = {"content": [{"type": "text", "text": text}] + blocks, "isError": error}
                else:
                    result = {}
                data = json.dumps({"jsonrpc": "2.0", "id": body["id"], "result": result}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                if stop:
                    threading.Thread(target=fake.close, daemon=True).start()

        self.tmp = tempfile.TemporaryDirectory()
        self.datadir = Path(self.datadir or Path(self.tmp.name) / "dd")
        self.server_json = edge_mcp.server_file(self.datadir, self.instance)
        self.server_json.parent.mkdir(parents=True, exist_ok=True)
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.server_json.write_text(json.dumps(
            {"url": "http://127.0.0.1:%d/mcp" % self.port, "token": "secret", "port": self.port, "pid": self.pid}), encoding="utf-8")
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.open = True
        return self

    def close(self):
        if self.open:
            self.open = False
            self.server.shutdown()
            self.server.server_close()
            try:
                self.server_json.unlink()
            except OSError:
                pass

    def __exit__(self, *exc):
        self.close()
        self.thread.join(5)
        self.tmp.cleanup()


class StandIn:
    """What make_copy() gives `start` in these tests: the launcher's side of a copy, with a FakeCopy behind it."""

    made = []

    def __init__(self, exe, datadir, args=(), port=0, log=print, out=None):
        self.datadir, self.instance, self.private_hub = Path(datadir), "", False
        self.pid, self.process, self.ended_by, self.fake = 4000 + len(StandIn.made), None, "", None
        StandIn.made.append(self)

    def start(self):
        self.fake = FakeCopy(datadir=self.datadir, instance=self.instance, pid=self.pid)
        self.fake.__enter__()

    def wait_server(self, timeout):
        client = edge_mcp.McpClient.from_datadir(self.datadir, self.instance)
        client.initialize()
        return client

    def exited(self):
        return not self.fake.open

    def sample_outbound(self):
        pass

    def outbound_seen(self):
        return []

    def end(self):
        self.fake.__exit__()


class Holder:
    """`edge_mcp.py start` in a thread of this process, with a StandIn for the copy. Its lines are in `lines`."""

    def __init__(self, fake, *more, datadir=None, out="out"):
        self.argv = ["start", "--exe", str(fake.exe), "--datadir", str(datadir or fake.scratch), "--out",
                     str(fake.scratch.parent / out)] + list(more)
        self.log = fake.scratch.parent / out / "run.log"

    def __enter__(self):
        import threading
        import time
        self.original, self.code = edge_mcp.make_copy, None
        edge_mcp.make_copy = StandIn
        count = len(StandIn.made)

        def hold():
            self.code = edge_mcp.main(self.argv)

        self.thread = threading.Thread(target=hold, daemon=True)
        self.thread.start()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and self.thread.is_alive() and "READY " not in self.text():
            time.sleep(0.05)
        self.copy = StandIn.made[count] if len(StandIn.made) > count else None
        return self

    def text(self):
        try:
            return self.log.read_text(encoding="utf-8")
        except OSError:
            return ""

    def ready_line(self):
        return json.loads(self.text().split("READY ", 1)[1].splitlines()[0])

    def __exit__(self, *exc):
        if self.copy is not None and self.copy.fake is not None:
            self.copy.end()
        self.thread.join(20)
        edge_mcp.make_copy = self.original


def command(argv):
    """(exit code, what the command printed) of one launcher command line."""
    import contextlib
    import io
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        try:
            code = edge_mcp.main(argv)
        except SystemExit as stop:
            code = stop.code
    return code, out.getvalue()


class WindowSize(unittest.TestCase):
    VALUE = "40; 40; 1700; 900; 0"

    @staticmethod
    def conf_bytes(body):
        """A conf as the app writes it on Windows: CRLF lines and the checksum line after the body."""
        body = body.replace("\n", "\r\n").encode("utf-8")
        return body + b"\r\n# MD5 checksum " + edge_mcp.conf_checksum(body) + b"\r\n"

    def window_of(self, conf):
        raw = conf.read_bytes()
        return json.loads(raw[: raw.rfind(b"}") + 1].decode("utf-8"))["app"]["window_mainframe"]

    def test_the_size_is_wxh_or_keep(self):
        self.assertEqual(edge_mcp.parse_window("1700x900"), (1700, 900))
        self.assertEqual(edge_mcp.parse_window(edge_mcp.WINDOW_DEFAULT), (1700, 900))
        self.assertIsNone(edge_mcp.parse_window("keep"))
        for bad in ("", "big", "1700", "1700x", "x900", "1700X900", "1700x900x1", "17000000x900", "100x100", "1700x-900", " 1700x900"):
            with self.assertRaises(ValueError, msg=bad):
                edge_mcp.parse_window(bad)

    def test_a_new_folder_gets_a_conf_with_the_size_alone(self):
        with FakeProfileRoot() as fake:
            new = fake.scratch / "new"
            self.assertIn("created", edge_mcp.set_window(str(new), str(fake.exe), (1700, 900)))
            self.assertEqual(json.loads((new / "EdgeSlicer.conf").read_text(encoding="utf-8")), {"app": {"window_mainframe": self.VALUE}})
            self.assertEqual(sorted(p.name for p in new.iterdir()), ["EdgeSlicer.conf"])

    def test_a_conf_with_the_key_changes_in_that_value_only(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            text = '{\n    "app": {\n        "version": "1",\n        "window_mainframe": "1960; 296; 1200; 800; 0",\n        "zoom": "1"\n    },\n    "models": []\n}'
            conf.write_bytes(self.conf_bytes(text))
            self.assertIn("changed", edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900)))
            # Byte for byte the conf the app would have written with that size: the value, and the checksum of it.
            self.assertEqual(conf.read_bytes(), self.conf_bytes(text.replace("1960; 296; 1200; 800; 0", self.VALUE)))
            # The same size again writes nothing.
            before = conf.read_bytes()
            self.assertIn("already", edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900)))
            self.assertEqual(conf.read_bytes(), before)

    def test_a_checksum_that_was_not_right_is_left_as_it_is(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            conf.write_bytes(b'{"app": {"window_mainframe": "0; 0; 1200; 800; 0"}}\n# MD5 checksum 0123\n# a note\n')
            edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900))
            self.assertEqual(conf.read_bytes(), b'{"app": {"window_mainframe": "' + self.VALUE.encode() + b'"}}\n# MD5 checksum 0123\n# a note\n')

    def test_a_conf_without_the_key_gets_it_and_keeps_the_rest(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            text = '{\n    "app": {\n        "version": "1"\n    },\n    "models": []\n}'
            conf.write_bytes(self.conf_bytes(text))
            self.assertIn("added", edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900)))
            added = '\n        "window_mainframe": "%s",' % self.VALUE
            self.assertEqual(conf.read_bytes(), self.conf_bytes(text.replace('"app": {', '"app": {' + added)))
            # However little the conf holds, the result is a conf with the size and what was there.
            for body, rest in (('{"app": {}}', {}), ('{"app": {"real": "1"}}', {}), ("{}", {}), ('{"models": [1]}', {"models": [1]}),
                               ('{"app": {  }, "models": []}', {"models": []})):
                conf.write_bytes(body.encode("utf-8") + b"\n")
                edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900))
                data = json.loads(conf.read_text(encoding="utf-8"))
                self.assertEqual(data["app"].pop("window_mainframe"), self.VALUE, msg=body)
                self.assertEqual(data.pop("app"), json.loads(body).get("app", {}), msg=body)
                self.assertEqual(data, rest, msg=body)

    def test_keep_changes_nothing_and_creates_nothing(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            conf.write_bytes(self.conf_bytes('{"app": {"window_mainframe": "0; 0; 1200; 800; 0"}}'))
            before = conf.read_bytes()
            self.assertEqual(edge_mcp.set_window(str(fake.scratch), str(fake.exe), None), "kept")
            self.assertEqual(conf.read_bytes(), before)
            edge_mcp.set_window(str(fake.scratch / "new"), str(fake.exe), None)
            self.assertFalse((fake.scratch / "new").exists())

    def test_a_conf_it_cannot_read_is_refused_and_left_alone(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            for broken in (b"not a conf", b'{"app": [1]}', b'{"app": {"a": }}'):
                conf.write_bytes(broken)
                with self.assertRaises(ValueError, msg=broken):
                    edge_mcp.set_window(str(fake.scratch), str(fake.exe), (1700, 900))
                self.assertEqual(conf.read_bytes(), broken)

    def test_a_folder_with_real_profiles_is_never_written(self):
        with FakeProfileRoot() as fake:
            before = fake.conf.read_bytes()
            for size in ((1700, 900), None):
                with self.assertRaises(ValueError):
                    edge_mcp.set_window(str(fake.profile), str(fake.exe), size)
            with self.assertRaises(ValueError):
                edge_mcp.set_window("scratch", str(fake.exe), (1700, 900))
            self.assertEqual(fake.conf.read_bytes(), before)

    def test_a_bad_size_exits_with_2_before_anything_is_written(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            conf.write_bytes(self.conf_bytes('{"app": {"window_mainframe": "0; 0; 1200; 800; 0"}}'))
            before = conf.read_bytes()
            out = fake.scratch / "out"
            for name in ("start", "run"):
                for bad in ("big", "100x100", "1700"):
                    code, _ = command([name, "--exe", str(fake.exe), "--datadir", str(fake.scratch), "--out", str(out), "--window", bad])
                    self.assertEqual(code, edge_mcp.EXIT_USAGE, msg=(name, bad))
            self.assertEqual(conf.read_bytes(), before)
            self.assertFalse(out.exists())
            self.assertEqual(self.window_of(conf), "0; 0; 1200; 800; 0")

    def test_start_and_run_exit_with_2_on_a_conf_they_cannot_read_and_start_nothing(self):
        with FakeProfileRoot() as fake:
            conf = fake.scratch / "EdgeSlicer.conf"
            conf.write_bytes(b"not a conf")
            for name in ("start", "run"):
                code, printed = command([name, "--exe", str(fake.exe), "--datadir", str(fake.scratch), "--out", str(fake.scratch / "out")])
                self.assertEqual(code, edge_mcp.EXIT_USAGE, msg=name)
                self.assertIn("--window keep", printed, msg=name)
            self.assertEqual(conf.read_bytes(), b"not a conf")
            # No copy was started, no session note is left and the folder is free again: only the lock file stays.
            self.assertEqual([p.name for p in (fake.scratch / "mcp").iterdir()], ["holder.lock"])
            self.assertEqual(edge_mcp.live_copies(fake.scratch), {})


class SessionArguments(unittest.TestCase):
    def test_arguments_come_as_json_or_from_a_file(self):
        self.assertEqual(edge_mcp.tool_arguments("", None), {})
        self.assertEqual(edge_mcp.tool_arguments('{"plates": "all"}', None), {"plates": "all"})
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "a.json"
            path.write_text('﻿{"name": "0.20mm Standard", "slot": 1}', encoding="utf-8")  # a BOM, as PowerShell writes
            self.assertEqual(edge_mcp.tool_arguments("", str(path)), {"name": "0.20mm Standard", "slot": 1})
            for text, file in (('{"a": 1}', str(path)), ("{plates: all}", None), ("[1]", None), ('"all"', None), ("", str(Path(tmp) / "none.json"))):
                with self.assertRaises(ValueError, msg=repr((text, file))):
                    edge_mcp.tool_arguments(text, file)

    def test_a_wrong_command_line_exits_with_2_and_asks_nothing(self):
        with FakeCopy() as fake:
            dd = str(fake.datadir)
            for argv in (["call", "--datadir", dd], ["call", "plate_slice"], ["call", "--datadir", dd, "plate_slice", "{plates}"],
                         ["call", "--datadir", dd, "plate_slice", "[1]"], ["tools"], ["stop"], ["stop", "--datadir", dd, "--force"],
                         ["start", "--exe", "x.exe", "--datadir", dd], ["start", "--datadir", dd, "--out", dd]):
                self.assertEqual(command(argv)[0], edge_mcp.EXIT_USAGE, msg=argv)
            self.assertEqual(fake.calls, [])

    def test_the_brief_line_of_a_tool(self):
        self.assertEqual(edge_mcp.brief_schema({"name": "app_state"}), "app_state()")
        self.assertEqual(edge_mcp.brief_schema({"name": "t", "inputSchema": {"required": ["a"], "properties": {
            "a": {"type": "string", "enum": ["x", "y"]}, "b": {"type": ["string", "integer"], "default": "current"}, "c": {}}}}),
            't(a: "x"|"y", b?: string|integer = "current", c?: any)')


class StartGuard(unittest.TestCase):
    def test_start_refuses_a_profile_folder_before_it_writes_or_starts_anything(self):
        with FakeProfileRoot() as fake:
            before = fake.conf.read_bytes()
            portable = fake.exe.parent / "data_dir"
            for datadir in (str(fake.profile), str(fake.appdata), str(portable), "scratch"):
                out = fake.scratch / "out"
                code, _ = command(["start", "--exe", str(fake.exe), "--datadir", datadir, "--out", str(out), "--seed-send-preset"])
                self.assertEqual(code, edge_mcp.EXIT_USAGE, msg=datadir)
                self.assertFalse(out.exists(), msg=datadir)
            self.assertEqual(fake.conf.read_bytes(), before)
            self.assertEqual(sorted(p.name for p in fake.profile.iterdir()), ["EdgeSlicer.conf"])
            self.assertFalse(portable.exists())


@unittest.skipUnless(sys.platform == "win32", "--private-hub is Windows only")
class PrivateHub(unittest.TestCase):
    def test_a_new_or_empty_folder_gets_a_marker_naming_it(self):
        with FakeProfileRoot() as fake:
            for name in ("new", "empty"):
                datadir = fake.scratch / name
                if name == "empty":
                    datadir.mkdir()
                made = edge_mcp.private_hub_folder(str(datadir), str(fake.exe))
                lines = (datadir / edge_mcp.PRIVATE_HUB_MARKER).read_text(encoding="utf-8").splitlines()
                self.assertEqual(lines, [edge_mcp.PRIVATE_HUB_FIRST_LINE, str(made)])
                (datadir / "EdgeSlicer.conf").write_text("{}", encoding="utf-8")
                self.assertEqual(edge_mcp.private_hub_folder(str(datadir), str(fake.exe)), made)  # a second start

    def test_the_marker_is_the_one_the_app_reads(self):
        source = (Path(__file__).resolve().parents[2] / "src" / "common_func" / "PrivateHubGuard.hpp").read_text(encoding="utf-8")
        self.assertIn('"%s"' % edge_mcp.PRIVATE_HUB_MARKER, source)
        self.assertIn('"%s"' % edge_mcp.PRIVATE_HUB_FIRST_LINE, source)

    def test_any_other_folder_is_refused_and_left_alone(self):
        with FakeProfileRoot() as fake:
            used = fake.scratch / "used"
            used.mkdir()
            (used / "EdgeSlicer.conf").write_text("{}", encoding="utf-8")
            first, copied = fake.scratch / "first", fake.scratch / "copied"
            edge_mcp.private_hub_folder(str(first), str(fake.exe))
            copied.mkdir()
            marker = (first / edge_mcp.PRIVATE_HUB_MARKER).read_bytes()
            (copied / edge_mcp.PRIVATE_HUB_MARKER).write_bytes(marker)
            for datadir in (used, copied, fake.profile, fake.appdata / "BambuStudio", fake.exe.parent / "data_dir"):
                before = sorted(p.name for p in datadir.iterdir()) if datadir.exists() else None
                out = datadir / "out"  # --out inside the folder must not make it either
                code, _ = command(["start", "--exe", str(fake.exe), "--datadir", str(datadir), "--out", str(out),
                                   "--private-hub", "--seed-printer"])
                self.assertEqual(code, edge_mcp.EXIT_USAGE, msg=str(datadir))
                self.assertEqual(sorted(p.name for p in datadir.iterdir()) if datadir.exists() else None, before, msg=str(datadir))
            self.assertEqual((copied / edge_mcp.PRIVATE_HUB_MARKER).read_bytes(), marker)


def files_of(folder):
    return {str(p.relative_to(folder)): p.read_bytes() if p.name != "holder.lock" else None
            for p in Path(folder).rglob("*") if p.is_file()}


class Instances(unittest.TestCase):
    def start(self, fake, *more, out="out2"):
        return command(["start", "--exe", str(fake.exe), "--datadir", str(fake.scratch), "--out", str(fake.scratch.parent / out)] + list(more))

    def test_the_name_is_the_one_the_app_takes(self):
        for good in ("a", "B2", "second-copy", "x_1", "a" * 32):
            self.assertEqual(edge_mcp.parse_instance(good), good)
        for bad in ("", "-a", "_a", "a b", "a/b", "..", "a.b", "a" * 33, "\u00e9", "a\n", "a\\b"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                edge_mcp.parse_instance(bad)
        for name in ("call", "tools", "ready", "stop", "screenshot", "start"):
            argv = [name, "--datadir", "x", "--instance", "a/b"] + {"call": ["app_state"], "screenshot": ["--file", "f"],
                                                                      "start": ["--exe", "e", "--out", "o"]}.get(name, [])
            self.assertEqual(command(argv)[0], edge_mcp.EXIT_USAGE, msg=name)
        source = Path(edge_mcp.__file__).resolve().parents[2] / "src" / "slic3r" / "GUI" / "Mcp" / "McpToken.cpp"
        self.assertIn('"%s" + instance' % edge_mcp.INSTANCE_PREFIX, source.read_text(encoding="utf-8"))

    def test_each_command_reaches_the_copy_it_names(self):
        with FakeCopy() as one, FakeCopy(datadir=one.datadir, instance="b", pid=2) as two:
            folder = str(one.datadir)
            command(["call", "--datadir", folder, "app_state", '{"n": 1}'])
            command(["call", "--datadir", folder, "--instance", "b", "app_state", '{"n": 2}'])
            self.assertEqual((one.calls, two.calls), ([("app_state", {"n": 1})], [("app_state", {"n": 2})]))
            code, out = command(["ready", "--datadir", folder, "--instance", "b", "--timeout", "5"])
            self.assertEqual((code, json.loads(out)), (0, {"ready": True, "pid": 2, "port": two.port, "dialogs": ["Restore"], "instance": "b"}))
            shot = Path(folder) / "b.png"
            code, _ = command(["screenshot", "--datadir", folder, "--instance", "b", "--file", str(shot)])
            self.assertEqual((code, two.calls[-1][0], shot.is_file()), (0, "window_screenshot", True))
            self.assertEqual(command(["tools", "--datadir", folder, "--instance", "b"])[0], 0)
            code, _ = command(["stop", "--datadir", folder, "--instance", "b", "--timeout", "10"])
            self.assertEqual((code, one.open, two.open), (0, True, False))
            code, out = command(["call", "--datadir", folder, "--instance", "b", "app_state"])
            self.assertEqual((code, json.loads(out)["code"]), (edge_mcp.EXIT_NO_COPY, "no_copy"))
            self.assertIn("running there: one without --instance", json.loads(out)["error"])

    def test_two_copies_are_held_on_one_folder(self):
        with FakeProfileRoot() as fake, Holder(fake) as first, Holder(fake, "--instance", "b", out="out2") as second:
            conf = (fake.scratch / "EdgeSlicer.conf").read_bytes()
            self.assertEqual((first.ready_line()["pid"], "instance" in first.ready_line()), (first.copy.pid, False))
            self.assertEqual((second.ready_line()["pid"], second.ready_line()["instance"]), (second.copy.pid, "b"))
            self.assertIn("(conf created)", first.text())
            self.assertIn("left alone", second.text())
            live = edge_mcp.live_copies(fake.scratch)
            self.assertEqual({name: copy["pid"] for name, copy in live.items()}, {"": first.copy.pid, "b": second.copy.pid})
            code, out = command(["stop", "--datadir", str(fake.scratch), "--instance", "b", "--timeout", "10"])
            reply = next(json.loads(line) for line in out.splitlines() if line.startswith("{"))  # beside the holder's own lines
            self.assertEqual((code, reply["holder_ended"]), (0, True))
            self.assertEqual(list(edge_mcp.live_copies(fake.scratch)), [""])
            self.assertTrue(first.copy.fake.open)
            self.assertEqual((fake.scratch / "EdgeSlicer.conf").read_bytes(), conf)

    def test_a_second_start_without_a_name_is_refused_and_changes_nothing(self):
        with FakeProfileRoot() as fake, Holder(fake) as first:
            before = files_of(fake.scratch)
            made = len(StandIn.made)
            code, out = self.start(fake)
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            for part in ("already runs with this data folder", "pid %d" % first.copy.pid, "--instance NAME", "stop --datadir"):
                self.assertIn(part, out)
            code, out = command(["run", "--exe", str(fake.exe), "--datadir", str(fake.scratch), "--out", str(fake.scratch.parent / "out3")])
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            self.assertIn("already runs with this data folder", out)
            self.assertEqual((files_of(fake.scratch), len(StandIn.made)), (before, made))
            self.assertFalse((fake.scratch.parent / "out2").exists())
            self.assertEqual(command(["call", "--datadir", str(fake.scratch), "app_state"])[0], 0)  # the first is still the one reached

    def test_what_a_copy_beside_another_may_not_ask_for(self):
        with FakeProfileRoot() as fake, Holder(fake, "--instance", "a") as first:
            before = files_of(fake.scratch)
            for more, why in ((["--instance", "A"], "already runs"),
                              (["--instance", "b", "--seed-printer"], "--seed-printer write into"),
                              (["--instance", "b", "--private-hub"], "no other copy uses"),
                              (["--instance", "b", "--port", str(first.copy.fake.port)], "is the port of a copy")):
                code, out = self.start(fake, *more)
                self.assertEqual(code, edge_mcp.EXIT_USAGE, msg=more)
                self.assertIn(why, out)
            code, out = self.start(fake, "--instance", "b", out="out")
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            self.assertIn("name another", out)
            code, out = command(["run", "--exe", str(fake.exe), "--datadir", str(fake.scratch), "--out", str(fake.scratch.parent / "out3")])
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            self.assertIn("no other copy uses", out)
            after = files_of(fake.scratch)
            after.pop(os.path.join("mcp", "holder.lock"), None)  # run made that one: it had no copy of its own name in the way
            self.assertEqual(after, before)

    def test_a_folder_with_a_private_hub_takes_no_second_copy(self):
        hub = {"": {"pid": 5, "port": 1, "out": "", "private_hub": True}}
        with self.assertRaisesRegex(ValueError, "no other copy uses"):
            edge_mcp.refuse_shared_start("dd", "b", hub)

    def test_a_copy_that_is_only_being_started_holds_its_folder(self):
        with FakeProfileRoot() as fake:
            claim = edge_mcp.Claim(fake.scratch)  # nothing serves yet
            try:
                code, out = self.start(fake)
                self.assertEqual(code, edge_mcp.EXIT_USAGE)
                self.assertIn("it is starting", out)
            finally:
                claim.release()
            self.assertEqual(edge_mcp.live_copies(fake.scratch), {})

    def test_what_a_copy_that_was_ended_left_behind_does_not_hold_the_folder(self):
        with FakeProfileRoot() as fake:
            for instance in ("", "b"):
                folder = edge_mcp.instance_folder(fake.scratch, instance)
                folder.mkdir(parents=True)
                # This process's own pid: a pid that runs is not what makes a copy live.
                (folder / "server.json").write_text(json.dumps({"url": "http://127.0.0.1:9/mcp", "token": "t", "pid": os.getpid()}), encoding="utf-8")
                (folder / "session.json").write_text(json.dumps({"holder_pid": os.getpid(), "pid": os.getpid()}), encoding="utf-8")
                (folder / "holder.lock").write_bytes(b"")
            self.assertEqual(edge_mcp.live_copies(fake.scratch), {})
            with Holder(fake) as first:
                self.assertEqual(first.ready_line()["pid"], first.copy.pid)

    def test_a_copy_of_an_older_launcher_is_seen_by_its_answer(self):
        with FakeProfileRoot() as fake, FakeCopy(datadir=fake.scratch, pid=77):  # no holder.lock, no session.json
            code, out = self.start(fake)
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            self.assertIn("pid 77", out)


class StartQuestion(unittest.TestCase):
    """A file given with --arg makes the app ask something while it opens."""

    def test_ready_returns_at_once_with_the_dialog(self):
        import time
        with FakeCopy(question="Customized Preset") as fake:
            began = time.monotonic()
            code, out = command(["ready", "--datadir", str(fake.datadir), "--timeout", "60"])
            reply = json.loads(out)
            self.assertLess(time.monotonic() - began, 20)
            self.assertEqual((code, reply["ready"], reply["code"], reply["dialogs"]),
                             (edge_mcp.EXIT_REFUSED, False, "dialog_open", ["Customized Preset"]))
            command(["call", "--datadir", str(fake.datadir), "dialog_answer", '{"button": "ok"}'])
            code, out = command(["ready", "--datadir", str(fake.datadir), "--timeout", "5"])
            self.assertEqual((code, json.loads(out)["ready"]), (0, True))

    def test_start_says_so_and_keeps_the_copy(self):
        original = StandIn.start

        def asks(copy):
            original(copy)
            copy.fake.question = "Customized Preset"

        StandIn.start = asks
        try:
            with FakeProfileRoot() as fake, Holder(fake) as first:
                line = first.ready_line()
                self.assertEqual((line["ready"], line["dialogs"]), (False, ["Customized Preset"]))
                self.assertTrue(first.thread.is_alive())
                self.assertEqual(command(["call", "--datadir", str(fake.scratch), "app_state"])[0], 0)
        finally:
            StandIn.start = original

    def test_stop_waits_for_a_load_that_is_ending(self):
        with FakeCopy(question="") as fake:
            code, out = command(["stop", "--datadir", str(fake.datadir), "--timeout", "10"])
            self.assertEqual((code, json.loads(out)["ended"], len(fake.calls)), (0, True, 2))


class SessionCalls(unittest.TestCase):
    def test_a_call_prints_the_reply_and_exits_with_0(self):
        with FakeCopy() as fake:
            code, out = command(["call", "--datadir", str(fake.datadir), "plate_slice", '{"plates": "all"}'])
            self.assertEqual((code, json.loads(out)), (0, {"tool": "plate_slice", "arguments": {"plates": "all"}}))
            code, out = command(["call", "--datadir", str(fake.datadir), "app_state"])
            self.assertEqual((code, json.loads(out)["arguments"]), (0, {}))
            path = fake.datadir / "args.json"
            path.write_text('{"type": "process", "name": "a \\"quoted\\" name"}', encoding="utf-8")
            code, out = command(["call", "--datadir", str(fake.datadir), "preset_select", "--args-file", str(path)])
            self.assertEqual((code, fake.calls[-1]), (0, ("preset_select", {"type": "process", "name": 'a "quoted" name'})))

    def test_a_refusal_prints_its_code_and_exits_with_1(self):
        with FakeCopy() as fake:
            code, out = command(["call", "--datadir", str(fake.datadir), "plate_slice", '{"plates": 99}'])
            reply = json.loads(out)
            self.assertEqual((code, reply["refused"], reply["code"]), (edge_mcp.EXIT_REFUSED, True, "no_such_plate"))
            self.assertIn("index of a plate", reply["error"])

    def test_a_tool_the_copy_does_not_have_gets_a_code(self):
        self.assertEqual(edge_mcp._refusal(edge_mcp.McpError('{"code": -32602, "message": "Unknown tool: nope"}'))["code"], "unknown_tool")
        self.assertEqual(edge_mcp._refusal(edge_mcp.McpError("No modal dialog is open"))["code"], "")

    def test_ready_waits_for_a_copy_and_gives_up_in_time(self):
        with FakeCopy() as fake:
            code, out = command(["ready", "--datadir", str(fake.datadir), "--timeout", "5"])
            self.assertEqual((code, json.loads(out)), (0, {"ready": True, "pid": 1, "port": fake.port, "dialogs": ["Restore"]}))
        with tempfile.TemporaryDirectory() as tmp:
            code, out = command(["ready", "--datadir", tmp, "--timeout", "1"])
            self.assertEqual((code, json.loads(out)["ready"]), (edge_mcp.EXIT_NO_COPY, False))

    def test_no_copy_exits_with_3_for_every_command(self):
        with tempfile.TemporaryDirectory() as tmp:
            for argv in (["call", "--datadir", tmp, "app_state"], ["tools", "--datadir", tmp], ["stop", "--datadir", tmp]):
                code, out = command(argv)
                self.assertEqual((code, json.loads(out)["code"]), (edge_mcp.EXIT_NO_COPY, "no_copy"), msg=argv)
        with FakeCopy() as fake:
            datadir = str(fake.datadir)
            info = (fake.datadir / "mcp" / "server.json").read_text(encoding="utf-8")
            fake.close()
            (fake.datadir / "mcp" / "server.json").write_text(info, encoding="utf-8")  # left behind by a copy that was ended
            code, out = command(["call", "--datadir", datadir, "app_state"])
            self.assertEqual((code, json.loads(out)["code"]), (edge_mcp.EXIT_NO_COPY, "no_copy"))

    def test_an_endpoint_that_is_not_loopback_is_never_asked(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "mcp").mkdir()
            (Path(tmp) / "mcp" / "server.json").write_text(json.dumps({"url": "http://192.0.2.1:80/mcp", "token": "t"}), encoding="utf-8")
            code, out = command(["call", "--datadir", tmp, "app_state"])
            self.assertEqual((code, json.loads(out)["code"]), (edge_mcp.EXIT_NO_COPY, "no_copy"))

    def test_a_picture_goes_to_the_file(self):
        with FakeCopy() as fake:
            target = fake.datadir / "shots" / "a.png"
            code, out = command(["call", "--datadir", str(fake.datadir), "window_screenshot", '{"target": "canvas"}', "--file", str(target)])
            self.assertEqual((code, json.loads(out)), (0, {"width": 2, "height": 1, "file": str(target)}))
            self.assertEqual(target.read_bytes(), FakeCopy.PNG)
            code, out = command(["call", "--datadir", str(fake.datadir), "window_screenshot"])
            self.assertEqual((code, json.loads(out)["images"]), (0, 1))
            self.assertNotIn("cGljdHVyZQ", out)  # the picture's bytes are never printed

    def test_screenshot_prints_a_refusal_as_call_does(self):
        with FakeCopy() as fake:
            target = fake.datadir / "p.png"
            code, out = command(["screenshot", "--datadir", str(fake.datadir), "--file", str(target), "--target", "w9"])
            reply = json.loads(out)
            self.assertEqual((code, reply["refused"], reply["code"]), (edge_mcp.EXIT_REFUSED, True, "unsupported"))
            self.assertFalse(target.exists())
            code, out = command(["screenshot", "--datadir", str(fake.datadir), "--file", str(target)])
            self.assertEqual((code, json.loads(out)["file"], target.read_bytes()), (0, str(target), FakeCopy.PNG))
        with tempfile.TemporaryDirectory() as tmp:
            code, out = command(["screenshot", "--datadir", tmp, "--file", str(Path(tmp) / "p.png")])
            self.assertEqual((code, json.loads(out)["code"]), (edge_mcp.EXIT_NO_COPY, "no_copy"))

    def test_output_is_utf8_whatever_the_code_page(self):
        import subprocess
        script = ("import sys; sys.path.insert(0, %r); import edge_mcp; edge_mcp.utf8_output(); "
                  "edge_mcp._emit('tree \\u2713 \\u4e2d \\U0001f512')" % os.path.dirname(os.path.abspath(edge_mcp.__file__)))
        env = dict(os.environ, PYTHONIOENCODING="cp1252")
        done = subprocess.run([sys.executable, "-B", "-c", script], capture_output=True, env=env)
        self.assertEqual((done.returncode, done.stdout.decode("utf-8").strip()), (0, "tree ✓ 中 \U0001f512"))

    def test_tools_lists_names_and_schemas(self):
        with FakeCopy() as fake:
            code, out = command(["tools", "--datadir", str(fake.datadir)])
            listed = json.loads(out)
            self.assertEqual((code, [t["name"] for t in listed]), (0, ["plate_slice", "preset_select"]))
            self.assertEqual(listed[1]["inputSchema"]["required"], ["type", "name"])
            code, out = command(["tools", "--datadir", str(fake.datadir), "--brief"])
            self.assertEqual((code, out.splitlines()), (0, ['plate_slice(plates?: string|integer = "current")',
                                                            'preset_select(type: "printer"|"process", name: string, slot?: integer)']))

    def test_two_copies_are_told_apart_by_their_data_folder(self):
        with FakeCopy() as one, FakeCopy() as two:
            self.assertNotEqual(one.port, two.port)
            command(["call", "--datadir", str(one.datadir), "app_state", '{"n": 1}'])
            command(["call", "--datadir", str(two.datadir), "app_state", '{"n": 2}'])
            self.assertEqual((one.calls, two.calls), ([("app_state", {"n": 1})], [("app_state", {"n": 2})]))


class SessionStop(unittest.TestCase):
    def test_stop_exits_with_0_when_the_copy_ended(self):
        with FakeCopy() as fake:
            code, out = command(["stop", "--datadir", str(fake.datadir), "--timeout", "10"])
            reply = json.loads(out)
            self.assertEqual((code, reply["ended"], reply["app_quit"]["discarded_changes"]), (0, True, False))
            self.assertEqual(fake.calls, [("app_quit", {})])

    def test_stop_does_not_drop_changes_unless_told_to(self):
        with FakeCopy(unsaved=True) as fake:
            code, out = command(["stop", "--datadir", str(fake.datadir), "--timeout", "10"])
            reply = json.loads(out)
            self.assertEqual((code, reply["ended"], reply["code"]), (edge_mcp.EXIT_REFUSED, False, "unsaved_changes"))
            self.assertTrue(fake.open)
            code, out = command(["stop", "--datadir", str(fake.datadir), "--discard", "--timeout", "10"])
            self.assertEqual((code, json.loads(out)["ended"], fake.calls[-1]), (0, True, ("app_quit", {"discard": True})))

    def test_stop_exits_with_1_when_the_copy_does_not_end(self):
        with FakeCopy(quits=False) as fake:
            code, out = command(["stop", "--datadir", str(fake.datadir), "--timeout", "1"])
            self.assertEqual((code, json.loads(out)["ended"]), (edge_mcp.EXIT_REFUSED, False))

    def test_stop_waits_for_the_holder_to_finish(self):
        with FakeCopy() as fake:
            note = edge_mcp.session_file(fake.datadir)
            note.write_text("{}", encoding="utf-8")
            import threading
            threading.Timer(1.5, note.unlink).start()
            code, out = command(["stop", "--datadir", str(fake.datadir), "--timeout", "10"])
            self.assertEqual((code, json.loads(out)["holder_ended"]), (0, True))


class ScriptedApp:
    """A stand-in for a copy's tools, enough for check_set: a sidebar with two setting fields, a checkbox, a combo
    box, three preset lists and a Preferences dialog with one combo box. `deaf` names controls whose handlers do
    not run: the control takes the value and nothing behind it changes, which is what the check must catch."""

    PROCESSES = ["0.16 Optimal", "0.20 Standard"]

    def __init__(self, datadir, deaf=(), modified=()):
        self.datadir, self.deaf = Path(datadir), set(deaf)
        self.values = {"layer_height": "0.16", "initial_layer_print_height": "0.2", "only_one_wall_top": "0", "seam_position": "aligned"}
        self.modified = set(modified)
        self.shown = {}  # what a deaf control shows, apart from what the app holds
        self.presets = {"printer": "Test printer", "process": self.PROCESSES[0], "filaments": ["Generic PLA @System"]}
        self.dialogs, self.page, self.sets = [], 0, []
        (self.datadir / "EdgeSlicer.conf").write_text('{"app": {"default_page": "0"}}\n# MD5 checksum 0\n', encoding="utf-8")

    def visible_desktop(self):
        return {"foreground": 1, "foreground_is_copy": False, "pointer": [0, 0]}

    def lines(self):
        v = self.values
        if self.dialogs and self.dialogs[-1]["title"] == "Preferences":
            return ['[w30] combo "Default Page" = "%s" (ComboBox) [options: Home | Prepare]' % ("Home", "Prepare")[self.page]]
        return ['[m1] menu_item "Preferences"',
                '[w1] button "Slice plate" (Button)',
                '[w2] combo "Bed type" = "Smooth Plate" (ComboBox) [disabled] [options: Smooth Plate | Textured Plate]',
                '[w3] combo = "%s" (PlaterPresetComboBox) [options: ------ User presets ------ | Test printer | Other printer]' % self.presets["printer"],
                '[w4] combo = "Generic PLA" (PlaterPresetComboBox) [options: Generic PETG | Generic PLA]',
                '[w5] combo = "%s" (TabPresetComboBox) [options: ------ System presets ------ | %s]' % (self.presets["process"], " | ".join(self.PROCESSES)),
                '[w6] text "Layer height" = "%s" (TextInput) option=layer_height' % self.shown.get("w6", v["layer_height"]),
                '[w7] text "First layer height" = "%s" (TextInput) option=initial_layer_print_height' % v["initial_layer_print_height"],
                '[w8] checkbox "Only one wall on top surfaces" (CheckBox) option=only_one_wall_top [%s]' % ("checked" if v["only_one_wall_top"] == "1" else "unchecked"),
                '[w9] combo "Seam position" = "%s" (ComboBox) option=seam_position [options: Aligned | Back | Random]' % v["seam_position"].capitalize()]

    def refuse(self, code, **more):
        raise edge_mcp.McpError("refused\n" + json.dumps(dict(more, code=code)))

    def call(self, name, arguments=None):
        a = arguments or {}
        if name == "widget_list":
            query = a.get("query", "").lower()
            return {"tree": "\n".join(l for l in self.lines() if query in l.lower())}
        if name == "settings_get":
            return {"values": {k: self.values[k] for k in a["keys"]}, "modified": sorted(self.modified)}
        if name == "app_state":
            return {"presets": json.loads(json.dumps(self.presets)), "dialogs": list(self.dialogs)}
        if name == "preset_list":
            return {"presets": [{"name": n} for n in self.PROCESSES]}
        if name == "window_list":
            return {"windows": [{"title": d["title"], "modal": True} for d in self.dialogs]}
        if name == "widget_click":
            self.dialogs.append({"title": "Preferences", "buttons": [{"label": "Close"}]})
            return {"queued": True}
        if name == "dialog_answer":
            closed = self.dialogs.pop()
            if closed["title"] == "Preferences":
                (self.datadir / "EdgeSlicer.conf").write_text(json.dumps({"app": {"default_page": str(self.page)}}) + "\n# MD5 checksum 0\n", encoding="utf-8")
            else:
                self.values["layer_height"] = "0.28"  # Adjust
            return {}
        assert name == "widget_set", name
        return self.widget_set(a["ref"], a["value"], a.get("commit", "focus"))

    def widget_set(self, ref, value, commit):
        self.sets.append((ref, value))
        in_dialog = bool(self.dialogs)
        if ref == "w99999999":
            self.refuse("stale_ref")
        if in_dialog and ref != "w30":
            self.refuse("dialog_open")
        if commit not in ("focus", "enter", "none"):
            self.refuse("invalid_arguments", why="commit is focus, enter or none")
        if ref in ("w1", "m1"):
            self.refuse("unsupported", **{"class": "Button"})
        if ref == "w2":
            self.refuse("disabled")
        if ref in self.deaf:
            self.shown[ref] = value
            return {"queued": True}
        if ref in ("w6", "w7"):
            key = "layer_height" if ref == "w6" else "initial_layer_print_height"
            self.values[key] = str(value)
            self.modified.add(key)
            if str(value) == "5":
                self.dialogs.append({"title": "EdgeSlicer info", "buttons": [{"label": "Adjust"}, {"label": "Ignore"}]})
        elif ref == "w8":
            if value not in (True, False):
                self.refuse("invalid_arguments")
            if (self.values["only_one_wall_top"] == "1") == value:
                return {"queued": False, "changed": False}
            self.values["only_one_wall_top"] = "1" if value else "0"
        elif ref == "w9":
            self.values["seam_position"] = value.lower()
        elif ref == "w5":
            if value == 0:
                self.refuse("invalid_arguments", options=[])
            self.presets["process"] = value
        elif ref == "w4":
            self.presets["filaments"][0] = value + " @System"
        elif ref == "w3":
            if value == 0:
                self.refuse("invalid_arguments", options=[])
            self.presets["printer"] = value + " (0.4 nozzle)"
        elif ref == "w30":
            if value not in ("Home", "Prepare"):
                self.refuse("invalid_arguments", options=[{"index": 0, "label": "Home"}, {"index": 1, "label": "Prepare"}])
            self.page = ("Home", "Prepare").index(value)
        return {"queued": True}


class SetCheck(unittest.TestCase):
    def run_check(self, **app):
        from unittest import mock
        wait_for, wait_dialogs = edge_mcp._wait_for, edge_mcp._wait_dialogs
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(edge_mcp, "_wait_for", lambda read, good, timeout=10: wait_for(read, good, 0.4)), \
                mock.patch.object(edge_mcp, "_wait_dialogs", lambda client, want, timeout=15: wait_dialogs(client, want, 0.4)), \
                mock.patch.object(edge_mcp.time, "sleep", lambda seconds: None):
            # A step that fails waits out its time; the stand-in answers at once, so the waits are cut short.
            fake, report = ScriptedApp(tmp, **app), {}
            passed = edge_mcp.check_set(fake, fake, report, tmp)
            return passed, report["set"], fake

    def test_wait_for_returns_at_once_or_gives_the_last_value_when_time_is_up(self):
        reads = iter(range(100))
        self.assertEqual(edge_mcp._wait_for(lambda: next(reads), lambda v: v >= 0), 0)
        self.assertEqual(edge_mcp._wait_for(lambda: next(reads), lambda v: v == 3, timeout=5), 3)
        self.assertEqual(edge_mcp._wait_for(lambda: "never", lambda v: False, timeout=0.4), "never")

    def test_every_step_holds_when_each_set_reaches_what_is_behind_the_control(self):
        passed, result, fake = self.run_check()
        self.assertEqual(result["failed"], [])
        self.assertTrue(passed)
        self.assertEqual(set(result["steps"]), {
            "text_field_marks_preset_modified", "checkbox_toggles", "setting_combo_picks_a_row", "preset_combo_switches_preset",
            "filament_combo_switches_filament", "dialog_from_a_set_does_not_hold_the_call", "preferences_combo_is_stored",
            "printer_combo_switches_printer"})
        self.assertEqual(result["steps"]["text_field_marks_preset_modified"]["option"], "layer_height")
        self.assertEqual(result["steps"]["printer_combo_switches_printer"]["printer_after"], "Other printer (0.4 nozzle)")
        self.assertGreaterEqual(len(result["refusals"]), 9)
        self.assertFalse(fake.dialogs)

    def test_a_control_that_takes_the_value_while_nothing_behind_it_changes_fails_its_step(self):
        # The field shows 0.24, and settings_get still says 0.16 with nothing modified.
        passed, result, _ = self.run_check(deaf={"w6"})
        self.assertFalse(passed)
        self.assertIn("text_field_marks_preset_modified", result["failed"])
        for ref, step in (("w5", "preset_combo_switches_preset"), ("w9", "setting_combo_picks_a_row"), ("w30", "preferences_combo_is_stored")):
            passed, result, _ = self.run_check(deaf={ref})
            self.assertFalse(passed, msg=step)
            self.assertIn(step, result["failed"])

    def test_the_text_step_takes_a_setting_the_preset_does_not_hold_modified_yet(self):
        passed, result, fake = self.run_check(modified={"layer_height"})
        self.assertTrue(passed, msg=result["failed"])
        self.assertEqual(result["steps"]["text_field_marks_preset_modified"]["option"], "initial_layer_print_height")
        self.assertEqual(fake.sets[0][0], "w7")


class OutboundTools(unittest.TestCase):
    """The commands check's no_export_or_send_tool rule: of the tools that write or send, export_gcode alone is allowed
    (owner D1, 2026-12-18). The pretend printer and the private hub reach nothing outside the copy."""

    def test_export_gcode_alone_is_allowed(self):
        self.assertEqual(edge_mcp.outbound_tools(["project_save", "plate_slice", "export_gcode", "preset_list"]), [])

    def test_the_pretend_printer_and_the_private_hub_are_no_way_out(self):
        self.assertEqual(edge_mcp.outbound_tools(["pretend_printer_load", "pretend_printer_report", "pretend_printer_state",
                                                  "pretend_printer_remove", "private_hub_printers"]), [])
        self.assertEqual(edge_mcp.outbound_tools(["pretend_printer_send", "printer_load"]), ["pretend_printer_send", "printer_load"])

    def test_every_other_export_send_print_or_upload_tool_is_caught(self):
        for name in ("export_3mf", "export_stl", "export_gcode_to_printer", "gcode_export", "send_print", "plate_send",
                     "print_plate", "upload_gcode", "printer_upload", "Export_Gcode", "export_gcode2", "project_export"):
            with self.subTest(name=name):
                self.assertEqual(edge_mcp.outbound_tools(["export_gcode", name]), [name])


if __name__ == "__main__":
    unittest.main()
