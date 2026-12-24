"""Work List PR 5 + PR 6 end to end: a person's Start and the compatibility checks, against fake printers only.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings
its own hub up). Three printers are known to that hub, all on loopback or documentation addresses:

  * a Snapmaker U1 (sm:) served by tests/slic3rutils/fake_moonraker.py on 127.0.0.1;
  * an Elegoo Centauri Carbon (ph:, Elegoo Link) served by tests/phone/mock_elegoo_sdcp.py on a
    127.0.0.x where ports 80 and 3030 are free (ElegooLink's ports are fixed);
  * a Bambu Lab P1S row seeded into hub/printers.json at 192.0.2.x (never reachable), for a dry run
    only; the data dir has no network plug-in.

Rows:
  S1  U1: add a sliced file, Start (confirm, plate tick, this window's pid) -> delivered; the job goes
      Sending -> Printing, the fake got the upload and /printer/print/start for that file; the fake
      finishes -> the job is Done, in History, and its file is gone from the Work List
  S2  U1: Start while the fake is printing -> refused as printer_busy, nothing uploaded
  S3  CC1: the same as S1 over Elegoo Link (chunked upload with MD5, Cmd 128 Ack 0); the mock
      completes the print -> the job is Done and in History
  S4  Bambu P1S dry run: Start with dry_run -> the job state never changes; the row's dry_run
      result arrives (ok or a refusal) and nothing is sent anywhere
  S5  PR 6 blocked: a U1 job needing ABS (the fake has PLA / PETG / TPU) -> the list's compat says
      filament_mismatch in words, Start is refused as filament_mismatch, nothing uploaded; the fake
      reports a 0.6 mm nozzle -> a 0.4 mm job is nozzle_mismatch, Start refused, nothing uploaded
  S6  PR 6 pool: an "Any Snapmaker U1" job -> the list's compat resolves it to the U1; Start without a
      printer -> printer_required with the U1 suggested; Start on the U1 -> Printing -> Done
Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_start_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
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
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_start_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List Start E2E")

U1_SN = "FAKE-WL-U1"
U1 = "sm:" + U1_SN
CC1_DEV = "wlcc1mock"
CC1 = "ph:" + CC1_DEV
P1S = "01P00AWLE2E01"
U1_PRESET, U1_PROCESS, U1_FIL = "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle"
CC_PRESET, CC_PROCESS, CC_FIL = "Elegoo Centauri Carbon 0.4 nozzle", "0.20mm Standard @Elegoo CC 0.4 nozzle", "Elegoo PLA @ECC"


def free_port(host="127.0.0.1"):
    s = socket.socket()
    s.bind((host, 0))
    p = s.getsockname()[1]
    s.close()
    return p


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


def slice_bambu_3mf():
    """A P1S plate sliced into a .gcode.3mf (what a Bambu job is), by the install's CLI."""
    out = os.path.join(WORK, "wl_p1s_cube.gcode.3mf")
    cube = os.path.join(REPO, "tests", "data", "20mm_cube.obj")
    cmd = [EXE, "--slice", "0", "--allow-newer-file", "--export-3mf", out, "--datadir", os.path.join(WORK, "clidd"),
           "--printer-preset", "Bambu Lab P1S 0.4 nozzle", "--process-preset", "0.20mm Standard @BBL X1C",
           "--filament-presets", "Generic PLA", cube]
    with open(os.path.join(WORK, "cli_p1s.log"), "w", encoding="utf-8") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=300, cwd=WORK)
    if not os.path.isfile(out):
        raise SystemExit("the CLI made no .gcode.3mf for the P1S (see cli_p1s.log)")
    return out


def slice_gcode(name, preset, process, fil):
    """One 20 mm cube sliced by the install's CLI on a scratch data dir: the job's file."""
    out = os.path.join(WORK, "slice_" + name)
    os.makedirs(out, exist_ok=True)
    cube = os.path.join(REPO, "tests", "data", "20mm_cube.obj")
    cmd = [EXE, "--slice", "0", "--allow-newer-file", "--outputdir", out, "--datadir", os.path.join(WORK, "clidd"),
           "--printer-preset", preset, "--process-preset", process, "--filament-presets", fil, cube]
    with open(os.path.join(WORK, "cli_%s.log" % name), "w", encoding="utf-8") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=300, cwd=WORK)
    files = [f for f in os.listdir(out) if f.endswith(".gcode")]
    if not files:
        raise SystemExit("the CLI made no G-code for %s (see cli_%s.log)" % (name, name))
    dst = os.path.join(WORK, "wl_%s_cube.gcode" % name)
    shutil.copy2(os.path.join(out, files[0]), dst)
    return dst


class Hub:
    def __init__(self, hj):
        self.base = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
        self.h = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}

    def get(self, sub=""):
        st, j = g.http(self.base + sub, headers=self.h, timeout=20)
        return st, j

    def post(self, sub, d):
        # JSON, not gate_common's form body (the Work List routes answer 415 to anything else).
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

    def rev(self):
        return self.get()[1].get("rev", 0)

    def job(self, jid):
        _, l = self.get()
        return next((j for j in l.get("jobs", []) if j.get("id") == jid), None)

    def add(self, path, model, printer, ftype="PLA", pool=False):
        t0 = time.time()
        while True:  # the printer row appears after the hub's first poll of it
            st, a = self.post("/jobs", {"rev": self.rev(), "file": path, "job": {
                "title": "E2E " + (model if pool else printer), "sliced_for": {"printer_model": model, "nozzles": [0.4]},
                "target": {"model": model} if pool else {"printer": printer}, "start": "manual",
                # What the panel's add carries from the slice: the plate's filament, so the send
                # can map it (the mock CC1's tray 0 holds green PLA).
                "filaments": [{"index": 0, "type": ftype, "colour": "#1E7A3C", "grams": 3.0}]}})
            if a.get("code") not in ("unknown_printer", "stale") or time.time() - t0 > 60:
                break
            time.sleep(5)
        L.check(st == 200, "the job for %s is added (%s %s)" % (printer, st, a.get("code", "")))
        return a.get("id", "")

    def start(self, jid, pid, **extra):
        """Start, retrying while the printer row is not yet fresh (the hub polls every 10 s)."""
        t0 = time.time()
        while True:
            body = dict({"rev": self.rev(), "confirm": True, "plate_clear": True, "instance_pid": pid}, **extra)
            st, r = self.post("/jobs/%s/start" % jid, body)
            if r.get("code") not in ("status_unknown", "printer_offline", "stale") or time.time() - t0 > 90:
                return st, r
            time.sleep(5)

    def wait_compat(self, jid, pred, timeout):
        """The job's list row until its `compat` (PR 6, worked out at read time) says what we wait for."""
        t0 = time.time()
        c = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            c = (j or {}).get("compat")
            if c is not None and pred(c):
                return c
            time.sleep(3)
        return c

    def wait_state(self, jid, states, timeout):
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or j.get("state") in states:
                return j
            time.sleep(3)
        return j


def wait_history(hub, jid, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        _, h = hub.get("/history")
        rows = h.get("rows") or []
        if any(r.get("job_id") == jid and r.get("result") == "done" for r in rows if isinstance(r, dict)):
            return True
        hub.get()  # keeps the rows watched
        time.sleep(3)
    return False


def seed_bambu(hub_dir):
    p = os.path.join(hub_dir, "printers.json")
    doc = json.load(open(p, encoding="utf-8")) if os.path.isfile(p) else {"printers": [], "configured": []}
    now_ms, now_s = int(time.time() * 1000), int(time.time())
    row = {"id": P1S, "kind": "bambu", "name": "E2E P1S", "model": "C12", "online": True, "watched": True,
           "status": "IDLE", "status_at": now_s, "status_source": "report", "lan_mode": True, "print_status": "IDLE",
           "ip": "192.0.2.77"}
    doc.setdefault("printers", []).append({"id": P1S, "row": row, "at": now_ms, "instance": 0})
    doc.setdefault("configured", []).append(P1S)
    json.dump(doc, open(p, "w", encoding="utf-8"))


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    cc1_host = pick_cc1_host()
    mport, mctl = free_port(), free_port()
    print("work %s\nexe %s\nfake U1 127.0.0.1:%d, mock CC1 %s:80/3030" % (WORK, EXE, mport, cc1_host), flush=True)
    u1_gcode = slice_gcode("u1", U1_PRESET, U1_PROCESS, U1_FIL)
    cc_gcode = slice_gcode("cc1", CC_PRESET, CC_PROCESS, CC_FIL)
    p1s_3mf = slice_bambu_3mf()

    lan = {"devices": [{"id": U1_SN, "name": "E2E U1", "model": "Snapmaker U1", "ip": "127.0.0.1", "port": mport, "added_by": "manual"}]}
    devices = {"version": 1, "models": {"Elegoo Centauri Carbon": {"current": CC1_DEV, "migrated": [], "devices": [{
        "id": CC1_DEV, "alias": "E2E CC1", "address": cc1_host, "host_type": "elegoolink", "auth_type": "key", "apikey": "",
        "user": "", "password": "", "printer_model": "Elegoo Centauri Carbon", "created": 1760000000, "last_used": 0}]}}}
    g.make_datadir(TEMPLATE, DD, u1_gcode, "Snapmaker U1", "Snapmaker", print_host_devices=devices, snapmaker_lan=lan)
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)  # no network plug-in: the Bambu row is a dry run only
    seed_bambu(os.path.join(DD, "hub"))

    logs = open(os.path.join(WORK, "fakes.log"), "w")
    fake = subprocess.Popen([sys.executable, "-u", os.path.join(REPO, "tests", "slic3rutils", "fake_moonraker.py"),
                             "--port", str(mport), "--control", str(mctl), "--sn", U1_SN], stdout=logs, stderr=subprocess.STDOUT)
    mock = subprocess.Popen([sys.executable, "-u", os.path.join(HERE, "mock_elegoo_sdcp.py"), "--host", cc1_host,
                             "--port", "3030", "--http-port", "80"], stdout=logs, stderr=subprocess.STDOUT)
    ctl = "http://127.0.0.1:%d" % mctl
    mk = "http://%s:3030" % cc1_host
    inst = g.Instance(EXE, DD, os.path.join(DD, "hub", "uploads", "gate", os.path.basename(u1_gcode)))
    try:
        time.sleep(2)
        g.http(ctl + "/fake/reset")
        g.http(mk + "/mock/reset")
        inst.start()
        hub = Hub(inst.hub)

        L.row("S4", "Bambu P1S dry run (no plug-in, documentation address)")
        jb = hub.add(p1s_3mf, "Bambu Lab P1S", P1S)
        if jb:
            st, r = hub.start(jb, inst.pid, dry_run=True)
            L.check(st in (200, 409, 503), "the dry run is taken or refused safely (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
            t0 = time.time()
            j = hub.job(jb)
            while st == 200 and time.time() - t0 < 90 and not (j or {}).get("dry_run"):
                time.sleep(3)
                j = hub.job(jb)
            L.check(j is not None and j.get("state") in ("queued", "blocked", "ready"),
                    "the job's state did not change (%s)" % (j or {}).get("state"))
            if st == 200:
                L.check(bool((j or {}).get("dry_run")), "the dry run's result is on the row (%s)" % (j or {}).get("dry_run"))
            hub.post("/jobs/%s/remove" % jb, {"rev": hub.rev()})

        L.row("S1", "U1 Start -> Printing -> Done")
        g.http(ctl + "/fake/state?state=standby")
        j1 = hub.add(u1_gcode, "Snapmaker U1", U1)
        st, r = hub.start(j1, inst.pid)
        L.check(st == 200 and r.get("delivered") is True and "ticket" not in r,
                "Start is delivered to this window, the ticket not answered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = hub.wait_state(j1, ("printing", "failed", "unknown"), 180)
        L.check((j or {}).get("state") == "printing", "the job is Printing (%s %s)" % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        _, f = g.http(ctl + "/fake/files")
        L.check(f.get("uploads", 0) >= 1 and f.get("started"), "the fake got the upload and the start (%s)" % f.get("started"))
        sent = (f.get("started") or [""])[-1]
        time.sleep(25)  # the hub sees it printing (seen_printing) on a poll or two
        g.http(ctl + "/fake/state?" + urllib.parse.urlencode({"state": "complete", "file": sent}))
        L.check(wait_history(hub, j1, 90), "the job is Done and in History")
        L.check(hub.job(j1) is None, "... and gone from the list")
        L.check(not os.path.isdir(os.path.join(DD, "hub", "worklist", "files", j1)), "... its file is dropped")

        L.row("S2", "U1 busy")
        g.http(ctl + "/fake/state?state=printing&file=someone_else.gcode")
        time.sleep(22)
        j2 = hub.add(u1_gcode, "Snapmaker U1", U1)
        before = g.http(ctl + "/fake/files")[1].get("uploads", 0)
        st, r = hub.start(j2, inst.pid)
        L.check(st == 409 and r.get("code") == "printer_busy", "refused as printer_busy (%s %s)" % (st, r.get("code")))
        L.check(g.http(ctl + "/fake/files")[1].get("uploads", 0) == before, "nothing was uploaded")
        hub.post("/jobs/%s/remove" % j2, {"rev": hub.rev()})
        g.http(ctl + "/fake/state?state=standby")

        L.row("S3", "CC1 Start -> Printing -> Done")
        j3 = hub.add(cc_gcode, "Elegoo Centauri Carbon", CC1)
        # The confirm sheet's mapping (CANVAS position 0, the green PLA tray), as the page sends it.
        st, r = hub.start(j3, inst.pid, mapping="0:0")
        L.check(st == 200 and r.get("delivered") is True, "Start is delivered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = hub.wait_state(j3, ("printing", "failed", "unknown"), 240)
        L.check((j or {}).get("state") == "printing", "the job is Printing (%s %s)" % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        _, mf = g.http(mk + "/mock/files")
        L.check(mf.get("uploads", 0) >= 1 and any(a == 0 for _, a in mf.get("starts", [])),
                "the mock got the chunked upload (MD5 good) and Cmd 128 Ack 0 (%s)" % mf.get("starts"))
        time.sleep(20)
        g.http(mk + "/mock/print?state=complete")  # the file name stays shown, as on the printer
        L.check(wait_history(hub, j3, 90), "the job is Done and in History")
        L.check(hub.job(j3) is None, "... and gone from the list")

        L.row("S5", "PR 6: a blocked job (filament, then nozzle)")
        g.http(ctl + "/fake/state?state=standby")
        j5 = hub.add(u1_gcode, "Snapmaker U1", U1, ftype="ABS")
        c = hub.wait_compat(j5, lambda c: c.get("state") == "mismatch", 60)
        L.check((c or {}).get("block") == "filament_mismatch" and "ABS" in (c or {}).get("text", ""),
                "the list says filament_mismatch in words (%s)" % c)
        before = g.http(ctl + "/fake/files")[1].get("uploads", 0)
        st, r = hub.start(j5, inst.pid)
        L.check(st == 409 and r.get("code") == "filament_mismatch" and "ABS" in r.get("error", ""),
                "Start is refused as filament_mismatch (%s %s %s)" % (st, r.get("code"), r.get("error")))
        L.check(g.http(ctl + "/fake/files")[1].get("uploads", 0) == before, "nothing was uploaded")
        hub.post("/jobs/%s/remove" % j5, {"rev": hub.rev()})
        g.http(ctl + "/fake/nozzle?d=0.6")
        j5b = hub.add(u1_gcode, "Snapmaker U1", U1)
        c = hub.wait_compat(j5b, lambda c: c.get("block") == "nozzle_mismatch", 60)
        L.check((c or {}).get("block") == "nozzle_mismatch" and "0.6 mm" in (c or {}).get("text", ""),
                "a 0.6 mm nozzle: the list says nozzle_mismatch (%s)" % c)
        st, r = hub.start(j5b, inst.pid)
        L.check(st == 409 and r.get("code") == "nozzle_mismatch", "Start is refused as nozzle_mismatch (%s %s)" % (st, r.get("code")))
        L.check(g.http(ctl + "/fake/files")[1].get("uploads", 0) == before, "nothing was uploaded")
        hub.post("/jobs/%s/remove" % j5b, {"rev": hub.rev()})
        g.http(ctl + "/fake/nozzle?d=0.4")

        L.row("S6", "PR 6: an \"Any Snapmaker U1\" pool job")
        j6 = hub.add(u1_gcode, "Snapmaker U1", U1, pool=True)
        c = hub.wait_compat(j6, lambda c: c.get("printer") == U1, 60)
        L.check(bool((c or {}).get("pool")) and (c or {}).get("printer") == U1, "the list resolves the pool to the U1 (%s)" % c)
        st, r = hub.start(j6, inst.pid)
        L.check(r.get("code") == "printer_required" and r.get("suggested") == U1,
                "Start without a printer: printer_required, the U1 suggested (%s %s %s)" % (st, r.get("code"), r.get("suggested")))
        st, r = hub.start(j6, inst.pid, printer=U1, mapping="0:0")  # the sheet's mapping, as the page sends it
        L.check(st == 200 and r.get("delivered") is True, "Start on the U1 is delivered (%s %s %s)" % (st, r.get("code", ""), r.get("error", "")))
        j = hub.wait_state(j6, ("printing", "failed", "unknown"), 180)
        L.check((j or {}).get("state") == "printing", "the pool job is Printing on the U1 (%s %s)" % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        sent = (g.http(ctl + "/fake/files")[1].get("started") or [""])[-1]
        time.sleep(25)
        g.http(ctl + "/fake/state?" + urllib.parse.urlencode({"state": "complete", "file": sent}))
        L.check(wait_history(hub, j6, 90), "the pool job is Done and in History")
    finally:
        inst.stop()
        for p in (fake, mock):
            p.kill()  # our own processes, by handle
        logs.close()
        print("(work dir: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
