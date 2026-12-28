#!/usr/bin/env python3
"""Tests of the macOS launcher in edge_mcp.py (MacCopy) that need no EdgeSlicer: a scripted stand-in plays the app.

    python -I tools/mcp/test_edge_mcp_mac.py

The stand-in is a small Python program started with this interpreter in place of the app's executable: it writes
<datadir>/mcp/server.json as the app does and answers initialize, tools/list and a few tools on 127.0.0.1. Its
`--mode` makes it misbehave (end at once, name the wrong pid, ignore app_quit or SIGTERM, leave a child behind).
Most tests run on Windows too; the ones about process groups and the macOS system tools need macOS (or POSIX)."""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import edge_mcp  # noqa: E402

POSIX = hasattr(os, "killpg")

# The stand-in. It takes the app's own arguments (--mcp, --datadir, --no-hub...) and ignores those it does not use.
FAKE_APP = r'''
import argparse, http.server, json, os, signal, subprocess, sys, threading, time
from pathlib import Path

parser = argparse.ArgumentParser(allow_abbrev=False)
parser.add_argument("--mode", default="normal")
parser.add_argument("--mcp-instance", default="")
parser.add_argument("--datadir", required=True)
parser.add_argument("--pidfile", default="")
args, _ = parser.parse_known_args()
mode = args.mode
if mode == "crash":
    sys.exit(3)
if mode in ("ignore_term", "child_ignores_term"):
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
child = None
if mode.startswith("child"):
    code = "import signal, time\n"
    if mode == "child_ignores_term":
        code += "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
    code += "time.sleep(120)\n"
    child = subprocess.Popen([sys.executable, "-I", "-c", code])
    Path(args.pidfile).write_text(str(child.pid), encoding="utf-8")


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])).decode("utf-8"))
        if self.headers.get("Authorization") != "Bearer secret":
            self.send_error(401)
            return
        method, params, quit_now = body["method"], body.get("params", {}), False
        if method == "initialize":
            result = {"protocolVersion": params["protocolVersion"]}
        elif method == "tools/list":
            result = {"tools": [{"name": "app_quit"}, {"name": "app_state"}, {"name": "window_list"}]}
        elif method == "tools/call":
            name = params["name"]
            if name == "app_quit":
                text, quit_now = json.dumps({"quitting": True}), mode not in ("ignore_quit", "ignore_term")
            elif name == "window_list":
                text = json.dumps({"windows": [{"kind": "main", "width": 1200, "height": 700}]})
            elif name == "app_wait":
                text = json.dumps({"satisfied": True})
            else:
                text = json.dumps({"tool": name, "pid": os.getpid(), "dialogs": []})
            result = {"content": [{"type": "text", "text": text}], "isError": False}
        else:
            result = {}
        data = json.dumps({"jsonrpc": "2.0", "id": body["id"], "result": result}).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        if quit_now:
            threading.Timer(0.2, lambda: os._exit(0)).start()


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
port = server.server_address[1]
mcp = Path(args.datadir) / "mcp"
if args.mcp_instance:
    mcp = mcp / ("instance-" + args.mcp_instance)
mcp.mkdir(parents=True, exist_ok=True)
pid = 1 if mode == "wrong_pid" else os.getpid()
(mcp / "server.json").write_text(json.dumps({"url": "http://127.0.0.1:%d/mcp" % port, "token": "secret", "port": port,
                                             "pid": pid}), encoding="utf-8")
server.serve_forever()
'''


def alive(pid):
    """Whether process `pid` is still running (not a zombie)."""
    if not POSIX:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
    return bool(state) and not state.startswith("Z")


class Stand:
    """A temporary folder with the stand-in app, a scratch data folder, and a MacCopy that starts the stand-in."""

    def __init__(self, mode="normal"):
        self.mode = mode
        self.lines = []

    def __enter__(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.app = root / "EdgeSlicer.app"
        self.exe = self.app / "Contents" / "MacOS" / "EdgeSlicer"
        self.exe.parent.mkdir(parents=True)
        script = root / "fake_app.py"
        script.write_text(FAKE_APP, encoding="utf-8")
        self.exe.write_bytes(b"")
        self.datadir = root / "data"
        self.pidfile = root / "child.pid"
        self.copy = edge_mcp.MacCopy(
            str(self.app), str(self.datadir), log=self.lines.append, copy_log=str(root / "copy.log"),
            prefix=[sys.executable, "-I", str(script), "--mode", self.mode, "--pidfile", str(self.pidfile)], interval=0.2)
        return self

    def child_pid(self, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                return int(self.pidfile.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                time.sleep(0.1)
        raise AssertionError("the stand-in started no child")

    def __exit__(self, *exc):
        if self.copy.process is not None:
            self.copy.stop(2, None)
        self.tmp.cleanup()


class Paths(unittest.TestCase):
    def test_a_bundle_names_its_executable_and_resources(self):
        app = Path("/Volumes/x/EdgeSlicer.app")
        exe = edge_mcp.app_executable(app)
        self.assertEqual(exe, app / "Contents" / "MacOS" / "EdgeSlicer")
        self.assertEqual(edge_mcp.app_executable(exe), exe)
        self.assertEqual(edge_mcp.resources_dir(exe), app / "Contents" / "Resources")
        self.assertEqual(edge_mcp.resources_dir(Path("C:/EdgeSlicer/EdgeSlicer.exe")), Path("C:/EdgeSlicer/resources"))

    @unittest.skipUnless(sys.platform == "darwin", "the macOS profile root")
    def test_the_macos_profile_root_is_refused(self):
        exe = edge_mcp.app_executable("/Applications/EdgeSlicer.app")
        support = Path.home() / "Library" / "Application Support"
        self.assertIn(support, edge_mcp.protected_roots(exe))
        for datadir in (support, support / "EdgeSlicer", support / "BambuStudio", support / "EdgeSlicer" / "x"):
            with self.assertRaises(ValueError, msg=str(datadir)):
                edge_mcp.check_datadir(str(datadir), exe)
        self.assertEqual(edge_mcp.check_datadir(str(Path.home() / "EdgeSlicerTest" / "d"), exe),
                         Path.home() / "EdgeSlicerTest" / "d")


class SystemTools(unittest.TestCase):
    """The parsers of lsappinfo and lsof output, on what those tools print."""

    def test_lsappinfo_front(self):
        self.assertEqual(edge_mcp.parse_lsappinfo_front("ASN:0x0-0x1b31b3:\n"), "ASN:0x0-0x1b31b3:")
        self.assertEqual(edge_mcp.parse_lsappinfo_front("[ NULL ]\n"), "")
        self.assertEqual(edge_mcp.parse_lsappinfo_front(""), "")

    def test_lsappinfo_info(self):
        listed = ('[ NULL ]  ASN:0x0-0x1b31b3: (in front) \n    bundleID=[ NULL ] \n    bundle path=[ NULL ] \n'
                  '    executable path=[ NULL ] \n    pid = 73493 !cgsConnection !signalled type="Foreground"  flavor=[ NULL ]  '
                  'Version=[ NULL ]  Arch=!!none \n')
        self.assertEqual(edge_mcp.parse_lsappinfo_info(listed), {"pid": 73493, "type": "Foreground"})
        self.assertEqual(edge_mcp.parse_lsappinfo_info('    pid = 12 type="BackgroundOnly"'), {"pid": 12, "type": "BackgroundOnly"})
        self.assertEqual(edge_mcp.parse_lsappinfo_info("    type=[ NULL ]"), {"pid": None, "type": None})
        self.assertEqual(edge_mcp.parse_lsappinfo_info(""), {"pid": None, "type": None})

    def test_lsof_keeps_only_connections_to_other_computers(self):
        listed = "\n".join([
            "COMMAND   PID USER   FD   TYPE             DEVICE SIZE/OFF NODE NAME",
            "EdgeSlice 501 me   12u  IPv4 0x1      0t0  TCP 127.0.0.1:61000 (LISTEN)",
            "EdgeSlice 501 me   13u  IPv4 0x2      0t0  TCP 127.0.0.1:61000->127.0.0.1:61001 (ESTABLISHED)",
            "EdgeSlice 501 me   14u  IPv4 0x3      0t0  TCP 192.168.1.5:61002->192.0.2.1:443 (ESTABLISHED)",
            "EdgeSlice 501 me   15u  IPv6 0x4      0t0  TCP [::1]:61003->[::1]:61004 (ESTABLISHED)",
            "EdgeSlice 502 me   16u  IPv6 0x5      0t0  TCP [fe80::1]:61005->[2001:db8::7]:80 (SYN_SENT)",
            "EdgeSlice 501 me   17u  IPv4 0x6      0t0  TCP 192.168.1.5:61006->192.0.2.9:8883 (CLOSED)",
            "lsof: WARNING: something"])
        self.assertEqual(edge_mcp.parse_lsof_tcp(listed), {(501, "192.0.2.1", 443), (502, "2001:db8::7", 80)})
        self.assertEqual(edge_mcp.parse_lsof_tcp(""), set())

    def test_shown_windows_are_on_screen_and_not_see_through(self):
        windows = [{"onscreen": True, "alpha": 1.0, "rect": [0, 0, 500, 400]},
                   {"onscreen": True, "alpha": 0.0, "rect": [0, 0, 500, 400]},
                   {"onscreen": False, "alpha": 1.0, "rect": [0, 0, 500, 400]},
                   {"onscreen": True, "alpha": 1.0, "rect": [0, 0, 1, 1]}]
        self.assertEqual(edge_mcp.shown_windows(windows), windows[:1])

    @unittest.skipUnless(sys.platform == "darwin", "the window server")
    def test_the_window_server_lists_windows_without_asking_for_permission(self):
        graphics = edge_mcp._CoreGraphics()
        self.assertEqual(graphics.windows({-1}), [])  # no process has that id
        for window in graphics.windows({os.getpid()}):  # this interpreter has none, or windows of the stated shape
            self.assertEqual(set(window), {"number", "pid", "layer", "alpha", "onscreen", "rect"})


class StartAndStop(unittest.TestCase):
    def test_start_ready_call_and_quit(self):
        with Stand() as stand:
            copy = stand.copy.start()
            self.assertEqual(copy.exe, stand.exe.absolute())
            client = copy.wait_server(30)
            self.assertEqual(client.call("app_state")["pid"], copy.pid)
            self.assertEqual(copy.pgid, copy.pid)
            self.assertIn(copy.pid, copy.pids())
            self.assertEqual(edge_mcp.window_warning(client, (1200, 700)), None)
            self.assertIn("1700x900", edge_mcp.window_warning(client, (1700, 900)))
            self.assertIsNone(edge_mcp.window_warning(client, None))
            self.assertEqual(copy.stop(10, client), 0)
            self.assertEqual((copy.ended_by, copy.ended_by_job), ("app_quit", False))
            self.assertIsNone(copy.process)
            self.assertIsNone(copy.stop(10, client))  # a second stop does nothing

    def test_the_copy_gets_the_app_arguments_and_no_hub(self):
        with Stand() as stand:
            stand.copy.args = ["--extra"]
            stand.copy.start()
            stand.copy.wait_server(30)
            if sys.platform == "darwin":
                listed = subprocess.run(["ps", "-o", "command=", "-p", str(stand.copy.pid)], capture_output=True, text=True).stdout
                for part in ("--mcp", "--datadir " + str(stand.datadir), "--no-hub", "--extra"):
                    self.assertIn(part, listed)
            stand.copy.stop(10, stand.copy.client)

    def test_a_copy_with_a_name_has_its_own_server_json(self):
        with Stand() as stand:
            stand.copy.instance = "b"
            client = stand.copy.start().wait_server(30)
            self.assertEqual(client.call("app_state")["pid"], stand.copy.pid)
            self.assertFalse((stand.datadir / "mcp" / "server.json").exists())
            self.assertTrue((stand.datadir / "mcp" / "instance-b" / "server.json").exists())
            stand.copy.stop(10, stand.copy.client)

    def test_a_stale_server_json_is_removed_before_the_start(self):
        with Stand() as stand:
            stale = stand.datadir / "mcp" / "server.json"
            stale.parent.mkdir(parents=True)
            stale.write_text(json.dumps({"url": "http://127.0.0.1:9/mcp", "token": "old", "pid": 4242}), encoding="utf-8")
            stand.copy.start()
            self.assertIn("removed a server.json left by a copy that was ended", stand.lines)
            stand.copy.wait_server(30)
            self.assertEqual(json.loads(stale.read_text(encoding="utf-8"))["pid"], stand.copy.pid)
            stand.copy.stop(10, stand.copy.client)

    def test_a_server_json_of_another_pid_is_not_ready(self):
        with Stand("wrong_pid") as stand:
            stand.copy.start()
            with self.assertRaises(TimeoutError):
                stand.copy.wait_server(3)
            self.assertEqual(stand.copy.stop(1, None), -signal.SIGTERM if POSIX else 1)
            self.assertEqual(stand.copy.ended_by, "SIGTERM")

    def test_a_copy_that_ends_during_the_start(self):
        with Stand("crash") as stand:
            stand.copy.start()
            with self.assertRaises(RuntimeError):
                stand.copy.wait_server(30)
            self.assertEqual(stand.copy.stop(1, None), 3)
            self.assertEqual(stand.copy.ended_by, "itself")

    def test_a_copy_that_ignores_app_quit_gets_sigterm(self):
        with Stand("ignore_quit") as stand:
            client = stand.copy.start().wait_server(30)
            code = stand.copy.stop(1, client)
            self.assertEqual(stand.copy.ended_by, "SIGTERM")
            self.assertNotEqual(code, 0)


@unittest.skipUnless(POSIX, "process groups")
class ProcessGroup(unittest.TestCase):
    def test_a_copy_that_ignores_sigterm_gets_sigkill(self):
        with Stand("ignore_term") as stand:
            client = stand.copy.start().wait_server(30)
            started = time.monotonic()
            self.assertEqual(stand.copy.stop(1, client), -signal.SIGKILL)
            self.assertEqual((stand.copy.ended_by, stand.copy.ended_by_job), ("SIGKILL", True))
            self.assertLess(time.monotonic() - started, 20)

    def test_a_child_left_behind_is_ended_with_the_group(self):
        with Stand("child") as stand:
            client = stand.copy.start().wait_server(30)
            child = stand.child_pid()
            self.assertIn(child, stand.copy.pids())
            self.assertEqual(stand.copy.stop(10, client), 0)
            self.assertEqual(stand.copy.ended_by, "app_quit")
            self.assertTrue(any("processes left in group" in line for line in stand.lines))
            deadline = time.monotonic() + 5
            while alive(child) and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertFalse(alive(child))

    def test_a_child_that_ignores_sigterm_gets_sigkill(self):
        with Stand("child_ignores_term") as stand:
            client = stand.copy.start().wait_server(30)
            child = stand.child_pid()
            stand.copy.stop(1, client)
            self.assertEqual(stand.copy.ended_by, "app_quit")  # the copy ended; what it left behind did not
            self.assertTrue(any("SIGKILL to what is left" in line for line in stand.lines), stand.lines)
            deadline = time.monotonic() + 10
            while alive(child) and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertFalse(alive(child))

    def test_only_the_copy_group_is_signalled(self):
        # A process of this test, outside the copy's group, lives through the copy's end.
        bystander = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(60)"])
        try:
            with Stand("ignore_term") as stand:
                stand.copy.start().wait_server(30)
                self.assertNotIn(bystander.pid, stand.copy.pids())
                stand.copy.stop(1, None)
            self.assertIsNone(bystander.poll())
        finally:
            bystander.kill()
            bystander.wait(10)

    def test_sigterm_to_the_holder_ends_the_copy(self):
        # The holder is a separate Python that starts the stand-in with MacCopy and then waits; SIGTERM to it must
        # end the copy before the holder ends.
        with Stand() as stand:
            script = Path(stand.tmp.name) / "holder.py"
            script.write_text(
                "import sys, time\nsys.path.insert(0, %r)\nimport edge_mcp\n"
                "copy = edge_mcp.MacCopy(%r, %r, log=lambda t: print(t, flush=True), prefix=%r)\n"
                "try:\n    copy.start()\n    copy.wait_server(30)\n    print('READY', copy.pid, flush=True)\n"
                "    while not copy.exited():\n        time.sleep(0.2)\n"
                "except KeyboardInterrupt:\n    print('interrupted', flush=True)\n"
                "finally:\n    copy.stop(5, copy.client)\n" % (
                    os.path.dirname(os.path.abspath(edge_mcp.__file__)), str(stand.app), str(stand.datadir) + "-h",
                    stand.copy.prefix), encoding="utf-8")
            holder = subprocess.Popen([sys.executable, "-I", str(script)], stdout=subprocess.PIPE, text=True)
            try:
                line = ""
                deadline = time.monotonic() + 30
                while not line.startswith("READY") and time.monotonic() < deadline:
                    line = holder.stdout.readline()
                self.assertTrue(line.startswith("READY"), line)
                pid = int(line.split()[1])
                self.assertTrue(alive(pid))
                holder.send_signal(signal.SIGTERM)
                rest = holder.communicate(timeout=30)[0]
                self.assertIn("interrupted", rest)
                self.assertIn("ended, exit code 0", rest)
                self.assertFalse(alive(pid))
            finally:
                if holder.poll() is None:
                    holder.kill()
                    holder.wait(10)


@unittest.skipUnless(sys.platform == "darwin", "the session commands start a MacCopy on macOS")
class Session(unittest.TestCase):
    def test_start_writes_the_process_group_and_stop_ends_it(self):
        import threading
        with Stand() as stand:
            # An executable stand-in in the bundle, as the app's own executable is.
            script = Path(stand.tmp.name) / "fake_app.py"
            stand.exe.write_text("#!%s -I\n" % sys.executable + script.read_text(encoding="utf-8"), encoding="utf-8")
            stand.exe.chmod(0o755)
            out = Path(stand.tmp.name) / "out"
            result = {}
            holder = threading.Thread(target=lambda: result.update(code=edge_mcp.main(
                ["start", "--exe", str(stand.app), "--datadir", str(stand.datadir), "--out", str(out), "--window", "keep"])))
            holder.start()
            note = edge_mcp.session_file(stand.datadir)
            log, deadline = out / "run.log", time.monotonic() + 30
            while time.monotonic() < deadline and not (log.exists() and "READY" in log.read_text(encoding="utf-8")):
                time.sleep(0.2)
            held = json.loads(note.read_text(encoding="utf-8"))
            self.assertEqual(held["pgid"], held["pid"])
            self.assertEqual(held["holder_pid"], os.getpid())
            self.assertTrue(alive(held["pid"]))
            code, _ = self._command(["call", "--datadir", str(stand.datadir), "app_state"])
            self.assertEqual(code, 0)
            code, printed = self._command(["stop", "--datadir", str(stand.datadir), "--timeout", "20"])
            self.assertEqual(code, 0, printed)
            self.assertTrue(json.loads(printed.strip().splitlines()[-1])["ended"], printed)
            holder.join(30)
            self.assertFalse(holder.is_alive())
            self.assertEqual(result.get("code"), 0)
            self.assertFalse(note.exists())
            self.assertFalse(alive(held["pid"]))

    def test_the_send_preset_and_the_message_close_are_refused_on_macos(self):
        with Stand() as stand:
            out = Path(stand.tmp.name) / "out"
            for extra in (["--seed-send-preset"],):
                code, _ = self._command(["start", "--exe", str(stand.app), "--datadir", str(stand.datadir), "--out", str(out)] + extra)
                self.assertEqual(code, edge_mcp.EXIT_USAGE)
            code, _ = self._command(["run", "--exe", str(stand.app), "--datadir", str(stand.datadir), "--out", str(out),
                                     "--close-dialogs-by-message"])
            self.assertEqual(code, edge_mcp.EXIT_USAGE)
            self.assertFalse(stand.datadir.exists())

    @staticmethod
    def _command(argv):
        import contextlib
        import io
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(io.StringIO()):
            try:
                code = edge_mcp.main(argv)
            except SystemExit as stop:
                code = stop.code
        return code, printed.getvalue()


class TestPrinter(unittest.TestCase):
    def test_the_j1_is_selected_without_a_host(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "EdgeSlicer.app" / "Contents" / "MacOS" / "EdgeSlicer"
            datadir = Path(tmp) / "data"
            edge_mcp.set_window(str(datadir), str(exe), (1700, 900))
            self.assertEqual(edge_mcp.seed_test_printer(str(datadir), str(exe)), edge_mcp.SEND_MODEL_PRESET)
            edge_mcp.seed_test_printer(str(datadir), str(exe))  # twice: the model is listed once
            conf = json.loads((datadir / "EdgeSlicer.conf").read_text(encoding="utf-8"))
            self.assertEqual(conf["presets"]["machine"], edge_mcp.SEND_MODEL_PRESET)
            self.assertEqual([m["model"] for m in conf["models"]], ["Snapmaker J1"])
            self.assertEqual(conf["app"]["window_mainframe"], "40; 40; 1700; 900; 0")
            self.assertFalse((datadir / "user").exists())  # no preset of its own, so no print host anywhere
            self.assertNotIn("print_host", json.dumps(conf))


if __name__ == "__main__":
    unittest.main()
