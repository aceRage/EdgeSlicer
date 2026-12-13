#!/usr/bin/env python3
"""Low travel scan (shared tool pass, tests/spike_shared_tool_pass.md section 4).

Walks a G-code file with object labels and fails on any XY move made below the top an
object has already been printed to, inside that object's footprint grown by a margin.

The footprint of an object (one label block id, so one instance) is the convex hull of its
extrusions over the whole print, supports included, brims and skirts left out (a brim is
one layer high, so a travel above the first layer near it is not over the object).

A move counts at the lower of its two end Zs (a diagonal move is checked at its low end); a
Z-only move is a point at its low end. G2 / G3 arcs are sampled along the arc (a full circle
is not its zero-length chord). G90 / G91 and G92 are followed; every other command is ignored.

The default margin, 1.5 mm, is the nozzle tip plus room; the shared tool pass keeps grouped
objects 2 mm apart (hull to hull), so an honest plate passes up to about 1.9 mm.

Not known to the scan: the prime tower (not an object block) and a second nozzle.

grouped_layers counts the layers where an object extrusion is below the layer's reported Z
(Z_HEIGHT / ;Z:), so a PASS on a key-on file shows how much was grouped.

Usage: gcode_low_travel_scan.py [--margin 1.5] [--eps 0.002] [--max-report 20] [--require-groups] [--self-test] file.gcode [...]
Exit code: 0 every file passes, 1 a violation, 2 a file without object labels, unreadable, or
(--require-groups) with the key on and no grouped layer. --self-test first scans built-in
G-codes (a clean one; a low travel, a Z-only descent and a full-circle arc over the other
object) and exits 1 when one comes out wrong.
Prints one summary line per file: "SCAN <file> PASS|FAIL|NO-GROUPS objects=N ... grouped_layers=G moves_checked=M violations=V".
"""

import argparse
import math
import re
import sys

LABEL_START = [
    re.compile(r'^; start printing object, unique label id: (\d+)'),
    re.compile(r'^EXCLUDE_OBJECT_START NAME=(\S+)'),
    re.compile(r'^M486 S(\d+)\b'),
]
LABEL_END = [
    re.compile(r'^; stop printing object, unique label id: (\d+)'),
    re.compile(r'^EXCLUDE_OBJECT_END\b'),
    re.compile(r'^M486 S-1\b'),
]
# Comment labels ("; printing object <name> id:<id> copy <n>"), used when the file has no exclude-object labels.
COMMENT_START = re.compile(r'^; printing object .* id:(\d+) copy (\d+)')
COMMENT_END = re.compile(r'^; stop printing object .* id:(\d+) copy (\d+)')
FEATURE = re.compile(r'^;\s*(?:FEATURE:|TYPE:)\s*(.*)$')
WORD = re.compile(r'([A-Za-z])\s*([-+]?(?:\d+\.?\d*|\.\d+))')
NO_FOOTPRINT_FEATURES = ('brim', 'skirt')
# The layer's reported Z (Bambu "; Z_HEIGHT: z", others ";Z:z") and the shared tool pass key in the config block.
LAYER_Z = re.compile(r'^;\s*(?:Z_HEIGHT:|Z:)\s*([-+]?\d*\.?\d+)\s*$')
KEY_ON = re.compile(r'^;\s*mixed_layering_shared_pass\s*=\s*1\s*$')


class Move:
    __slots__ = ('x0', 'y0', 'z0', 'x1', 'y1', 'z1', 'extrudes', 'obj', 'line', 'feature')

    def __init__(self, x0, y0, z0, x1, y1, z1, extrudes, obj, line, feature):
        self.x0, self.y0, self.z0, self.x1, self.y1, self.z1 = x0, y0, z0, x1, y1, z1
        self.extrudes, self.obj, self.line, self.feature = extrudes, obj, line, feature


def parse(path):
    """The XY moves of the file in order, each with the object block it is in (None outside one)."""
    moves = []
    x = y = z = 0.0
    e = 0.0
    absolute = True
    absolute_e = True
    obj = None
    feature = ''
    use_comment_labels = None
    key_on = False
    layer_z = None
    grouped_layers = set()
    with open(path, 'r', encoding='utf-8', errors='replace') as f:
        lines = f.readlines()
    # Prefer the exclude-object labels; comment labels only when there are none.
    has_exclude = any(p.match(l) for l in lines for p in LABEL_START)
    use_comment_labels = not has_exclude
    for no, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line:
            continue
        if line[0] == ';':
            m = FEATURE.match(line)
            if m:
                feature = m.group(1).strip().lower()
                continue
            m = LAYER_Z.match(line)
            if m:
                layer_z = float(m.group(1))
                continue
            if KEY_ON.match(line):
                key_on = True
                continue
            if use_comment_labels:
                m = COMMENT_START.match(line)
                if m:
                    obj = m.group(1) + '/' + m.group(2)
                    continue
                if COMMENT_END.match(line):
                    obj = None
                    continue
            else:
                for p in LABEL_START[:1]:
                    m = p.match(line)
                    if m:
                        obj = m.group(1)
                for p in LABEL_END[:1]:
                    if p.match(line):
                        obj = None
            continue
        if not use_comment_labels:
            started = False
            for p in LABEL_START[1:]:
                m = p.match(line)
                if m:
                    obj = m.group(1)
                    started = True
            if started:
                continue
            if any(p.match(line) for p in LABEL_END[1:]):
                obj = None
                continue
        code = line.split(';', 1)[0].strip()
        if not code:
            continue
        head = code.split()[0].upper()
        if head == 'G90':
            absolute = True
            continue
        if head == 'G91':
            absolute = False
            continue
        if head == 'M82':
            absolute_e = True
            continue
        if head == 'M83':
            absolute_e = False
            continue
        words = {k.upper(): float(v) for k, v in WORD.findall(code[len(head):])}
        if head == 'G92':
            if 'X' in words: x = words['X']
            if 'Y' in words: y = words['Y']
            if 'Z' in words: z = words['Z']
            if 'E' in words: e = words['E']
            continue
        if head not in ('G0', 'G1', 'G2', 'G3', 'G00', 'G01', 'G02', 'G03'):
            continue
        nx = (words['X'] if absolute else x + words['X']) if 'X' in words else x
        ny = (words['Y'] if absolute else y + words['Y']) if 'Y' in words else y
        nz = (words['Z'] if absolute else z + words['Z']) if 'Z' in words else z
        extrudes = False
        if 'E' in words:
            if absolute_e:
                extrudes = words['E'] > e + 1e-9
                e = words['E']
            else:
                extrudes = words['E'] > 1e-9
        # A grouped layer: an object extrusion below the layer's reported Z (the group top).
        if extrudes and obj is not None and layer_z is not None and min(z, nz) < layer_z - 0.002:
            grouped_layers.add(layer_z)
        if head in ('G2', 'G3', 'G02', 'G03') and ('I' in words or 'J' in words):
            cx, cy = x + words.get('I', 0.0), y + words.get('J', 0.0)
            r = math.hypot(x - cx, y - cy)
            a0 = math.atan2(y - cy, x - cx)
            a1 = math.atan2(ny - cy, nx - cx)
            cw = head in ('G2', 'G02')
            if cw:
                while a1 >= a0: a1 -= 2 * math.pi
            else:
                while a1 <= a0: a1 += 2 * math.pi
            n = max(2, int(abs(a1 - a0) * max(r, 0.1) / 0.5) + 1)
            px, py, pz = x, y, z
            for k in range(1, n + 1):
                t = k / n
                a = a0 + (a1 - a0) * t
                qx, qy, qz = cx + r * math.cos(a), cy + r * math.sin(a), z + (nz - z) * t
                if k == n:
                    qx, qy, qz = nx, ny, nz
                moves.append(Move(px, py, pz, qx, qy, qz, extrudes, obj, no, feature))
                px, py, pz = qx, qy, qz
        elif nx != x or ny != y or nz != z:
            # A Z-only move is a point, checked at its low end: a descent beside another object counts.
            moves.append(Move(x, y, z, nx, ny, nz, extrudes, obj, no, feature))
        x, y, z = nx, ny, nz
    return moves, use_comment_labels, key_on, grouped_layers


def convex_hull(points):
    pts = sorted(set(points))
    if len(pts) <= 2:
        return pts
    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])
    lower, upper = [], []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    return lower[:-1] + upper[:-1]


def point_in_convex(p, hull):
    if len(hull) < 3:
        return False
    sign = 0
    for i in range(len(hull)):
        a, b = hull[i], hull[(i + 1) % len(hull)]
        c = (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])
        if abs(c) < 1e-12:
            continue
        s = 1 if c > 0 else -1
        if sign == 0:
            sign = s
        elif s != sign:
            return False
    return True


def seg_seg_distance(p1, p2, q1, q2):
    def dot(a, b): return a[0] * b[0] + a[1] * b[1]
    def sub(a, b): return (a[0] - b[0], a[1] - b[1])
    def pt_seg(p, a, b):
        ab = sub(b, a)
        l2 = dot(ab, ab)
        t = 0.0 if l2 == 0 else max(0.0, min(1.0, dot(sub(p, a), ab) / l2))
        c = (a[0] + ab[0] * t, a[1] + ab[1] * t)
        return math.hypot(p[0] - c[0], p[1] - c[1])
    def orient(a, b, c):
        return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
    o1, o2, o3, o4 = orient(p1, p2, q1), orient(p1, p2, q2), orient(q1, q2, p1), orient(q1, q2, p2)
    if ((o1 > 0) != (o2 > 0)) and ((o3 > 0) != (o4 > 0)) and o1 != 0 and o2 != 0 and o3 != 0 and o4 != 0:
        return 0.0
    return min(pt_seg(p1, q1, q2), pt_seg(p2, q1, q2), pt_seg(q1, p1, p2), pt_seg(q2, p1, p2))


def seg_near_hull(a, b, hull, margin):
    """Whether segment a-b comes within `margin` of the convex polygon `hull` (touching or inside counts)."""
    if not hull:
        return False
    if len(hull) >= 3 and (point_in_convex(a, hull) or point_in_convex(b, hull)):
        return True
    if len(hull) == 1:
        return seg_seg_distance(a, b, hull[0], hull[0]) <= margin
    for i in range(len(hull)):
        if seg_seg_distance(a, b, hull[i], hull[(i + 1) % len(hull)]) <= margin:
            return True
    return False


def scan(path, margin, eps, max_report, require_groups=False):
    moves, comment_labels, key_on, grouped_layers = parse(path)
    footprint_points = {}
    for m in moves:
        if m.extrudes and m.obj is not None and not any(w in m.feature for w in NO_FOOTPRINT_FEATURES):
            pts = footprint_points.setdefault(m.obj, [])
            pts.append((m.x0, m.y0))
            pts.append((m.x1, m.y1))
    if not footprint_points:
        print('SCAN %s NO-LABELS' % path)
        return 2, []
    hulls = {o: convex_hull(p) for o, p in footprint_points.items()}
    boxes = {}
    for o, h in hulls.items():
        xs, ys = [p[0] for p in h], [p[1] for p in h]
        boxes[o] = (min(xs) - margin, min(ys) - margin, max(xs) + margin, max(ys) + margin)
    top = {o: -1e9 for o in hulls}
    violations = []
    checked = 0
    for m in moves:
        low = min(m.z0, m.z1)
        for o, t in top.items():
            if t <= low + eps:
                continue
            bx0, by0, bx1, by1 = boxes[o]
            if max(m.x0, m.x1) < bx0 or min(m.x0, m.x1) > bx1 or max(m.y0, m.y1) < by0 or min(m.y0, m.y1) > by1:
                continue
            checked += 1
            if seg_near_hull((m.x0, m.y0), (m.x1, m.y1), hulls[o], margin):
                violations.append((m.line, o, t, low, m.extrudes, m.obj))
        if m.extrudes and m.obj is not None and m.obj in top and not any(w in m.feature for w in NO_FOOTPRINT_FEATURES):
            top[m.obj] = max(top[m.obj], m.z0, m.z1)
    status = 'PASS' if not violations else 'FAIL'
    code = 0 if not violations else 1
    if not violations and require_groups and key_on and not grouped_layers:
        # The key is on but no layer printed an object below its reported Z: nothing grouped, nothing was tested.
        status, code = 'NO-GROUPS', 2
    print('SCAN %s %s objects=%d labels=%s key=%s grouped_layers=%d moves=%d moves_checked=%d violations=%d' %
          (path, status, len(hulls), 'comment' if comment_labels else 'exclude', 'on' if key_on else 'off', len(grouped_layers),
           len(moves), checked, len(violations)))
    for line, o, t, low, ext, mobj in violations[:max_report]:
        print('  line %d: %s at Z %.3f over object %s printed to Z %.3f (move in object %s)' %
              (line, 'extrusion' if ext else 'travel', low, o, t, mobj))
    return code, violations


# Self-test: small G-codes the scan must pass or fail, so an edit cannot leave it blind. Two 10 mm squares 2.5 mm
# apart: object 2 is printed to Z 0.4 first, then object 1 at Z 0.32 in the same layer (reported Z 0.4).
def _square(x0, y0, z, label):
    out = ['; start printing object, unique label id: %s' % label, 'G1 Z%.2f' % (z + 0.6), 'G1 X%.1f Y%.1f' % (x0, y0),
           'G1 Z%.2f' % z]
    for x, y in ((x0 + 10, y0), (x0 + 10, y0 + 10), (x0, y0 + 10), (x0, y0)):
        out.append('G1 X%.1f Y%.1f E0.5' % (x, y))
    return out


def _self_test_cases():
    head = ['; mixed_layering_shared_pass = 1', 'G90', 'M83', '; Z_HEIGHT: 0.2'] + _square(0, 0, 0.2, '1') + \
           ['; stop printing object, unique label id: 1'] + _square(12.5, 0, 0.2, '2') + \
           ['; stop printing object, unique label id: 2', 'G1 Z1', '; Z_HEIGHT: 0.4'] + _square(12.5, 0, 0.4, '2') + \
           ['; stop printing object, unique label id: 2', 'G1 Z1']
    visit = _square(0, 0, 0.32, '1')
    tail = ['; stop printing object, unique label id: 1', 'G1 Z1']
    return [
        ('clean', head + visit + tail, 0),
        # A travel at Z 0.32 across object 2.
        ('low travel', head + visit + ['G1 X17 Y5', 'G1 X5 Y5'] + tail, 1),
        # Level at Z 1 over object 2, then a Z-only move down to 0.32 there.
        ('Z-only descent', head + visit + ['G1 Z1', 'G1 X17 Y5', 'G1 Z0.32', 'G1 Z1', 'G1 X5 Y5', 'G1 Z0.32'] + tail, 1),
        # A full circle (start = end, so its chord is a point) whose far side reaches into object 2.
        ('arc', head + visit + ['G1 X9 Y5', 'G2 X9 Y5 I2 J0'] + tail, 1),
    ]


def self_test(margin, eps):
    import os
    import tempfile
    failed = 0
    for name, lines, want in _self_test_cases():
        fd, path = tempfile.mkstemp(suffix='.gcode')
        try:
            with os.fdopen(fd, 'w', encoding='utf-8', newline='\n') as f:
                f.write('\n'.join(lines) + '\n')
            code, _ = scan(path, margin, eps, 0, require_groups=True)
        finally:
            os.remove(path)
        ok = code == want
        failed += 0 if ok else 1
        print('SELFTEST %s %s (exit %d, expected %d)' % (name, 'ok' if ok else 'WRONG', code, want))
    print('SELFTEST %s' % ('PASS' if failed == 0 else 'FAIL'))
    return 0 if failed == 0 else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('files', nargs='*')
    ap.add_argument('--margin', type=float, default=1.5, help='footprint growth in mm (default 1.5)')
    ap.add_argument('--eps', type=float, default=0.002, help='Z tolerance in mm (default 0.002)')
    ap.add_argument('--max-report', type=int, default=20)
    ap.add_argument('--require-groups', action='store_true',
                    help='exit 2 (NO-GROUPS) for a file with the key on and no grouped layer')
    ap.add_argument('--self-test', action='store_true', help='scan built-in G-codes that must pass or fail, then the files')
    args = ap.parse_args()
    worst = 0
    if args.self_test:
        worst = self_test(args.margin, args.eps)
    elif not args.files:
        ap.error('no files')
    for f in args.files:
        try:
            code, _ = scan(f, args.margin, args.eps, args.max_report, args.require_groups)
        except OSError as ex:
            print('SCAN %s ERROR %s' % (f, ex))
            code = 2
        worst = max(worst, code)
    return worst


if __name__ == '__main__':
    sys.exit(main())
