"""A stand-in Snapmaker U1 for its Device page (resources/web/orca/u1.html) in a running EdgeSlicer.

It answers what GUI/U1Page.cpp and SnapmakerLan ask a U1, over HTTP and, for camera.*, over /websocket: who it is, its
objects, its state, its files with a plate picture, a camera picture that moves, and two time-lapses (the first is the
film given on the command line, the second is not there). What is sent to it changes its state where the page would show that.

  GET /fake/set?state=printing&serial=X&camera=0   the print's state (standby, printing, paused, ...), another serial
                                                   number, a camera that does not start
  GET /fake/asked                                  how often each path was read
  GET /fake/log                                    every POST in order, and the websocket calls

Binds 127.0.0.1 only; nothing here talks to a real printer. Needs Pillow for the pictures.
usage: mock_u1_page.py <port> [film.mp4]     (prints "READY <port>", runs until killed)
"""
import base64
import io
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl, unquote, urlparse

from PIL import Image, ImageDraw

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "slic3rutils"))
from fake_moonraker_ws import GUID, read_frame, send_frame  # noqa: E402

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18191
FILM = sys.argv[2] if len(sys.argv) > 2 else ""
S = {"state": "standby", "serial": "MOCKU1PAGE0001", "camera": True, "light": 0.5, "speed": 1.0, "fan": 0.0, "held": 0, "targets": {}}
LOG = []
ASKED = {}
HEADS = ["extruder", "extruder1", "extruder2", "extruder3"]
JOB = "calibration plate 0.20mm PLA.gcode"


def picture(text, colour, size=(640, 360), kind="JPEG"):
    image = Image.new("RGB", size, colour)
    ImageDraw.Draw(image).text((20, 20), text, fill="white", font_size=max(12, size[1] // 10))
    out = io.BytesIO()
    image.save(out, kind)
    return out.getvalue()


def status():
    job = S["state"] in ("printing", "paused", "complete")
    st = {
        "print_stats": {"state": S["state"], "filename": JOB if job else "", "message": "", "print_duration": 2400 if job else 0,
                        "info": {"current_layer": 57 if job else None, "total_layer": 136 if job else None}},
        "display_status": {"progress": 0.42 if job else 0},
        "virtual_sdcard": {"progress": 0.42 if job else 0, "file_position": 420000 if job else 0, "file_path": "/gcodes/" + JOB if job else None},
        "gcode_move": {"speed_factor": S["speed"]},
        "toolhead": {"homed_axes": "xyz", "extruder": HEADS[S["held"]]},
        "fan": {"speed": S["fan"]},
        "fan_generic cavity_fan": {"speed": 0.3 if job else 0},
        "led cavity_led": {"color_data": [[0, 0, 0, S["light"]]]},
        "print_task_config": {
            "filament_type": ["PLA", "PETG", "PLA", ""], "filament_sub_type": ["Matte", "", "Silk", ""], "filament_vendor": ["Snapmaker", "Generic", "Snapmaker", ""],
            "filament_color_rgba": ["E72F1DFF", "F8F81CFF", "1E88E5FF", "FFFFFFFF"], "filament_exist": [True, True, True, False],
            "filament_official": [True, False, True, False], "filament_edit": [True, True, False, False]},
    }
    for i, head in enumerate(HEADS):
        target = S["targets"].get(head, 220 if job and i == 0 else 0)
        st[head] = {"temperature": target or 25.0 + i, "target": target, "nozzle_diameter": 0.4, "state": "ACTIVATE" if i == S["held"] else "PARKED"}
    st["heater_bed"] = {"temperature": S["targets"].get("heater_bed", 60 if job else 27), "target": S["targets"].get("heater_bed", 60 if job else 0)}
    return st


def socket_answer(method):
    if method == "camera.start_monitor":
        return {"state": "success", "url": "/files/camera/monitor.jpg"} if S["camera"] else {"state": "error"}
    if method == "camera.stop_monitor":
        return {"state": "success"}
    if method == "camera.get_timelapse_instance":
        return {"state": "success", "total_count": 2, "instances": [
            {"gcode_name": "film %d.gcode" % n, "unix_timestamp_s": 1790000000 + n * 86400, "video_file_size": n * 5000000, "video_duration": "00:1%d" % n,
             "video_local_url_suffix": "/files/camera/film%d.mp4" % n, "thumbnail_base64": base64.b64encode(picture("film %d" % n, (60, 60 * n, 90))).decode()}
            for n in (1, 2)]}
    return None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, body, code=200, kind="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def film(self):
        with open(FILM, "rb") as f:
            data = f.read()
        start, _, end = (self.headers.get("Range") or "bytes=0-").partition("=")[2].partition("-")
        first, last = int(start or 0), min(int(end or len(data) - 1), len(data) - 1)
        LOG.append("film %d-%d" % (first, last))
        self.send_response(206 if self.headers.get("Range") else 200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Range", "bytes %d-%d/%d" % (first, last, len(data)))
        self.send_header("Content-Length", str(last + 1 - first))
        self.end_headers()
        self.wfile.write(data[first:last + 1])

    def websocket(self):
        import hashlib
        self.send_response(101, "Switching Protocols")
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(hashlib.sha1((self.headers["Sec-WebSocket-Key"] + GUID).encode()).digest()).decode())
        self.end_headers()
        self.close_connection = True
        try:
            while True:
                opcode, data = read_frame(self.rfile)
                if opcode == 8:
                    return send_frame(self.wfile, 8, data[:2])
                if opcode != 1:
                    continue
                ask = json.loads(data)
                LOG.append("ws " + ask.get("method", ""))
                result = socket_answer(ask.get("method", ""))
                out = {"jsonrpc": "2.0", "id": ask.get("id")}
                out.update({"result": result} if result is not None else {"error": {"code": -32601, "message": "Method not found"}})
                send_frame(self.wfile, 1, json.dumps(out).encode())
        except (EOFError, OSError, ValueError):
            pass

    def do_GET(self):
        u = urlparse(self.path)
        path, q = unquote(u.path), dict(parse_qsl(u.query))
        if path == "/websocket":
            return self.websocket()
        if path == "/fake/set":
            for key, value in q.items():
                S[key] = value != "0" if key == "camera" else value
            return self.reply(S)
        if path == "/fake/asked":
            return self.reply(ASKED)
        if not path.startswith("/fake/"):
            ASKED[path] = ASKED.get(path, 0) + 1
        if path == "/fake/log":
            return self.reply(LOG)
        if path == "/server/files/camera/monitor.jpg":
            return self.reply(picture("camera " + time.strftime("%H:%M:%S"), (62, 98, 115)), kind="image/jpeg")
        if path == "/server/files/camera/film1.mp4" and FILM:
            return self.film()
        if path.startswith("/server/files/gcodes/.thumbs/"):
            return self.reply(picture("plate", (120, 80, 60), (300, 300), "PNG"), kind="image/png")
        answers = {
            "/server/info": lambda: {"klippy_connected": True, "klippy_state": "ready"},
            "/access/info": lambda: {"login_required": False, "trusted": True},
            "/printer/info": lambda: {"state": "ready", "hostname": "mock-u1"},
            "/machine/system_info": lambda: {"system_info": {"product_info": {
                "machine_type": "Snapmaker U1", "serial_number": S["serial"], "device_name": "Mock U1"}}},
            "/printer/objects/list": lambda: {"objects": list(status())},
            "/printer/objects/query": lambda: {"eventtime": time.time(), "status": status()},
            "/server/webcams/list": lambda: {"webcams": []},
            "/server/files/list": lambda: [{"path": name, "size": (n + 1) * 1234567, "modified": 1790000000 + n * 86400}
                                           for n, name in enumerate(["benchy.gcode", "folder/gear box.gcode", JOB])],
            "/server/files/metadata": lambda: {"filename": q.get("filename"), "size": 1000000, "modified": 1790000000, "estimated_time": 5400,
                                               "gcode_start_byte": 0, "gcode_end_byte": 1000000, "layer_count": 136,
                                               "thumbnails": [{"width": 300, "height": 300, "size": 900, "relative_path": ".thumbs/plate-300x300.png"}]},
        }
        if path in answers:
            return self.reply({"result": answers[path]()})
        self.reply({"error": {"code": 404, "message": "Not Found"}}, 404)

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length") or 0))
        u = urlparse(self.path)
        LOG.append(unquote(self.path))
        states = {"/printer/print/pause": "paused", "/printer/print/resume": "printing", "/printer/print/cancel": "standby"}
        if u.path in states:
            S["state"] = states[u.path]
        elif u.path != "/printer/gcode/script":
            return self.reply({"error": {"code": 404, "message": "Not Found"}}, 404)
        self.reply({"result": "ok"})


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    print("READY %d" % PORT, flush=True)
    server.serve_forever()
