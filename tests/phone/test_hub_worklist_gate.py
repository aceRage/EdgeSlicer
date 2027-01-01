"""Gate for the hub's Work List store (design tests/design_work_list_queue.md, PR 2): the loopback
routes under /hub/worklist, revisions, plate-clear rules and crash recovery. Nothing here contacts a
printer, the live hub or its data dir: the printer rows are seeded into a scratch data dir's
hub/printers.json (documentation addresses only), and no slicer window is started.

What it checks:
  W1  the routes need the X-Hub-Secret (403 without); a new list is empty and paused (D22)
  W2  add: a sliced file to a known printer; a stale rev is 409 `stale` with the current list, a
      missing rev 400, a non-JSON body 415, an unknown printer 404, a printer of another model 409,
      the preset's own "host" 400, an .stl 400
  W3  edit (hold, note), move before, remove (the payload folder goes with it)
  W4  plate clear: a fresh idle row gives a token; a stale row and a printing row are refused
  W5  pause / resume need no rev and always work
  W6  a hub restart turns a job found in Sending into Unknown (notice), never re-sent
  W7  a Work List file that is not JSON is set aside on load, the list starts empty
  W8  Start (PR 5) refuses without the confirm sheet, a printer, the plate tick, a free printer or a
      slicer window to send it (this gate starts none), and never leaves the job in Sending; a
      made-up ticket is refused and an outcome for a job that is not sending too; the job's file is
      served to the slicer window (payload); still no /dispatch or /rules route (404)
  W10 EDGE_WORKLIST_NO_DISPATCH=1 switches Start off (409 dispatch_off)
  W9  models compare in one spelling: a file sliced for "Bambu Lab P1S" goes to a row whose model is
      the code C12, a file sliced for another Bambu model does not
  W11 the app's token routes (PR 9, feature work_list): /pair lists work_list and /api the routes; the
      phone's list has printers + phone {actions, pc_only} and no address; the auto-start switch,
      Resume lane, quiet hours, adding a file, Hand off and It printed are 403 pc_only and change
      nothing; the executor's routes (redeem, outcome, payload) are 404; hold / move / pause / plate
      clear (by phone) work; an edit of the start rule is refused; a stale rev answers the phone's
      list; Start from the phone is checked like the PC's (no window here: needs_slicer, nothing
      sent, never a dry run); a wrong token reaches nothing
  W12 a job whose send is in doubt (Unknown) cannot be removed or queued again from the phone
  W13 a U1 known only as the Device tab's connect through the Snapmaker cloud (PR 12): with its own
      answer in the row it is the printer sm:<serial> (a pool takes it, Start by hand only and only
      when the sheet named the cloud, no automatic start, not from the phone); without that answer
      the list says that it cannot be reached and asks for its address; a LAN card that answers wins

usage: test_hub_worklist_gate.py --install=<install dir> --datadir=<scratch dir, wiped>
"""
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

# No tray popups on the desktop of whoever runs this (RemoteHub.cpp, balloon()); events are stored as always.
os.environ["SNORCA_NO_TRAY_NOTICES"] = "1"

opts = {a.split("=")[0]: a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith("--") and "=" in a}
INSTALL = opts.get("--install")
DD = opts.get("--datadir")
if not INSTALL or not DD:
    raise SystemExit(__doc__)
EXE = os.path.join(INSTALL, "EdgeSlicer.exe")
HUB = os.path.join(DD, "hub")
HUB_JSON = os.path.join(HUB, "hub.json")
TOKEN = "wl9gatetoken0001"  # this scratch hub's own phone token (never a real one)
WL = os.path.join(HUB, "worklist")

U1 = "sm:GATE-WL-U1"          # fresh, idle
U1_BUSY = "sm:GATE-WL-BUSY"   # fresh, printing
U1_OLD = "sm:GATE-WL-OLD"     # last heard a day ago (stale)
P1S = "01P00AGATE0001"        # a Bambu row naming its model by code (C12 = Bambu Lab P1S)

fails = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what, flush=True)
    if not cond:
        fails.append(what)


def http(url, method="GET", headers=None, body=None, timeout=20):
    req = urllib.request.Request(url, method=method, data=body)
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    try:
        r = urllib.request.urlopen(req, timeout=timeout)
        return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:  # noqa
        return 0, str(e).encode()


def wait_for(pred, timeout, step=0.5):
    end = time.time() + timeout
    while time.time() < end:
        v = pred()
        if v:
            return v
        time.sleep(step)
    return pred()


def start_hub(env=None):
    try:
        os.remove(HUB_JSON)
    except OSError:
        pass
    proc = subprocess.Popen([EXE, "--hub", "--datadir", DD], env=dict(os.environ, **(env or {})),
                            creationflags=subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP, close_fds=True)
    hj = wait_for(lambda: (lambda j: j if j.get("admin_port") else None)(
        json.load(open(HUB_JSON, encoding="utf-8")) if os.path.isfile(HUB_JSON) else {}), 120)
    if not hj:
        proc.kill()
        raise SystemExit("the hub did not come up")
    return proc, hj


def stop_hub(proc, hj):
    try:
        http("http://127.0.0.1:%d/hub/quit" % hj["admin_port"], "POST", {"X-Hub-Secret": hj["secret"]}, b"via=test", timeout=8)
    except Exception:  # noqa
        pass
    for _ in range(40):
        if proc.poll() is not None:
            return
        time.sleep(0.5)
    proc.kill()  # our own process, by handle


def seed_printers():
    now_ms = int(time.time() * 1000)
    now_s = int(time.time())

    def row(pid, status, at_ms, **extra):
        r = {"id": pid, "kind": "snapmaker", "name": pid, "model": "Snapmaker U1", "online": True, "watched": True,
             "status": status, "status_at": now_s, "task": "gate_last.gcode", "ip": "192.0.2.10"}
        r.update(extra)
        return {"id": pid, "row": r, "at": at_ms, "instance": 0}

    with open(os.path.join(HUB, "printers.json"), "w", encoding="utf-8") as f:
        json.dump({"printers": [row(U1, "standby", now_ms), row(U1_BUSY, "printing", now_ms, printing=True),
                                row(U1_OLD, "standby", now_ms - 24 * 3600 * 1000),
                                row(P1S, "IDLE", now_ms, kind="bambu", model="C12", status_source="report", lan_mode=True,
                                    print_status="IDLE")],
                   "configured": [U1, U1_BUSY, U1_OLD, P1S]}, f)


def body(d):
    return json.dumps(d).encode()


# ------------------------------------------------------------------ setup ----

if not os.path.isfile(EXE):
    raise SystemExit("no install at %s" % INSTALL)
shutil.rmtree(DD, ignore_errors=True)
os.makedirs(HUB, exist_ok=True)
FILES = os.path.join(DD, "gate_files")
os.makedirs(FILES, exist_ok=True)
GCODE = os.path.join(FILES, "gate plate 1.gcode")
with open(GCODE, "w", encoding="utf-8") as f:
    f.write("; generated by the Work List gate\nG28\n")
STL = os.path.join(FILES, "model.stl")
with open(STL, "w", encoding="utf-8") as f:
    f.write("solid x\nendsolid x\n")
seed_printers()
# Phone access on, with this gate's own token, so the token routes (W11) can be reached on loopback.
with open(os.path.join(HUB, "settings.json"), "w", encoding="utf-8") as f:
    json.dump({"phone": True, "token": TOKEN, "remote_on": False, "notify": {"destinations": []}}, f)


def job(target, model="Snapmaker U1"):
    return {"title": "Gate job", "sliced_for": {"printer_model": model, "nozzles": [0.4]}, "target": target, "start": "manual"}


proc, hj = start_hub()
try:
    ADM = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
    H = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}
    print("hub pid %s (admin %d)" % (hj["pid"], hj["admin_port"]))

    def get():
        st, b = http(ADM, headers=H)
        return st, (json.loads(b) if st == 200 else {})

    def post(sub, d, headers=None):
        st, b = http(ADM + sub, "POST", headers or H, body(d))
        try:
            return st, json.loads(b)
        except Exception:  # noqa
            return st, {}

    print("W1 secret, empty and paused")
    st, _ = http(ADM)
    check(st == 403, "GET without the secret is 403 (%s)" % st)
    st, _ = http(ADM + "/jobs", "POST", {"Content-Type": "application/json"}, b"{}")
    check(st == 403, "POST without the secret is 403 (%s)" % st)
    st, L = get()
    check(st == 200 and L.get("paused") is True and L.get("rev") == 0 and L.get("jobs") == [],
          "a new Work List is empty, rev 0 and paused (%s %s)" % (st, L))

    print("W2 add")
    st, a = post("/jobs", {"rev": 0, "file": GCODE, "job": job({"printer": U1})})
    check(st == 200 and a.get("rev") == 1, "a sliced file for a known printer is added (%s %s)" % (st, a))
    id1 = a.get("id", "")
    check(os.path.isfile(os.path.join(WL, "files", id1, "gate_plate_1.gcode")), "... its file is copied into files/<id>/")
    check("name" not in a.get("job", {}).get("payload", {}), "... and no payload path is answered")
    st, s = post("/jobs", {"rev": 0, "file": GCODE, "job": job({"printer": U1})})
    check(st == 409 and s.get("code") == "stale" and len(s.get("list", {}).get("jobs", [])) == 1,
          "a stale rev is 409 stale with the current list (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"file": GCODE, "job": job({"printer": U1})})
    check(st == 400 and s.get("code") == "rev_required", "no rev is 400 (%s %s)" % (st, s.get("code")))
    st, _ = post("/jobs", {"rev": 1}, {"X-Hub-Secret": hj["secret"], "Content-Type": "text/plain"})
    check(st == 415, "a non-JSON body is 415 (%s)" % st)
    st, s = post("/jobs", {"rev": 1, "file": GCODE, "job": job({"printer": "sm:NOT-KNOWN"})})
    check(st == 404 and s.get("code") == "unknown_printer", "an unknown printer is 404 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"rev": 1, "file": GCODE, "job": job({"printer": U1}, "Snapmaker J1")})
    check(st == 409 and s.get("code") == "model_mismatch", "a printer of another model is 409 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"rev": 1, "file": GCODE, "job": job({"printer": "host"})})
    check(st == 400 and s.get("code") == "bad_target", "the preset's own host is not a target (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"rev": 1, "file": STL, "job": job({"printer": U1})})
    check(st == 400 and s.get("code") == "not_sliced", "an unsliced file is refused (%s %s)" % (st, s.get("code")))
    st, b2 = post("/jobs", {"rev": 1, "file": GCODE, "job": job({"model": "Snapmaker U1"})})
    check(st == 200, "a pool job (any Snapmaker U1) is added (%s %s)" % (st, b2.get("code")))
    id2 = b2.get("id", "")

    print("W3 edit, move, remove")
    st, e = post("/jobs/" + id1, {"rev": 2, "hold": True, "note": "gate note"})
    check(st == 200 and e.get("job", {}).get("hold") is True, "edit: hold and note (%s)" % st)
    st, _ = post("/jobs/" + id2 + "/move", {"rev": 3, "before": id1})
    _, L = get()
    check(st == 200 and [j["id"] for j in L.get("jobs", [])] == [id2, id1], "move before: the pool job is first (%s)" % st)
    st, _ = post("/jobs/" + id1 + "/remove", {"rev": 4})
    _, L = get()
    check(st == 200 and [j["id"] for j in L.get("jobs", [])] == [id2], "remove (%s)" % st)
    check(not os.path.exists(os.path.join(WL, "files", id1)), "... its files are gone")

    print("W4 plate clear")
    q = lambda pid: "/printers/" + urllib.parse.quote(pid, safe="") + "/plate_clear"
    st, p = post(q(U1), {})
    check(st == 200, "a fresh idle printer takes a plate confirmation (%s %s)" % (st, p))
    st, p = post(q(U1_BUSY), {})
    check(st == 409 and p.get("code") == "plate_not_offered", "a printing printer refuses it (%s %s)" % (st, p.get("code")))
    st, p = post(q(U1_OLD), {})
    check(st == 409 and p.get("code") == "status_unknown", "a stale row refuses it (%s %s)" % (st, p.get("code")))
    st, p = post(q("sm:NOT-KNOWN"), {})
    check(st == 404, "an unknown printer is 404 (%s)" % st)
    _, L = get()
    check(L.get("plate_tokens", {}).get(U1, {}).get("active") is True, "the list shows the token as active")

    print("W5 pause / resume")
    st, p = post("/pause", {"paused": False})
    check(st == 200 and p.get("paused") is False, "resume with no rev (%s)" % st)
    st, p = post("/pause", {"paused": True})
    check(st == 200 and p.get("paused") is True, "pause with no rev (%s)" % st)

    print("W8 start refusals, ticket, outcome, payload")
    for sub in ("/jobs/%s/dispatch" % id2, "/rules"):
        st, _ = post(sub, {"rev": 0})
        check(st == 404, "POST %s is 404 (%s)" % (sub, st))
    _, L = get()
    r0 = L.get("rev")
    st, s = post("/jobs/%s/start" % id2, {"rev": r0, "plate_clear": True, "printer": U1})
    check(st == 400 and s.get("code") == "confirm_required", "start without the sheet's confirm is 400 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/start" % id2, {"rev": r0, "confirm": True, "plate_clear": True})
    check(st == 400 and s.get("code") == "printer_required", "a pool job needs a printer (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/start" % id2, {"rev": r0, "confirm": True, "printer": U1})
    check(st == 400 and s.get("code") == "plate_not_confirmed", "no plate tick is 400 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/start" % id2, {"rev": r0 - 1, "confirm": True, "plate_clear": True, "printer": U1})
    check(st == 409 and s.get("code") == "stale", "a stale rev is 409 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/start" % id2, {"rev": r0, "confirm": True, "plate_clear": True, "printer": U1_BUSY})
    check(st == 409 and s.get("code") == "printer_busy", "a printing printer is refused (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/start" % id2, {"rev": r0, "confirm": True, "plate_clear": True, "printer": U1})
    check(st == 409 and s.get("code") == "needs_slicer",
          "no slicer window to send it: refused before anything happens (%s %s)" % (st, s.get("code")))
    _, L = get()
    j2 = [j for j in L.get("jobs", []) if j["id"] == id2]
    check(j2 and j2[0].get("state") in ("queued", "blocked", "ready") and not (j2[0].get("attempt") or {}).get("id"),
          "... the job is still waiting, with no attempt (%s)" % (j2[0].get("state") if j2 else None))
    st, s = post("/tickets/redeem", {"ticket": "0" * 32})
    check(st in (400, 404, 410) and s.get("code") in ("bad_ticket", "ticket_gone", "ticket_expired"),
          "a made-up ticket is refused (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs/%s/outcome" % id2, {"attempt": "x", "result": "sent"})
    check(st == 409 and s.get("code") in ("no_dispatch", "not_sending"), "an outcome for a waiting job is refused (%s %s)" % (st, s.get("code")))
    st, b = http(ADM + "/jobs/%s/payload" % id2, headers=H)
    pl = json.loads(b) if st == 200 else {}
    check(st == 200 and os.path.isfile(pl.get("path", "")) and pl.get("name") == "gate_plate_1.gcode",
          "the job's file is served to a slicer window (%s %s)" % (st, pl.get("name")))
    st, _ = http(ADM + "/jobs/%s/payload" % id2)
    check(st == 403, "... never without the secret (%s)" % st)

    print("W9 one spelling of a model")
    _, L = get()
    st, s = post("/jobs", {"rev": L.get("rev"), "file": GCODE, "job": job({"printer": P1S}, "Bambu Lab P1S")})
    check(st == 200, "a P1S file goes to the row that says C12 (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"rev": s.get("rev"), "file": GCODE, "job": job({"printer": P1S}, "C12")})
    check(st == 200, "... and so does one whose file names the code (%s %s)" % (st, s.get("code")))
    st, s = post("/jobs", {"rev": s.get("rev"), "file": GCODE, "job": job({"printer": P1S}, "Bambu Lab X1 Carbon")})
    check(st == 409 and s.get("code") == "model_mismatch", "an X1C file does not (%s %s)" % (st, s.get("code")))

    print("W11 the app's token routes (PR 9)")
    PUB = "http://127.0.0.1:%d/r/%s" % (hj["port"], TOKEN)
    PH = {"Content-Type": "application/json"}

    def pget(sub, base=None):
        st, b = http((base or PUB) + sub)
        try:
            return st, json.loads(b)
        except Exception:  # noqa
            return st, {}

    def ppost(sub, d, headers=None, base=None):
        st, b = http((base or PUB) + sub, "POST", headers or PH, body(d))
        try:
            return st, json.loads(b)
        except Exception:  # noqa
            return st, {}

    st, pr = pget("/pair")
    check(st == 200 and "work_list" in (pr.get("features") or []), "/pair lists work_list (%s)" % st)
    st, api = pget("/api")
    check(st == 200 and any(x.get("path") == "/worklist" for x in api.get("routes", [])), "/api lists /worklist (%s)" % st)
    st, _ = pget("/worklist", "http://127.0.0.1:%d/r/%s" % (hj["port"], "not" + TOKEN))
    check(st in (401, 403, 404), "a wrong token reaches nothing (%s)" % st)
    st, PL = pget("/worklist")
    check(st == 200 and isinstance(PL.get("jobs"), list) and PL.get("rev") is not None, "GET /worklist (%s)" % st)
    ph = PL.get("phone") or {}
    check("start" in ph.get("actions", []) and "auto_start" in ph.get("pc_only", []) and "auto_start" not in ph.get("actions", []),
          "... phone {actions, pc_only} (%s)" % ph)
    prs = {p.get("id"): p for p in PL.get("printers", [])}
    check(U1 in prs and prs[U1].get("plate_offered") is True and U1_BUSY in prs and prs[U1_BUSY].get("plate_offered") is False,
          "... printers with plate_offered (%s)" % sorted(prs))
    check(U1_OLD in prs and prs[U1_OLD].get("plate_offered") is False, "... a stale row offers no plate confirmation")
    check("192.0.2." not in json.dumps(PL) and "gate_plate_1" not in json.dumps(PL) and DD.replace("\\", "/") not in json.dumps(PL).replace("\\\\", "/"),
          "... no address, no file name, no path in the phone's list")
    st, hi = pget("/worklist/history")
    check(st == 200 and isinstance(hi.get("rows"), list), "GET /worklist/history (%s)" % st)

    # The PC's own routes: 403 pc_only, and nothing changes.
    rev0 = PL.get("rev")
    U1E = urllib.parse.quote(U1, safe="")
    for sub, d in (("/worklist/printers/%s/rule" % U1E, {"rev": rev0, "auto_start": True, "acknowledged": True}),
                   ("/worklist/printers/%s/resume" % U1E, {"rev": rev0}),
                   ("/worklist/settings", {"rev": rev0, "quiet_hours": None, "stagger_s": 1}),
                   ("/worklist/jobs", {"rev": rev0, "file": GCODE, "job": job({"printer": U1})}),
                   ("/worklist/jobs/%s/handoff" % id2, {"rev": rev0}),
                   ("/worklist/jobs/%s/printed" % id2, {"rev": rev0})):
        st, s = ppost(sub, d)
        check(st == 403 and s.get("code") == "pc_only", "POST %s is 403 pc_only (%s %s)" % (sub.split("/worklist")[1], st, s.get("code")))
    for sub in ("/worklist/tickets/redeem", "/worklist/jobs/%s/outcome" % id2):
        st, _ = ppost(sub, {"ticket": "0" * 32, "attempt": "x", "result": "sent"})
        check(st == 404, "POST %s is 404 on the token plane (%s)" % (sub.split("/worklist")[1], st))
    st, _ = pget("/worklist/jobs/%s/payload" % id2)
    check(st == 404, "the job's file path is never served to the phone (%s)" % st)
    _, L = get()
    check(L.get("rev") == rev0 and not (L.get("rules", {}).get(U1) or {}).get("auto_start"),
          "... nothing changed: same rev, the switch is off (%s -> %s)" % (rev0, L.get("rev")))

    # What the phone may do.
    st, e = ppost("/worklist/jobs/" + id2, {"rev": rev0, "hold": True})
    check(st == 200 and e.get("job", {}).get("hold") is True, "hold from the phone (%s %s)" % (st, e.get("code")))
    st, e = ppost("/worklist/jobs/" + id2, {"rev": e.get("rev"), "start": "auto"})
    check(st == 403 and e.get("code") == "pc_only", "the start rule is the PC's (%s %s)" % (st, e.get("code")))
    st, e = ppost("/worklist/jobs/" + id2, {"rev": 1, "hold": False})
    check(st == 409 and e.get("code") == "stale" and "printers" in (e.get("list") or {}),
          "a stale rev answers the phone's list (%s %s)" % (st, e.get("code")))
    _, PL = pget("/worklist")
    st, e = ppost("/worklist/jobs/" + id2, {"rev": PL.get("rev"), "hold": False})
    check(st == 200 and e.get("job", {}).get("hold") is False, "release from the phone (%s)" % st)
    st, _ = http(PUB + "/worklist/jobs/" + id2, "POST", {"Content-Type": "text/plain"}, body({"rev": e.get("rev"), "hold": True}))
    check(st == 415, "a non-JSON body is 415 (%s)" % st)
    st, e = ppost("/worklist/pause", {"paused": False})
    check(st == 200 and e.get("paused") is False, "Running from the phone (%s)" % st)
    st, e = ppost("/worklist/pause", {"paused": True})
    check(st == 200 and e.get("paused") is True, "Paused from the phone (%s)" % st)
    st, e = ppost("/worklist/printers/%s/plate_clear" % U1E, {})
    check(st == 200, "Plate is clear from the phone (%s %s)" % (st, e.get("code")))
    _, L = get()
    check((L.get("plate_tokens", {}).get(U1) or {}).get("by") == "phone", "... the token says the phone (%s)" % L.get("plate_tokens", {}).get(U1))
    st, e = ppost("/worklist/printers/%s/plate_clear" % urllib.parse.quote(U1_BUSY, safe=""), {})
    check(st == 409 and e.get("code") == "plate_not_offered", "... refused on a printing printer (%s %s)" % (st, e.get("code")))
    st, e = ppost("/worklist/jobs/%s/start" % id2, {"rev": L.get("rev"), "plate_clear": True, "printer": U1})
    check(st == 400 and e.get("code") == "confirm_required", "a phone Start needs the confirm (%s %s)" % (st, e.get("code")))
    st, e = ppost("/worklist/jobs/%s/start" % id2, {"rev": L.get("rev"), "confirm": True, "plate_clear": True, "printer": U1,
                                                    "dry_run": True, "instance_pid": 1})
    check(st == 409 and e.get("code") == "needs_slicer" and "ticket" not in e,
          "a phone Start is checked like the PC's: no window, needs_slicer, no ticket (%s %s)" % (st, e.get("code")))
    _, L = get()
    j2 = [j for j in L.get("jobs", []) if j["id"] == id2]
    check(j2 and j2[0].get("state") in ("queued", "blocked", "ready") and "dry_run" not in j2[0],
          "... nothing sent, and never a dry run (%s)" % (j2[0] if j2 else None))
    st, e = ppost("/worklist/jobs/%s/move" % id2, {"rev": L.get("rev"), "before": ""})
    check(st == 200, "move from the phone (%s %s)" % (st, e.get("code")))
finally:
    stop_hub(proc, hj)

print("W10 EDGE_WORKLIST_NO_DISPATCH=1")
proc, hj = start_hub({"EDGE_WORKLIST_NO_DISPATCH": "1"})
try:
    ADM = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
    H = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}
    st, b = http(ADM, headers=H)
    L = json.loads(b) if st == 200 else {}
    st, b = http(ADM + "/jobs/%s/start" % id2, "POST", H,
                 body({"rev": L.get("rev"), "confirm": True, "plate_clear": True, "printer": U1}))
    s = json.loads(b) if b else {}
    check(st == 409 and s.get("code") == "dispatch_off", "Start is switched off (%s %s)" % (st, s.get("code")))
finally:
    stop_hub(proc, hj)

print("W6 restart: Sending -> Unknown")
with open(os.path.join(WL, "worklist.json"), encoding="utf-8") as f:
    doc = json.load(f)
for j in doc["jobs"]:
    if j["id"] == id2:
        j["state"] = "sending"
        j["attempt"] = {"id": "gate-attempt", "printer": U1, "started_at": int(time.time())}
with open(os.path.join(WL, "worklist.json"), "w", encoding="utf-8") as f:
    json.dump(doc, f)
seed_printers()
proc, hj = start_hub()
try:
    ADM = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
    H = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}
    st, b = http(ADM, headers=H)
    L = json.loads(b) if st == 200 else {}
    states = {j["id"]: j["state"] for j in L.get("jobs", [])}
    check(states.get(id2) == "unknown", "the job found in Sending is Unknown after the restart (%s)" % states)
    check(bool(L.get("notice")), "... with a notice")
    with open(os.path.join(WL, "worklist.json"), encoding="utf-8") as f:
        check(any(j["id"] == id2 and j["state"] == "unknown" for j in json.load(f)["jobs"]), "... written back to the file")

    print("W12 a job in doubt is settled at the PC")
    PUB = "http://127.0.0.1:%d/r/%s" % (hj["port"], TOKEN)
    for verb in ("remove", "requeue"):
        st, b = http(PUB + "/worklist/jobs/%s/%s" % (id2, verb), "POST", {"Content-Type": "application/json"}, body({"rev": L.get("rev")}))
        s = json.loads(b) if b else {}
        check(st == 403 and s.get("code") == "pc_only", "phone %s of an Unknown job is 403 pc_only (%s %s)" % (verb, st, s.get("code")))
    st, b = http(ADM, headers=H)
    check(any(j["id"] == id2 and j["state"] == "unknown" for j in json.loads(b).get("jobs", [])), "... it is still Unknown")
finally:
    stop_hub(proc, hj)

print("W7 garbage is set aside")
with open(os.path.join(WL, "worklist.json"), "w", encoding="utf-8") as f:
    f.write("{ not json")
seed_printers()
proc, hj = start_hub()
try:
    ADM = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
    H = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}
    st, b = http(ADM, headers=H)
    L = json.loads(b) if st == 200 else {}
    check(st == 200 and L.get("jobs") == [] and bool(L.get("notice")), "an unreadable file: empty list with a notice (%s)" % st)
    check(any(n.startswith("worklist.json.broken-") for n in os.listdir(WL)), "... the file was set aside, not lost")
finally:
    stop_hub(proc, hj)

print("W13 a U1 reached through the Snapmaker cloud")


def seed_cloud(answers, card=None):
    now_ms, now_s = int(time.time() * 1000), int(time.time())
    connect = {"id": "connect", "kind": "connect", "name": "Cloud U1", "model": "Snapmaker U1", "via": "cloud", "lan_id": "sm:GATE-CLOUD",
               "online": True, "can_upload": True, "can_print": True}
    if answers:
        connect["cloud"] = {"serial": "GATE-CLOUD", "status_at": now_s, "watched": True, "status": "standby", "print_status": "standby",
                            "task": "", "toolheads": [{"index": 0, "type": "PLA", "color": "#FF0000", "loaded": True, "nozzle": 0.4}]}
    rows = [{"id": "connect", "row": connect, "at": now_ms, "instance": 0}]
    if card is not None:
        rows.append({"id": "sm:GATE-CLOUD", "at": now_ms, "instance": 0,
                     "row": {"id": "sm:GATE-CLOUD", "kind": "snapmaker", "name": "My U1", "model": "Snapmaker U1", "online": card, "watched": card,
                             "status": "standby", "status_at": now_s, "task": "", "ip": "192.0.2.11"}})
    with open(os.path.join(HUB, "printers.json"), "w", encoding="utf-8") as f:
        json.dump({"printers": rows}, f)
    if os.path.isdir(WL):
        shutil.rmtree(WL)


for name, answers, card in (("answers", True, None), ("silent", False, None), ("card silent", True, False), ("card answers", True, True)):
    seed_cloud(answers, card)
    proc, hj = start_hub()
    try:
        ADM = "http://127.0.0.1:%d/hub/worklist" % hj["admin_port"]
        PUB = "http://127.0.0.1:%d/r/%s" % (hj["port"], TOKEN)
        H = {"X-Hub-Secret": hj["secret"], "Content-Type": "application/json"}

        def cpost(url, d, headers=H):
            st, b = http(url, "POST", headers, body(d))
            return st, (json.loads(b) if b else {})

        rev = json.loads(http(ADM, headers=H)[1])["rev"]
        st, a = cpost(ADM + "/jobs", {"rev": rev, "file": GCODE, "job": job({"model": "Snapmaker U1"})})
        jid = a.get("id")
        L = json.loads(http(ADM, headers=H)[1])
        comp = next((j.get("compat") or {} for j in L.get("jobs", []) if j["id"] == jid), {})
        if not answers:
            check(not comp.get("printer") and comp.get("needs_address") is True and "cannot be reached through the Snapmaker cloud" in comp.get("text", ""),
                  "%s: the job says so and asks for the address (%s)" % (name, comp.get("text")))
            continue
        check(st == 200 and comp.get("printer") == "sm:GATE-CLOUD" and not comp.get("needs_address"), "%s: the pool takes the printer by its serial (%s)" % (name, comp))
        check(len(comp.get("candidates", [])) == 1, "%s: one printer, not two" % name)
        go = {"rev": L["rev"], "confirm": True, "plate_clear": True, "printer": "sm:GATE-CLOUD"}
        st, e = cpost(ADM + "/jobs/%s/start" % jid, go)
        want = "needs_slicer" if card else "cloud_route"
        check(st == 409 and e.get("code") == want, "%s: a start whose sheet named no cloud: %s (%s)" % (name, want, e.get("code")))
        if card:
            continue
        st, e = cpost(ADM + "/jobs/%s/start" % jid, dict(go, route="cloud"))
        check(st == 409 and e.get("code") == "needs_slicer", "%s: with it, only the window with that session could send (%s)" % (name, e.get("code")))
        st, e = cpost(PUB + "/worklist/jobs/%s/start" % jid, dict(go, route="cloud"), {"Content-Type": "application/json"})
        check(st == 409 and e.get("code") == "cloud_route", "%s: not from the phone (%s %s)" % (name, st, e.get("code")))
        st, e = cpost(ADM + "/printers/sm%3AGATE-CLOUD/rule", {"rev": L["rev"], "auto_start": True, "acknowledged": True})
        check(st == 409 and e.get("code") == "manual_only", "%s: automatic start stays off (%s)" % (name, e.get("code")))
        L = json.loads(http(ADM, headers=H)[1])
        check([j["state"] for j in L["jobs"]] == ["queued"], "%s: the job still waits" % name)
    finally:
        stop_hub(proc, hj)

print("%d failure(s)" % len(fails))
sys.exit(1 if fails else 0)
