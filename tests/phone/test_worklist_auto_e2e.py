"""Work List PR 7 end to end: automatic starts on a Snapmaker U1, against a fake printer only.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings
its own hub up and is the window that executes sends). One printer is known to that hub: a
Snapmaker U1 (sm:) served by tests/slic3rutils/fake_moonraker.py on 127.0.0.1. The stagger (30 s)
and the cooldown after a finished print (60 s) are the real ones: the rows wait them out.

Rows:
  A0  the switch: on needs the acknowledgement (refused without it); the list is set running
  A1  no plate confirmation: an automatic job does not start; the list says plate_not_cleared
  A2  "Plate is clear" -> exactly one automatic start (trigger auto, one upload, one print start);
      a second automatic job does not start while it prints, nor after it finished (the token was
      spent) -> plate_not_cleared again
  A3  not before: with a new plate confirmation, a job whose not-before is an hour away waits
  A4  quiet hours: the same job, not-before cleared, waits through quiet hours that cover now
  A5  a failed automatic send (the fake answers the print start with 500 after the upload): the job
      is Unknown (the file is on the printer), the
      lane paused, nothing is sent again; queued again with a new confirmation it still waits
      (lane_paused) until the lane is resumed, then starts exactly once
  A6  an interrupted send: the hub stops with a job in Sending (trigger auto); after the restart it
      is Unknown, the lane is paused and no other automatic job starts on that printer, even with
      the lane resumed and the plate confirmed (needs_attention); once a person says It printed,
      the next job starts by itself
Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_auto_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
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
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_auto_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List auto-start E2E")

U1_SN = "FAKE-WL-AUTO"
U1 = "sm:" + U1_SN
U1_ENC = urllib.parse.quote(U1, safe="")
U1_PRESET, U1_PROCESS, U1_FIL = "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle"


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
    dst = os.path.join(WORK, "wl_auto_cube.gcode")
    shutil.copy2(os.path.join(out, files[0]), dst)
    return dst


class Hub:
    def __init__(self, hj):
        self.base = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
        self.h = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}

    def get(self, sub=""):
        return g.http(self.base + sub, headers=self.h, timeout=20)

    def post(self, sub, d):
        req = urllib.request.Request(self.base + sub, method="POST", data=json.dumps(d).encode(), headers=self.h)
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

    def list(self):
        return self.get()[1]

    def rev(self):
        return self.list().get("rev", 0)

    def job(self, jid):
        return next((j for j in self.list().get("jobs", []) if j.get("id") == jid), None)

    def rule(self):
        return (self.list().get("rules") or {}).get(U1) or {}

    def add(self, path, title):
        t0 = time.time()
        while True:  # the printer row appears after the hub's first poll of it
            st, a = self.post("/jobs", {"rev": self.rev(), "file": path, "job": {
                "title": title, "sliced_for": {"printer_model": "Snapmaker U1", "nozzles": [0.4]},
                "target": {"printer": U1}, "start": "auto",
                # T1 of the fake holds red PLA: the colour check (exact) passes on T1 only.
                "filaments": [{"index": 0, "type": "PLA", "colour": "#FF0000", "grams": 3.0}]}})
            if a.get("code") not in ("unknown_printer", "stale") or time.time() - t0 > 60:
                break
            time.sleep(5)
        L.check(st == 200 and a.get("job", {}).get("start") == "auto", "the automatic job '%s' is added (%s %s)" % (title, st, a.get("code", "")))
        return a.get("id", "")

    def plate_clear(self):
        t0 = time.time()
        while True:
            st, r = self.post("/printers/%s/plate_clear" % U1_ENC, {"rev": self.rev()})
            if st == 200 or time.time() - t0 > 90:
                break
            time.sleep(5)
        L.check(st == 200, "the plate is confirmed clear (%s %s)" % (st, r.get("code", "")))

    def wait_job(self, jid, pred, timeout):
        """The job's list row until pred(row) holds; None when it left the list."""
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or pred(j):
                return j
            time.sleep(3)
        return j

    def wait_reason(self, jid, reason, timeout=60):
        j = self.wait_job(jid, lambda j: (j.get("auto_wait") or {}).get("reason") == reason, timeout)
        return (j or {}).get("auto_wait") or {}

    def hold_still(self, jid, seconds):
        """Read the list for `seconds` (keeps the rows watched); the job's states seen."""
        seen = set()
        t0 = time.time()
        while time.time() - t0 < seconds:
            j = self.job(jid)
            seen.add((j or {}).get("state"))
            time.sleep(3)
        return seen


def fake_files(ctl):
    return g.http(ctl + "/fake/files")[1]


def start_requests(ctl):
    return (g.http(ctl + "/fake/stats")[1].get("requests") or {}).get("/printer/print/start", 0)


def local_minute():
    t = time.localtime()
    return t.tm_hour * 60 + t.tm_min


def wait_history(hub, jid, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        _, h = hub.get("/history")
        if any(r.get("job_id") == jid and r.get("result") == "done" for r in (h.get("rows") or []) if isinstance(r, dict)):
            return True
        hub.get()
        time.sleep(3)
    return False


def finish_print(hub, ctl, jid):
    """The fake prints the job's file for a poll or two, then completes it."""
    sent = (fake_files(ctl).get("started") or [""])[-1]
    time.sleep(25)  # the hub sees it printing (seen_printing)
    g.http(ctl + "/fake/state?" + urllib.parse.urlencode({"state": "complete", "file": sent}))
    L.check(wait_history(hub, jid, 90), "the job is Done and in History")


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    mport, mctl = free_port(), free_port()
    print("work %s\nexe %s\nfake U1 127.0.0.1:%d" % (WORK, EXE, mport), flush=True)
    gcode = slice_gcode()
    lan = {"devices": [{"id": U1_SN, "name": "Auto U1", "model": "Snapmaker U1", "ip": "127.0.0.1", "port": mport, "added_by": "manual"}]}
    g.make_datadir(TEMPLATE, DD, gcode, "Snapmaker U1", "Snapmaker", snapmaker_lan=lan)
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)

    logs = open(os.path.join(WORK, "fakes.log"), "w")
    fake = subprocess.Popen([sys.executable, "-u", os.path.join(REPO, "tests", "slic3rutils", "fake_moonraker.py"),
                             "--port", str(mport), "--control", str(mctl), "--sn", U1_SN], stdout=logs, stderr=subprocess.STDOUT)
    ctl = "http://127.0.0.1:%d" % mctl
    fixture = os.path.join(DD, "hub", "uploads", "gate", os.path.basename(gcode))
    inst = g.Instance(EXE, DD, fixture)
    try:
        time.sleep(2)
        g.http(ctl + "/fake/reset")
        inst.start()
        hub = Hub(inst.hub)

        L.row("A0", "the switch is the PC's, needs the acknowledgement; the list runs")
        # The phone / LAN side never reaches it: not through the token routes, not on the public port.
        body = json.dumps({"rev": hub.rev(), "auto_start": True, "acknowledged": True}).encode()
        pub = inst.hub["port"]
        for url, hdrs in (("http://127.0.0.1:%d/r/%s/hub/worklist/printers/%s/rule" % (pub, g.TOKEN, U1_ENC), {"Content-Type": "application/json"}),
                          ("http://127.0.0.1:%d/hub/worklist/printers/%s/rule" % (pub, U1_ENC), hub.h),
                          ("http://127.0.0.1:%d/r/%s/i/%d/api/hub/worklist/printers/%s/rule" % (pub, g.TOKEN, inst.pid, U1_ENC), {"Content-Type": "application/json"})):
            req = urllib.request.Request(url, method="POST", data=body, headers=hdrs)
            try:
                code = urllib.request.urlopen(req, timeout=20).status
            except urllib.error.HTTPError as e:
                code = e.code
            except OSError:
                code = 0
            L.check(code != 200, "the switch is refused from %s (%s)" % (url.split("/", 3)[3].split("/printers")[0], code))
        L.check(not hub.rule().get("auto_start"), "... and is still off")
        st, r = hub.post("/printers/%s/rule" % U1_ENC, {"rev": hub.rev(), "auto_start": True})
        L.check(st == 400 and r.get("code") == "acknowledge_required", "on without the acknowledgement is refused (%s %s)" % (st, r.get("code")))
        t0 = time.time()
        while True:  # the U1 row appears after the hub's first poll of it
            st, r = hub.post("/printers/%s/rule" % U1_ENC, {"rev": hub.rev(), "auto_start": True, "acknowledged": True})
            if r.get("code") != "unknown_printer" or time.time() - t0 > 90:
                break
            time.sleep(5)
        L.check(st == 200 and hub.rule().get("auto_start") is True, "on with it is taken (%s %s)" % (st, r.get("code", "")))
        st, r = hub.post("/pause", {"paused": False})
        L.check(st == 200 and hub.list().get("paused") is False, "the list runs (%s)" % st)

        L.row("A1", "no plate confirmation: no start")
        j1 = hub.add(gcode, "Auto one")
        w = hub.wait_reason(j1, "plate_not_cleared", 60)
        L.check(w.get("reason") == "plate_not_cleared" and bool(w.get("text")), "the list says it waits for the plate (%s)" % w)
        seen = hub.hold_still(j1, 25)
        L.check(not (seen & {"sending", "printing"}) and start_requests(ctl) == 0 and fake_files(ctl).get("uploads", 0) == 0,
                "nothing was sent (states %s)" % sorted(s for s in seen if s))

        L.row("A2", "Plate is clear -> exactly one automatic start")
        hub.plate_clear()
        j = hub.wait_job(j1, lambda j: j.get("state") in ("printing", "failed", "unknown"), 150)
        L.check((j or {}).get("state") == "printing", "the job started by itself and is Printing (%s %s)"
                % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        L.check(((j or {}).get("attempt") or {}).get("trigger") == "auto", "... as an automatic start (%s)" % ((j or {}).get("attempt") or {}).get("trigger"))
        f = fake_files(ctl)
        L.check(f.get("uploads") == 1 and len(f.get("started") or []) == 1 and start_requests(ctl) == 1,
                "the fake got one upload and one print start (%s, %s)" % (f.get("uploads"), f.get("started")))
        tok = (hub.list().get("plate_tokens") or {}).get(U1) or {}
        L.check(not tok.get("active"), "the plate confirmation is spent (%s)" % tok)
        j2 = hub.add(gcode, "Auto two")
        finish_print(hub, ctl, j1)
        seen = hub.hold_still(j2, 35)
        L.check(not (seen & {"sending", "printing"}) and start_requests(ctl) == 1, "the second job did not start (%s)" % sorted(s for s in seen if s))
        w = hub.wait_reason(j2, "plate_not_cleared", 120)  # after the 60 s cooldown
        L.check(w.get("reason") == "plate_not_cleared", "... it waits for a new plate confirmation (%s)" % w)

        L.row("A3", "not before")
        st, r = hub.post("/jobs/%s" % j2, {"rev": hub.rev(), "not_before": int(time.time()) + 3600})
        L.check(st == 200, "not-before set an hour ahead (%s %s)" % (st, r.get("code", "")))
        hub.plate_clear()
        w = hub.wait_reason(j2, "not_before", 60)
        L.check(w.get("reason") == "not_before", "the job waits for its time (%s)" % w)
        seen = hub.hold_still(j2, 15)
        L.check(not (seen & {"sending", "printing"}) and start_requests(ctl) == 1, "nothing was sent")

        L.row("A4", "quiet hours")
        m = local_minute()
        st, r = hub.post("/settings", {"rev": hub.rev(), "quiet_hours": {"start_min": (m - 5) % 1440, "end_min": (m + 60) % 1440}})
        L.check(st == 200, "quiet hours set around now (%s %s)" % (st, r.get("code", "")))
        st, r = hub.post("/jobs/%s" % j2, {"rev": hub.rev(), "not_before": 0})
        L.check(st == 200, "not-before cleared (%s)" % st)
        w = hub.wait_reason(j2, "quiet_hours", 60)
        L.check(w.get("reason") == "quiet_hours", "the job waits through quiet hours (%s)" % w)
        seen = hub.hold_still(j2, 15)
        L.check(not (seen & {"sending", "printing"}) and start_requests(ctl) == 1, "nothing was sent")

        L.row("A5", "a failed automatic send pauses the lane; never re-sent")
        g.http(ctl + "/fake/fail_start?on=1")
        st, r = hub.post("/settings", {"rev": hub.rev(), "quiet_hours": None})
        L.check(st == 200, "quiet hours off (%s)" % st)
        j = hub.wait_job(j2, lambda j: j.get("state") in ("failed", "unknown", "printing"), 150)
        # The file reached the printer and its start was refused: the send cannot rule out that it
        # printed, so it is Unknown (a send in doubt), never Failed-and-retried.
        L.check((j or {}).get("state") == "unknown", "the start was tried and the job is Unknown (%s %s)"
                % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        L.check(hub.rule().get("lane_paused") is True, "the lane is paused (%s)" % hub.rule())
        tries = start_requests(ctl)
        L.check(tries >= 2 and len(fake_files(ctl).get("started") or []) == 1, "the print start was asked and refused (%d requests in all)" % tries)
        g.http(ctl + "/fake/fail_start?on=0")
        hub.hold_still(j2, 30)
        L.check(start_requests(ctl) == tries and (hub.job(j2) or {}).get("state") == "unknown", "it is not sent again by itself")
        st, r = hub.post("/jobs/%s/requeue" % j2, {"rev": hub.rev()})
        L.check(st == 200, "queued again by a person (%s %s)" % (st, r.get("code", "")))
        hub.plate_clear()
        w = hub.wait_reason(j2, "lane_paused", 60)
        L.check(w.get("reason") == "lane_paused", "it waits for the lane (%s)" % w)
        hub.hold_still(j2, 15)
        L.check(start_requests(ctl) == tries, "nothing was sent while the lane is paused")
        st, r = hub.post("/printers/%s/resume" % U1_ENC, {"rev": hub.rev()})
        L.check(st == 200 and not hub.rule().get("lane_paused"), "the lane is resumed (%s %s)" % (st, r.get("code", "")))
        j = hub.wait_job(j2, lambda j: j.get("state") in ("printing", "failed", "unknown"), 150)
        started = fake_files(ctl).get("started") or []
        L.check((j or {}).get("state") == "printing" and len(started) == 2,
                "it starts once (%s, started %s)" % ((j or {}).get("state"), started))
        finish_print(hub, ctl, j2)

        L.row("A6", "an interrupted automatic send: Unknown, lane paused, nothing else starts")
        j3 = hub.add(gcode, "Auto three (interrupted)")
        j4 = hub.add(gcode, "Auto four")
        st, r = hub.post("/pause", {"paused": True})  # nothing starts while the scene is set up
        L.check(st == 200, "the list is paused for the restart (%s)" % st)
        inst.stop()
        wl = os.path.join(DD, "hub", "worklist", "worklist.json")
        with open(wl, encoding="utf-8") as fh:
            doc = json.load(fh)
        for jj in doc["jobs"]:
            if jj["id"] == j3:
                jj["state"] = "sending"
                jj["attempt"] = {"id": "e2e-auto-attempt", "printer": U1, "started_at": int(time.time()), "trigger": "auto"}
        doc["paused"] = False
        with open(wl, "w", encoding="utf-8") as fh:
            json.dump(doc, fh)
        tries = start_requests(ctl)
        inst = g.Instance(EXE, DD, fixture)
        inst.start()
        hub = Hub(inst.hub)
        j = hub.job(j3)
        L.check((j or {}).get("state") == "unknown", "the job found in Sending is Unknown after the restart (%s)" % (j or {}).get("state"))
        L.check(hub.rule().get("lane_paused") is True and hub.rule().get("auto_start") is True,
                "the lane is paused, the switch still on (%s)" % hub.rule())
        L.check(hub.list().get("paused") is False, "the list runs")
        hub.plate_clear()
        st, r = hub.post("/printers/%s/resume" % U1_ENC, {"rev": hub.rev()})
        L.check(st == 200, "the lane is resumed (%s)" % st)
        w = hub.wait_reason(j4, "needs_attention", 60)
        L.check(w.get("reason") == "needs_attention", "the next job waits for the send in doubt (%s)" % w)
        seen = hub.hold_still(j4, 25)
        L.check(not (seen & {"sending", "printing"}) and start_requests(ctl) == tries and (hub.job(j3) or {}).get("state") == "unknown",
                "nothing was sent; the interrupted job was not re-sent")
        st, r = hub.post("/jobs/%s/printed" % j3, {"rev": hub.rev()})
        L.check(st == 200, "a person says it printed (%s %s)" % (st, r.get("code", "")))
        j = hub.wait_job(j4, lambda j: j.get("state") in ("printing", "failed", "unknown"), 150)
        started = fake_files(ctl).get("started") or []
        L.check((j or {}).get("state") == "printing" and len(started) == 3,
                "then the next job starts by itself, once (%s, started %s)" % ((j or {}).get("state"), started))
        L.check(hub.job(j3) is None, "the interrupted job left the list")
        finish_print(hub, ctl, j4)
    finally:
        inst.stop()
        fake.kill()  # our own process, by handle
        logs.close()
        print("(work dir: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
