#!/usr/bin/env python3
"""Writes the test models of the resin wells feature (tests/design_resin_wells.md, section 11) as STL and 3MF.

    python scripts/generate_resin_wells.py <output folder>

The letters are made of boxes, so no font is needed. Standard library only. scripts/gcode_resin_well_scan.py checks the
G-code sliced from them.
"""
import math
import os
import struct
import sys
import zipfile

# ---- meshes: lists of triangles, each three (x, y, z) --------------------------------------------------------------------


def quad(a, b, c, d):
    return [(a, b, c), (a, c, d)]


def box(x0, y0, z0, x1, y1, z1):
    p = [(x, y, z) for z in (z0, z1) for x, y in ((x0, y0), (x1, y0), (x1, y1), (x0, y1))]
    out = quad(p[3], p[2], p[1], p[0]) + quad(p[4], p[5], p[6], p[7])
    for i in range(4):
        j = (i + 1) % 4
        out += quad(p[i], p[j], p[j + 4], p[i + 4])
    return out


def blocks(solids, holes):
    """The boxes `solids` minus the boxes `holes`, (x0, y0, z0, x1, y1, z1) each, as one closed mesh."""
    axes = [sorted({b[k] for b in solids + holes} | {b[k + 3] for b in solids + holes}) for k in range(3)]

    def inside(c, group):
        return any(all(b[k] < c[k] < b[k + 3] for k in range(3)) for b in group)

    mids = [[0.5 * (a[i] + a[i + 1]) for i in range(len(a) - 1)] for a in axes]
    n = [len(m) for m in mids]
    full = {(i, j, k) for i in range(n[0]) for j in range(n[1]) for k in range(n[2])
            if inside((mids[0][i], mids[1][j], mids[2][k]), solids) and not inside((mids[0][i], mids[1][j], mids[2][k]), holes)}
    out = []
    for i, j, k in full:
        x0, x1, y0, y1, z0, z1 = axes[0][i], axes[0][i + 1], axes[1][j], axes[1][j + 1], axes[2][k], axes[2][k + 1]
        if (i - 1, j, k) not in full:
            out += quad((x0, y0, z0), (x0, y0, z1), (x0, y1, z1), (x0, y1, z0))
        if (i + 1, j, k) not in full:
            out += quad((x1, y0, z0), (x1, y1, z0), (x1, y1, z1), (x1, y0, z1))
        if (i, j - 1, k) not in full:
            out += quad((x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1))
        if (i, j + 1, k) not in full:
            out += quad((x0, y1, z0), (x0, y1, z1), (x1, y1, z1), (x1, y1, z0))
        if (i, j, k - 1) not in full:
            out += quad((x0, y0, z0), (x0, y1, z0), (x1, y1, z0), (x1, y0, z0))
        if (i, j, k + 1) not in full:
            out += quad((x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1))
    return out


def loft(rings):
    """A closed mesh through rings of the same number of points (bottom first, counter-clockwise), with flat ends."""
    out = []
    count = len(rings[0])
    for lower, upper in zip(rings, rings[1:]):
        for i in range(count):
            j = (i + 1) % count
            out += quad(lower[i], lower[j], upper[j], upper[i])
    for ring, up in ((rings[0], False), (rings[-1], True)):
        centre = tuple(sum(p[k] for p in ring) / count for k in range(3))
        for i in range(count):
            a, b = ring[i], ring[(i + 1) % count]
            out.append((centre, a, b) if up else (centre, b, a))
    return out


def circle(cx, cy, r, z, n=96, turn=0.0):
    return [(cx + r * math.cos(2 * math.pi * (i + turn) / n), cy + r * math.sin(2 * math.pi * (i + turn) / n), z) for i in range(n)]


def disc(top_turn=0.0, d=40.0, h=3.0):
    return loft([circle(0, 0, d / 2, 0), circle(0, 0, d / 2, h, turn=top_turn)])


def rect(x0, y0, x1, y1, z, inset=0.0):
    return [(x0 + inset, y0 + inset, z), (x1 - inset, y0 + inset, z), (x1 - inset, y1 - inset, z), (x0 + inset, y1 - inset, z)]


def plate_with_hole(x0, y0, x1, y1, h, cx, cy, r, n=48):
    """A plate with a round through-hole. n: a multiple of 4."""
    c = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    out = []
    for i in range(4):
        a, b = c[i], c[(i + 1) % 4]
        out += quad((a[0], a[1], 0), (b[0], b[1], 0), (b[0], b[1], h), (a[0], a[1], h))
    # The corner each point of the circle connects to: 0 at (-,-), counter-clockwise like c.
    ring = [(cx + r * math.cos(2 * math.pi * i / n), cy + r * math.sin(2 * math.pi * i / n)) for i in range(n)]
    for i in range(n):
        a, b = ring[i], ring[(i + 1) % n]
        out += quad((b[0], b[1], 0), (a[0], a[1], 0), (a[0], a[1], h), (b[0], b[1], h))
        k = (i // (n // 4) + 2) % 4
        flat = [(c[k], b, a)]
        if i % (n // 4) == 0:
            flat.append((c[(k + 3) % 4], c[k], a))
        for t in flat:
            out.append(tuple((p[0], p[1], h) for p in t))
            out.append(tuple((p[0], p[1], 0) for p in reversed(t)))
    return out


# ---- letters -------------------------------------------------------------------------------------------------------------

LETTER_W, LETTER_H = 10.0, 14.0


def letter(name, x, y, s=3.0):
    """Boxes (x0, y0, x1, y1) of a letter with strokes `s` wide in a 10 x 14 mm cell."""
    w, h = LETTER_W, LETTER_H
    m = (h - s) / 2
    parts = {
        "E": [(0, 0, s, h), (s, 0, w, s), (s, m, w - 2, m + s), (s, h - s, w, h)],
        "O": [(0, 0, s, h), (w - s, 0, w, h), (s, 0, w - s, s), (s, h - s, w - s, h)],
        "8": [(0, 0, s, h), (w - s, 0, w, h), (s, 0, w - s, s), (s, m, w - s, m + s), (s, h - s, w - s, h)],
        "A": [(0, 0, s, h), (w - s, 0, w, h), (s, m, w - s, m + s), (s, h - s, w - s, h)],
    }[name]
    return [(x + a, y + b, x + c, y + d) for a, b, c, d in parts]


def text(word="EO8A", x=5.5, y=3.0, pitch=13.0):
    return [r for i, ch in enumerate(word) for r in letter(ch, x + i * pitch, y)]


def prisms(rects, z0, z1):
    return [(a, b, z0, c, d, z1) for a, b, c, d in rects]


def mesh_of(boxes):
    return blocks(boxes, [])


PLATE = (0.0, 0.0, 0.0, 60.0, 20.0, 3.0)
BARS = (0.4, 0.6, 0.9, 1.5, 2.5)


def bars(y=4.0, length=12.0):
    out, x = [], 6.0
    for w in BARS:
        out.append((x, y, x + w, y + length))
        x += w + 5.0
    # Two letters that touch.
    return out + letter("O", 36.0, 3.0) + letter("E", 46.0, 3.0)


def rounded_rings(r=1.0, chamfer=False, h=3.0, steps=8):
    rings = [rect(0, 0, 60, 20, 0)]
    for i in range(steps + 1):
        a = 0.5 * math.pi * i / steps
        t = i / steps
        inset, z = (r * t, h - r + r * t) if chamfer else (r * (1 - math.cos(a)), h - r + r * math.sin(a))
        rings.append(rect(0, 0, 60, 20, z, inset))
    return rings


def wedge():
    return loft([rect(0, 0, 40, 20, 0), [(0, 0, 2), (40, 0, 9), (40, 20, 9), (0, 20, 2)]])


# ---- files ---------------------------------------------------------------------------------------------------------------


def normal(t):
    u = [t[1][k] - t[0][k] for k in range(3)]
    v = [t[2][k] - t[0][k] for k in range(3)]
    n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
    length = math.sqrt(sum(c * c for c in n)) or 1.0
    return tuple(c / length for c in n)


def write_stl(path, triangles):
    with open(path, "wb") as f:
        f.write(b"EdgeSlicer resin wells test model".ljust(80, b" "))
        f.write(struct.pack("<I", len(triangles)))
        for t in triangles:
            f.write(struct.pack("<12fH", *normal(t), *t[0], *t[1], *t[2], 0))


def write_3mf(path, name, parts, settings=()):
    """parts: (part name, triangles, filament, {setting: value}[, subtype]); settings: of the object."""
    objects, components, meta = [], [], []
    for i, part in enumerate(parts, 1):
        part_name, triangles, filament, own = part[:4]
        subtype = part[4] if len(part) > 4 else "normal_part"
        index, vertices, faces = {}, [], []
        for t in triangles:
            ids = []
            for p in t:
                key = tuple(round(c, 5) for c in p)
                if key not in index:
                    index[key] = len(vertices)
                    vertices.append(key)
                ids.append(index[key])
            faces.append(ids)
        objects.append('<object id="%d" type="model"><mesh><vertices>%s</vertices><triangles>%s</triangles></mesh></object>' % (
            i, "".join('<vertex x="%g" y="%g" z="%g"/>' % v for v in vertices),
            "".join('<triangle v1="%d" v2="%d" v3="%d"/>' % tuple(f) for f in faces)))
        components.append('<component objectid="%d"/>' % i)
        lines = ['<metadata key="name" value="%s"/>' % part_name, '<metadata key="extruder" value="%d"/>' % filament]
        lines += ['<metadata key="%s" value="%s"/>' % kv for kv in own.items()]
        meta.append('<part id="%d" subtype="%s">%s</part>' % (i, subtype, "".join(lines)))
    top = len(parts) + 1
    model = ('<?xml version="1.0" encoding="UTF-8"?>\n<model unit="millimeter" xml:lang="en-US" '
             'xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02" xmlns:BambuStudio="http://schemas.bambulab.com/package/2021">'
             '<metadata name="Application">BambuStudio-2.0.0</metadata><metadata name="BambuStudio:3mfVersion">1</metadata><resources>%s'
             '<object id="%d" type="model"><components>%s</components></object></resources>'
             '<build><item objectid="%d" transform="1 0 0 0 1 0 0 0 1 100 100 0" printable="1"/></build></model>') % (
                 "".join(objects), top, "".join(components), top)
    lines = ['<metadata key="name" value="%s"/>' % name, '<metadata key="extruder" value="1"/>']
    lines += ['<metadata key="%s" value="%s"/>' % kv for kv in dict(settings).items()]
    config = '<?xml version="1.0" encoding="UTF-8"?>\n<config><object id="%d">%s%s</object></config>' % (top, "".join(lines), "".join(meta))
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", '<?xml version="1.0" encoding="UTF-8"?>\n<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                   '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
                   '<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        z.writestr("_rels/.rels", '<?xml version="1.0" encoding="UTF-8"?>\n<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                   '<Relationship Target="/3D/3dmodel.model" Id="rel-1" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')
        z.writestr("3D/3dmodel.model", model)
        z.writestr("Metadata/model_settings.config", config)


def models():
    """name -> triangles, for the one-mesh models."""
    letters = text()
    hole = plate_with_hole(0, 0, 14, 20, 3, 7, 10, 2)
    return {
        "disc": disc(),
        # The top ring turned by half a step: every layer's outline differs a little, like the badge's.
        "disc_twisted": disc(top_turn=0.5),
        "plaque_recessed": blocks([PLATE], prisms(letters, 2.2, 3.0)),
        "plaque_raised": blocks([PLATE] + prisms(letters, 3.0, 3.8), []),
        # The plate goes on left of the letters, with a ring hole.
        "keychain": [tuple((x - 14, y, z) for x, y, z in t) for t in hole] + blocks([PLATE] + prisms(letters, 3.0, 3.8), []),
        "bars_raised": blocks([(0, 0, 0, 60, 20, 3)] + prisms(bars(), 3.0, 4.6), []),
        "bars_recessed": blocks([PLATE], prisms(bars(), 2.2, 3.0)),
        "plaque_chamfered": loft(rounded_rings(chamfer=True)) + blocks(prisms(letters, 2.5, 3.8), []),
        "plaque_rounded": loft(rounded_rings()) + blocks(prisms(letters, 2.5, 3.8), []),
        "wedge": wedge(),
        "thin_plate": blocks([(0, 0, 0, 40, 20, 0.6)], []),
        "recess_with_hole": blocks([(0, 0, 0, 30, 20, 3)], [(5, 5, 1.8, 25, 15, 3), (14, 9, 0, 16, 11, 3)]),
    }


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, triangles in models().items():
        write_stl(os.path.join(out, name + ".stl"), triangles)
    base, letters = blocks([PLATE], []), blocks(prisms(text(), 3.0, 3.8), [])
    # The raised plaque as two parts, the letters in a second filament: the setting on the object, the base or the letters.
    for tag, on_object, on_base, on_letters in (
            ("backdrop_object", {"resin_well_mode": "lower_backdrop"}, {}, {}),
            ("border_object", {"resin_well_mode": "border"}, {}, {}),
            ("border_base", {}, {"resin_well_mode": "border"}, {}),
            ("backdrop_base", {}, {"resin_well_mode": "lower_backdrop"}, {}),
            ("highest_base", {}, {"resin_well_mode": "lower_highest"}, {}),
            ("highest_letters", {}, {}, {"resin_well_mode": "lower_highest"})):
        write_3mf(os.path.join(out, "parts_%s.3mf" % tag), "plaque " + tag,
                  [("base", base, 1, on_base), ("letters", letters, 2, on_letters)], on_object)
    # One mesh, a modifier over the left half (it reaches through the plate).
    left = blocks([(-1, -1, -1, 31, 21, 5)], [])
    raised = models()["plaque_raised"]
    write_3mf(os.path.join(out, "modifier_on.3mf"), "modifier on",
              [("plaque", raised, 1, {}), ("wells here", left, 1, {"resin_well_mode": "lower_backdrop"}, "modifier_part")])
    write_3mf(os.path.join(out, "modifier_off.3mf"), "modifier off",
              [("plaque", raised, 1, {}), ("dry", left, 1, {"resin_well_mode": "off"}, "modifier_part")], {"resin_well_mode": "border"})
    print("%d files in %s" % (len(os.listdir(out)), out))


if __name__ == "__main__":
    main()
