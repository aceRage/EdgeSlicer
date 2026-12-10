#!/usr/bin/env python3
"""Tests of edge_mcp.py that need no EdgeSlicer: the data folder guard, the loopback rule, no proxy.

    python -I tools/mcp/test_edge_mcp.py

The "real profile" folder of these tests is a temporary folder that APPDATA (or its counterpart) is pointed at for
the length of a test; nothing outside the temporary folder is read or written."""

import json
import os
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
        self.appdata = root / "appdata"
        self.profile = self.appdata / "EdgeSlicer"
        self.profile.mkdir(parents=True)
        self.conf = self.profile / "EdgeSlicer.conf"
        self.conf.write_text('{"app": {"real": "1"}}\n# MD5 checksum 0123\n', encoding="utf-8")
        self.scratch = root / "scratch"
        self.scratch.mkdir()
        self.saved = {name: os.environ.get(name) for name in ("APPDATA", "XDG_CONFIG_HOME", "HOME")}
        os.environ["APPDATA"] = str(self.appdata)
        os.environ["XDG_CONFIG_HOME"] = str(self.appdata)
        return self

    def __exit__(self, *exc):
        for name, value in self.saved.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value
        self.tmp.cleanup()


@unittest.skipIf(sys.platform == "darwin", "the protected root on macOS is under the home folder, not an environment variable")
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


class FakeCopy:
    """A stand-in for a running copy: an MCP endpoint on 127.0.0.1 with three tools, and the mcp/server.json a
    copy writes into its data folder. `app_quit` stops it, as the app's own does."""

    PNG = b"\x89PNG\r\n\x1a\n" + b"picture"

    def __init__(self, quits=True, unsaved=False):
        self.quits, self.unsaved, self.calls = quits, unsaved, []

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
                    if name == "plate_slice" and arguments.get("plates") == 99:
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
        self.datadir = Path(self.tmp.name) / "dd"
        (self.datadir / "mcp").mkdir(parents=True)
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        (self.datadir / "mcp" / "server.json").write_text(json.dumps(
            {"url": "http://127.0.0.1:%d/mcp" % self.port, "token": "secret", "port": self.port, "pid": 1}), encoding="utf-8")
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
                (self.datadir / "mcp" / "server.json").unlink()
            except OSError:
                pass

    def __exit__(self, *exc):
        self.close()
        self.thread.join(5)
        self.tmp.cleanup()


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


@unittest.skipIf(sys.platform == "darwin", "the protected root on macOS is under the home folder, not an environment variable")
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
            self.assertFalse((fake.scratch / "mcp").exists())  # no copy was started: no session note, no token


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


@unittest.skipIf(sys.platform == "darwin", "the protected root on macOS is under the home folder, not an environment variable")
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


if __name__ == "__main__":
    unittest.main()
