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


if __name__ == "__main__":
    unittest.main()
