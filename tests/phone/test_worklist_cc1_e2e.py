"""Work List PR 8 end to end: the Elegoo Centauri Carbon 1 and automatic starts, against a mock printer only.

PR 8's finding: a CC1 cannot pass every automatic-start check (its SDCP status names no nozzle
diameter; a CANVAS tray is not a slot-by-slot verified mapping), so it stays manual. This checks
that on a running copy, and that a CC1 start whose answer is lost is handled as PR 7's rules say:
Unknown, the lane paused, nothing sent again.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings
its own hub up and is the window that executes sends). One printer is known to that hub: an Elegoo
Centauri Carbon (ph:, Elegoo Link) served by tests/phone/mock_elegoo_sdcp.py on a 127.0.0.x where
ports 80, 3030 and 3031 are free (ElegooLink's ports are fixed).

Rows:
  C0  the auto-start switch on the CC1 is refused (manual_only, the reason names the nozzle) and
      stays off; the list is set running
  C1  an automatic job for the CC1, the list running, the plate confirmed, the printer idle and
      watched: over several scheduler ticks nothing is uploaded and no Cmd 128 is sent; the job
      waits as manual_only
  C2  a person's Start whose Cmd 128 is never answered (/mock/start?answer=0): the job ends Unknown
      (not Failed), the lane is paused; one upload and one Cmd 128 only, and still one after a wait;
      a second job's Start is refused as lane_paused and sends nothing
  C3  the person looks: the job is queued again, the lane resumed, the printer answers again ->
      exactly one more Cmd 128 (Ack 0), the job prints, completes, and is Done
Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_cc1_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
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
from emu_proc import assert_loopback  # noqa: E402

opts = {a.split("=")[0]: a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith("--") and "=" in a}
EXE = opts.get("--exe", g.DEFAULT_EXE)
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_cc1_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List CC1 E2E")

CC1_DEV = "wlcc1auto"
CC1 = "ph:" + CC1_DEV
CC1_ENC = urllib.parse.quote(CC1, safe="")
MODEL = "Elegoo Centauri Carbon"
CC_PRESET, CC_PROCESS, CC_FIL = "Elegoo Centauri Carbon 0.4 nozzle", "0.20mm Standard @Elegoo CC 0.4 nozzle", "Elegoo PLA @ECC"


def port_free(host, port):
    s = socket.socket()
    try:
        s.bind((host, port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def pick_cc1_host():
    for n in range(150 + os.getpid() % 40, 200):
        h = "127.0.0.%d" % n
        if all(port_free(h, p) for p in (80, 3030, 3031)):
            return assert_loopback(h)
    raise SystemExit("no 127.0.0.x with ports 80, 3030 and 3031 free")


def slice_gcode():
    out = os.path.join(WORK, "slice_cc1")
    os.makedirs(out, exist_ok=True)
    cube = os.path.join(REPO, "tests", "data", "20mm_cube.obj")
    cmd = [EXE, "--slice", "0", "--allow-newer-file", "--outputdir", out, "--datadir", os.path.join(WORK, "clidd"),
           "--printer-preset", CC_PRESET, "--process-preset", CC_PROCESS, "--filament-presets", CC_FIL, cube]
    with open(os.path.join(WORK, "cli_cc1.log"), "w", encoding="utf-8") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=300, cwd=WORK)
    files = [f for f in os.listdir(out) if f.endswith(".gcode")]
    if not files:
        raise SystemExit("the CLI made no G-code (see cli_cc1.log)")
    dst = os.path.join(WORK, "wl_cc1_cube.gcode")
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
        return (self.list().get("rules") or {}).get(CC1) or {}

    def add(self, path, title, start):
        t0 = time.time()
        while True:  # the printer row appears after the hub's first poll of it
            st, a = self.post("/jobs", {"rev": self.rev(), "file": path, "job": {
                "title": title, "sliced_for": {"printer_model": MODEL, "nozzles": [0.4]},
                "target": {"printer": CC1}, "start": start,
                # The mock's CANVAS tray 0 holds green PLA.
                "filaments": [{"index": 0, "type": "PLA", "colour": "#1E7A3C", "grams": 3.0}]}})
            if a.get("code") not in ("unknown_printer", "stale") or time.time() - t0 > 60:
                break
            time.sleep(5)
        L.check(st == 200, "the %s job '%s' is added (%s %s)" % (start, title, st, a.get("code", "")))
        return a.get("id", "")

    def retry(self, fn, codes, timeout=90):
        t0 = time.time()
        while True:
            st, r = fn()
            if r.get("code") not in codes or time.time() - t0 > timeout:
                return st, r
            time.sleep(5)

    def start(self, jid, pid, **extra):
        return self.retry(lambda: self.post("/jobs/%s/start" % jid, dict(
            {"rev": self.rev(), "confirm": True, "plate_clear": True, "instance_pid": pid}, **extra)),
            ("status_unknown", "printer_offline", "stale"))

    def plate_clear(self):
        st, r = self.retry(lambda: self.post("/printers/%s/plate_clear" % CC1_ENC, {"rev": self.rev()}),
                           ("status_unknown", "plate_not_offered", "unknown_printer", "stale"))
        L.check(st == 200, "the plate is confirmed clear (%s %s)" % (st, r.get("code", "")))

    def wait_job(self, jid, pred, timeout):
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or pred(j):
                return j
            time.sleep(3)
        return j

    def hold_still(self, jid, seconds):
        seen = set()
        t0 = time.time()
        while time.time() - t0 < seconds:
            seen.add((self.job(jid) or {}).get("state"))
            time.sleep(3)
        return seen


def mock_files(mk):
    return g.http(mk + "/mock/files")[1]


def wait_history(hub, jid, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        _, h = hub.get("/history")
        if any(r.get("job_id") == jid and r.get("result") == "done" for r in (h.get("rows") or []) if isinstance(r, dict)):
            return True
        hub.get()
        time.sleep(3)
    return False


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    cc1_host = pick_cc1_host()
    print("work %s\nexe %s\nmock CC1 %s:80/3030" % (WORK, EXE, cc1_host), flush=True)
    gcode = slice_gcode()
    devices = {"version": 1, "models": {MODEL: {"current": CC1_DEV, "migrated": [], "devices": [{
        "id": CC1_DEV, "alias": "E2E CC1", "address": cc1_host, "host_type": "elegoolink", "auth_type": "key", "apikey": "",
        "user": "", "password": "", "printer_model": MODEL, "created": 1760000000, "last_used": 0}]}}}
    # As test_worklist_start_e2e.py: the CC1 device is listed whatever preset is selected.
    g.make_datadir(TEMPLATE, DD, gcode, "Snapmaker U1", "Snapmaker", print_host_devices=devices)
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)

    logs = open(os.path.join(WORK, "fakes.log"), "w")
    mock = subprocess.Popen([sys.executable, "-u", os.path.join(HERE, "mock_elegoo_sdcp.py"), "--host", cc1_host,
                             "--port", "3030", "--http-port", "80"], stdout=logs, stderr=subprocess.STDOUT)
    mk = "http://%s:3030" % cc1_host
    inst = g.Instance(EXE, DD, os.path.join(DD, "hub", "uploads", "gate", os.path.basename(gcode)))
    try:
        time.sleep(2)
        g.http(mk + "/mock/reset")
        inst.start()
        hub = Hub(inst.hub)

        L.row("C0", "the CC1's auto-start switch is refused; the list runs")
        st, r = hub.retry(lambda: hub.post("/printers/%s/rule" % CC1_ENC, {"rev": hub.rev(), "auto_start": True, "acknowledged": True}),
                          ("unknown_printer",))
        L.check(st == 409 and r.get("code") == "manual_only" and "nozzle" in r.get("error", ""),
                "switching it on is refused as manual_only, in words (%s %s %s)" % (st, r.get("code"), r.get("error")))
        L.check(not hub.rule().get("auto_start"), "... and the switch is still off")
        st, _ = hub.post("/pause", {"paused": False})
        L.check(st == 200 and hub.list().get("paused") is False, "the list runs (%s)" % st)

        L.row("C1", "armed automatic job, plate confirmed, idle CC1: no start")
        j1 = hub.add(gcode, "CC1 auto", "auto")
        hub.plate_clear()
        j = hub.wait_job(j1, lambda j: (j.get("auto_wait") or {}).get("reason") == "manual_only", 60)
        L.check(((j or {}).get("auto_wait") or {}).get("reason") == "manual_only",
                "the job waits as manual_only (%s)" % (j or {}).get("auto_wait"))
        seen = hub.hold_still(j1, 45)  # four or more scheduler ticks
        mf = mock_files(mk)
        L.check(not (seen & {"sending", "printing", "unknown", "failed"}), "the job never left the list (states %s)" % sorted(s for s in seen if s))
        L.check(mf.get("uploads", 0) == 0 and not mf.get("starts"), "nothing was uploaded, no Cmd 128 (%s, %s)" % (mf.get("uploads"), mf.get("starts")))
        tok = (hub.list().get("plate_tokens") or {}).get(CC1) or {}
        L.check(bool(tok.get("active")), "the plate confirmation is unspent (%s)" % tok)
        hub.post("/jobs/%s/remove" % j1, {"rev": hub.rev()})

        L.row("C2", "a Start whose Cmd 128 answer is lost: Unknown, lane paused, not re-sent")
        g.http(mk + "/mock/start?answer=0")
        j2 = hub.add(gcode, "CC1 hung start", "manual")
        st, r = hub.start(j2, inst.pid, mapping="0:0")
        L.check(st == 200 and r.get("delivered") is True, "Start is delivered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = hub.wait_job(j2, lambda j: j.get("state") in ("printing", "failed", "unknown"), 240)
        att = (j or {}).get("attempt") or {}
        L.check((j or {}).get("state") == "unknown", "the job is Unknown, not Failed (%s: %s)" % ((j or {}).get("state"), att.get("error", "")))
        L.check(bool(hub.rule().get("lane_paused")), "the CC1's lane is paused (%s)" % hub.rule())
        mf = mock_files(mk)
        L.check(mf.get("uploads") == 1 and len(mf.get("starts") or []) == 1, "one upload, one Cmd 128 (%s, %s)" % (mf.get("uploads"), mf.get("starts")))
        seen = hub.hold_still(j2, 40)
        mf = mock_files(mk)
        L.check(mf.get("uploads") == 1 and len(mf.get("starts") or []) == 1 and seen <= {"unknown"},
                "nothing was sent again (%s, %s, states %s)" % (mf.get("uploads"), mf.get("starts"), sorted(s for s in seen if s)))
        j3 = hub.add(gcode, "CC1 next", "manual")
        st, r = hub.start(j3, inst.pid, mapping="0:0")
        L.check(st == 409 and r.get("code") == "lane_paused", "another Start on the CC1 is refused as lane_paused (%s %s)" % (st, r.get("code")))
        time.sleep(5)
        mf = mock_files(mk)
        L.check(mf.get("uploads") == 1 and len(mf.get("starts") or []) == 1, "... and sent nothing (%s, %s)" % (mf.get("uploads"), mf.get("starts")))
        hub.post("/jobs/%s/remove" % j3, {"rev": hub.rev()})

        L.row("C3", "a person looked: queued again, lane resumed -> exactly one more start")
        g.http(mk + "/mock/start?answer=1")
        st, r = hub.post("/jobs/%s/requeue" % j2, {"rev": hub.rev()})
        L.check(st == 200, "queued again (%s %s)" % (st, r.get("code", "")))
        st, r = hub.post("/printers/%s/resume" % CC1_ENC, {"rev": hub.rev()})
        L.check(st == 200 and not hub.rule().get("lane_paused"), "the lane is resumed (%s %s)" % (st, r.get("code", "")))
        st, r = hub.start(j2, inst.pid, mapping="0:0")
        L.check(st == 200 and r.get("delivered") is True, "Start is delivered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = hub.wait_job(j2, lambda j: j.get("state") in ("printing", "failed", "unknown"), 240)
        L.check((j or {}).get("state") == "printing", "the job is Printing (%s %s)" % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        mf = mock_files(mk)
        starts = mf.get("starts") or []
        L.check(len(starts) == 2 and starts[-1][1] == 0, "exactly one more Cmd 128, Ack 0 (%s)" % starts)
        time.sleep(20)
        g.http(mk + "/mock/print?state=complete")
        L.check(wait_history(hub, j2, 90), "the job is Done and in History")
    finally:
        inst.stop()
        mock.kill()  # our own process, by handle
        logs.close()
        print("(work dir: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
