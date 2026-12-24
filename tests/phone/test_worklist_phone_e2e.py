"""Work List PR 9 end to end: the companion app's token routes (/r/<token>/worklist..., feature
work_list), against a fake printer only.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings
its own hub up and is the window that executes sends). One printer is known to that hub: a
Snapmaker U1 (sm:) served by tests/slic3rutils/fake_moonraker.py on 127.0.0.1. Every request below
that stands for the app goes through the token plane, as the app does; the loopback control plane
(X-Hub-Secret) is used only to add the job (adding is the PC's) and to read back what changed.

Rows:
  P0  /pair lists work_list; the phone's list has the U1 with plate_offered, phone {actions, pc_only}
  P1  the PC's own routes from the phone: the auto-start switch, Resume lane and quiet hours are 403
      pc_only and change nothing (the switch stays off)
  P2  the phone's "Plate is clear" (token by phone), then the phone's Start (confirm + plate tick; a
      dry_run and an instance_pid in the body are dropped): delivered, exactly one upload and one
      print start on the fake, Printing, then Done in History
  P3  the phone's Start on a printing printer: printer_busy, nothing uploaded
  P4  hold / release / move / remove from the phone; an edit of the start rule is 403; a stale rev is
      409 with the phone's list
The answers the phone got are saved as <work>/phone_samples.json (the iOS brief's JSON shapes).
Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_phone_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
           [--template=<a data dir with the first-run wizard done>]
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tests", "emulator"))
import gate_common as g  # noqa: E402

opts = {a.split("=")[0]: a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith("--") and "=" in a}
EXE = opts.get("--exe", g.DEFAULT_EXE)
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_phone_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List phone routes E2E")

U1_SN = "FAKE-WL-PHONE"
U1 = "sm:" + U1_SN
U1_ENC = urllib.parse.quote(U1, safe="")
U1_PRESET, U1_PROCESS, U1_FIL = "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle"
SAMPLES = {}


def free_port(host="127.0.0.1"):
    s = socket.socket()
    s.bind((host, 0))
    p = s.getsockname()[1]
    s.close()
    return p


def slice_gcode():
    out = os.path.join(WORK, "slice_u1")
    os.makedirs(out, exist_ok=True)
    cube = os.path.join(REPO, "tests", "data", "20mm_cube.obj")
    cmd = [EXE, "--slice", "0", "--allow-newer-file", "--outputdir", out, "--datadir", os.path.join(WORK, "clidd"),
           "--printer-preset", U1_PRESET, "--process-preset", U1_PROCESS, "--filament-presets", U1_FIL, cube]
    with open(os.path.join(WORK, "cli_u1.log"), "w", encoding="utf-8") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=300, cwd=WORK)
    files = [f for f in os.listdir(out) if f.endswith(".gcode")]
    if not files:
        raise SystemExit("the CLI made no G-code (see cli_u1.log)")
    dst = os.path.join(WORK, "wl_phone_cube.gcode")
    shutil.copy2(os.path.join(out, files[0]), dst)
    return dst


def call(url, method="GET", d=None, headers=None):
    req = urllib.request.Request(url, method=method, data=None if d is None else json.dumps(d).encode(),
                                 headers=headers or {"Content-Type": "application/json"})
    try:
        r = urllib.request.urlopen(req, timeout=60)
        raw, st = r.read(), r.status
    except urllib.error.HTTPError as e:
        raw, st = e.read(), e.code
    except OSError as e:
        return 0, {"error": str(e)}
    try:
        return st, json.loads(raw or b"{}")
    except ValueError:
        return st, {}


class Pc:
    """The PC's own control plane: only to add the job and to read back."""

    def __init__(self, hj):
        self.base = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
        self.h = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}

    def list(self):
        return call(self.base, headers=self.h)[1]

    def add(self, path):
        t0 = time.time()
        while True:  # the printer row appears after the hub's first poll of it
            st, a = call(self.base + "/jobs", "POST", {"rev": self.list().get("rev", 0), "file": path, "job": {
                "title": "Phone E2E", "sliced_for": {"printer_model": "Snapmaker U1", "nozzles": [0.4]},
                "target": {"printer": U1}, "start": "manual",
                "filaments": [{"index": 0, "type": "PLA", "colour": "#1E7A3C", "grams": 3.0}]}}, self.h)
            if a.get("code") not in ("unknown_printer", "stale") or time.time() - t0 > 60:
                break
            time.sleep(5)
        L.check(st == 200, "the PC adds a job for the U1 (%s %s)" % (st, a.get("code", "")))
        return a.get("id", "")


class Phone:
    def __init__(self, port):
        self.base = "http://127.0.0.1:%d/r/%s/worklist" % (port, g.TOKEN)
        self.root = "http://127.0.0.1:%d/r/%s" % (port, g.TOKEN)

    def list(self):
        return call(self.base)[1]

    def post(self, sub, d):
        return call(self.base + sub, "POST", d)

    def job(self, jid):
        return next((j for j in self.list().get("jobs", []) if j.get("id") == jid), None)

    def printer(self, pid):
        return next((p for p in self.list().get("printers", []) if p.get("id") == pid), None)

    def wait_offered(self, timeout=90):
        t0 = time.time()
        p = None
        while time.time() - t0 < timeout:
            p = self.printer(U1)
            if p and p.get("plate_offered"):
                return p
            time.sleep(5)
        return p

    def start(self, jid, **extra):
        """The app's Start, retried only while the row is not fresh yet (never after a send)."""
        t0 = time.time()
        while True:
            body = dict({"rev": self.list().get("rev"), "confirm": True, "plate_clear": True}, **extra)
            st, r = self.post("/jobs/%s/start" % jid, body)
            if r.get("code") not in ("status_unknown", "printer_offline", "stale") or time.time() - t0 > 90:
                return st, r
            time.sleep(5)

    def wait_state(self, jid, states, timeout):
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or j.get("state") in states:
                return j
            time.sleep(3)
        return j

    def wait_done(self, jid, timeout):
        t0 = time.time()
        while time.time() - t0 < timeout:
            st, h = call(self.base + "/history")
            if any(r.get("job_id") == jid and r.get("result") == "done" for r in (h.get("rows") or []) if isinstance(r, dict)):
                SAMPLES["GET /worklist/history"] = h
                return True
            self.list()  # keeps the rows watched
            time.sleep(3)
        return False


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    mport, mctl = free_port(), free_port()
    print("work %s\nexe %s\nfake U1 127.0.0.1:%d" % (WORK, EXE, mport), flush=True)
    gcode = slice_gcode()
    lan = {"devices": [{"id": U1_SN, "name": "E2E U1", "model": "Snapmaker U1", "ip": "127.0.0.1", "port": mport, "added_by": "manual"}]}
    fixture = g.make_datadir(TEMPLATE, DD, gcode, "Snapmaker U1", "Snapmaker", snapmaker_lan=lan)
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)  # no network plug-in

    logs = open(os.path.join(WORK, "fakes.log"), "w")
    fake = subprocess.Popen([sys.executable, "-u", os.path.join(REPO, "tests", "slic3rutils", "fake_moonraker.py"),
                             "--port", str(mport), "--control", str(mctl), "--sn", U1_SN], stdout=logs, stderr=subprocess.STDOUT)
    ctl = "http://127.0.0.1:%d" % mctl
    inst = g.Instance(EXE, DD, fixture)
    try:
        time.sleep(2)
        g.http(ctl + "/fake/reset")
        g.http(ctl + "/fake/state?state=standby")
        inst.start()
        pc = Pc(inst.hub)
        ph = Phone(inst.hub["port"])

        L.row("P0", "/pair and the phone's list")
        st, pr = call(ph.root + "/pair")
        L.check(st == 200 and "work_list" in (pr.get("features") or []), "/pair lists work_list (%s)" % st)
        j1 = pc.add(gcode)
        p = ph.wait_offered()
        L.check(bool(p) and p.get("plate_offered") is True and p.get("can_start") is True and p.get("auto_start") is False,
                "the phone's list has the U1, plate offered, can start, switch off (%s)" % p)
        lst = ph.list()
        SAMPLES["GET /worklist"] = lst
        L.check("start" in lst.get("phone", {}).get("actions", []) and "auto_start" in lst.get("phone", {}).get("pc_only", []),
                "... phone {actions, pc_only} (%s)" % lst.get("phone"))
        L.check("127.0.0.1" not in json.dumps(lst) and "wl_phone_cube" not in json.dumps(lst),
                "... no address, no file name in it")

        L.row("P1", "the PC's own routes are refused from the phone")
        rev = ph.list().get("rev")
        for sub, d in (("/printers/%s/rule" % U1_ENC, {"rev": rev, "auto_start": True, "acknowledged": True}),
                       ("/printers/%s/resume" % U1_ENC, {"rev": rev}),
                       ("/settings", {"rev": rev, "quiet_hours": {"start_min": 0, "end_min": 1439}})):
            st, r = ph.post(sub, d)
            SAMPLES.setdefault("403 pc_only", r)
            L.check(st == 403 and r.get("code") == "pc_only" and "PC" in r.get("error", ""),
                    "%s from the phone: 403 pc_only in words (%s %s)" % (sub.split("/")[-1], st, r.get("code")))
        L.check(not (pc.list().get("rules", {}).get(U1) or {}).get("auto_start") and pc.list().get("rev") == rev,
                "... the switch is still off and nothing changed")

        L.row("P2", "Plate is clear + Start from the phone -> Printing -> Done")
        st, r = ph.post("/printers/%s/plate_clear" % U1_ENC, {})
        SAMPLES["POST /worklist/printers/{id}/plate_clear"] = r
        L.check(st == 200, "Plate is clear from the phone (%s %s)" % (st, r.get("code")))
        L.check((pc.list().get("plate_tokens", {}).get(U1) or {}).get("by") == "phone", "... the PC sees the token as the phone's")
        before = g.http(ctl + "/fake/files")[1].get("uploads", 0)
        st, r = ph.start(j1, dry_run=True, instance_pid=1)
        SAMPLES["POST /worklist/jobs/{id}/start"] = r
        L.check(st == 200 and r.get("delivered") is True and "ticket" not in r and not r.get("dry_run"),
                "the phone's Start is delivered, a real start, no ticket answered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = ph.wait_state(j1, ("printing", "failed", "unknown"), 180)
        L.check((j or {}).get("state") == "printing", "the job is Printing (%s %s)" % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        L.check(((j or {}).get("attempt") or {}).get("token_by") == "phone", "... authorised by the phone's plate tick")
        if j:
            SAMPLES["job row (printing)"] = j
        _, f = g.http(ctl + "/fake/files")
        L.check(f.get("uploads", 0) == before + 1 and len(f.get("started") or []) >= 1,
                "the fake got exactly one upload and the start (%s %s)" % (f.get("uploads"), f.get("started")))
        sent = (f.get("started") or [""])[-1]
        time.sleep(25)  # the hub sees it printing on a poll or two
        g.http(ctl + "/fake/state?" + urllib.parse.urlencode({"state": "complete", "file": sent}))
        L.check(ph.wait_done(j1, 90), "the job is Done in the phone's History")
        L.check(g.http(ctl + "/fake/files")[1].get("uploads", 0) == before + 1, "... still one upload")

        L.row("P3", "Start on a printing printer from the phone")
        g.http(ctl + "/fake/state?state=printing&file=someone_else.gcode")
        time.sleep(22)
        j3 = pc.add(gcode)
        before = g.http(ctl + "/fake/files")[1].get("uploads", 0)
        st, r = ph.start(j3)
        SAMPLES["409 refusal"] = r
        L.check(st == 409 and r.get("code") == "printer_busy", "refused as printer_busy (%s %s)" % (st, r.get("code")))
        L.check(g.http(ctl + "/fake/files")[1].get("uploads", 0) == before, "nothing was uploaded")
        p = ph.printer(U1)
        L.check(bool(p) and p.get("plate_offered") is False, "... and the phone is not offered the plate while it prints")
        g.http(ctl + "/fake/state?state=standby")

        L.row("P4", "hold, move, remove from the phone; the start rule is the PC's; a stale rev")
        j4 = pc.add(gcode)
        rev = ph.list().get("rev")
        st, r = ph.post("/jobs/" + j4, {"rev": rev, "hold": True})
        SAMPLES["POST /worklist/jobs/{id}"] = r
        L.check(st == 200 and r.get("job", {}).get("hold") is True, "hold (%s)" % st)
        st, r = ph.post("/jobs/" + j4, {"rev": r.get("rev"), "start": "auto"})
        L.check(st == 403 and r.get("code") == "pc_only", "the start rule is 403 pc_only (%s %s)" % (st, r.get("code")))
        st, r = ph.post("/jobs/" + j4, {"rev": 0, "hold": False})
        SAMPLES["409 stale"] = {k: v for k, v in r.items() if k != "list"}
        L.check(st == 409 and r.get("code") == "stale" and "printers" in (r.get("list") or {}), "a stale rev: 409 with the phone's list (%s)" % st)
        rev = ph.list().get("rev")
        st, r = ph.post("/jobs/%s/move" % j4, {"rev": rev, "before": j3})
        order = [j.get("id") for j in ph.list().get("jobs", [])]
        L.check(st == 200 and order.index(j4) < order.index(j3), "move before (%s %s)" % (st, order))
        for jid in (j4, j3):
            st, r = ph.post("/jobs/%s/remove" % jid, {"rev": ph.list().get("rev")})
            L.check(st == 200, "remove (%s %s)" % (st, r.get("code")))
        L.check(ph.list().get("jobs") == [], "the list is empty")
    finally:
        inst.stop()
        fake.kill()  # our own process, by handle
        logs.close()
        with open(os.path.join(WORK, "phone_samples.json"), "w", encoding="utf-8") as f:
            json.dump(SAMPLES, f, indent=1)
        print("(work dir: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
