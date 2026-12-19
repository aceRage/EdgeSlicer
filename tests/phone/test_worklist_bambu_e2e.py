"""Work List PR 8b end to end: an automatic start on a Bambu Lab X1 Carbon in LAN-only mode, against
a loopback fake printer only.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings
its own hub up and is the window that executes sends). The data dir knows exactly one Bambu printer:
SNFAKEX1C0001 on 127.0.0.1, saved as a LAN printer with a generated access code, served by
tests/phone/fake_bambu_status.py (UltraNet's tools/fakeprinter.py with an idle X1 Carbon report:
AMS 1 white PLA + black PLA, 0.4 stainless nozzle, SD card). The network plug-in is copied from the
UltraNet ship stage into the scratch data dir only.

Rows:
  B0  before the window has the printer selected (no report on this session): the switch is refused
      in words (the printer has not reported its nozzles)
  B1  the printer selected through a reprint preview (as a person's Start would); the switch is
      taken with the acknowledgement; the list runs
  B2  an automatic job, no plate confirmation: it waits (plate_not_cleared), nothing is published
  B3  Plate is clear -> exactly one automatic start over the LAN: trigger auto, one FTPS upload, one
      MQTT project_file with the AMS mapping the hub verified ([0, 1]); the token is spent; nothing
      more is sent over the next 45 s
Nothing here contacts a real printer. Not exercised here (unit tests only, worklist_bambu_tests.cpp):
a cloud-bound printer, an H2D / H2C, a window that does not have the printer selected while the
row is live, a spool swapped between the hub's check and the send.

usage: python tests/phone/test_worklist_bambu_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
           [--template=<a data dir with the first-run wizard done>] [--fakeprinter=<ultranet>/tools/fakeprinter.py]
           [--plugin=<dir with bambu_networking.dll, BambuSource.dll, ultranet.txt>]
"""
import hashlib
import json
import os
import random
import shutil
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
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_bambu_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
FAKEPRINTER = opts.get("--fakeprinter", "C:/Dev/ultranet_ship_src/tools/fakeprinter.py")
PLUGIN = opts.get("--plugin", "C:/Dev/ultranet_ship_stage")
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List Bambu LAN auto-start E2E")

SN = "SNFAKEX1C0001"
MODEL = "Bambu Lab X1 Carbon"
FIXTURE = os.path.join(REPO, "tests", "data", "bambu_reprint", "x1c_two_colour.gcode.3mf")
# A test value for the loopback fake only, made here; never printed.
CODE = "".join(random.choice("0123456789") for _ in range(8))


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
        return (self.list().get("rules") or {}).get(SN) or {}

    def wait_job(self, jid, pred, timeout):
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or pred(j):
                return j
            time.sleep(3)
        return j


class Fake:
    """The fake X1 Carbon on 127.0.0.1:8883 / 990, recording what it receives."""

    def __init__(self):
        self.record = os.path.join(WORK, "fake_x1c.json")
        self.log = os.path.join(WORK, "fake_x1c.log")
        cmd = [sys.executable, "-u", os.path.join(HERE, "fake_bambu_status.py"), "--fakeprinter", FAKEPRINTER, "--profile", "x1c",
               "--", "--host", "127.0.0.1", "--out", self.record, "--seconds", "1500", "--status-interval", "2", "--serial", SN,
               "--access-code", CODE]
        self.proc = subprocess.Popen(cmd, stdout=open(self.log, "w"), stderr=subprocess.STDOUT)
        t0 = time.time()
        while time.time() - t0 < 30:
            if "READY" in open(self.log).read():
                return
            if self.proc.poll() is not None:
                break
            time.sleep(0.2)
        raise SystemExit("the fake printer did not come up (see %s)" % self.log)

    def rec(self):
        try:
            return json.load(open(self.record, encoding="utf-8"))
        except (OSError, ValueError):
            return {"publishes": [], "uploads": []}

    def project_files(self):
        return [json.loads(p["payload"]) for p in self.rec().get("publishes", []) if '"project_file"' in p.get("payload", "")]

    def uploads(self):
        return self.rec().get("uploads", [])

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def make_dd():
    fixture = g.make_datadir(TEMPLATE, DD, FIXTURE, MODEL, "BBL")
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)
    os.makedirs(os.path.join(DD, "plugins"))
    for f in ("bambu_networking.dll", "BambuSource.dll", "ultranet.txt"):
        shutil.copy2(os.path.join(PLUGIN, f), os.path.join(DD, "plugins", f))
    p = os.path.join(DD, "EdgeSlicer.conf")
    t = open(p, encoding="utf-8").read()
    j = json.loads(t[:t.rfind("}") + 1])
    j["local_machines"] = {SN: {"dev_name": "Fake X1C", "dev_ip": "127.0.0.1", "printer_type": "BL-P001"}}
    j["access_code"] = {SN: CODE}
    j["user_access_code"] = {SN: CODE}
    j.setdefault("app", {})["ultra_gcode_archive"] = "true"
    with open(p, "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(j, indent=4) + "\n")
    # The archive record the preview reads (as the reprint gate writes it): this selects the printer.
    archive = os.path.join(DD, "gcode_archive")
    os.makedirs(archive, exist_ok=True)
    rid = "20261219-100000_FakeX1C_wl8b"
    shutil.copyfile(FIXTURE, os.path.join(archive, rid + ".gcode.3mf"))
    data = open(FIXTURE, "rb").read()
    side = {"id": rid, "time": int(time.time()) - 3600, "file": rid + ".gcode.3mf", "sent_name": "two_colour.gcode.3mf",
            "size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
            "printer": {"id": SN, "kind": "bambu", "name": "Fake X1C", "model": MODEL}, "plate": 0, "plate_name": "",
            "project_title": "wl8b", "source": "desktop", "mode": "print", "filaments": [], "spoolman_deduct": False}
    json.dump(side, open(os.path.join(archive, rid + ".json"), "w"), indent=2)
    return fixture, rid


def preview(inst, rid, budget=90):
    """The reprint preview selects the printer on the PC; repeat until its report has arrived."""
    t0 = time.time()
    st, j = 0, {}
    while time.time() - t0 < budget:
        st, j = inst.call("/archive/%s/preview" % rid, "POST", urllib.parse.urlencode({"printer": SN}), timeout=90)
        if st == 200:
            return st, j
        time.sleep(3)
    return st, j


def main():
    os.makedirs(WORK, exist_ok=True)
    for path in (EXE, FAKEPRINTER, FIXTURE, os.path.join(PLUGIN, "bambu_networking.dll")):
        if not os.path.isfile(path):
            raise SystemExit("missing: %s" % path)
    print("work %s\nexe %s\nfake X1C 127.0.0.1:8883/990" % (WORK, EXE), flush=True)
    fixture, rid = make_dd()
    payload = os.path.join(WORK, "wl8b_x1c.gcode.3mf")
    shutil.copyfile(FIXTURE, payload)
    fake = Fake()
    inst = g.Instance(EXE, DD, fixture)
    try:
        inst.start()
        hub = Hub(inst.hub)
        rule_body = lambda: {"rev": hub.rev(), "auto_start": True, "acknowledged": True}  # noqa: E731

        L.row("B0", "not selected yet: the switch is refused in words")
        st, r = 0, {}
        t0 = time.time()
        while time.time() - t0 < 60:  # the row appears after the hub's first poll
            st, r = hub.post("/printers/%s/rule" % SN, rule_body())
            if r.get("code") != "unknown_printer":
                break
            time.sleep(4)
        L.check(st == 409 and r.get("code") == "manual_only", "the switch is refused before a report (%s %s: %s)"
                % (st, r.get("code"), r.get("error", "")))
        L.check(not hub.rule().get("auto_start"), "... and is still off")

        L.row("B1", "selected through a preview; the switch is taken; the list runs")
        st, pv = preview(inst, rid)
        L.check(st == 200 and pv.get("mapping") == "0:0-0,1:0-1", "the preview answers with the AMS mapping (%s %s)"
                % (st, pv.get("mapping") or pv.get("error")))
        t0 = time.time()
        while time.time() - t0 < 90:  # the hub's row catches up with the window's (selected, full report)
            st, r = hub.post("/printers/%s/rule" % SN, rule_body())
            if st == 200:
                break
            time.sleep(4)
        L.check(st == 200 and hub.rule().get("auto_start") is True, "the switch is on (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        st, r = hub.post("/pause", {"paused": False})
        L.check(st == 200 and hub.list().get("paused") is False, "the list runs (%s)" % st)

        L.row("B2", "an automatic job without a plate confirmation: no start")
        st, a = hub.post("/jobs", {"rev": hub.rev(), "file": payload, "job": {
            "title": "Bambu auto one", "sliced_for": {"printer_model": MODEL, "nozzles": [0.4]}, "target": {"printer": SN},
            "start": "auto", "filaments": [{"index": 0, "type": "PLA", "colour": "#FFFFFF", "grams": 3.0},
                                           {"index": 1, "type": "PLA", "colour": "#000000", "grams": 3.0}]}})
        j1 = a.get("id", "")
        L.check(st == 200 and bool(j1), "the automatic job is added (%s %s %s)" % (st, a.get("code", ""), a.get("error", "")))
        j = hub.wait_job(j1, lambda j: (j.get("auto_wait") or {}).get("reason") == "plate_not_cleared", 60)
        L.check(((j or {}).get("auto_wait") or {}).get("reason") == "plate_not_cleared", "it waits for the plate (%s)" % (j or {}).get("auto_wait"))
        time.sleep(20)
        L.check(not fake.project_files() and not fake.uploads(), "nothing was uploaded or started")

        L.row("B3", "Plate is clear -> exactly one automatic start over the LAN")
        st, r = hub.post("/printers/%s/plate_clear" % SN, {"rev": hub.rev()})
        L.check(st == 200, "the plate is confirmed clear (%s %s)" % (st, r.get("code", "")))
        j = hub.wait_job(j1, lambda j: j.get("state") in ("printing", "failed", "unknown", "done"), 180)
        att = (j or {}).get("attempt") or {}
        L.check((j or {}).get("state") == "printing", "the job was sent by itself and is Printing (%s %s)" % ((j or {}).get("state"), att.get("error", "")))
        L.check(att.get("trigger") == "auto", "... as an automatic start (%s)" % att.get("trigger"))
        pf = fake.project_files()
        L.check(len(pf) == 1 and len(fake.uploads()) == 1, "the fake got one upload and one project_file (%d, %d)" % (len(fake.uploads()), len(pf)))
        if pf:
            p = pf[0].get("print", {})
            L.check(p.get("ams_mapping") == [0, 1], "project_file maps the slots the hub verified (%s)" % p.get("ams_mapping"))
            L.check(p.get("use_ams") is True, "... from the AMS (%s)" % p.get("use_ams"))
        tok = (hub.list().get("plate_tokens") or {}).get(SN) or {}
        L.check(not tok.get("active"), "the plate confirmation is spent (%s)" % tok)
        time.sleep(45)
        L.check(len(fake.project_files()) == 1, "nothing more was started (%d project_file)" % len(fake.project_files()))
        L.check(not hub.rule().get("lane_paused"), "the lane is not paused (%s)" % hub.rule())
    finally:
        try:
            inst.stop()
        finally:
            fake.stop()
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
