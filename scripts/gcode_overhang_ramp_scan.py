#!/usr/bin/env python3
"""Acceleration near overhangs scan (overhang_ramp_acceleration, tests/design_overhang_speed_ramp.md section 10).

Walks a sliced G-code file and checks every outer wall above the first layer:
  steps    each speed step of 10 mm/s or more from or to a slowed stretch, and the whole stretch, is printed at the
           setting's acceleration or a lower one;
  long     outside the length the speed change needs (with the 25 % margin) the normal acceleration is in force;
  short    ... and inside that length (without the margin, and to within 10 mm/s) the lower one is.
A slowed stretch is a part of the wall 10 mm/s or more below the wall's own (highest) speed.

With --off <the same slice with the setting off> it also compares the two moves for moves: the same line, speeds and
flow, and the same acceleration everywhere but on outer walls. Only cuts in the outer walls and acceleration (and
pressure advance) lines may differ. Layer cooling follows the time estimate and may answer the few extra milliseconds
with other speeds: slice both with slow_down_for_layer_cooling = 0 for this check, or read the "speeds differ" count.

Usage: gcode_overhang_ramp_scan.py [--off off.gcode] [--accel N] [--max-report 10] [--self-test] [on.gcode ...]
--accel overrides the setting read from the config block (a file whose objects set it).
Exit code: 0 all pass, 1 a violation, 2 unreadable, no config block or the setting off.
"""

import argparse
import math
import re
import sys

MARGIN = 1.25
STEP = 10.0
MIN_GAP = 2.0  # two zones nearer to each other are one
OUTER = 'Outer wall'
WALLS = (OUTER, 'Overhang wall')
WORD = re.compile(r'([XYZEFIJ])([-+]?(?:\d+\.?\d*|\.\d+))')


class Move:
    __slots__ = ('x0', 'y0', 'x1', 'y1', 'z', 'e', 'speed', 'acc', 'role', 'layer', 'wall', 'length', 'line', 'obj', 'arc')

    def __init__(self, **k):
        for n, v in k.items():
            setattr(self, n, v)


def arc_length(x0, y0, x1, y1, i, j, ccw):
    cx, cy = x0 + i, y0 + j
    a0, a1 = math.atan2(y0 - cy, x0 - cx), math.atan2(y1 - cy, x1 - cx)
    turn = (a1 - a0) if ccw else (a0 - a1)
    if turn <= 1e-9:
        turn += 2 * math.pi
    return turn * math.hypot(i, j)


def parse(lines):
    """The XY moves in order and the config block. Moves with no travel between them have the same .wall number."""
    moves, config = [], {}
    x = y = z = e = f = 0.0
    acc = 0
    layer, wall = -1, 0
    role = ''
    obj = None
    relative_e = False
    in_config = False
    for number, raw in enumerate(lines, 1):
        line = raw.rstrip('\r\n')
        if line.startswith(';'):
            if line.startswith('; CONFIG_BLOCK_START'):
                in_config = True
            elif line.startswith('; CONFIG_BLOCK_END'):
                in_config = False
            elif in_config and ' = ' in line:
                key, value = line[2:].split(' = ', 1)
                config[key] = value
            elif line.startswith(';TYPE:'):
                role = line[6:]
            elif line.startswith('; FEATURE: '):
                role = line[11:]
            elif line.startswith(';LAYER_CHANGE') or line.startswith('; CHANGE_LAYER'):
                layer += 1
                wall += 1
            elif line.startswith('; start printing object, unique label id: '):
                obj = line.rsplit(' ', 1)[1]
            continue
        code = line.split(';', 1)[0].rstrip()
        if not code:
            continue
        if code.startswith('EXCLUDE_OBJECT_START'):
            obj = code.split('NAME=', 1)[-1]
            continue
        if code.startswith('M204'):
            m = re.search(r' [PS](\d+)', code)
            if m:
                acc = int(m.group(1))
            continue
        if code.startswith('SET_VELOCITY_LIMIT'):
            m = re.search(r' ACCEL=(\d+)', code)
            if m:
                acc = int(m.group(1))
            continue
        if code in ('M82', 'M83'):
            relative_e = code == 'M83'
            continue
        cmd = code.split(' ', 1)[0]
        if cmd not in ('G0', 'G1', 'G2', 'G3', 'G92'):
            continue
        w = {k: float(v) for k, v in WORD.findall(code[len(cmd):])}
        if cmd == 'G92':
            e = w.get('E', e)
            continue
        nx, ny, nz = w.get('X', x), w.get('Y', y), w.get('Z', z)
        f = w.get('F', f)
        de = 0.0
        if 'E' in w:
            de = w['E'] if relative_e else w['E'] - e
            e = w['E']
        arc = cmd in ('G2', 'G3')
        length = arc_length(x, y, nx, ny, w.get('I', 0.0), w.get('J', 0.0), cmd == 'G3') if arc else math.hypot(nx - x, ny - y)
        if length > 0:
            if de <= 0:
                wall += 1
            moves.append(Move(x0=x, y0=y, x1=nx, y1=ny, z=nz, e=de, speed=f / 60, acc=acc, role=role, layer=layer, wall=wall,
                              length=length, line=number, obj=obj, arc=arc))
        x, y, z = nx, ny, nz
    return moves, config


def outer_walls(moves):
    walls = {}
    for m in moves:
        if m.e > 0 and m.role in WALLS:
            walls.setdefault(m.wall, []).append(m)
    return [w for w in walls.values() if any(m.role == OUTER for m in w)]


def setting(config):
    """The acceleration of the setting, 0 when it is off."""
    value = config.get('overhang_ramp_acceleration', '0').split(',')[0]
    if value.endswith('%'):
        base = float(config.get('outer_wall_acceleration', '0').split(',')[0]) or float(config.get('default_acceleration', '0').split(',')[0])
        return int(math.floor(float(value[:-1]) * 0.01 * base + 0.5))
    return int(math.floor(float(value) + 0.5))


def check_walls(moves, ramp):
    count = dict(walls=0, zoned=0, steps=0, in_zone_mm=0.0, outer_mm=0.0, longest=0.0)
    bad = []
    walls = outer_walls(moves)
    fastest = max((m.speed for w in walls for m in w if m.role == OUTER and w[0].layer > 0), default=0.0)
    for wall in walls:
        if wall[0].layer <= 0:
            bad += [('first layer', m) for m in wall if m.acc == ramp]
            continue
        count['walls'] += 1
        own = max(m.speed for m in wall if m.role == OUTER)
        slowest = min(m.speed for m in wall)
        # Slowed all along: the wall's own speed is not in the file, so how far a zone may reach is not known.
        never_own = own < fastest - 1
        total = sum(m.length for m in wall)
        count['outer_mm'] += total
        slowed = [own - m.speed >= STEP - 0.02 for m in wall]
        if not any(slowed):
            continue
        count['zoned'] += 1
        # The same loop: a zone goes on across the seam. An open wall or a scarf joint has no such neighbour, and the
        # looser reading is right for it too.
        closed = math.hypot(wall[0].x0 - wall[-1].x1, wall[0].y0 - wall[-1].y1) < 0.5
        edges, pos = [], 0.0
        for i, m in enumerate(wall):
            if slowed[i] and (i == 0 or not slowed[i - 1]):
                edges.append((pos, m.speed))
            pos += m.length
            if slowed[i] and (i + 1 == len(wall) or not slowed[i + 1]):
                edges.append((pos, m.speed))
        pos = 0.0
        for i, m in enumerate(wall):
            if m.acc <= ramp:
                count['in_zone_mm'] += m.length
            if i and abs(m.speed - wall[i - 1].speed) >= STEP and (slowed[i] or slowed[i - 1]):
                count['steps'] += 1
                if max(m.acc, wall[i - 1].acc) > ramp:
                    bad.append(('step', m))
            if slowed[i]:
                if m.acc > ramp:
                    bad.append(('slowed stretch', m))
            else:
                # Points along the move: a long one can be in the zones of two stretches.
                n = max(1, int(m.length / 0.25))
                reach, spare = 0.0, 1e9
                for k in range(n + 1):
                    p = pos + m.length * k / n
                    near = [abs(p - edge - turn) for edge, _ in edges for turn in ((-total, 0.0, total) if closed else (0.0,))]
                    reach = max(reach, min(near))
                    for edge, speed in edges:
                        # A last rise of less than a step may be outside.
                        target = max(speed, m.speed - STEP)
                        spare = min(spare, abs(p - edge) - (target ** 2 - speed ** 2) / (2 * ramp))
                if m.acc <= ramp:
                    count['longest'] = max(count['longest'], reach)
                    if m.acc == ramp and not never_own and reach > (own * own - slowest * slowest) / (2 * ramp) * MARGIN + 0.11 + MIN_GAP / 2:
                        bad.append(('long', m))
                elif spare < -0.005:
                    bad.append(('short', m))
            pos += m.length
    return count, bad


def compare(off, on):
    """off's moves in on, outer wall moves possibly cut: differences as text, and the counts."""
    diffs, cuts, speeds, arcs, j = [], 0, 0, 0, 0
    for a in off:
        length = e = 0.0
        pieces = 0
        while True:
            if j == len(on):
                return diffs + ['line %d: the other file ends' % a.line], cuts, speeds, arcs
            b = on[j]
            j += 1
            pieces += 1
            length += b.length
            e += b.e
            if b.role != a.role or b.layer != a.layer:
                return diffs + ['line %d / %d: %s in layer %d, %s in layer %d' % (a.line, b.line, a.role, a.layer, b.role, b.layer)], cuts, speeds, arcs
            if abs(b.speed - a.speed) > 0.02:
                speeds += 1
            if a.role not in WALLS and a.acc != b.acc:
                diffs.append('line %d / %d: %s at %d, %d' % (a.line, b.line, a.role, a.acc, b.acc))
            if math.hypot(b.x1 - a.x1, b.y1 - a.y1) < 2e-3 and length > a.length - 0.02:
                break
            if length > a.length + 0.02 or a.role not in WALLS:
                return diffs + ['line %d / %d: the lines part' % (a.line, b.line)], cuts, speeds, arcs
        cuts += pieces - 1
        # An arc is written as the straight moves it was fitted to when a zone cuts its wall.
        arcs += a.arc and pieces > 1
        if abs(length - a.length) > (0.02 if a.arc else 2e-3) or abs(e - a.e) > 2e-5 * (pieces + 1) + (2e-3 * a.e if a.arc else 0):
            diffs.append('line %d / %d: length %.4f, %.4f, E %.5f, %.5f' % (a.line, b.line, a.length, length, a.e, e))
    if j != len(on):
        diffs.append('line %d: moves the other file has not' % on[j].line)
    return diffs, cuts, speeds, arcs


def merge_straight(moves):
    """For files with arcs: an arc that became straight moves has other points than its ends, and the straight moves of
    such a wall are compared as one. Joins the outer wall moves of one speed that follow each other."""
    out = []
    for m in moves:
        p = out[-1] if out else None
        if p is not None and m.e > 0 and p.e > 0 and m.role in WALLS and p.role == m.role and p.wall == m.wall and abs(p.speed - m.speed) < 1e-6:
            p.x1, p.y1, p.length, p.e = m.x1, m.y1, p.length + m.length, p.e + m.e
            p.arc = p.arc or m.arc
        else:
            out.append(Move(**{n: getattr(m, n) for n in Move.__slots__}))
    return out


def run(name, on_lines, off_lines, accel, max_report):
    on, config = parse(on_lines)
    ramp = accel or setting(config)
    if not on or not ramp:
        print('RAMP %s OFF' % name)
        return 2
    count, bad = check_walls(on, ramp)
    text = ''
    diffs = []
    if off_lines is not None:
        off = parse(off_lines)[0]
        if any(m.arc for m in off):
            off, on = merge_straight(off), merge_straight(on)
        diffs, cuts, speeds, _ = compare(off, on)
        text = ' compared=%d cuts=%d speeds_differ=%d differences=%d' % (len(off), cuts, speeds, len(diffs))
    print('RAMP %s %s accel=%d walls=%d zoned=%d steps=%d in_zone=%.0f%% longest=%.1fmm violations=%d%s' %
          (name, 'FAIL' if bad or diffs else 'PASS', ramp, count['walls'], count['zoned'], count['steps'],
           100 * count['in_zone_mm'] / max(count['outer_mm'], 1e-9), count['longest'], len(bad), text))
    for kind, m in bad[:max_report]:
        print('  line %d: %s: %s at %.0f mm/s, %d mm/s2, layer %d' % (m.line, kind, m.role, m.speed, m.acc, m.layer))
    for d in diffs[:max_report]:
        print('  ' + d)
    return 1 if bad or diffs else 0


def self_test():
    def wall(zone):
        """A 100 mm wall, slowed to 50 mm/s from 45 to 55 mm. zone: where 2000 mm/s2 begins and ends."""
        out = ['; overhang_ramp_acceleration', 'M83', ';LAYER_CHANGE', ';LAYER_CHANGE', 'G1 X0 Y0 Z0.4 F30000', ';TYPE:Outer wall', 'M204 S7000']
        points = sorted({45.0, 55.0, 100.0, *zone})
        x = 0.0
        for p in points:
            if x == 0.0 or x == 55.0:
                out.append('G1 F12000')
            if x == 45.0:
                out.append('G1 F3000')
            if zone and x == zone[0]:
                out.append('M204 S2000')
            if zone and x == zone[1]:
                out.append('M204 S7000')
            out.append('G1 X%g Y0 E%.5f' % (p, (p - x) * 0.03))
            x = p
        return out + ['; CONFIG_BLOCK_START', '; overhang_ramp_acceleration = 2000', '; CONFIG_BLOCK_END']
    lead = (200 ** 2 - 50 ** 2) / 4000 * MARGIN
    good = wall((round(45 - lead, 3), round(55 + lead, 3)))
    faster = [line.replace('G1 F12000', 'G1 F11000') for line in good]
    cases = [
        ('good', good, wall(()), 0),
        ('no zone', wall(()), None, 1),
        ('zone too short', wall((40.0, 60.0)), None, 1),
        ('zone too long', wall((20.0, 80.0)), None, 1),
        ('ends at the step', wall((round(45 - lead, 3), 55.0)), None, 1),
        ('more flow', [line.replace('E0.30000', 'E0.31000') for line in good], wall(()), 1),
        ('setting off', [line.replace('= 2000', '= 0') for line in good], None, 2),
    ]
    wrong = 0
    for name, on, off, expected in cases:
        got = run(name, on, off, 0, 2)
        if got != expected:
            wrong += 1
            print('SELFTEST %s: %d, expected %d' % (name, got, expected))
    speeds = compare(parse(wall(()))[0], parse(faster)[0])[2]
    if speeds == 0:
        wrong += 1
        print('SELFTEST another speed was not seen')
    print('SELFTEST %s' % ('FAIL' if wrong else 'PASS'))
    return 1 if wrong else 0


def read(path):
    with open(path, 'r', encoding='utf-8', errors='replace') as f:
        return f.readlines()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('files', nargs='*')
    ap.add_argument('--off')
    ap.add_argument('--accel', type=int, default=0)
    ap.add_argument('--max-report', type=int, default=10)
    ap.add_argument('--self-test', action='store_true')
    args = ap.parse_args()
    code = self_test() if args.self_test else 0
    if not args.files and not args.self_test:
        ap.error('no file given')
    for path in args.files:
        try:
            code = max(code, run(path, read(path), read(args.off) if args.off else None, args.accel, args.max_report))
        except OSError as error:
            print('RAMP %s UNREADABLE %s' % (path, error))
            code = 2
    return code


if __name__ == '__main__':
    sys.exit(main())
