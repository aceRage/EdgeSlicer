#!/usr/bin/env python3
"""Looks for voids in sliced G-code that hold a liquid, and checks what a resin well needs (tests/design_resin_wells.md).

    python scripts/gcode_resin_well_scan.py file.gcode [--from Z] [--grid 0.05] [--min-pools N] [--plot folder] [--json file]
    python scripts/gcode_resin_well_scan.py --self-test

It rasters the printed lines of every layer, at their own width, and finds the pools from the lines alone: closed all
around on their layer, open to the sky and closed below. For each one it reports the area, the depth and the volume, and
checks that

  seam     every wall along the pool ends where it starts (an ordinary loop leaves the seam gap, 0.04 mm on a 0.4 nozzle);
  floor    the layer below is Top surface, or a wall, over the whole pool;
  solid    nothing under the pool is Sparse infill for --solid layers (default 3), as far as the part reaches;
  empty    nothing prints inside the pool above its floor (true by construction: a line there would not be a pool).

Exit code 0: every pool passes (and there are at least --min-pools of them); 1: something fails.
Needs numpy and Pillow.
"""
import argparse
import json
import math
import os
import re
import sys

import numpy as np
from PIL import Image, ImageDraw

WALLS = ("Outer wall", "Inner wall", "Overhang wall")
SKIP = ("Skirt", "Brim", "Prime tower", "Support", "Support interface", "Support transition", "Custom", "Flush", "Undefined", "Ironing")
MIN_POOL_WIDTH = 0.6  # mm: a narrower gap between lines is no pool (0.8 mm lines leave such ones where they turn)
WORD = re.compile(r"([XYZEIJF])(-?\d*\.?\d+)")


class Layer:
    def __init__(self, z, height):
        self.z, self.height, self.lines, self.runs = z, height, [], []
        self.tall = []  # (height, line): a coarse nozzle prints several layers of a finer one at once


def parse(text):
    """The layers of a G-code: lines (type, width, tool, [points]) and wall runs (type, first point, last point, points)."""
    layers, layer = [], None
    x = y = z = e = 0.0
    relative = True
    kind, width, tool, height = "Custom", 0.4, 0, 0.2
    run = None

    def close():
        nonlocal run
        if run is not None and layer is not None and len(run[3]) > 1:
            layer.lines.append((run[0], run[1], run[2], run[3]))
            if "ridge" not in run[0] and run[0] != "Overhang wall":
                layer.tall.append((run[4], layer.lines[-1]))
            if run[0] in WALLS:
                layer.runs.append((run[0], run[3][0], run[3][-1], run[3]))
        run = None

    for raw in text.splitlines():
        if raw.startswith(";"):
            c = raw[1:].strip()
            if c.startswith("TYPE:") or c.startswith("FEATURE:"):
                new = c.split(":", 1)[1].strip()
                # One loop can hold overhang and plain stretches: only a change to another feature ends it.
                if not (new in WALLS and kind in WALLS):
                    close()
                kind = new
            elif c.startswith("WIDTH:") or c.startswith("LINE_WIDTH:"):
                width = float(c.split(":", 1)[1])
            elif c.startswith("HEIGHT:") or c.startswith("LAYER_HEIGHT:"):
                height = float(c.split(":", 1)[1])
            elif c.startswith("LAYER_CHANGE") or c.startswith("CHANGE_LAYER"):
                close()
                layer = Layer(None, height)
                layers.append(layer)
            elif c.startswith("Z:") or c.startswith("Z_HEIGHT:"):
                if layer is not None and layer.z is None:
                    layer.z = float(c.split(":", 1)[1])
            continue
        code = raw.split(";", 1)[0].strip()
        if not code:
            continue
        head = code.split()[0]
        if head in ("G0", "G1", "G2", "G3"):
            v = {k: float(n) for k, n in WORD.findall(code)}
            nx, ny = v.get("X", x), v.get("Y", y)
            de = (v["E"] if relative else v["E"] - e) if "E" in v else 0.0
            if "E" in v:
                e = v["E"] if not relative else 0.0
            z = v.get("Z", z)
            moved = nx != x or ny != y
            if layer is not None and moved and de > 0:
                if run is None or run[0] not in WALLS and run[0] != kind or abs(run[1] - width) > 1e-6 and run[0] not in WALLS:
                    close()
                    run = [kind, width, tool, [(x, y)], height]
                if head in ("G2", "G3"):
                    cx, cy = x + v.get("I", 0.0), y + v.get("J", 0.0)
                    r, a0 = math.hypot(x - cx, y - cy), math.atan2(y - cy, x - cx)
                    a1 = math.atan2(ny - cy, nx - cx)
                    sweep = (a1 - a0) % (2 * math.pi) if head == "G3" else -((a0 - a1) % (2 * math.pi))
                    if abs(sweep) < 1e-9:
                        sweep = 2 * math.pi if head == "G3" else -2 * math.pi
                    n = max(2, int(abs(sweep) * r / 0.2) + 1)
                    run[3] += [(cx + r * math.cos(a0 + sweep * i / n), cy + r * math.sin(a0 + sweep * i / n)) for i in range(1, n)]
                run[3].append((nx, ny))
            elif moved:
                close()
            x, y = nx, ny
        elif head == "G92":
            m = re.search(r"E(-?\d*\.?\d+)", code)
            e = float(m.group(1)) if m else e
        elif head == "M82":
            relative = False
        elif head == "M83":
            relative = True
        elif re.fullmatch(r"T\d+", head):
            close()
            tool = int(head[1:])
    close()
    layers = [l for l in layers if l.z is not None]
    for i, l in enumerate(layers):
        l.height = l.z - (layers[i - 1].z if i else 0.0)
        for h, line in l.tall:
            for below in layers[:i]:
                if below.z > l.z - h + 0.01:
                    below.lines.append(line)
                    if line[0] in WALLS:
                        below.runs.append((line[0], line[3][0], line[3][-1], line[3]))
    return [l for l in layers if l.z is not None and any(n[0] not in SKIP for n in l.lines)]


class Raster:
    def __init__(self, layers, grid):
        pts = [p for l in layers for n in l.lines if n[0] not in SKIP for p in n[3]]
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        self.grid, self.x0, self.y0 = grid, min(xs) - 1.0, min(ys) - 1.0
        self.size = (int((max(xs) + 1.0 - self.x0) / grid) + 1, int((max(ys) + 1.0 - self.y0) / grid) + 1)

    def px(self, p):
        return ((p[0] - self.x0) / self.grid, (p[1] - self.y0) / self.grid)

    def draw(self, layer, wanted):
        image = Image.new("1", self.size, 0)
        d = ImageDraw.Draw(image)
        for kind, width, _, points in layer.lines:
            if not wanted(kind):
                continue
            w = width / self.grid
            q = [self.px(p) for p in points]
            d.line(q, fill=1, width=max(1, int(round(w))))
            for a, b in q:
                d.ellipse((a - w / 2, b - w / 2, a + w / 2, b + w / 2), fill=1)
        return np.array(image, dtype=bool)


def grow(mask, r):
    """Dilation by a disc of `r` pixels."""
    r = int(round(r))
    out = mask.copy()
    for dy in range(-r, r + 1):
        dx = int(math.sqrt(r * r - dy * dy))
        row = np.zeros_like(mask)
        src = mask[max(0, -dy):mask.shape[0] - max(0, dy)]
        row[max(0, dy):mask.shape[0] - max(0, -dy)] = src
        c = np.cumsum(np.pad(row, ((0, 0), (dx + 1, dx)), constant_values=False), axis=1, dtype=np.int32)
        out |= (c[:, 2 * dx + 1:] - c[:, :c.shape[1] - 2 * dx - 1]) > 0
    return out


def shrink(mask, r):
    return ~grow(~mask, r)


def components(mask):
    """4-connected components: (labels, count). 0 is background."""
    labels = np.zeros(mask.shape, dtype=np.int32)
    parent = [0]

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    previous = []
    for y in range(mask.shape[0]):
        row = mask[y]
        edges = np.flatnonzero(np.diff(np.concatenate(([0], row.view(np.int8), [0]))))
        runs = []
        k = 0
        for a, b in zip(edges[::2], edges[1::2]):
            label = 0
            while k < len(previous) and previous[k][1] <= a:
                k += 1
            j = k
            while j < len(previous) and previous[j][0] < b:
                other = find(previous[j][2])
                if label == 0:
                    label = other
                elif other != label:
                    parent[other] = label
                j += 1
            if label == 0:
                parent.append(len(parent))
                label = len(parent) - 1
            runs.append((a, b, label))
            labels[y, a:b] = label
        previous = runs
    roots = {}
    table = np.zeros(len(parent), dtype=np.int32)
    for i in range(1, len(parent)):
        table[i] = roots.setdefault(find(i), len(roots) + 1)
    return table[labels], len(roots)


def scan(layers, grid=0.05, z_from=0.0, solid=3):
    raster = Raster(layers, grid)
    printed = []
    for layer in layers:
        # Hair gaps between neighbouring lines are printed shut.
        m = raster.draw(layer, lambda k: k not in SKIP)
        printed.append(shrink(grow(m, 0.12 / grid), 0.12 / grid))
    n = len(layers)
    # A plate with a coarse nozzle has slabs of several layers: `solid` counts layers of the usual height.
    step = min((l.height for l in layers if l.height > 0.01), default=0.2)
    air, count, outside = [], [], []
    for m in printed:
        labels, k = components(~m)
        air.append(labels)
        count.append(k)
        outside.append(set(np.unique(np.concatenate((labels[0], labels[-1], labels[:, 0], labels[:, -1])))) - {0})
    small = max(4, int(0.02 / grid ** 2))

    def over(a, i, b):
        """Air of layer b under or over air component i of layer a."""
        ids, sizes = np.unique(air[b][air[a] == i], return_counts=True)
        return [int(c) for c, s in zip(ids, sizes) if c and s >= small]

    tight = [dict() for _ in range(n)]
    for a in range(n):
        for i in range(1, count[a] + 1):
            tight[a][i] = i not in outside[a] and a > 0 and all(c not in outside[a - 1] and tight[a - 1].get(c) for c in over(a, i, a - 1))
    is_open = [dict() for _ in range(n)]
    for a in reversed(range(n)):
        for i in range(1, count[a] + 1):
            is_open[a][i] = i in outside[a] or a == n - 1 or any(is_open[a + 1].get(c) for c in over(a, i, a + 1))

    # Pools of one layer that sit on each other are one pool.
    pools, body = [], {}
    for a in range(n):
        if layers[a].z < z_from:
            continue
        for i in range(1, count[a] + 1):
            if i in outside[a] or not tight[a][i] or not is_open[a][i]:
                continue
            mask = air[a] == i
            if mask.sum() < small or not shrink(mask, 0.5 * MIN_POOL_WIDTH / grid).any():
                continue
            below = {body[(a - 1, c)] for c in over(a, i, a - 1) if (a - 1, c) in body}
            if below:
                keep = min(below)
                for other in below - {keep}:
                    pools[keep]["parts"] += pools[other]["parts"]
                    pools[other]["parts"] = []
                    for key, v in body.items():
                        if v == other:
                            body[key] = keep
            else:
                pools.append({"parts": []})
                keep = len(pools) - 1
            pools[keep]["parts"].append((a, i))
            body[(a, i)] = keep

    types = {}

    def drawn(a, kinds):
        key = (a, kinds)
        if key not in types:
            types[key] = raster.draw(layers[a], lambda k: k in kinds)
        return types[key]

    out = []
    for pool in pools:
        if not pool["parts"]:
            continue
        depth_z = sorted({layers[a].z for a, _ in pool["parts"]})
        area = max(float((air[a] == i).sum()) * grid ** 2 for a, i in pool["parts"])
        volume = sum(float((air[a] == i).sum()) * grid ** 2 * layers[a].height for a, i in pool["parts"])
        gaps, loops, floor_bad, floor_all, sparse = [], 0, 0.0, 0.0, 0.0
        for a, i in pool["parts"]:
            mask = air[a] == i
            # The two lines next to the pool: the far side of a thin letter holds nothing.
            near = grow(mask, 0.8 / grid)
            for kind, first, last, points in layers[a].runs:
                q = np.array([raster.px(p) for p in points]).round().astype(int)
                if near[q[:, 1].clip(0, near.shape[0] - 1), q[:, 0].clip(0, near.shape[1] - 1)].any():
                    loops += 1
                    gaps.append(math.dist(first, last))
            floor = shrink(mask & printed[a - 1], 0.1 / grid)
            floor_all += floor.sum() * grid ** 2
            top = grow(drawn(a - 1, WALLS + ("Top surface", "Gap infill")), 0.1 / grid)
            floor_bad += (floor & ~top).sum() * grid ** 2
            for b in (b for b in range(a) if layers[a - 1].z - layers[b].z < (solid - 0.5) * step):
                sparse += (floor & drawn(b, ("Sparse infill",))).sum() * grid ** 2
        centre = np.argwhere(air[pool["parts"][-1][0]] == pool["parts"][-1][1]).mean(axis=0) * grid
        out.append({
            "x": round(float(centre[1]) + raster.x0, 1), "y": round(float(centre[0]) + raster.y0, 1),
            "z": [depth_z[0], depth_z[-1]], "layers": len(depth_z), "area_mm2": round(area, 2), "ml": round(volume / 1000, 3),
            "walls": loops, "max_seam_gap_mm": round(max(gaps, default=0.0), 4),
            "floor_mm2": round(floor_all, 2), "floor_not_top_mm2": round(float(floor_bad), 2), "sparse_under_mm2": round(float(sparse), 2),
        })
    for p in out:
        bad = []
        if p["max_seam_gap_mm"] > 0.002:
            bad.append("seam")
        if p["floor_not_top_mm2"] > max(0.3, 0.01 * p["floor_mm2"]):
            bad.append("floor")
        if p["sparse_under_mm2"] > 0.3:
            bad.append("solid")
        if not p["walls"]:
            bad.append("no wall")
        p["result"] = "ok" if not bad else "FAIL: " + ", ".join(bad)
    # What an ordinary loop leaves, for comparison.
    ordinary = [math.dist(r[1], r[2]) for l in layers[: max(1, n // 3)] for r in l.runs if r[0] == "Outer wall"]
    return out, (sorted(ordinary)[len(ordinary) // 2] if ordinary else None), raster, air


COLOURS = {"Outer wall": (230, 90, 30), "Inner wall": (240, 190, 60), "Overhang wall": (60, 60, 230), "Top surface": (220, 60, 90),
           "Bottom surface": (110, 90, 160), "Internal solid infill": (170, 80, 200), "Sparse infill": (170, 60, 50), "Gap infill": (120, 200, 120),
           "Ironing": (255, 160, 170), "Internal Bridge": (90, 140, 230), "Bridge": (90, 140, 230)}


def plot(layers, pools, folder, name, scale=14):
    """One picture per layer that has a pool, plus the layer below the lowest one."""
    os.makedirs(folder, exist_ok=True)
    zs = sorted({l.z for l in layers for p in pools if p["z"][0] - l.height - 1e-6 <= l.z <= p["z"][1] + 1e-6})
    raster = Raster(layers, 1.0 / scale)
    for layer in layers:
        if layer.z not in zs:
            continue
        image = Image.new("RGB", raster.size, (255, 255, 255))
        d = ImageDraw.Draw(image)
        for kind, width, tool, points in layer.lines:
            if kind in SKIP and kind != "Ironing":
                continue
            q = [raster.px(p) for p in points]
            d.line(q, fill=COLOURS.get(kind, (120, 120, 120)), width=max(1, int(width * scale * 0.85)))
            if kind in WALLS:
                d.ellipse((q[0][0] - 2, q[0][1] - 2, q[0][0] + 2, q[0][1] + 2), fill=(0, 0, 0))
        image.transpose(Image.FLIP_TOP_BOTTOM).save(os.path.join(folder, "%s_z%.2f.png" % (name, layer.z)))


def report(path, args):
    with open(path, encoding="utf-8", errors="replace") as f:
        layers = parse(f.read())
    if not layers:
        print("%s: no layers" % path)
        return False
    pools, ordinary, _, _ = scan(layers, args.grid, args.z_from, args.solid)
    name = os.path.splitext(os.path.basename(path))[0]
    print("%s: %d layers, %d pool(s), ordinary seam gap %s mm" % (name, len(layers), len(pools), "?" if ordinary is None else "%.3f" % ordinary))
    for p in pools:
        print("  (%.1f, %.1f) z %.2f..%.2f %d layers  area %.1f mm2  %.3f ml  walls %d  seam %.3f  floor %.1f (not top %.2f)  sparse %.2f  %s" % (
            p["x"], p["y"], p["z"][0], p["z"][1], p["layers"], p["area_mm2"], p["ml"], p["walls"], p["max_seam_gap_mm"], p["floor_mm2"],
            p["floor_not_top_mm2"], p["sparse_under_mm2"], p["result"]))
    if args.plot:
        plot(layers, pools, args.plot, name)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(pools, f, indent=1)
    return len(pools) >= args.min_pools and all(p["result"] == "ok" for p in pools)


def self_test():
    """A 20 mm tray made by hand: 2 floor layers and 2 wall layers; then with a seam gap, a hole in the floor and a sparse floor."""
    def tray(gap=0.0, hole=False, sparse=False, wall_break=False, slab=False):
        out = ["M83"]
        for i in range(5):
            z = 0.2 * (i + 1)
            out += [";LAYER_CHANGE", ";Z:%.1f" % z, ";HEIGHT:0.2", ";TYPE:Outer wall", ";WIDTH:0.5"]
            if slab and i == 3:  # printed with the next layer
                out += ["G1 X0.25 Y0.25", "G1 X0.5 Y0.25 E1"]
                continue
            if slab and i == 4:
                out.append(";HEIGHT:0.4")
            for inset in (0.25, 0.7):
                a, b = inset, 20 - inset
                out += ["G1 X%g Y%g" % (a, a), "G1 X%g Y%g E1" % (b, a), "G1 X%g Y%g E1" % (b, b), "G1 X%g Y%g E1" % (a, b),
                        "G1 X%g Y%g E1" % (a, a + (gap if i > 2 else 0.04) + (3 if wall_break and i == 3 else 0))]
            if i < 3:
                out += [";TYPE:" + ("Top surface" if i == 2 else "Sparse infill" if sparse else "Internal solid infill"), ";WIDTH:0.5"]
                y = 1.1
                while y < 19:
                    if hole and 9 < y < 11:
                        out += ["G1 X1 Y%g" % y, "G1 X9 Y%g E1" % y, "G1 X11 Y%g" % y, "G1 X19 Y%g E1" % y]
                    else:
                        out += ["G1 X1 Y%g" % y, "G1 X19 Y%g E1" % y]
                    y += 0.45
        return scan(parse("\n".join(out)))[0]

    good = tray()
    checks = [
        ("a tray", len(good) == 1 and good[0]["result"] == "ok" and good[0]["layers"] == 2 and abs(good[0]["area_mm2"] - 18.1 ** 2) < 8),
        ("a seam gap", [p["result"] for p in tray(gap=0.04)] == ["FAIL: seam"]),
        ("a hole in the floor", tray(hole=True) == []),
        ("sparse infill below", [p["result"] for p in tray(sparse=True)] == ["FAIL: solid"]),
        ("a broken wall", tray(wall_break=True) == []),
        ("a wall two layers high", [(p["result"], p["layers"]) for p in tray(slab=True)] == [("ok", 2)]),
    ]
    for name, ok in checks:
        print("%s: %s" % (name, "ok" if ok else "FAILED"))
    print("SELFTEST " + ("PASS" if all(ok for _, ok in checks) else "FAIL"))
    return all(ok for _, ok in checks)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("files", nargs="*")
    parser.add_argument("--from", dest="z_from", type=float, default=0.0, help="ignore pools below this height")
    parser.add_argument("--grid", type=float, default=0.05, help="raster size in mm")
    parser.add_argument("--solid", type=int, default=3, help="layers under a pool that must not be sparse")
    parser.add_argument("--min-pools", type=int, default=0)
    parser.add_argument("--plot", help="write a picture of every layer with a pool into this folder")
    parser.add_argument("--json", help="write the pools of the (last) file here")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return 0 if self_test() else 1
    if not args.files:
        parser.error("no G-code given")
    results = [report(f, args) for f in args.files]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
