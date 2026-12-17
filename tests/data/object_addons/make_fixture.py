#!/usr/bin/env python3
"""Build object_addons.3mf: four objects on one plate, support anchors and brim fins set per object.

    python -I tests/data/object_addons/make_fixture.py --exe <EdgeSlicer.exe> --datadir <isolated dd>

The G-code gate case for per-object support anchors and brim fins (owner 2026-12-12). The print
preset leaves supports, anchors and brim fins off; the objects carry their own values:

    cone_anchored   an inverted shallow cone resting on its tip: normal supports on, anchors Auto, count 2
    cone_plain      the same cone: normal supports on, anchors left at the print preset's Off
    box_fins        a 20 x 20 x 3 mm box: brim fins Auto, radius 9, count 2
    box_plain       the same box: nothing of its own

As make_group_fixture.py does, the slicer writes the project (ids, presets) with --export-3mf; this
script injects the object metadata into Metadata/model_settings.config and asks the slicer to load
and save the result once more, to prove the values are read back.
"""
import argparse
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TARGET = os.path.join(HERE, "object_addons.3mf")

PRINTER = "Snapmaker U1 (0.4 nozzle)"
PROCESS = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)"
FILAMENTS = "Generic PLA @U1 0.4 nozzle"

OBJECT_METADATA = {
    "cone_anchored": [("enable_support", "1"), ("support_type", "normal(auto)"), ("support_anchors", "auto"),
                      ("support_anchor_count", "2")],
    "cone_plain":    [("enable_support", "1"), ("support_type", "normal(auto)")],
    "box_fins":      [("brim_fins", "auto"), ("brim_fin_radius", "9"), ("brim_fin_count", "2")],
    "box_plain":     [],
}

# Where each object stands on the U1's 270 x 270 mm plate (its centre, mm): well apart, so the fins and the support
# of one never reach another.
PLACES = {
    "cone_anchored": (70., 70.),
    "cone_plain":    (200., 70.),
    "box_fins":      (70., 200.),
    "box_plain":     (200., 200.),
}

CONTENT_TYPES = """<?xml version="1.0" encoding="UTF-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
 <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
 <Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>
</Types>
"""

RELS = """<?xml version="1.0" encoding="UTF-8"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
 <Relationship Target="/3D/3dmodel.model" Id="rel-1" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>
</Relationships>
"""


def box(x0, y0, dx, dy, dz):
    v = [(x0, y0, 0), (x0 + dx, y0, 0), (x0 + dx, y0 + dy, 0), (x0, y0 + dy, 0),
         (x0, y0, dz), (x0 + dx, y0, dz), (x0 + dx, y0 + dy, dz), (x0, y0 + dy, dz)]
    t = [(0, 2, 1), (0, 3, 2), (4, 5, 6), (4, 6, 7), (0, 1, 5), (0, 5, 4),
         (1, 2, 6), (1, 6, 5), (2, 3, 7), (2, 7, 6), (3, 0, 4), (3, 4, 7)]
    return v, t


def inverted_cone(cx, cy, radius, height, n=48):
    """A cone standing on its tip at (cx, cy, 0), its flat top at `height`: 8.5 degrees from flat for 20 / 3."""
    v = [(cx, cy, 0.), (cx, cy, height)]
    for k in range(n):
        a = 2. * math.pi * k / n
        v.append((cx + radius * math.cos(a), cy + radius * math.sin(a), height))
    t = []
    for k in range(n):
        a, b = 2 + k, 2 + (k + 1) % n
        t.append((0, b, a))   # underside, facing down and out
        t.append((1, a, b))   # top, facing up
    return v, t


def mesh_xml(vertices, triangles):
    out = ["   <mesh>", "    <vertices>"]
    out += ['     <vertex x="%.6f" y="%.6f" z="%.6f"/>' % p for p in vertices]
    out += ["    </vertices>", "    <triangles>"]
    out += ['     <triangle v1="%d" v2="%d" v3="%d"/>' % f for f in triangles]
    out += ["    </triangles>", "   </mesh>"]
    return "\n".join(out)


def write_source(path):
    objects = [
        ("cone_anchored", inverted_cone(60., 70., 20., 3.)),
        ("cone_plain",    inverted_cone(170., 70., 20., 3.)),
        ("box_fins",      box(50., 170., 20., 20., 3.)),
        ("box_plain",     box(160., 170., 20., 20., 3.)),
    ]
    res, build = [], []
    for i, (name, (v, t)) in enumerate(objects, start=1):
        res.append('  <object id="%d" name="%s" type="model">\n%s\n  </object>' % (i, name, mesh_xml(v, t)))
        build.append('  <item objectid="%d"/>' % i)
    model = ('<?xml version="1.0" encoding="UTF-8"?>\n'
             '<model unit="millimeter" xml:lang="en-US" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">\n'
             ' <resources>\n' + "\n".join(res) + '\n </resources>\n <build>\n' + "\n".join(build) + '\n </build>\n</model>\n')
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in (("[Content_Types].xml", CONTENT_TYPES), ("_rels/.rels", RELS), ("3D/3dmodel.model", model)):
            info = zipfile.ZipInfo(name, date_time=(2026, 12, 12, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o600 << 16
            z.writestr(info, data)


def export_3mf(exe, datadir, src, dst):
    cmd = [exe, "--datadir", datadir, "--allow-newer-file", "--no-thumbnails", "--export-3mf", dst,
           "--printer-preset", PRINTER, "--process-preset", PROCESS, "--filament-presets", FILAMENTS, src]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0 or not os.path.exists(dst):
        sys.exit("--export-3mf failed (%d):\n%s" % (proc.returncode, proc.stderr.decode("utf-8", "replace")[-2000:]))


def inject(src, dst):
    zin = zipfile.ZipFile(src)
    settings = zin.read("Metadata/model_settings.config").decode("utf-8")
    out, pos, seen, ids = [], 0, set(), {}
    while True:
        at = settings.find("<object id=", pos)
        if at < 0:
            break
        line_end = settings.index("\n", at) + 1
        name_at = settings.find('<metadata key="name" value="', line_end)
        name = settings[name_at + len('<metadata key="name" value="'):settings.index('"', name_at + len('<metadata key="name" value="'))]
        out.append(settings[pos:line_end])
        for key, value in OBJECT_METADATA.get(name, []):
            out.append('    <metadata key="%s" value="%s"/>\n' % (key, value))
        ids[re.match(r'<object id="(\d+)"', settings[at:line_end]).group(1)] = name
        seen.add(name)
        pos = line_end
    out.append(settings[pos:])
    missing = set(OBJECT_METADATA) - seen
    if missing:
        sys.exit("objects not found in the exported project: %s" % ", ".join(sorted(missing)))

    # Arrange packs the objects as if they had neither fins nor support: put each back on its own spot, far apart.
    model = zin.read("3D/3dmodel.model").decode("utf-8")

    def place(m):
        name = ids.get(m.group(2))
        if name is None:
            sys.exit("build item for an unknown object %s" % m.group(2))
        x, y = PLACES[name]
        nums = m.group(3).split()
        nums[9], nums[10] = "%g" % x, "%g" % y
        return m.group(1) + " ".join(nums) + '"'

    model, n = re.subn(r'(<item objectid="(\d+)"[^>]*? transform=")([^"]*)"', place, model)
    if n != len(OBJECT_METADATA):
        sys.exit("expected %d build items, found %d" % (len(OBJECT_METADATA), n))

    zout = zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED)
    for item in zin.infolist():
        if item.filename == "Metadata/model_settings.config":
            data = "".join(out).encode("utf-8")
        elif item.filename == "3D/3dmodel.model":
            data = model.encode("utf-8")
        else:
            data = zin.read(item.filename)
        zout.writestr(item, data)
    zout.close()
    zin.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", required=True, help="EdgeSlicer.exe of a side install, never the user's")
    ap.add_argument("--datadir", required=True, help="an isolated data folder")
    ap.add_argument("--out", default=TARGET)
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="objaddons_")
    try:
        source = os.path.join(tmp, "source.3mf")
        write_source(source)
        exported = os.path.join(tmp, "exported.3mf")
        print("1. exporting a project from the four objects")
        export_3mf(a.exe, a.datadir, source, exported)
        print("2. injecting the per-object values")
        inject(exported, a.out)
        print("3. re-exporting it, to prove the slicer reads them back")
        verify = os.path.join(tmp, "verify.3mf")
        export_3mf(a.exe, a.datadir, a.out, verify)
        back = zipfile.ZipFile(verify).read("Metadata/model_settings.config").decode("utf-8")
        for name, rows in OBJECT_METADATA.items():
            for key, value in rows:
                if '<metadata key="%s" value="%s"/>' % (key, value) not in back:
                    sys.exit("%s: %s=%s was not written back" % (name, key, value))
        print("   ok: every injected value survived a load and save by the slicer")
        print("wrote %s (%d bytes)" % (a.out, os.path.getsize(a.out)))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
