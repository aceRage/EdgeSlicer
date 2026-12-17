#!/usr/bin/env python3
"""A fake multiACE+ web backend for testing EdgeSlicer without the hardware.

Development tool only: it is not part of any EdgeSlicer installer. It listens on a loopback address of this PC only
(127.x.x.x or ::1) and answers the multiACE HTTP endpoints EdgeSlicer uses, with made-up sample data:

    GET    /multiace/api/version
    GET    /multiace/api/preflight/livedata
    GET    /multiace/api/state
    GET    /multiace/api/preflight/inbox      {pending, name, size, ts}
    POST   /multiace/api/preflight/inbox      multipart/form-data, field "file"
    DELETE /multiace/api/preflight/inbox
    GET    /multiace/                         a small page: the inbox banner and a fake "preflight"

The shapes follow multiACE's published interface documents (LOADOUT_API.md, SEND_TO_MULTIACE.md, ENGINE_API.md in
github.com/decay71/multiACE). multiACE is separate software (GPL-3.0); this file contains none of its code. A test that
passes against this fake shows that EdgeSlicer follows those documents, not that it works with a real printer.

Python 3.8+, standard library only. See README.md next to this file, or run with --help.
"""

import argparse
import html
import ipaddress
import json
import mmap
import os
import re
import shutil
import socket
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

API = "/multiace/api"
PAGE = "/multiace/"
INBOX = API + "/preflight/inbox"
GCODE_EXTENSIONS = (".gcode", ".gco", ".g")
PROCESSED_MARKERS = (b"; multiACE processed:", b"; multiACE auto-load:")
HEADER_SCAN_BYTES = 256 * 1024
FAKE_VERSION = "1.97b-fake"
OLD_VERSION = "0.99.7b-fake"

# Sample spools: (material, colour, brand, subtype). Made-up values for testing.
SPOOLS = [
    ("PLA", "#d32f2f", "Anycubic", "Basic"),
    ("PETG", "#1565c0", "Sunlu", "Basic"),
    ("PLA", "#f5f5f5", "Elegoo", "Basic"),
    ("PLA", "#212121", "Anycubic", "Basic"),
    ("PLA", "#c9a227", "Anycubic", "Silk"),
    ("ABS", "#2e7d32", "Bambu Lab", "Basic"),
    ("PLA", "#ff9800", "Polymaker", "Matte"),
    ("PETG", "#6a1b9a", "Sunlu", "Basic"),
    ("PLA", "#00acc1", "Elegoo", "Basic"),
    ("TPU", "#90a4ae", "Generic", "Basic"),
    ("PLA", "#ec407a", "Anycubic", "Basic"),
    ("ASA", "#795548", "Polymaker", "Basic"),
    ("PLA", "#cddc39", "Elegoo", "Basic"),
    ("PETG", "#ffeb3b", "Sunlu", "Basic"),
    ("PLA", "#3949ab", "Anycubic", "Matte"),
    ("PLA", "#8d6e63", "Generic", "Wood"),
]
FEEDER_SPOOLS = [("PLA", "#ffffff", "Snapmaker", "Basic"), ("PETG", "#000000", "Snapmaker", "Basic"),
                 ("PLA", "#ff5722", "Snapmaker", "Basic"), ("TPU", "#9e9e9e", "Snapmaker", "Basic")]


# ------------------------------------------------------------------ the scenario ----

class Scenario:
    """What the fake printer reports. Built once from the command line."""

    def __init__(self, args):
        self.mode = args.mode
        self.units = args.units
        self.slots = args.slots
        self.units_off = set(args.unit_off or [])
        self.manual_heads = set(args.manual_head or [])
        self.feeder_heads = set(args.feeder_head or [])
        self.drying = set(args.drying or [])
        self.old = args.old
        self.not_installed = args.not_installed
        self.no_state = args.no_state
        self.printing = args.printing
        self.delay = args.delay
        self.no_reply = args.no_reply
        self.max_bytes = int(args.max_mb * 1024 * 1024)

    def unit_connected(self, ace):
        return ace < self.units and (ace + 1) not in self.units_off

    def slot(self, ace, slot):
        """(state, source, spool) of one slot; source is rfid / override / derived / None."""
        spool = SPOOLS[(ace * 4 + slot) % len(SPOOLS)]
        if self.slots == "empty":
            return "empty", None, None
        if self.slots == "rfid":
            return "ready", "rfid", spool
        if self.slots == "hint":
            return "ready", "derived", spool
        # mixed: a tagged spool, one set by hand, a hint from an earlier print, an empty slot (shifted per unit)
        kind = (slot + ace) % 4
        if kind == 0:
            return "ready", "rfid", spool
        if kind == 1:
            return "ready", "override", spool
        if kind == 2:
            return "ready", "derived", spool
        return "empty", None, None

    def head_ace(self):
        """Head mode wiring, head -> unit: one unit per head while units last; other heads use the side feeder."""
        wiring = {}
        for head in range(4):
            if head < self.units and (head + 1) not in self.feeder_heads:
                wiring[str(head)] = head
        return wiring

    # ---- documented replies ----

    def version(self):
        return {"version": OLD_VERSION if self.old else FAKE_VERSION}

    def livedata(self):
        live_slots, empty_slots = [], []
        for ace in range(self.units):
            if not self.unit_connected(ace):
                continue
            for s in range(4):
                state, source, spool = self.slot(ace, s)
                if state == "empty":
                    empty_slots.append({"ace": ace, "slot": s})
                elif source in ("rfid", "override"):  # identity known; hints are left out on purpose
                    live_slots.append({"ace": ace, "slot": s, "material": spool[0], "color": spool[1]})
        ctx = {
            "mode": self.mode,
            "head_ace": {},
            "ace_heads": [],
            "feeders": [],
            "manual_heads": [],
            "head_nozzles": {str(h): 0.4 for h in range(4)},
            "head_nozzle_types": {str(h): "standard" for h in range(4)},
            "connected_aces": [a for a in range(self.units) if self.unit_connected(a)],
            "empty_slots": empty_slots,
            "bg_available": False,
            "bg_heads": [],
        }
        if self.mode == "head":
            ctx["head_ace"] = self.head_ace()
            ctx["ace_heads"] = sorted(int(h) for h in ctx["head_ace"])
            for head in range(4):
                if str(head) not in ctx["head_ace"]:
                    spool = FEEDER_SPOOLS[head]
                    ctx["feeders"].append({"head": head, "material": spool[0], "color": spool[1]})
        elif self.mode == "multi":
            for head in sorted(self.manual_heads):
                spool = FEEDER_SPOOLS[(head - 1) % 4]
                ctx["manual_heads"].append({"head": head - 1, "material": spool[0], "color": spool[1]})
        return {"live_slots": live_slots if self.mode != "normal" else [], "head_ctx": ctx,
                "cost_params": {"main": {}, "per_ace": {}}}

    def state(self):
        aces = []
        for ace in range(self.units):
            connected = self.unit_connected(ace)
            protocol = "v2" if ace % 2 == 0 else "v1"
            unit = {"idx": ace, "connected": connected, "protocol": protocol, "kind": protocol,
                    "unit_name": "", "unit_present": connected, "temp": 26 if connected else None,
                    "humidity": (35 + ace) if connected and protocol == "v2" else None,
                    "dryer": {"status": "drying", "target_temp": 55} if (ace + 1) in self.drying else {"status": "stop"},
                    "slots": []}
            if connected:
                for s in range(4):
                    state, source, spool = self.slot(ace, s)
                    entry = {"index": s, "state": state}
                    if spool is not None:
                        entry.update({"material": spool[0], "color": spool[1], "brand": spool[2], "subtype": spool[3],
                                      "sku": ""})
                    if source is not None:
                        entry["source"] = source
                    unit["slots"].append(entry)
            aces.append(unit)
        toolheads = []
        wiring = self.head_ace()
        for head in range(4):
            entry = {"head": head, "feeder": False, "manual": False, "source": None}
            if self.mode == "multi" and (head + 1) in self.manual_heads:
                entry["manual"] = True
            elif self.mode == "head" and str(head) not in wiring:
                entry["feeder"] = True
            elif self.mode != "normal":
                # The first connected unit with a spool in this head's slot feeds it (multi), or its own unit (head).
                aces_to_try = [wiring[str(head)]] if self.mode == "head" and str(head) in wiring else range(self.units)
                for ace in aces_to_try:
                    slot = head if self.mode == "multi" else 0
                    if self.unit_connected(ace) and self.slot(ace, slot)[0] != "empty":
                        entry["source"] = {"ace": ace, "slot": slot}
                        break
            toolheads.append(entry)
        return {"mode": self.mode, "display_index_base": 1, "printing": self.printing, "aces": aces,
                "toolheads": toolheads}


# ------------------------------------------------------------------ the inbox ----

class Inbox:
    """One waiting file, newest wins, delivered once."""

    def __init__(self, folder, save_dir):
        self.folder = folder
        self.save_dir = save_dir
        self.lock = threading.Lock()
        self.pending = None  # {"name", "size", "ts", "path"}
        self.last_picked = None  # what the fake preflight showed last

    def status(self):
        with self.lock:
            if self.pending is None:
                return {"pending": False, "name": None, "size": 0, "ts": None}
            return {"pending": True, "name": self.pending["name"], "size": self.pending["size"], "ts": self.pending["ts"]}

    def put(self, name, path, size):
        with self.lock:
            old = self.pending
            target = os.path.join(self.folder, "inbox.gcode")
            if old is not None and os.path.exists(old["path"]):
                os.remove(old["path"])
            shutil.move(path, target)
            self.pending = {"name": name, "size": size, "ts": round(time.time(), 3), "path": target}

    def discard(self):
        with self.lock:
            had = self.pending is not None
            if had and os.path.exists(self.pending["path"]):
                os.remove(self.pending["path"])
            self.pending = None
            return had

    def take(self):
        """The fake preflight picks the file up: the inbox is empty afterwards."""
        with self.lock:
            item = self.pending
            self.pending = None
        if item is None:
            return None
        report = analyse(item["path"])
        report.update({"name": item["name"], "size": item["size"]})
        if self.save_dir:
            os.makedirs(self.save_dir, exist_ok=True)
            saved = os.path.join(self.save_dir, time.strftime("%Y%m%d-%H%M%S_") + safe_name(item["name"]))
            shutil.copyfile(item["path"], saved)
            report["saved"] = saved
        os.remove(item["path"])
        self.last_picked = report
        return report


def safe_name(name):
    return re.sub(r"[^A-Za-z0-9._-]", "_", name)[:120] or "plate.gcode"


def analyse(path):
    """What a fake preflight shows about a file: tool changes, colours, ACE_SET_PURGE lines."""
    tools, colours, purge_lengths, resets, lines = set(), [], [], 0, 0
    tool_re = re.compile(rb"^T(\d+)\s*(;.*)?$")
    with open(path, "rb") as fh:
        for raw in fh:
            lines += 1
            line = raw.strip()
            m = tool_re.match(line)
            if m:
                tools.add(int(m.group(1)))
            elif line.startswith(b"ACE_SET_PURGE"):
                m2 = re.search(rb"LENGTH=(\d+)", line)
                if m2:
                    purge_lengths.append(int(m2.group(1)))
                elif b"RESET=1" in line:
                    resets += 1
            elif line.startswith(b"; filament_colour =") or line.startswith(b"; filament_colour="):
                colours = [c.strip() for c in line.split(b"=", 1)[1].decode("utf-8", "replace").split(";")]
    return {"lines": lines, "tools": sorted(tools), "colours": colours, "purge_lengths": purge_lengths, "purge_resets": resets}


# ------------------------------------------------------------------ multipart ----

def multipart_file(path, boundary):
    """The field "file" of a multipart body stored at `path`: (filename, start, end) offsets, or None."""
    delimiter = b"--" + boundary
    with open(path, "rb") as fh:
        size = os.fstat(fh.fileno()).st_size
        if size == 0:
            return None
        with mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ) as body:
            pos = body.find(delimiter)
            while pos >= 0:
                header_start = pos + len(delimiter)
                if body[header_start:header_start + 2] == b"--":
                    return None  # the closing delimiter
                header_end = body.find(b"\r\n\r\n", header_start)
                if header_end < 0:
                    return None
                headers = body[header_start:header_end].decode("utf-8", "replace")
                data_start = header_end + 4
                next_pos = body.find(b"\r\n" + delimiter, data_start)
                if next_pos < 0:
                    return None
                disposition = ""
                for h in headers.split("\r\n"):
                    if h.lower().startswith("content-disposition:"):
                        disposition = h
                name = re.search(r'\bname="([^"]*)"', disposition)
                filename = re.search(r'\bfilename="([^"]*)"', disposition)
                if name and name.group(1) == "file":
                    return (filename.group(1) if filename else ""), data_start, next_pos
                pos = next_pos + 2
    return None


def copy_range(src, dst, start, end):
    with open(src, "rb") as fin, open(dst, "wb") as fout:
        fin.seek(start)
        left = end - start
        while left > 0:
            chunk = fin.read(min(left, 1 << 20))
            if not chunk:
                break
            fout.write(chunk)
            left -= len(chunk)


def already_processed(path):
    with open(path, "rb") as fh:
        head = fh.read(HEADER_SCAN_BYTES)
    return any(marker in head for marker in PROCESSED_MARKERS)


# ------------------------------------------------------------------ the server ----

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "multiace-fake/1"
    scenario = None  # set by main()
    inbox = None
    stop = None

    def log_message(self, fmt, *args):
        sys.stdout.write("%s %s\n" % (time.strftime("%H:%M:%S"), fmt % args))
        sys.stdout.flush()

    # ---- replies ----

    def send_body(self, status, body, content_type):
        data = body.encode("utf-8") if isinstance(body, str) else body
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)
        self.close_connection = True

    def send_json(self, status, obj):
        self.send_body(status, json.dumps(obj, indent=1), "application/json")

    def send_detail(self, status, detail):
        self.send_json(status, {"detail": detail})

    def send_not_found(self):
        # A web server's own 404 page, as the printer's server answers for a path it does not have.
        self.send_body(404, "<html><head><title>404 Not Found</title></head><body><h1>404 Not Found</h1></body></html>",
                       "text/html")

    # ---- scenarios that answer slowly or not at all ----

    def stall(self):
        sc = self.scenario
        if sc.no_reply:
            # Never answer: hold the connection until the client gives up or the server stops.
            self.stop.wait(3600)
            self.close_connection = True
            return True
        if sc.delay > 0:
            self.stop.wait(sc.delay)
        return False

    def handled_by_scenario(self):
        """True when the scenario has already answered (or decided not to)."""
        if not self.path.startswith("/multiace"):
            return False
        if self.stall():
            return True
        path = self.path.split("?", 1)[0]
        if self.scenario.not_installed:
            self.drain()
            self.send_not_found()
            return True
        if self.scenario.old and path != API + "/version":
            self.drain()
            self.send_not_found()
            return True
        if self.scenario.no_state and path == API + "/state":
            self.send_not_found()
            return True
        return False

    def drain(self):
        """Read and drop a request body, so the client sees the answer and not a reset connection."""
        left = int(self.headers.get("Content-Length") or 0)
        while left > 0:
            chunk = self.rfile.read(min(left, 1 << 20))
            if not chunk:
                break
            left -= len(chunk)

    def handle_expect_100(self):
        # A too-large upload is refused before the client sends it.
        if self.command == "POST" and self.path.split("?", 1)[0] == INBOX and not self.scenario.not_installed \
                and not self.scenario.old and not self.scenario.no_reply:
            length = int(self.headers.get("Content-Length") or 0)
            if length > self.scenario.max_bytes:
                self.send_detail(413, self.too_large_text())
                return False
        return super().handle_expect_100()

    def too_large_text(self):
        return ("The file is larger than the inbox limit of %d MB (fake server: --max-mb). On a real printer the limit is "
                "the inbox_max_mb setting." % (self.scenario.max_bytes // (1024 * 1024)))

    # ---- methods ----

    def do_GET(self):
        if self.handled_by_scenario():
            return
        path = self.path.split("?", 1)[0]
        sc = self.scenario
        if path == API + "/version":
            self.send_json(200, sc.version())
        elif path == API + "/preflight/livedata":
            self.send_json(200, sc.livedata())
        elif path == API + "/state":
            self.send_json(200, sc.state())
        elif path == INBOX:
            self.send_json(200, self.inbox.status())
        elif path in ("/multiace", PAGE):
            self.send_body(200, self.page(), "text/html; charset=utf-8")
        elif path == "/":
            self.send_body(200, '<html><body><a href="/multiace/">multiACE (fake)</a></body></html>', "text/html")
        else:
            self.send_not_found()

    def do_DELETE(self):
        if self.handled_by_scenario():
            return
        if self.path.split("?", 1)[0] == INBOX:
            had = self.inbox.discard()
            self.send_json(200, {"ok": True, "discarded": had})
        else:
            self.send_not_found()

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        if path == "/_fake/quit":
            # Fake-only (not a multiACE endpoint): lets a test stop the server it started.
            self.drain()
            self.send_json(200, {"ok": True})
            threading.Thread(target=self.server.shutdown, daemon=True).start()
            return
        if self.handled_by_scenario():
            return
        if path == INBOX:
            self.receive_upload()
        elif path == "/multiace/_fake/start":
            self.drain()
            self.send_body(200, self.page(started=True), "text/html; charset=utf-8")
        else:
            self.drain()
            self.send_not_found()

    def receive_upload(self):
        sc = self.scenario
        length = int(self.headers.get("Content-Length") or 0)
        if length > sc.max_bytes:
            self.drain()
            self.send_detail(413, self.too_large_text())
            return
        content_type = self.headers.get("Content-Type", "")
        m = re.search(r'boundary="?([^";]+)"?', content_type)
        if not content_type.lower().startswith("multipart/form-data") or not m:
            self.drain()
            self.send_detail(400, "Expected multipart/form-data with a field named file.")
            return
        fd, body_path = tempfile.mkstemp(prefix="body_", dir=self.inbox.folder)
        try:
            with os.fdopen(fd, "wb") as out:
                left = length
                while left > 0:
                    chunk = self.rfile.read(min(left, 1 << 20))
                    if not chunk:
                        break
                    out.write(chunk)
                    left -= len(chunk)
            part = multipart_file(body_path, m.group(1).encode("latin-1"))
            if part is None:
                self.send_detail(400, "No field named file in the upload.")
                return
            filename, start, end = part
            name = os.path.basename(filename.replace("\\", "/"))
            if not name or not name.lower().endswith(GCODE_EXTENSIONS):
                self.send_detail(400, "Invalid file name: the file must end in .gcode, .gco or .g.")
                return
            if end <= start:
                self.send_detail(400, "The file is empty.")
                return
            fd2, file_path = tempfile.mkstemp(prefix="file_", dir=self.inbox.folder)
            os.close(fd2)
            copy_range(body_path, file_path, start, end)
            if already_processed(file_path):
                os.remove(file_path)
                self.send_detail(409, "This file has already been processed by multiACE (fake server). Send the original "
                                      "slicer export.")
                return
            self.inbox.put(name, file_path, end - start)
            self.send_json(200, {"ok": True, "name": name, "size": end - start})
        finally:
            if os.path.exists(body_path):
                os.remove(body_path)

    # ---- the page ----

    def page(self, started=False):
        sc = self.scenario
        e = html.escape
        parts = ["<!doctype html><html><head><meta charset='utf-8'><title>multiACE (fake)</title>",
                 "<style>body{font-family:sans-serif;margin:24px;max-width:760px}"
                 ".banner{background:#fff3cd;border:1px solid #e0c060;padding:10px;margin:12px 0}"
                 ".ok{background:#e6f4ea;border:1px solid #7cb342;padding:10px;margin:12px 0}"
                 ".note{color:#666;font-size:90%}td,th{padding:2px 8px;text-align:left}</style></head><body>",
                 "<h2>multiACE preflight (fake server)</h2>",
                 "<p class='note'>Test double for EdgeSlicer development. Nothing here talks to a printer, and nothing "
                 "prints.</p>"]
        report = None
        if started:
            parts.append("<div class='ok'>Fake: the print would start now on a real printer. Nothing was printed.</div>")
        elif sc.printing:
            status = self.inbox.status()
            if status["pending"]:
                parts.append("<div class='banner'>File from slicer: <b>%s</b> waits until the printer is free "
                             "(fake: --printing).</div>" % e(status["name"]))
            else:
                parts.append("<p>No file from the slicer is waiting.</p>")
        else:
            report = self.inbox.take()
            if report is None:
                parts.append("<p>No file from the slicer is waiting. Upload from the slicer, then reload this page.</p>")
                report = self.inbox.last_picked
                if report is not None:
                    parts.append("<p class='note'>The last file picked up is shown below.</p>")
            else:
                parts.append("<div class='banner'>File from slicer: <b>%s</b> (picked up; the inbox is empty now)</div>"
                             % e(report["name"]))
        if report is not None:
            parts.append("<h3>%s</h3><table>" % e(report["name"]))
            parts.append("<tr><th>Size</th><td>%d bytes, %d lines</td></tr>" % (report["size"], report["lines"]))
            parts.append("<tr><th>Tools</th><td>%s</td></tr>" % e(", ".join("T%d" % t for t in report["tools"]) or "-"))
            parts.append("<tr><th>Colours</th><td>%s</td></tr>" % "".join(
                "<span style='display:inline-block;width:14px;height:14px;margin-right:3px;border:1px solid #888;"
                "background:%s' title='%s'></span>" % (e(c), e(c)) for c in report["colours"] if re.match(r"^#[0-9A-Fa-f]{6,8}$", c)))
            lengths = report["purge_lengths"]
            parts.append("<tr><th>ACE_SET_PURGE</th><td>%d LENGTH line(s)%s, %d RESET line(s)</td></tr>" % (
                len(lengths), (": " + e(", ".join(str(n) for n in lengths[:30])) + (" ..." if len(lengths) > 30 else "") + " mm")
                if lengths else "", report["purge_resets"]))
            if report.get("saved"):
                parts.append("<tr><th>Saved as</th><td>%s</td></tr>" % e(report["saved"]))
            parts.append("</table>")
            parts.append("<form method='post' action='/multiace/_fake/start'><button>Start print (fake)</button></form>")
        parts.append("<p class='note'>Scenario: mode %s, %d unit(s)%s.</p>" % (
            e(sc.mode), sc.units, (", off: " + ", ".join(str(u) for u in sorted(sc.units_off))) if sc.units_off else ""))
        parts.append("</body></html>")
        return "".join(parts)


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = False


def loopback(host):
    try:
        return ipaddress.ip_address(host).is_loopback
    except ValueError:
        return host == "localhost"


def make_server(host, port):
    if ":" in host:
        Server.address_family = socket.AF_INET6
    return Server((host, port), Handler)


def parse_args(argv):
    p = argparse.ArgumentParser(description="Fake multiACE+ web backend on this PC (127.x.x.x / ::1 only), for testing "
                                            "EdgeSlicer without the hardware. Never contacts a printer.")
    p.add_argument("--host", default="127.0.0.1", help="loopback address to listen on (127.x.x.x or ::1; default 127.0.0.1)")
    p.add_argument("--port", type=int, default=8765, help="port (default 8765; 80 lets EdgeSlicer use the bare address; "
                                                          "0 picks a free one)")
    p.add_argument("--mode", choices=["multi", "head", "normal"], default="multi", help="multiACE mode (default multi)")
    p.add_argument("--units", type=int, choices=[1, 2, 3, 4], default=2, help="changer units, 1-4 (default 2)")
    p.add_argument("--slots", choices=["mixed", "rfid", "hint", "empty"], default="mixed",
                   help="slot contents: mixed (RFID, set by hand, hint from an earlier print, empty), rfid, hint, empty")
    p.add_argument("--unit-off", type=int, action="append", metavar="N", help="unit N (1-4) is switched off (repeatable)")
    p.add_argument("--manual-head", type=int, action="append", metavar="N", help="multi mode: head N (1-4) is fed by hand")
    p.add_argument("--feeder-head", type=int, action="append", metavar="N",
                   help="head mode: head N (1-4) uses the side feeder (heads without a unit do anyway)")
    p.add_argument("--drying", type=int, action="append", metavar="N", help="unit N (1-4) is drying")
    p.add_argument("--old", action="store_true", help="a multiACE too old for slicers: only /api/version answers, "
                                                      "inbox and loadout 404")
    p.add_argument("--not-installed", action="store_true", help="no multiACE: every /multiace path answers 404")
    p.add_argument("--no-state", action="store_true", help="/api/state answers 404 (loadout without brands and hints)")
    p.add_argument("--printing", action="store_true", help="the printer is printing: the page shows the waiting file "
                                                           "and does not pick it up")
    p.add_argument("--delay", type=float, default=0., metavar="S", help="answer every multiACE request S seconds late")
    p.add_argument("--no-reply", action="store_true", help="accept connections but never answer (timeouts)")
    p.add_argument("--max-mb", type=float, default=256., help="inbox size limit in MB (default 256, like multiACE)")
    p.add_argument("--save-dir", help="copy every file the fake preflight picks up into this folder")
    p.add_argument("--port-file", help="write the port it listens on to this file once it listens (for tests)")
    p.add_argument("--exit-after", type=float, default=0., metavar="S", help="stop by itself after S seconds")
    p.add_argument("--self-test", action="store_true", help="start on a free port, check every endpoint, exit 0 or 1")
    args = p.parse_args(argv)
    if not loopback(args.host):
        p.error("--host must be a loopback address (127.x.x.x or ::1): the fake never listens on the network")
    for opt in ("unit_off", "manual_head", "feeder_head", "drying"):
        for n in getattr(args, opt) or []:
            if not 1 <= n <= 4:
                p.error("--%s takes 1-4" % opt.replace("_", "-"))
    return args


def serve(args, ready=None):
    """Run until stopped. `ready` (an Event) is set once listening; returns the server via ready.server."""
    folder = tempfile.mkdtemp(prefix="multiace_fake_")
    stop = threading.Event()
    Handler.scenario = Scenario(args)
    Handler.inbox = Inbox(folder, args.save_dir)
    Handler.stop = stop
    httpd = make_server(args.host, args.port)
    port = httpd.server_address[1]
    host_text = "[%s]" % args.host if ":" in args.host else args.host
    print("multiACE fake server on http://%s:%d/multiace/  (Ctrl+C stops it)" % (host_text, port))
    print("EdgeSlicer printer address: %s" % (host_text if port == 80 else "%s:%d" % (host_text, port)))
    sys.stdout.flush()
    if args.port_file:
        tmp = args.port_file + ".tmp"
        with open(tmp, "w") as fh:
            fh.write(str(port))
        os.replace(tmp, args.port_file)
    if args.exit_after > 0:
        timer = threading.Timer(args.exit_after, httpd.shutdown)
        timer.daemon = True
        timer.start()
    if ready is not None:
        ready.server = httpd
        ready.set()
    try:
        httpd.serve_forever(poll_interval=0.2)
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        httpd.server_close()
        shutil.rmtree(folder, ignore_errors=True)


# ------------------------------------------------------------------ self test ----

def self_test():
    """Exercise every endpoint over HTTP on a free port. Exit code 0 when all checks pass."""
    failures = []

    def check(cond, what):
        print(("ok   " if cond else "FAIL ") + what)
        if not cond:
            failures.append(what)

    def run(extra):
        args = parse_args(["--port", "0"] + extra)
        ready = threading.Event()
        t = threading.Thread(target=serve, args=(args, ready), daemon=True)
        t.start()
        ready.wait(10)
        return ready.server, "http://127.0.0.1:%d" % ready.server.server_address[1]

    def request(method, url, body=None, headers=None):
        req = urllib.request.Request(url, data=body, method=method, headers=headers or {})
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as err:
            return err.code, err.read()

    def upload(base, name, data):
        boundary = "----fakeboundary7MA4YWxk"
        body = ("--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
                "Content-Type: application/octet-stream\r\n\r\n" % (boundary, name)).encode() + data + \
               ("\r\n--%s--\r\n" % boundary).encode()
        return request("POST", base + INBOX, body, {"Content-Type": "multipart/form-data; boundary=" + boundary})

    srv, base = run(["--units", "3", "--unit-off", "2", "--max-mb", "0.01"])
    try:
        st, body = request("GET", base + API + "/version")
        check(st == 200 and json.loads(body)["version"] == FAKE_VERSION, "version")
        st, body = request("GET", base + API + "/preflight/livedata")
        live = json.loads(body)
        check(st == 200 and live["head_ctx"]["mode"] == "multi" and live["head_ctx"]["connected_aces"] == [0, 2], "livedata")
        check(all(s["ace"] != 1 for s in live["live_slots"]), "livedata leaves the unit that is off out")
        st, body = request("GET", base + API + "/state")
        check(st == 200 and len(json.loads(body)["aces"]) == 3 and not json.loads(body)["aces"][1]["connected"], "state")
        st, body = request("GET", base + INBOX)
        check(st == 200 and json.loads(body)["pending"] is False, "inbox empty")
        st, _ = upload(base, "a.gcode", b"; generated\nT0\nACE_SET_PURGE LENGTH=42\nT4\nACE_SET_PURGE RESET=1\n")
        check(st == 200, "upload accepted")
        st, body = upload(base, "b.gcode", b"; HEADER_BLOCK_START\nT1\n")
        check(st == 200 and json.loads(body)["name"] == "b.gcode", "second upload replaces the first")
        st, body = request("GET", base + INBOX)
        check(json.loads(body)["name"] == "b.gcode", "newest wins")
        st, body = upload(base, "c.gcode", b"; multiACE processed: 2026\nT1\n")
        check(st == 409 and "detail" in json.loads(body), "409 for a processed file")
        st, _ = upload(base, "d.txt", b"T0\n")
        check(st == 400, "400 for a wrong extension")
        st, _ = upload(base, "e.gcode", b"")
        check(st == 400, "400 for an empty file")
        st, body = upload(base, "big.gcode", b"G1 X1\n" * 4000)
        check(st == 413 and "detail" in json.loads(body), "413 over the size limit")
        st, page = request("GET", base + PAGE)
        check(st == 200 and b"b.gcode" in page, "page picks the file up")
        st, body = request("GET", base + INBOX)
        check(json.loads(body)["pending"] is False, "one-shot: the inbox is empty after the page")
        upload(base, "f.gcode", b"T0\n")
        st, body = request("DELETE", base + INBOX)
        check(st == 200 and json.loads(request("GET", base + INBOX)[1])["pending"] is False, "DELETE discards")
        upload(base, "g.gcode", b"T0\nACE_SET_PURGE LENGTH=42\nT4\nACE_SET_PURGE RESET=1\n")
        st, page = request("GET", base + PAGE)
        check(b"1 LENGTH line(s): 42 mm, 1 RESET line(s)" in page, "page counts ACE_SET_PURGE lines")
    finally:
        srv.shutdown()

    for flag, path, expected in (("--old", API + "/version", 200), ("--old", INBOX, 404), ("--old", API + "/preflight/livedata", 404),
                                 ("--not-installed", API + "/version", 404), ("--not-installed", INBOX, 404),
                                 ("--no-state", API + "/state", 404)):
        srv, base = run([flag])
        try:
            st, _ = request("GET", base + path)
            check(st == expected, "%s: GET %s -> %d" % (flag, path, expected))
        finally:
            srv.shutdown()

    srv, base = run(["--mode", "head", "--units", "2"])
    try:
        ctx = json.loads(request("GET", base + API + "/preflight/livedata")[1])["head_ctx"]
        check(ctx["head_ace"] == {"0": 0, "1": 1} and [f["head"] for f in ctx["feeders"]] == [2, 3], "head mode wiring")
    finally:
        srv.shutdown()

    srv, base = run(["--delay", "0.5"])
    try:
        t0 = time.time()
        request("GET", base + API + "/version")
        check(time.time() - t0 >= 0.45, "--delay")
    finally:
        srv.shutdown()

    print("%d check(s) failed" % len(failures) if failures else "all checks passed")
    return 1 if failures else 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if "--self-test" in argv:
        return self_test()
    serve(parse_args(argv))
    return 0


if __name__ == "__main__":
    sys.exit(main())
