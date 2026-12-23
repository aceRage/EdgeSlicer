"""Snapmaker U1 nozzle gate: a plate sliced for a 0.4 and a 0.6 nozzle, sent and reprinted over
EdgeSlicer's phone API to the emulated U1 (SnapmakerLan::auto_match, nozzle_misfit, gcode_mapping).

The plate has two cubes: filament 1 (red) is put on tool 2 (0.6), filament 2 (white) on tool 1 (0.4),
so the G-code's T0 is the white filament and its T1 the red one. The phone's mapping names the
project's filaments; SET_PRINT_EXTRUDER_MAP must name the G-code's tools.

  N1  white 0.4, red 0.6, yellow 0.4            T0 -> 0, T1 -> 1; the preview has no problem or warning
  N2  red 0.4, white 0.4, blue 0.6              red goes to the 0.6 toolhead, not to the red spool
  N3  every toolhead 0.4                        refused (409) naming toolhead and sizes, also with force=1;
                                                the preview says the same; nothing is sent
  N4  N1 with the two swapped by hand           refused, nothing sent
  N5  the only 0.6 toolhead is empty            refused: load it
  N6  the printer reports no nozzle sizes       the printer preset's sizes (0.4,0.6,0.4,0.4) are used
  N7  a reprint of N1's archived file           mapped by tool as well; refused once the nozzles are 0.4
  N8  the same, the record without the tools    mapped by tool all the same (read from the archived G-code)

The instance is asked directly on its loopback API: no hub is needed (a test copy with the
edgeslicer_no_hub marker works), and nothing asks for the printer list, so no mDNS search runs.

usage: python tests/emulator/test_send_u1_nozzle_gate.py [--exe=...EdgeSlicer.exe] [--work=<scratch dir>]
           [--template=<a data dir with the first-run wizard done>]
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from emu_proc import EmulatorProcess, assert_loopback, free_port  # noqa: E402
from emu_assert import Emulator  # noqa: E402
import gate_common as g  # noqa: E402

opts = {a.split("=")[0]: a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith("--") and "=" in a}
EXE = opts.get("--exe", g.DEFAULT_EXE)
WORK = os.path.abspath(opts.get("--work") or tempfile.mkdtemp(prefix="emu_u1_nozzle_"))
TEMPLATE = opts.get("--template") or g.DEFAULT_TEMPLATE
PRINTER_ID = "gate-u1"
SERIAL = "EMU-U1-GATEU1"  # what the emulator reports for id gate-u1
SM = "sm:" + SERIAL
MODEL, VENDOR = "Snapmaker U1", "Snapmaker"
PRESET = "Snapmaker U1 (0.4 nozzle)"
PROCESS = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)"
FILAMENT = "Generic PLA @U1 0.4 nozzle"
RED, WHITE, YELLOW, BLUE = "#D93A2B", "#F5F5F5", "#F5F04A", "#2040C0"
HOST = assert_loopback("127.0.0.%d" % (200 + os.getpid() % 40))
PORT = free_port(HOST)
DD = os.path.join(WORK, "dd")
FIXTURE = os.path.join(WORK, "u1_nozzles.3mf")
L = g.Ledger("U1 nozzle gate")


def slot(color, nozzle, loaded=True):
    return {"type": "PLA", "sub": "Basic", "vendor": "Snapmaker", "color": color, "loaded": loaded, "nozzle": nozzle}


FITTING = [slot(WHITE, 0.4), slot(RED, 0.6), slot(YELLOW, 0.4), slot("#000000", 0.4, False)]


def with_tools(src, dst):
    """The project with filament 1 on tool 2, filament 2 on tool 1 and tool 2 at 0.6 mm."""
    with zipfile.ZipFile(src) as zin, zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as zout:
        for item in zin.infolist():
            data = zin.read(item.filename)
            if item.filename == "Metadata/project_settings.config":
                j = json.loads(data)
                j["filament_nozzle_assignment"] = ["2", "1"]
                j["nozzle_diameter_override"] = ["0.4", "0.6", "0.4", "0.4"]
                data = json.dumps(j, indent=4).encode()
            zout.writestr(item, data)


class DirectInstance(g.Instance):
    """The instance on its own loopback API (<datadir>/hub/instances/<pid>.json), without a hub."""

    def start(self, timeout=600):
        env = dict(os.environ)
        env.update({"SNORCA_PHONE_ACCESS": g.TOKEN, "SNORCA_NEW_INSTANCE": "1", "SNORCA_HIDDEN": "1", "EDGESLICER_NO_HUB": "1"})
        for k in ("SNORCA_SEND_DRYRUN", "SNORCA_SDCP_PORT"):
            env.pop(k, None)
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
        self.proc = subprocess.Popen([self.exe, "--datadir", self.dd, self.fixture], env=env, creationflags=flags, close_fds=True)
        self.pid = self.proc.pid
        print("instance pid %d, data dir %s" % (self.pid, self.dd), flush=True)
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.proc.poll() is not None:
                raise SystemExit("the instance exited (%s)" % self.proc.returncode)
            try:
                f = json.load(open(os.path.join(self.dd, "hub", "instances", "%d.json" % self.pid), encoding="utf-8"))
                api = "http://127.0.0.1:%d/api" % f["port"]
                st, info = g.http(api + "/info", timeout=5)
                if st == 200 and info.get("title"):
                    self.api = api
                    print("ready: port %d, '%s' (%.0f s)" % (f["port"], info["title"], time.time() - t0), flush=True)
                    return
            except (OSError, ValueError, KeyError):
                pass
            time.sleep(2)
        raise SystemExit("the instance did not come up in %d s" % timeout)

    def preview(self, **extra):
        return self.call("/plates/0/send/preview", "POST", urllib.parse.urlencode(dict({"printer": SM, "mode": "print"}, **extra)), timeout=120)

    def reprint(self, record, **extra):
        form = dict({"printer": SM, "mode": "print", "confirm": "1"}, **extra)
        st, r = self.call("/archive/%s/send" % record, "POST", urllib.parse.urlencode(form), timeout=120)
        if st != 200 or "job" not in r:
            return {"state": "refused", "error": r.get("error", "HTTP %d" % st), "http": st}
        return self.wait_job(r["job"])


def setup(emu, slots):
    mark = emu.reset(PRINTER_ID, {"state": "standby", "slots": json.loads(json.dumps(slots))})
    time.sleep(5)  # the instance keeps a U1's reading for 4 s (Presence::PROBE_TTL_MS)
    return emu.mark() if mark is None else mark


def nothing_sent(emu, mark):
    for kind in ("upload", "extruder_map", "used_extruders", "preferences", "script", "start"):
        g.expect_none(L, emu, PRINTER_ID, "no %s" % kind, kind, mark)


def mapped(emu, mark, j, t0, t1):
    L.check(j.get("state") == "done", "the send job is done (%s %s)" % (j.get("state"), j.get("error", "")))
    g.expect(L, emu, PRINTER_ID, "the G-code's T0 (white, 0.4) -> toolhead %d" % (t0 + 1), "extruder_map", mark, config=0, map=t0)
    g.expect(L, emu, PRINTER_ID, "the G-code's T1 (red, 0.6) -> toolhead %d" % (t1 + 1), "extruder_map", mark, config=1, map=t1)


def refused(j, *words):
    said = j.get("error") or ""
    L.check(j.get("state") == "refused" and j.get("http") == 409 and all(w in said for w in words),
            "refused: %s (HTTP %s)" % (said or j.get("state"), j.get("http")))


def run_matrix(inst, emu):
    L.row("N1", "each filament's colour is on a fitting nozzle")
    mark = setup(emu, FITTING)
    st, sheet = inst.preview()
    L.check(st == 200 and sheet.get("can_send") and not sheet.get("problems") and not sheet.get("warnings"),
            "the preview can send, with nothing to say (%s %s %s)" % (st, sheet.get("problems"), sheet.get("warnings")))
    L.check(sheet.get("mapping") == "0:1,1:0", "the sheet's mapping is by project filament (%s)" % sheet.get("mapping"))
    L.check([f.get("nozzle") for f in sheet.get("filaments", [])] == [0.6, 0.4], "the sheet names the sliced nozzles")
    j = inst.send(SM, dry_run="1")
    r = j.get("result") or {}
    print("  note dry run mapping %s script %s" % (r.get("mapping"), json.dumps(r.get("mapping_script"))))
    nothing_sent(emu, mark)
    j = inst.send(SM)
    mapped(emu, mark, j, 0, 1)
    record = (j.get("result") or {}).get("archived")

    L.row("N2", "the red spool is on a 0.4 toolhead, the 0.6 one holds blue")
    mark = setup(emu, [slot(RED, 0.4), slot(WHITE, 0.4), slot(BLUE, 0.6), slot("#000000", 0.4, False)])
    mapped(emu, mark, inst.send(SM), 1, 2)

    L.row("N3", "no 0.6 nozzle on the printer")
    mark = setup(emu, [slot(WHITE, 0.4), slot(RED, 0.4), slot(YELLOW, 0.4), slot(BLUE, 0.4)])
    words = ("filament 1", "toolhead", "0.6 mm", "0.4 mm")
    refused(inst.send(SM), *words)
    refused(inst.send(SM, force="1"), *words)
    st, sheet = inst.preview(force="1")
    said = [p.get("text", "") for p in sheet.get("problems", [])]
    L.check(st == 200 and sheet.get("can_send") is False and len(said) == 1 and all(w in said[0] for w in words), "the preview says so: %s" % said)
    nothing_sent(emu, mark)

    L.row("N4", "a wrong toolhead picked by hand")
    mark = setup(emu, FITTING)
    refused(inst.send(SM, mapping="0:0,1:1"), "filament 1", "toolhead 1", "0.6 mm", "0.4 mm")
    nothing_sent(emu, mark)

    L.row("N5", "the only 0.6 toolhead is empty")
    mark = setup(emu, [slot(WHITE, 0.4), slot(RED, 0.4), slot(YELLOW, 0.4), slot("#000000", 0.6, False)])
    refused(inst.send(SM), "toolhead 4 is empty")
    nothing_sent(emu, mark)

    L.row("N6", "a printer that does not report its nozzles")
    mark = setup(emu, [slot(RED, 0), slot(BLUE, 0), slot(WHITE, 0), slot("#000000", 0, False)])
    mapped(emu, mark, inst.send(SM), 2, 1)
    setup(emu, [slot(RED, 0), slot(BLUE, 0), slot(WHITE, 0), slot("#000000", 0, False)])
    refused(inst.send(SM, mapping="0:0,1:2"), "toolhead 1", "by the printer preset")

    L.row("N7", "a reprint of the archived file")
    L.check(bool(record), "N1's file was archived (%s)" % record)
    side = json.load(open(os.path.join(DD, "gcode_archive", "%s.json" % record), encoding="utf-8"))
    L.check(side.get("nozzle_diameters") == [0.4, 0.6, 0.4, 0.4], "the record has the project's nozzle sizes (%s)" % side.get("nozzle_diameters"))
    mark = setup(emu, FITTING)
    mapped(emu, mark, inst.reprint(record), 0, 1)
    mark = setup(emu, [slot(WHITE, 0.4), slot(RED, 0.4), slot(YELLOW, 0.4), slot(BLUE, 0.4)])
    refused(inst.reprint(record), "filament 1", "toolhead 2", "0.6 mm", "0.4 mm")
    nothing_sent(emu, mark)

    L.row("N8", "a reprint of a record made before it named the tools")
    for f in side["filaments"]:
        f.pop("tool", None)
    with open(os.path.join(DD, "gcode_archive", "%s.json" % record), "w", encoding="utf-8") as out:
        json.dump(side, out, indent=2)
    mark = setup(emu, FITTING)
    mapped(emu, mark, inst.reprint(record), 0, 1)


def main():
    os.makedirs(WORK, exist_ok=True)
    if not os.path.isfile(EXE):
        raise SystemExit("no EdgeSlicer.exe at %s" % EXE)
    print("gate work dir %s\nexe %s\nemulated U1 at %s:%d (loopback)" % (WORK, EXE, HOST, PORT), flush=True)
    raw = os.path.join(WORK, "u1_plain.3mf")
    g.make_fixture(EXE, WORK, raw, PRESET, PROCESS, [FILAMENT, FILAMENT], [RED, WHITE])
    with_tools(raw, FIXTURE)
    lan = {"devices": [{"id": SERIAL, "name": "EMU gate U1", "model": MODEL, "ip": HOST, "port": PORT, "added_by": "manual"}]}
    opened = g.make_datadir(TEMPLATE, DD, FIXTURE, MODEL, VENDOR, snapmaker_lan=lan)
    # The printer networks' plug-ins look for printers on their own; this gate needs none of them.
    for name in ("plugins", "FlashNetwork"):
        shutil.rmtree(os.path.join(DD, name), ignore_errors=True)
    conf = os.path.join(DD, "EdgeSlicer.conf")
    j = json.load(open(conf, encoding="utf-8"))
    j["app"].update({"ultra_gcode_archive": True, "ultra_gcode_archive_dir": ""})
    json.dump(j, open(conf, "w", encoding="utf-8", newline="\n"), indent=4)
    printer = {"id": PRINTER_ID, "personality": "u1", "name": "EMU gate U1", "bind": HOST, "port": PORT, "state": "standby", "slots": FITTING}
    emu_p = EmulatorProcess(os.path.join(WORK, "emuhome"), [printer])
    inst = DirectInstance(EXE, DD, FIXTURE)
    try:
        emu_p.start()
        emu = Emulator(emu_p.control)
        inst.start()
        L.row("setup", "open and slice")
        inst.open_and_slice(L, opened, PRESET)
        if not L.fails:
            run_matrix(inst, emu)
    finally:
        inst.stop()
        emu_p.stop()
        print("(work dir with the instance, emulator and CLI logs: %s)" % WORK)
    return L.summary()


if __name__ == "__main__":
    sys.exit(main())
