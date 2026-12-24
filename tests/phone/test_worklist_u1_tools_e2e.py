"""Work List end to end on an emulated Snapmaker U1: moved filaments and mixed nozzle sizes.

The plate is the one of tests/emulator/test_send_u1_nozzle_gate.py: filament 1 (red) is put on tool 2
(0.6 mm), filament 2 (white) on tool 1 (0.4 mm), so the G-code's T0 is the white filament and its T1 the
red one. A job names the project's filaments; SET_PRINT_EXTRUDER_MAP must name the G-code's tools, and a
filament may only print from a toolhead with the nozzle it was sliced for - by hand and by itself.

  W1  the plate is queued for the printer the slicer has selected, and carries tool, nozzle and flow type
  W2  a person's Start, automatic mapping, the colours on other positions than the tools
  W3  a person's Start with the sheet's mapping: as picked; a toolhead with another nozzle is not sent to
  W4  no toolhead with the size: the list says so, Start is refused, nothing is sent
  W5  one toolhead chosen when it was queued: kept, the other filament matched
  W6  the G-code added as a file (its header is by tool), and a job queued before jobs named the tools
  W7  automatic start: by tool, in both orders of the toolheads
  W8  automatic start is held: wrong nozzle, nozzles the printer does not report, a High Flow slice on a
      Standard nozzle
  W9  no selected printer: the pool "Any Snapmaker U1", which starts by itself all the same

A hub and a hidden instance run on a scratch data dir (an install without the edgeslicer_no_hub marker);
the printer is tools/printer_emulator on 127.0.0.x. EDGESLICER_NO_DISCOVERY keeps the instance from looking
for other printers. Nothing here contacts a real printer.

usage: python tests/phone/test_worklist_u1_tools_e2e.py --exe=<install>/EdgeSlicer.exe [--work=<scratch dir>]
           [--template=<a data dir with the first-run wizard done>]
"""
import json
import os
import shutil
import sys
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tests", "emulator"))
sys.path.insert(0, HERE)
import test_send_u1_nozzle_gate as u1  # noqa: E402  (the plate, the emulated printer, slot())
import test_worklist_auto_e2e as wl    # noqa: E402  (the hub's list on its control plane)
from emu_assert import Emulator        # noqa: E402
from emu_proc import EmulatorProcess   # noqa: E402
import gate_common as g                # noqa: E402

SM, PID, WORK, DD = u1.SM, u1.PRINTER_ID, u1.WORK, u1.DD
SM_ENC = urllib.parse.quote(SM, safe="")
wl.U1, wl.U1_ENC = SM, SM_ENC
RED, WHITE, YELLOW, BLUE, slot = u1.RED, u1.WHITE, u1.YELLOW, u1.BLUE, u1.slot
L = u1.L = wl.L = g.Ledger("Work List: U1 tools and nozzles E2E")
EMPTY = slot("#000000", 0.4, False)
FITTING = [slot(WHITE, 0.4), slot(RED, 0.6), slot(YELLOW, 0.4), EMPTY]
MOVED = [slot(RED, 0.6), slot(YELLOW, 0.4), slot(WHITE, 0.4), EMPTY]
ALL_04 = [slot(WHITE, 0.4), slot(RED, 0.4), slot(YELLOW, 0.4), slot(BLUE, 0.4)]


class Bench:
    def __init__(self, inst, emu):
        self.inst, self.emu = inst, emu
        self.hub = wl.Hub(inst.hub)

    def toolheads(self, slots, **patch):
        """New toolheads on an idle printer; returns the emulator's log mark once the hub has read them."""
        mark = self.emu.reset(PID, dict({"state": "standby", "slots": json.loads(json.dumps(slots))}, **patch))
        mark = self.emu.mark() if mark is None else mark
        t0 = time.time()
        while time.time() - t0 < 40:  # the instance keeps a reading 4 s, the hub polls while the list is read
            self.hub.list()
            time.sleep(4)
        return mark

    def add(self, printer=SM, start="manual"):
        t0 = time.time()
        while True:  # the printer's row appears after the hub's first poll of it
            st, a = self.inst.worklist(printer=printer, notify="0")
            if st == 200 or "not known to this hub" not in str(a.get("error")) or time.time() - t0 > 60:
                break
            time.sleep(5)
        L.check(st == 200 and a.get("id"), "queued: %s (%s)" % (a.get("message") or a.get("error"), st))
        if start == "auto":
            self.set_auto(a.get("id"))
        return a.get("id"), a

    def add_file(self, path, title, filaments, start="manual", **job):
        body = {"rev": self.hub.rev(), "file": path, "job": dict({
            "title": title, "sliced_for": {"printer_model": u1.MODEL, "nozzles": [0.4, 0.6, 0.4, 0.4]},
            "target": {"printer": SM}, "start": start, "filaments": filaments}, **job)}
        st, a = self.hub.post("/jobs", body)
        L.check(st == 200, "'%s' is added (%s %s)" % (title, st, a.get("error", "")))
        return a.get("id", "")

    def set_auto(self, jid):
        st, r = self.hub.post("/jobs/%s" % jid, {"rev": self.hub.rev(), "start": "auto"})
        L.check(st == 200, "the job starts by itself (%s %s)" % (st, r.get("error", "")))

    def start(self, jid, **extra):
        return self.hub.post("/jobs/%s/start" % jid, dict({"rev": self.hub.rev(), "confirm": True, "plate_clear": True}, **extra))

    def printing(self, jid, timeout=150):
        j = self.hub.wait_job(jid, lambda j: j.get("state") in ("printing", "failed", "unknown", "cancelled"), timeout) or {}
        L.check(j.get("state") == "printing", "the job is Printing (%s %s)" % (j.get("state"), (j.get("attempt") or {}).get("error", "")))
        return j

    def mapped(self, mark, t0, t1):
        g.expect(L, self.emu, PID, "the G-code's T0 (white, 0.4) -> toolhead %d" % (t0 + 1), "extruder_map", mark, config=0, map=t0)
        g.expect(L, self.emu, PID, "the G-code's T1 (red, 0.6) -> toolhead %d" % (t1 + 1), "extruder_map", mark, config=1, map=t1)
        used = g.expect(L, self.emu, PID, "the used toolheads are named", "used_extruders", mark)
        print("  note used_extruders %s" % json.dumps((used or {}).get("payload") or used)[:200])

    def finish(self, jid):
        """The printer prints it, completes it; the job is Done."""
        t0 = time.time()
        while time.time() - t0 < 60:  # the hub follows it: seen printing
            if ((self.hub.job(jid) or {}).get("attempt") or {}).get("seen_printing"):
                break
            time.sleep(3)
        self.emu.set_state(PID, "complete")
        L.check(wl.wait_history(self.hub, jid, 120), "the job is Done")

    def nothing(self, mark):
        u1.nothing_sent(self.emu, mark)


def rows(b):
    hub, emu = b.hub, b.emu
    L.row("W1", "queued for the selected printer, by tool")
    b.toolheads(FITTING)
    jid, a = b.add("selected")
    L.check(a.get("target") == "EMU gate U1" and "(EMU gate U1)" in a.get("message", ""), "the answer names the printer (%s)" % a.get("message"))
    job = hub.job(jid) or {}
    L.check((job.get("target") or {}).get("printer") == SM, "the job is for the U1's LAN card (%s)" % job.get("target"))
    fil = {f["index"]: f for f in job.get("filaments") or []}
    L.check([(fil.get(i) or {}).get("tool") for i in (0, 1)] == [1, 0], "red is on the G-code's tool 2, white on tool 1 (%s)" % list(fil.values()))
    L.check([(fil.get(i) or {}).get("nozzle") for i in (0, 1)] == [0.6, 0.4], "... sliced for 0.6 and 0.4 mm")
    L.check([(fil.get(i) or {}).get("flow") for i in (0, 1)] == ["standard", "standard"], "... at Standard flow")
    L.check((job.get("compat") or {}).get("state") == "ok", "the list says it fits (%s)" % (job.get("compat") or {}).get("text"))

    L.row("W2", "Start by hand, the colours on other positions")
    mark = b.toolheads(MOVED)
    c = (hub.job(jid) or {}).get("compat") or {}
    L.check(c.get("state") == "ok" and [n.get("slot") for n in c.get("needs", [])] == ["T1", "T3"], "it still fits: red on T1, white on T3 (%s)" % c.get("needs"))
    st, r = b.start(jid)
    L.check(st == 200, "Start is taken (%s %s)" % (st, r.get("error", "")))
    j = b.printing(jid)
    b.mapped(mark, 2, 0)
    rec = (j.get("attempt") or {}).get("archive_id")
    b.finish(jid)
    side = {}
    try:
        side = json.load(open(os.path.join(DD, "gcode_archive", "%s.json" % rec), encoding="utf-8"))
    except (OSError, ValueError):
        pass
    L.check([f.get("tool") for f in side.get("filaments", [])] == [1, 0] and side.get("mapping") == "0:0,1:2",
            "its archive record names the tools and the mapping (%s %s)" % (side.get("filaments"), side.get("mapping")))
    mark = b.toolheads(MOVED)
    u1.mapped(emu, mark, b.inst.reprint(rec), 2, 0)  # a reprint replays that mapping, by tool too

    L.row("W3", "the sheet's own mapping")
    mark = b.toolheads([slot(WHITE, 0.4), slot(RED, 0.4), slot(WHITE, 0.4), slot(RED, 0.6)])
    jid, _ = b.add()
    st, r = b.start(jid, mapping="0:1,1:2")  # red onto a 0.4 toolhead
    j = hub.wait_job(jid, lambda j: j.get("state") in ("failed", "printing", "unknown"), 90) or {}
    err = (j.get("attempt") or {}).get("error", "") or r.get("error", "")
    L.check(j.get("state") != "printing" and "0.6 mm" in err and "toolhead 2" in err, "a toolhead with another nozzle is refused in words (%s: %s)" % (j.get("state"), err))
    b.nothing(mark)
    if j.get("state") == "failed":
        hub.post("/jobs/%s/requeue" % jid, {"rev": hub.rev()})
    hub.post("/printers/%s/resume" % SM_ENC, {"rev": hub.rev()})
    st, r = b.start(jid, mapping="0:3,1:2")
    L.check(st == 200, "Start with fitting toolheads is taken (%s %s)" % (st, r.get("error", "")))
    b.printing(jid)
    b.mapped(mark, 2, 3)
    b.finish(jid)

    L.row("W4", "no toolhead with a 0.6 mm nozzle")
    mark = b.toolheads(ALL_04)
    jid, _ = b.add()
    c = (hub.job(jid) or {}).get("compat") or {}
    L.check(c.get("block") == "nozzle_mismatch" and "0.6 mm" in c.get("text", "") and "filament 1" in c.get("text", ""), "the list says why (%s)" % c.get("text"))
    st, r = b.start(jid)
    L.check(st == 409 and r.get("code") == "nozzle_mismatch", "Start is refused (%s %s)" % (st, r.get("error")))
    time.sleep(5)
    b.nothing(mark)
    st, info = hub.get("/jobs/%s/payload" % jid)
    gcode = os.path.join(WORK, "swapped.gcode")
    shutil.copy2(info["path"], gcode)
    hub.post("/jobs/%s/remove" % jid, {"rev": hub.rev()})

    L.row("W5", "one toolhead chosen when it was queued")
    red = {"index": 0, "type": "PLA", "colour": RED, "grams": 3.0, "tool": 1, "nozzle": 0.6, "flow": "standard"}
    white = {"index": 1, "type": "PLA", "colour": WHITE, "grams": 3.0, "tool": 0, "nozzle": 0.4, "flow": "standard"}
    mark = b.toolheads([slot(WHITE, 0.4), slot(RED, 0.6), slot(WHITE, 0.4), EMPTY])
    jid = b.add_file(gcode, "Chosen", [red, white], mapping={"kind": "slots", "wire": "1:2"})
    st, r = b.start(jid)
    L.check(st == 200, "Start is taken (%s %s)" % (st, r.get("error", "")))
    b.printing(jid)
    b.mapped(mark, 2, 1)
    b.finish(jid)

    L.row("W6", "a file by tool, and a job that does not name the tools")
    mark = b.toolheads(MOVED)
    by_tool = [{"index": 0, "type": "PLA", "colour": WHITE, "grams": 3.0, "nozzle": 0.4, "flow": "standard"},
               {"index": 1, "type": "PLA", "colour": RED, "grams": 3.0, "nozzle": 0.6, "flow": "standard"},
               {"index": 2, "type": "PLA", "colour": BLUE, "grams": 0.0, "nozzle": 0.4, "flow": "standard"}]
    jid = b.add_file(gcode, "By tool, one unused", by_tool)
    st, r = b.start(jid)
    L.check(st == 200, "Start is taken (%s %s)" % (st, r.get("error", "")))
    b.printing(jid)
    b.mapped(mark, 2, 0)
    b.finish(jid)
    mark = b.toolheads(MOVED)
    old = [{k: v for k, v in f.items() if k not in ("tool", "nozzle", "flow")} for f in (red, white)]
    jid = b.add_file(gcode, "Queued before", old)
    L.check(((hub.job(jid) or {}).get("compat") or {}).get("nozzle") == "not_checked", "its nozzles are not checked")
    st, r = b.start(jid)
    L.check(st == 200, "Start by hand is taken (%s %s)" % (st, r.get("error", "")))
    b.printing(jid)
    b.mapped(mark, 2, 0)
    b.finish(jid)

    L.row("W7", "automatic start, by tool")
    st, r = hub.post("/printers/%s/rule" % SM_ENC, {"rev": hub.rev(), "auto_start": True, "acknowledged": True})
    L.check(st == 200, "the printer's switch is on (%s %s)" % (st, r.get("code", "")))
    st, r = hub.post("/pause", {"paused": False})
    L.check(st == 200, "the list runs")
    for heads, t0, t1 in ((MOVED, 2, 0), (FITTING, 0, 1)):
        mark = b.toolheads(heads)
        jid, _ = b.add(start="auto")
        time.sleep(15)
        b.nothing(mark)  # not before the plate is confirmed
        hub.plate_clear()
        j = b.printing(jid)
        L.check((j.get("attempt") or {}).get("trigger") == "auto", "... started by itself")
        b.mapped(mark, t0, t1)
        b.finish(jid)

    L.row("W8", "automatic start is held when a nozzle does not fit or is not known")
    mark = b.toolheads(ALL_04)
    jid, _ = b.add(start="auto")
    hub.plate_clear()
    w = hub.wait_reason(jid, "nozzle_mismatch", 60)
    L.check(w.get("reason") == "nozzle_mismatch", "all 0.4: held (%s)" % w)
    hub.hold_still(jid, 20)
    b.nothing(mark)
    mark = b.toolheads([slot(WHITE, 0), slot(RED, 0), slot(YELLOW, 0), EMPTY])
    hub.plate_clear()
    w = hub.wait_reason(jid, "nozzle_not_checked", 60)
    L.check(w.get("reason") == "nozzle_not_checked", "the printer reports no sizes: held (%s)" % w)
    # The notice is an event as always; SNORCA_NO_TRAY_NOTICES (gate_common) only keeps it off the desktop.
    st, ev = g.http("http://127.0.0.1:%d/r/%s/events?since=0" % (b.inst.hub["port"], g.TOKEN))
    told = [e.get("text", "") for e in (ev.get("events") or []) if "could not be checked" in e.get("text", "")]
    L.check(st == 200 and len(told) == 1, "... and told once, as a stored event (%s %s)" % (st, told))
    hub.hold_still(jid, 20)
    b.nothing(mark)
    hub.post("/jobs/%s/remove" % jid, {"rev": hub.rev()})
    mark = b.toolheads(FITTING)
    jid = b.add_file(gcode, "High Flow", [dict(red, flow="high_flow"), white], start="auto")
    hub.plate_clear()
    w = hub.wait_reason(jid, "nozzle_mismatch", 60)
    L.check(w.get("reason") == "nozzle_mismatch", "a High Flow slice, Standard nozzles: held (%s)" % w)
    hub.hold_still(jid, 20)
    b.nothing(mark)
    hub.post("/jobs/%s/remove" % jid, {"rev": hub.rev()})

    L.row("W9", "no selected printer: the pool")
    with open(os.path.join(DD, "hub", "print_host_devices.json"), "w", encoding="utf-8") as f:
        json.dump({"version": 1, "models": {}}, f)
    mark = b.toolheads(MOVED)
    jid, a = b.add("selected")
    job = hub.job(jid) or {}
    L.check(a.get("target") == "Any Snapmaker U1" and (job.get("target") or {}).get("model") == "Snapmaker U1", "queued for %s" % a.get("target"))
    b.set_auto(jid)
    hub.plate_clear()
    b.printing(jid)
    b.mapped(mark, 2, 0)
    b.finish(jid)


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(u1.EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % u1.EXE)
    if os.path.exists(os.path.join(os.path.dirname(u1.EXE), "edgeslicer_no_hub")):
        raise SystemExit("this install has the edgeslicer_no_hub marker: it cannot own a Work List (build it with --hub-test)")
    print("gate work dir %s\nexe %s\nemulated U1 at %s:%d (loopback)" % (WORK, u1.EXE, u1.HOST, u1.PORT), flush=True)
    raw = os.path.join(WORK, "u1_plain.3mf")
    g.make_fixture(u1.EXE, WORK, raw, u1.PRESET, u1.PROCESS, [u1.FILAMENT, u1.FILAMENT], [RED, WHITE])
    u1.with_tools(raw, u1.FIXTURE)
    lan = {"devices": [{"id": u1.SERIAL, "name": "EMU gate U1", "model": u1.MODEL, "ip": u1.HOST, "port": u1.PORT, "added_by": "manual"}]}
    # The slicer's selected U1: not connected on the Device tab (the emulator cannot hold that connection),
    # but saved by its address, which is the same printer as its LAN card.
    dev = {"version": 1, "models": {u1.MODEL: {"devices": [
        {"id": "gate-dev", "alias": "", "address": "%s:%d" % (u1.HOST, u1.PORT), "host_type": "moonraker", "printer_model": u1.MODEL}]}}}
    opened = g.make_datadir(u1.TEMPLATE, DD, u1.FIXTURE, u1.MODEL, u1.VENDOR, print_host_devices=dev, snapmaker_lan=lan)
    for name in ("plugins", "FlashNetwork"):  # no other vendor's printer search either
        shutil.rmtree(os.path.join(DD, name), ignore_errors=True)
    conf = os.path.join(DD, "EdgeSlicer.conf")
    j = json.load(open(conf, encoding="utf-8"))
    j["app"].update({"ultra_gcode_archive": True, "ultra_gcode_archive_dir": "", "developer_mode": "true"})
    json.dump(j, open(conf, "w", encoding="utf-8", newline="\n"), indent=4)
    printer = {"id": PID, "personality": "u1", "name": "EMU gate U1", "bind": u1.HOST, "port": u1.PORT, "state": "standby", "slots": FITTING}
    emu_p = EmulatorProcess(os.path.join(WORK, "emuhome"), [printer])

    class Inst(g.Instance):
        reprint = u1.DirectInstance.reprint

        def worklist(self, **form):
            """POST /api/plates/0/worklist on the instance's own loopback port: the hub does not proxy it (PC only)."""
            f = json.load(open(os.path.join(self.dd, "hub", "instances", "%d.json" % self.pid), encoding="utf-8"))
            return g.http("http://127.0.0.1:%d/api/plates/0/worklist" % f["port"], "POST", urllib.parse.urlencode(form), timeout=320)

    inst = Inst(u1.EXE, DD, u1.FIXTURE)
    try:
        emu_p.start()
        emu = Emulator(emu_p.control)
        inst.start()
        L.row("setup", "open and slice")
        st, a = inst.worklist(printer="selected", notify="0")
        L.check(st == 409 and "not sliced" in a.get("error", ""), "an unsliced plate is not queued, and said in one line (%s %s)" % (st, a.get("error")))
        inst.open_and_slice(L, opened, u1.PRESET)
        if not L.fails:
            rows(Bench(inst, emu))
    finally:
        inst.stop()
        emu_p.stop()
        print("(work dir with the instance, emulator and CLI logs: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
