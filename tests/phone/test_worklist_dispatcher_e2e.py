"""Work List PR 10 end to end: starts while the slicer is closed (the hub's hidden dispatcher), against
a fake Snapmaker U1 only.

An installed EdgeSlicer is started hidden on a scratch data dir (gate_common's Instance: it brings its
own hub up). That window is used only to set the scene - the printer's switch, a job, the plate
confirmation, which needs a watched row - while the list is paused, and is then closed (the instance
only; the hub keeps running). One printer is known: a U1 (sm:) served by
tests/slic3rutils/fake_moonraker.py on 127.0.0.1.

Rows:
  D0  setting off: the list runs, an armed job waits with no window open -> the hub starts nothing
      (no new EdgeSlicer process, no upload) for a minute
  D1  setting on (refused without the acknowledgement): the hub starts exactly one hidden dispatcher
      (an EdgeSlicer of this install, the dispatcher marker, hidden); exactly one upload and one print
      start; the job is Printing as an automatic start; never two dispatchers at once; the dispatcher
      quits by itself once idle, and nothing else is sent; its memory at start and end is in hub.log
  D2  a dispatcher stopped mid-send (the fake holds the upload; the test stops the dispatcher by its
      PID, after checking the PID is this install's EdgeSlicer.exe): within seconds the job is Unknown
      and the lane paused; nothing is sent again and no new dispatcher is started for it
  D3  (runs between D0 and D1) setting on while the data dir's first-run setup is not finished: no
      dispatcher is started, the list and the job say why in words, nothing is sent
Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_dispatcher_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
           [--template=<a data dir with the first-run wizard done>]
"""
import glob
import json
import os
import re
import shutil
import signal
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
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="wl_disp_e2e_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
DD = os.path.join(WORK, "dd")
L = g.Ledger("Work List hidden dispatcher E2E")

U1_SN = "FAKE-WL-DISP"
U1 = "sm:" + U1_SN
U1_ENC = urllib.parse.quote(U1, safe="")
U1_PRESET, U1_PROCESS, U1_FIL = "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle"

SPAWNED = set()  # every dispatcher pid seen (for the final clean-up, by PID only)


def conf_json():
    t = open(os.path.join(DD, "EdgeSlicer.conf"), encoding="utf-8").read()
    return json.loads(t[:t.rfind("}") + 1])


def setup_finished():
    return str((conf_json().get("firstguide") or {}).get("finish", "")).lower() in ("true", "1")


def set_setup_finished():
    j = conf_json()
    j.setdefault("firstguide", {})["finish"] = "true"
    with open(os.path.join(DD, "EdgeSlicer.conf"), "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(j, indent=4) + "\n")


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
    dst = os.path.join(WORK, "wl_disp_cube.gcode")
    shutil.copy2(os.path.join(out, files[0]), dst)
    return dst


class Hub:
    def __init__(self, hj):
        self.admin = "http://127.0.0.1:%d" % hj["admin_port"]
        self.base = self.admin + "/hub/worklist"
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

    def instances(self):
        """The hub's instances; None when the hub did not answer (never read as "none")."""
        st, j = g.http(self.admin + "/hub/instances", headers=self.h, timeout=20)
        return (j.get("instances") or []) if st == 200 else None

    def dispatchers(self):
        return [i for i in (self.instances() or []) if i.get("dispatcher")]

    def add(self, path, title):
        t0 = time.time()
        while True:  # the printer row appears after the hub's first poll of it
            st, a = self.post("/jobs", {"rev": self.rev(), "file": path, "job": {
                "title": title, "sliced_for": {"printer_model": "Snapmaker U1", "nozzles": [0.4]},
                "target": {"printer": U1}, "start": "auto",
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
        L.check(st == 200, "the plate is confirmed clear while a window watches the printer (%s %s)" % (st, r.get("code", "")))

    def pause(self, paused):
        st, _ = self.post("/pause", {"paused": paused})
        L.check(st == 200, "the list is %s (%s)" % ("paused" if paused else "running", st))

    def wait_job(self, jid, pred, timeout):
        t0 = time.time()
        j = None
        while time.time() - t0 < timeout:
            j = self.job(jid)
            if j is None or pred(j):
                return j
            time.sleep(2)
        return j


def fake_files(ctl):
    return g.http(ctl + "/fake/files")[1]


def start_requests(ctl):
    return (g.http(ctl + "/fake/stats")[1].get("requests") or {}).get("/printer/print/start", 0)


def image_path(pid):
    """The process's image path, read with QueryFullProcessImageNameW ("" when it is gone)."""
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    h = k32.OpenProcess(0x1000 | 0x100000, False, int(pid))  # QUERY_LIMITED_INFORMATION | SYNCHRONIZE
    if not h:
        return ""
    try:
        if k32.WaitForSingleObject(h, 0) == 0:  # signalled: it has ended
            return ""
        buf = ctypes.create_unicode_buffer(32768)
        n = wintypes.DWORD(len(buf))
        return buf.value if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n)) else ""
    finally:
        k32.CloseHandle(h)


def on_our_datadir(pid):
    ps = "(Get-CimInstance Win32_Process -Filter 'ProcessId=%d').CommandLine" % int(pid)
    for _ in range(3):
        try:
            r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True, timeout=90,
                               stdin=subprocess.DEVNULL)
        except (OSError, subprocess.SubprocessError) as e:
            print("command line of pid %s: %s" % (pid, e), flush=True)
            continue
        cl = r.stdout.strip()
        if cl:
            return os.path.normcase(DD) in os.path.normcase(cl)
        print("command line of pid %s: empty (%s)" % (pid, r.stderr.strip()[:300]), flush=True)
        time.sleep(2)
    return False


def pid_alive(pid):
    return bool(image_path(pid))


def same_file(a, b):
    return bool(a) and bool(b) and os.path.normcase(os.path.abspath(a)) == os.path.normcase(os.path.abspath(b))


def stop_pid(pid):
    """Stop one process we started, by PID, only when it is this install's EdgeSlicer.exe."""
    if same_file(image_path(pid), EXE):
        try:
            os.kill(int(pid), signal.SIGTERM)  # TerminateProcess on Windows
            return True
        except OSError:
            return False
    return False


def quit_window(inst):
    """Close the scene-setting window only; the hub keeps running."""
    g.http(inst.api + "/quit?discard=1", "POST", "via=gate", timeout=20)
    try:
        inst.proc.wait(90)
    except subprocess.TimeoutExpired:
        subprocess.run(["taskkill", "/PID", str(inst.pid), "/T", "/F"], capture_output=True)
    L.check(inst.proc.poll() is not None, "the window closed (pid %d)" % inst.pid)
    inst.api = None


def wait_no_windows(hub, timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if hub.instances() == []:
            return True
        time.sleep(2)
    return False


def hub_log():
    text = ""
    for p in sorted(glob.glob(os.path.join(DD, "log", "hub.log*"))):
        try:
            text += open(p, encoding="utf-8", errors="replace").read()
        except OSError:
            pass
    return text


def wait_dispatcher(hub, timeout):
    """The one dispatcher the hub starts; checks there is never more than one."""
    t0 = time.time()
    most = 0
    while time.time() - t0 < timeout:
        ds = hub.dispatchers()
        most = max(most, len(ds))
        for d in ds:
            SPAWNED.add(d.get("pid"))
        if ds:
            return ds[0], most
        time.sleep(2)
    return None, most


def scene(exe_fixture, hub_holder, gcode, title, follow=None):
    """A window: the list paused, one automatic job, the plate confirmed; then the window closes.
    `follow`: a job the window should see to its end first (the printer reports it complete)."""
    inst = g.Instance(EXE, DD, exe_fixture)
    inst.start()
    hub = Hub(inst.hub)
    hub_holder[0] = inst
    hub.pause(True)
    if follow:
        j = hub.wait_job(follow, lambda j: j.get("state") == "done", 90)
        L.check(j is None or j.get("state") == "done", "the window followed the first job to Done (%s)" % (j or {}).get("state"))
    jid = hub.add(gcode, title)
    hub.plate_clear()
    quit_window(inst)
    L.check(wait_no_windows(hub), "no EdgeSlicer window is left (%s)" % hub.instances())
    return hub, jid


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    mport, mctl = free_port(), free_port()
    print("work %s\nexe %s\nfake U1 127.0.0.1:%d" % (WORK, EXE, mport), flush=True)
    gcode = slice_gcode()
    lan = {"devices": [{"id": U1_SN, "name": "Dispatcher U1", "model": "Snapmaker U1", "ip": "127.0.0.1", "port": mport, "added_by": "manual"}]}
    g.make_datadir(TEMPLATE, DD, gcode, "Snapmaker U1", "Snapmaker", snapmaker_lan=lan)
    shutil.rmtree(os.path.join(DD, "plugins"), ignore_errors=True)
    # The template copy has not finished its first-run setup: D3 runs on it as it is, then the test
    # finishes it (set_setup_finished) as a real install has.

    logs = open(os.path.join(WORK, "fakes.log"), "w")
    fake = subprocess.Popen([sys.executable, "-u", os.path.join(REPO, "tests", "slic3rutils", "fake_moonraker.py"),
                             "--port", str(mport), "--control", str(mctl), "--sn", U1_SN], stdout=logs, stderr=subprocess.STDOUT)
    ctl = "http://127.0.0.1:%d" % mctl
    fixture = os.path.join(DD, "hub", "uploads", "gate", os.path.basename(gcode))
    holder = [None]
    hub = None
    try:
        time.sleep(2)
        g.http(ctl + "/fake/reset")

        # The scene: the switch on (PC only, acknowledged), one automatic job, the plate confirmed.
        inst = g.Instance(EXE, DD, fixture)
        inst.start()
        holder[0] = inst
        hub = Hub(inst.hub)
        hub.pause(True)
        t0 = time.time()
        while True:
            st, r = hub.post("/printers/%s/rule" % U1_ENC, {"rev": hub.rev(), "auto_start": True, "acknowledged": True})
            if r.get("code") != "unknown_printer" or time.time() - t0 > 90:
                break
            time.sleep(5)
        L.check(st == 200, "the U1's automatic start is on (%s %s)" % (st, r.get("code", "")))
        j1 = hub.add(gcode, "Closed one")
        hub.plate_clear()
        quit_window(inst)
        L.check(wait_no_windows(hub), "no EdgeSlicer window is left")

        L.row("D0", "setting off: nothing is started for an armed job with no window")
        L.check(hub.list().get("settings", {}).get("hidden_dispatcher") is False, "the setting is off by default")
        hub.pause(False)
        seen = set()
        t0 = time.time()
        while time.time() - t0 < 36:  # three printer polls; under the hub's 60 s idle exit (the setting is off)
            i = hub.instances()
            seen.add("no answer" if i is None else len(i))
            time.sleep(3)
        j = hub.job(j1) or {}
        L.check(seen == {0}, "no EdgeSlicer process was started, the hub answered every time (seen %s)" % sorted(str(x) for x in seen))
        L.check(j.get("state") not in ("sending", "printing") and fake_files(ctl).get("uploads", 0) == 0,
                "the job waits, nothing was sent (%s, %s)" % (j.get("state"), (j.get("auto_wait") or {}).get("reason")))
        L.check("hidden dispatcher pid" not in hub_log(), "hub.log names no dispatcher")

        L.row("D3", "setting on, first-run setup not finished: no dispatcher, the reason in words, nothing sent")
        L.check(not setup_finished(), "the data dir's first-run setup is not finished")
        st, r = hub.post("/settings", {"rev": hub.rev(), "hidden_dispatcher": True})
        L.check(st == 400 and r.get("code") == "acknowledge_required", "on without the acknowledgement is refused (%s %s)" % (st, r.get("code")))
        st, r = hub.post("/settings", {"rev": hub.rev(), "hidden_dispatcher": True, "acknowledged": True})
        L.check(st == 200 and hub.list().get("settings", {}).get("hidden_dispatcher") is True, "on with it is taken (%s %s)" % (st, r.get("code", "")))
        seen = set()
        t0 = time.time()
        while time.time() - t0 < 50:  # five printer polls: the hub would have started one by now
            i = hub.instances()
            seen.add("no answer" if i is None else len(i))
            time.sleep(3)
        L.check(seen == {0}, "no EdgeSlicer process was started, the hub answered every time (seen %s)" % sorted(str(x) for x in seen))
        lst = hub.list()
        j = next((x for x in lst.get("jobs", []) if x.get("id") == j1), {})
        w = j.get("auto_wait") or {}
        L.check("first-run setup is not finished" in (lst.get("dispatcher_blocked") or ""), "the list says why (%s)" % lst.get("dispatcher_blocked"))
        L.check(w.get("reason") == "needs_slicer" and "first-run setup is not finished" in (w.get("text") or "")
                and "Open EdgeSlicer on this PC" in (w.get("text") or ""), "the job says why, in words (%s)" % w.get("text"))
        L.check(j.get("state") not in ("sending", "printing") and fake_files(ctl).get("uploads", 0) == 0 and start_requests(ctl) == 0,
                "nothing was sent (%s)" % j.get("state"))
        log = hub_log()
        L.check("hidden dispatcher not started (blocked: EdgeSlicer's first-run setup is not finished" in log
                and "started a hidden dispatcher" not in log, "hub.log: not started (blocked), and no dispatcher was started")

        L.row("D1", "setting on: one hidden dispatcher, exactly one send, then it quits")
        # A real install has finished its first-run setup: the hub reads the flag each round.
        set_setup_finished()
        L.check(setup_finished(), "the first-run setup is now finished")
        d, most = wait_dispatcher(hub, 150)
        L.check(d is not None, "the hub started a dispatcher (%s)" % d)
        dpid = (d or {}).get("pid", 0)
        L.check(bool(d) and d.get("hidden") is True, "it is hidden")
        L.check(same_file(image_path(dpid), EXE), "it is this install's EdgeSlicer.exe (%s)" % image_path(dpid))
        if not on_our_datadir(dpid):
            stop_pid(dpid)
            L.check(False, "the dispatcher runs on the test's data dir (stopped it)")
            raise SystemExit("dispatcher not on the scratch data dir")
        L.check(True, "it runs on the test's data dir")
        j = hub.wait_job(j1, lambda j: j.get("state") in ("printing", "failed", "unknown"), 300)
        L.check((j or {}).get("state") == "printing", "the job was sent and is Printing (%s %s)"
                % ((j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        L.check(((j or {}).get("attempt") or {}).get("trigger") == "auto", "... as an automatic start")
        f = fake_files(ctl)
        L.check(f.get("uploads") == 1 and len(f.get("started") or []) == 1 and start_requests(ctl) == 1,
                "the fake got one upload and one print start (%s, %s)" % (f.get("uploads"), f.get("started")))
        # It quits by itself once idle (IDLE_EXIT_S after its last work); never a second one meanwhile.
        t0 = time.time()
        gone = False
        while time.time() - t0 < 420:
            ds = hub.dispatchers()
            most = max(most, len(ds))
            for x in ds:
                SPAWNED.add(x.get("pid"))
            if not ds and not pid_alive(dpid):
                gone = True
                break
            time.sleep(5)
        L.check(gone, "the dispatcher quit by itself after %.0f s" % (time.time() - t0))
        L.check(most == 1, "never more than one dispatcher (%d)" % most)
        time.sleep(20)
        f = fake_files(ctl)
        L.check(hub.instances() == [], "the hub still answers, with no window and no dispatcher")
        L.check(f.get("uploads") == 1 and start_requests(ctl) == 1 and not hub.dispatchers(),
                "nothing else was sent, no new dispatcher (%s uploads, %s starts)" % (f.get("uploads"), start_requests(ctl)))
        log = hub_log()
        m_up = re.search(r"hidden dispatcher pid %d is up after (\d+) s, memory ([^\r\n]+)" % dpid, log)
        m_end = re.search(r"hidden dispatcher pid %d ended \(([^)]*)\) after (\d+) s; (\d+) start\(s\) handed to it, (\d+) unanswered; "
                          r"memory at start ([^,]+), last ([^,]+), peak ([^\r\n]+)" % dpid, log)
        L.check(bool(m_up) and bool(m_end), "hub.log has its memory at start and at the end")
        if m_up and m_end:
            print("MEMORY D1: up after %s s at %s; ended (%s) after %s s; last %s, peak %s" % (
                m_up.group(1), m_up.group(2).strip(), m_end.group(1), m_end.group(2), m_end.group(6), m_end.group(7).strip()), flush=True)
            L.check(m_end.group(3) == "1" and m_end.group(4) == "0", "one start handed to it, answered")
        quit_line = re.search(r"asks the hidden dispatcher pid %d to quit \(([^)]*)\)" % dpid, log)
        L.check(bool(quit_line) and quit_line.group(1) == "idle", "it was asked to quit as idle (%s)" % (quit_line.group(1) if quit_line else None))

        L.row("D2", "a dispatcher stopped mid-send: Unknown, lane paused, never re-sent")
        # Let the print end (a window follows it to Done), then a second job and a new confirmation.
        sent = (fake_files(ctl).get("started") or [""])[-1]
        g.http(ctl + "/fake/state?" + urllib.parse.urlencode({"state": "complete", "file": sent}))
        hub, j2 = scene(fixture, holder, gcode, "Closed two (cut)", follow=j1)
        g.http(ctl + "/fake/hold_upload?on=1")
        uploads_before = fake_files(ctl).get("uploads", 0)
        hub.pause(False)
        d, most = wait_dispatcher(hub, 600)  # the gap after the last dispatcher is 5 minutes
        L.check(d is not None and most == 1, "one dispatcher was started for it (%s)" % d)
        dpid = (d or {}).get("pid", 0)
        if dpid and not on_our_datadir(dpid):
            stop_pid(dpid)
            raise SystemExit("dispatcher not on the scratch data dir")
        t0 = time.time()
        held = False
        while time.time() - t0 < 300:
            if fake_files(ctl).get("holding", 0) >= 1 and (hub.job(j2) or {}).get("state") == "sending":
                held = True
                break
            time.sleep(1)
        L.check(held, "the upload is in progress and the job is Sending")
        L.check(same_file(image_path(dpid), EXE), "the PID to stop is this install's EdgeSlicer.exe")
        L.check(stop_pid(dpid), "the dispatcher is stopped by its PID %d" % dpid)
        t0 = time.time()
        j = hub.wait_job(j2, lambda j: j.get("state") != "sending", 30)
        L.check((j or {}).get("state") == "unknown", "the job is Unknown within %.0f s (%s: %s)"
                % (time.time() - t0, (j or {}).get("state"), ((j or {}).get("attempt") or {}).get("error", "")))
        L.check(hub.rule().get("lane_paused") is True, "the lane is paused (%s)" % hub.rule().get("lane_pause_reason"))
        g.http(ctl + "/fake/hold_upload?on=0")
        starts = start_requests(ctl)
        seen = set()
        t0 = time.time()
        while time.time() - t0 < 90:
            seen.add((hub.job(j2) or {}).get("state"))
            for x in hub.dispatchers():
                SPAWNED.add(x.get("pid"))
                seen.add("dispatcher:%s" % x.get("pid"))
            time.sleep(5)
        f = fake_files(ctl)
        L.check(seen == {"unknown"}, "it stays Unknown and no dispatcher is started again (%s)" % sorted(str(s) for s in seen))
        L.check(start_requests(ctl) == starts and len(f.get("started") or []) == 1 and f.get("uploads", 0) == uploads_before + 1,
                "nothing was started or sent again (%s uploads, starts %s)" % (f.get("uploads"), f.get("started")))
        log = hub_log()
        L.check(re.search(r"hidden dispatcher pid %d ended \([^)]*\) after \d+ s; 1 start\(s\) handed to it, 1 unanswered" % dpid, log) is not None,
                "hub.log: the dispatcher ended with the start unanswered")
        m_end = re.search(r"hidden dispatcher pid %d ended .*?memory at start ([^,]+), last ([^,]+), peak ([^\r\n]+)" % dpid, log)
        if m_end:
            print("MEMORY D2: at start %s, last %s, peak %s" % (m_end.group(1), m_end.group(2), m_end.group(3).strip()), flush=True)
    finally:
        g.http(ctl + "/fake/hold_upload?on=0")
        for pid in list(SPAWNED):
            if pid and pid_alive(pid) and stop_pid(pid):
                print("stopped leftover dispatcher pid %s" % pid)
        if holder[0] is not None:
            holder[0].stop()  # the window (if any) and the hub, and any process on this data dir
        fake.kill()  # our own process, by handle
        logs.close()
        print("(work dir: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
