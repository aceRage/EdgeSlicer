#!/usr/bin/env python3
"""Acceleration near overhangs scan (overhang_ramp_acceleration, tests/design_overhang_speed_ramp.md section 10).

Walks a sliced G-code file and checks every outer wall above the first layer. A slowed stretch is a part of the wall 10 mm/s
or more below the wall's own (highest) speed. A speed step is any change of more than 1 mm/s into, inside or out of one.
  step     each speed step has the setting's acceleration or a lower one on both sides;
  short    ... and has it on its fast side for as long as the speed change needs (to within 10 mm/s);
  long     no other part of the wall has it: not beyond that length with its margin of 25 % (at least 1 mm on both sides
           of the step), except between two such parts less than 5 mm apart.
A speed change ends at a hard corner: one the printer takes no faster than the head is, at the setting's acceleration, at the
last speed step in front of it. The scan works the corners out from the moves and the jerk in the config block. "cut_leads" counts the speed changes that end at one.
"accel_lines" are the lines per layer that set an acceleration, the whole file through.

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

# As in GCode/OverhangRamp.hpp.
MIN_ACCELERATION = 500.0
SLOWED = 10.0
STEP = 1.0
MARGIN = 1.25
PAD = 1.0
MIN_GAP = 5.0  # two zones nearer to each other are one
MIN_CORNER_MOVE = 0.05
ROUNDING = 0.0015  # how far the length of a move with three decimals can be from the slicer's own
OUTER = 'Outer wall'
WALLS = (OUTER, 'Overhang wall')
WORD = re.compile(r'([XYZEFIJ])([-+]?(?:\d+\.?\d*|\.\d+))')


class Move:
    __slots__ = ('x0', 'y0', 'x1', 'y1', 'z', 'e', 'speed', 'acc', 'role', 'layer', 'wall', 'length', 'line', 'obj', 'arc', 'd0', 'd1', 'width')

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


def directions(x0, y0, x1, y1, w, cmd):
    """The directions at the start and at the end of a move, None for one too short to have one."""
    if cmd in ('G2', 'G3'):
        i, j = w.get('I', 0.0), w.get('J', 0.0)
        r = math.hypot(i, j)
        if r > 0:
            turn = 1 if cmd == 'G3' else -1
            ex, ey = x1 - x0 - i, y1 - y0 - j
            q = math.hypot(ex, ey) or 1.0
            return (turn * j / r, -turn * i / r), (-turn * ey / q, turn * ex / q)
    length = math.hypot(x1 - x0, y1 - y0)
    d = ((x1 - x0) / length, (y1 - y0) / length) if length >= MIN_CORNER_MOVE - ROUNDING else None
    return d, d


def parse(lines):
    """The XY moves in order and the config block. Moves with no travel between them have the same .wall number."""
    moves, config = [], {}
    x = y = z = e = f = 0.0
    acc, width = 0, 0.42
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
            elif line.startswith((';WIDTH:', '; LINE_WIDTH: ')):
                width = float(line.split(':', 1)[1])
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
            d0, d1 = directions(x, y, nx, ny, w, cmd)
            moves.append(Move(x0=x, y0=y, x1=nx, y1=ny, z=nz, e=de, speed=f / 60, acc=acc, role=role, layer=layer, wall=wall,
                              length=length, line=number, obj=obj, arc=arc, d0=d0, d1=d1, width=width))
        x, y, z = nx, ny, nz
    return moves, config


def outer_walls(moves):
    walls = {}
    for m in moves:
        if m.e > 0 and m.role in WALLS:
            walls.setdefault(m.wall, []).append(m)
    return [w for w in walls.values() if any(m.role == OUTER for m in w)]


def number(config, key):
    """The highest value of an option with one or more values, 0 without it."""
    values = [v for v in config.get(key, '').replace('%', '').split(',') if v and v != 'nil']
    return max((float(v) for v in values), default=0.0)


def wall_acceleration(config):
    """The highest acceleration of an outer wall, its overhang walls included."""
    wall = number(config, 'outer_wall_acceleration') or number(config, 'default_acceleration')
    bridge = number(config, 'bridge_acceleration') * (0.01 * wall if '%' in config.get('bridge_acceleration', '') else 1.0)
    return max(wall, bridge)


def setting(config):
    """The acceleration of the setting, 0 when it is off or not lower than the wall's own."""
    value = config.get('overhang_ramp_acceleration', '0').split(',')[0]
    if float(value.rstrip('%')) <= 0:
        return 0
    if value.endswith('%'):
        base = float(config.get('outer_wall_acceleration', '0').split(',')[0]) or float(config.get('default_acceleration', '0').split(',')[0])
        value = float(value[:-1]) * 0.01 * base
    value = int(math.floor(max(float(value), MIN_ACCELERATION) + 0.5))
    return 0 if 0 < wall_acceleration(config) <= value else value


def corner_jerk(config):
    """The speed the printer takes a 90 degree corner at, 0 when the file does not tell."""
    if config.get('gcode_flavor') == 'marlin2' and number(config, 'machine_max_junction_deviation') > 0:
        return math.sqrt(wall_acceleration(config) * number(config, 'machine_max_junction_deviation') / (math.sqrt(2) - 1))
    if number(config, 'default_jerk') > 0:
        return max(number(config, 'default_jerk'), number(config, 'outer_wall_jerk'))
    return max(number(config, 'machine_max_jerk_x'), number(config, 'machine_max_jerk_y'))


def corner_speed(change, jerk):
    """The highest speed at a corner. change: the length of the difference of the two directions."""
    if change <= 1e-6:
        return math.inf
    half = math.sqrt(max(0.0, 1 - min(change, 2.0) ** 2 / 4))
    # The faster one of the classic jerk rule and Klipper's junction deviation.
    return jerk * max(math.sqrt(2) / change, math.sqrt((math.sqrt(2) - 1) * half / max(1 - half, 1e-12)))


def corner_speeds(wall, closed, jerk):
    """Per move, the lowest and the highest value of the speed at which the printer takes the corner at its start. The slicer
    has more decimals than the file: on a short move the third one turns the direction by some degrees, and a move of about
    MIN_CORNER_MOVE can be one the slicer reads as a corner or not."""
    low, high = [math.inf] * len(wall), [0.0] * len(wall)
    for shortest in (MIN_CORNER_MOVE - ROUNDING, MIN_CORNER_MOVE + ROUNDING):
        moves = [(i, m) for i, m in enumerate(wall) if m.d0 and m.length >= shortest]
        speeds = {}
        for k, (i, m) in enumerate(moves):
            if jerk > 0 and (k or closed):
                before = moves[k - 1][1]
                change = math.hypot(m.d0[0] - before.d1[0], m.d0[1] - before.d1[1])
                error = ROUNDING * (1 / m.length + 1 / before.length)
                speeds[i] = corner_speed(change + error, jerk), corner_speed(change - error, jerk)
        for i in range(len(wall)):
            a, b = speeds.get(i, (math.inf, math.inf))
            low[i], high[i] = min(low[i], a), max(high[i], b)
    return low, high


def speed_steps(wall, closed, slowed, corners, ramp):
    """The speed steps of the slowed stretches: (position, 1 when the fast side is after it, else -1, the slow speed, how far
    the lower acceleration may reach there, how far it must at most, whether a hard corner ends it)."""
    n = len(wall)
    twice = 2 if closed else 1
    # The squared speed the head can have where it leaves a move, and (backwards) where it enters one.
    leave = [m.speed ** 2 for m in wall]
    enter = list(leave)
    for k in range(1, twice * n):
        i, b = k % n, n - 1 - k % n
        leave[i] = min(wall[i].speed ** 2, leave[i - 1] + 2 * ramp * wall[i].length)
        enter[b] = min(wall[b].speed ** 2, enter[(b + 1) % n] + 2 * ramp * wall[b].length)
    steps, pos = [], 0.0
    for i, m in enumerate(wall):
        before = wall[i - 1]
        if (i or closed) and abs(m.speed - before.speed) > STEP + 0.02 and (slowed[i] or slowed[i - 1]):
            up = m.speed > before.speed
            slow = min(m.speed, before.speed)
            head = leave[i - 1] if up else enter[i]
            reach = (max(w.speed for w in wall) ** 2 - slow ** 2) / (2 * ramp)
            walked, may, must, cut, hard = 0.0, None, math.inf, False, math.inf
            level = own = math.sqrt(head)
            for k in range(n):
                j = i + k if up else i - 1 - k
                if not closed and not 0 <= j < n:
                    break
                if k:
                    # The next speed step on the way: the head is faster by then.
                    a, b = (j - 1) % n if up else (j + 1) % n, j % n
                    if wall[b].speed > wall[a].speed + STEP + 0.02:
                        level = max(level, math.sqrt(leave[a] if up else enter[a]))
                corner = j % n if up else (j + 1) % n
                # A corner so near the limit that the rounding decides is given to the slicer's reading, whichever it was.
                if corners[0][corner] <= math.sqrt(level ** 2 + 4 * ramp * ROUNDING) and walked < must:
                    must, cut = walked, True
                if corners[1][corner] <= math.sqrt(max(own ** 2 - 4 * ramp * ROUNDING, 0.0)):
                    hard = walked
                    break
                if may is None:
                    need = (wall[j % n].speed ** 2 - head) / (2 * ramp)
                    if need <= wall[j % n].length:
                        may = max(MARGIN * (walked + max(need, 0.0)), PAD)
                    head += 2 * ramp * wall[j % n].length
                walked += wall[j % n].length
                if may is not None and walked >= max(may, reach):
                    break
            may = max(MARGIN * walked, PAD) if may is None else may
            steps.append((pos, 1 if up else -1, slow, min(may, hard), must, cut))
        pos += m.length
    return steps


def allowed_zones(steps, total, closed, snap):
    zones = []
    for at, side, _, may, _, _ in steps:
        if may <= 0:
            continue
        start, end = (at - PAD, at + may) if side > 0 else (at - may, at + PAD)
        zones += [(start + turn, end + turn) for turn in ((-total, 0.0, total) if closed else (0.0,))]
    merged = []
    for start, end in sorted(zones):
        if merged and start - merged[-1][1] < MIN_GAP + 2 * snap:
            merged[-1][1] = max(merged[-1][1], end)
        else:
            merged.append([start, end])
    return merged


def check_walls(moves, ramp, jerk, first_layer=0):
    """first_layer: the first layer's own acceleration, which can be the one of the setting."""
    count = dict(walls=0, zoned=0, steps=0, cut_leads=0, in_zone_mm=0.0, outer_mm=0.0, longest=0.0)
    bad = []
    walls = outer_walls(moves)
    fastest = max((m.speed for w in walls for m in w if m.role == OUTER and w[0].layer > 0), default=0.0)
    for wall in walls:
        if wall[0].layer <= 0:
            bad += [('first layer', m) for m in wall if m.acc == ramp != first_layer]
            continue
        count['walls'] += 1
        own = max(m.speed for m in wall if m.role == OUTER)
        # Slowed all along: the wall's own speed is not in the file, so not every slowed stretch in it is known.
        never_own = own < fastest - 1
        total = sum(m.length for m in wall)
        count['outer_mm'] += total
        slowed = [own - m.speed >= SLOWED - 0.02 for m in wall]
        if not any(slowed):
            if not never_own:
                bad += [('long', m) for m in wall if m.acc == ramp]
            continue
        # The same loop: a zone goes on across the seam. An open wall or a scarf joint has no such neighbour, and the
        # looser reading is right for it too.
        closed = math.hypot(wall[0].x0 - wall[-1].x1, wall[0].y0 - wall[-1].y1) < 0.5
        corners = corner_speeds(wall, closed, jerk)
        steps = speed_steps(wall, closed, slowed, corners, ramp)
        # A zone edge moves to the end of a move within a quarter of the line width.
        snap = 0.25 * max(m.width for m in wall) + 2 * ROUNDING
        zones = allowed_zones(steps, total, closed, snap)
        count['zoned'] += any(m.acc <= ramp for m in wall)
        count['steps'] += len(steps)
        count['cut_leads'] += sum(step[5] for step in steps)
        pos = 0.0
        for i, m in enumerate(wall):
            if m.acc <= ramp:
                count['in_zone_mm'] += m.length
            # The step at the start of the move. The one across the seam has a travel in between.
            if i and any(abs(at - pos) < 1e-9 and must > 0 for at, _, _, _, must, _ in steps) and max(m.acc, wall[i - 1].acc) > ramp:
                bad.append(('step', m))
            n = max(1, int(m.length / 0.25))
            points = [pos + m.length * k / n for k in range(n + 1)]
            if m.acc == ramp and not never_own:
                if any(all(p < start - snap or p > end + snap for start, end in zones) for p in points):
                    bad.append(('long', m))
            elif m.acc > ramp:
                spare = 1e9
                for at, side, slow, _, must, _ in steps:
                    # A last rise of less than 10 mm/s may be outside.
                    target = max(slow, m.speed - SLOWED)
                    need = min((target ** 2 - slow ** 2) / (2 * ramp), must)
                    for turn in ((-total, 0.0, total) if closed else (0.0,)):
                        # The part of the move on the fast side of the step.
                        near, far = sorted((side * (pos - at - turn), side * (pos + m.length - at - turn)))
                        if far > 1e-6:
                            spare = min(spare, max(near, 0.0) - need)
                if spare < -0.005:
                    bad.append(('short', m))
            pos += m.length
        run = 0.0
        for m in wall:
            run = run + m.length if m.acc <= ramp else 0.0
            count['longest'] = max(count['longest'], run)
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


def accel_lines(lines):
    """Lines per layer that set a print acceleration."""
    layers = sum(line.startswith((';LAYER_CHANGE', '; CHANGE_LAYER')) for line in lines)
    return sum(bool(re.match(r'M204 .*[PS]\d|SET_VELOCITY_LIMIT .*ACCEL=', line)) for line in lines) / max(layers, 1)


def run(name, on_lines, off_lines, accel, max_report):
    on, config = parse(on_lines)
    ramp = accel or setting(config)
    if not on or not ramp:
        print('RAMP %s OFF' % name)
        return 2
    count, bad = check_walls(on, ramp, corner_jerk(config), number(config, 'initial_layer_acceleration'))
    text = ' accel_lines=%.1f' % accel_lines(on_lines)
    diffs = []
    if off_lines is not None:
        off = parse(off_lines)[0]
        diffs, cuts, speeds, arcs = compare(off, on)
        text += ' (off %.1f) compared=%d cuts=%d arcs_cut=%d speeds_differ=%d differences=%d' % (accel_lines(off_lines), len(off), cuts, arcs, speeds, len(diffs))
    print('RAMP %s %s accel=%d walls=%d zoned=%d steps=%d cut_leads=%d in_zone=%.0f%% longest=%.1fmm violations=%d%s' %
          (name, 'FAIL' if bad or diffs else 'PASS', ramp, count['walls'], count['zoned'], count['steps'], count['cut_leads'],
           100 * count['in_zone_mm'] / max(count['outer_mm'], 1e-9), count['longest'], len(bad), text))
    for kind, m in bad[:max_report]:
        print('  line %d: %s: %s at %.0f mm/s, %d mm/s2, layer %d' % (m.line, kind, m.role, m.speed, m.acc, m.layer))
    for d in diffs[:max_report]:
        print('  ' + d)
    return 1 if bad or diffs else 0


def self_test():
    def wall(zones, speeds=((45.0, 200), (55.0, 50), (100.0, 200)), turns=(), setting='2000', arc=None):
        """A 100 mm wall, slowed to 50 mm/s from 45 to 55 mm. zones: where 2000 mm/s2 begins and ends. turns: where the
        wall turns, and by how many degrees. arc: the end of a half circle in front of it, written as an arc or, 'cut', as straight moves."""
        out = ['M83', ';LAYER_CHANGE', ';LAYER_CHANGE', 'G1 X0 Y0 Z0.4 F30000', ';TYPE:Outer wall', 'M204 S7000']
        points = sorted({p for p, _ in speeds} | {p for zone in zones for p in zone} | {at for at, _ in turns})
        x, speed, acc, px, py, heading = 0.0, 0, 7000, 0.0, 0.0, 0.0
        for p in points:
            now = next(v for end, v in speeds if p <= end + 1e-9)
            here = 2000 if any(start - 1e-9 <= x and p <= end + 1e-9 for start, end in zones) else 7000
            if now != speed:
                out.append('G1 F%d' % (now * 60))
            if here != acc:
                out.append('M204 S%d' % here)
            speed, acc = now, here
            px, py = px + (p - x) * math.cos(heading), py + (p - x) * math.sin(heading)
            out.append('G1 X%.3f Y%.3f E%.5f' % (px, py, (p - x) * 0.03))
            heading += math.radians(sum(by for at, by in turns if at == p))
            x = p
        if arc:
            end = 100.0
            steps = [math.pi * k / 16 for k in range(17)]
            out += (['G3 X%.3f Y4 I0 J2 E%.5f' % (end, 2 * math.pi * 0.03)] if arc == 'arc' else
                    ['G1 X%.3f Y%.3f E%.5f' % (end + 2 * math.sin(t), 2 - 2 * math.cos(t), 2 * math.pi * 0.03 / 16) for t in steps[1:]])
        return out + ['; CONFIG_BLOCK_START', '; overhang_ramp_acceleration = ' + setting, '; machine_max_jerk_x = 9,9',
                      '; outer_wall_acceleration = 7000', '; CONFIG_BLOCK_END']
    lead = (200 ** 2 - 50 ** 2) / 4000 * MARGIN
    before, after = (round(45 - lead, 3), 46.0), (54.0, round(55 + lead, 3))
    good = wall((before, after))
    faster = [line.replace('G1 F12000', 'G1 F11000') for line in good]
    # Eight steps of 9 mm/s: none is a big one, together they are.
    stairs = tuple((40.0 + 0.5 * k, 200 - 9 * k) for k in range(9)) + ((60.0, 128), (100.0, 200))
    stairs_after = (59.0, round(60 + (200 ** 2 - 128 ** 2) / 4000 * MARGIN, 3))
    late = ((45.0, 200), (55.0, 50), (55.5, 100), (100.0, 200))
    cases = [
        ('good', good, wall(()), 0),
        ('no zone', wall(()), None, 1),
        ('zone too short', wall(((40.0, 46.0), (54.0, 60.0))), None, 1),
        ('zone too long', wall(((20.0, 46.0), (54.0, 80.0))), None, 1),
        ('zone through the whole stretch', wall(((before[0], after[1]),)), None, 1),
        ('ends at the step', wall((before, (54.0, 55.0))), None, 1),
        ('begins at the step', wall((before, (55.0, after[1]))), None, 1),
        ('many small steps', wall(((36.2, 44.5), stairs_after), stairs), None, 0),
        ('many small steps, no zone', wall((stairs_after,), stairs), None, 1),
        ('ends at a hard corner', wall((before, (54.0, 58.0)), turns=((58.0, 90),)), None, 0),
        ('goes on behind a hard corner', wall((before, after), turns=((58.0, 90),)), None, 1),
        ('ends in front of a hard corner', wall((before, (54.0, 56.5)), turns=((58.0, 90),)), None, 1),
        ('hard corner at the step', wall((before,), turns=((55.0, 90),)), None, 0),
        # 50, 100, 200 mm/s. The head has only 67 of the 100 mm/s at the second step, and the corner there is taken at 90.
        ('soft corner behind a hard one', wall((before, (54.5, 66.586)), late, ((55.0, 90), (55.5, 10))), None, 0),
        ('soft corner behind a hard one, no zone', wall((before,), late, ((55.0, 90), (55.5, 10))), None, 1),
        # A corner at the step in front of a very short move. The slicer reads it from 0.05 mm on, which 0.0495 may have been.
        ('corner in front of a 0.0495 mm move', wall((before,), turns=((55.0, 25), (55.0495, 90))), None, 0),
        ('corner in front of a 0.045 mm move', wall((before,), turns=((55.0, 25), (55.045, 90))), None, 1),
        ('corner behind a 0.1 mm move', wall((before,), turns=((55.1, 90),)), None, 1),
        ('ends at a soft corner behind a short move', wall((before, (54.0, 55.2)), turns=((55.2, 12),)), None, 1),
        ('more flow', [line.replace('E0.03000', 'E0.04000') for line in good], wall(()), 1),
        ('arc written as straight moves', wall((before, after), arc='cut'), wall((), arc='arc'), 0),
        ('another line in front of an arc', [line.replace('X100.000 Y0.000', 'X100.000 Y0.030') for line in wall((before, after), arc='cut')],
         wall((), arc='arc'), 1),
        ('not lower than the wall', wall((), setting='7000'), None, 2),
        ('setting off', wall((before, after), setting='0'), None, 2),
        ('percentage', wall((before, after), setting='28.5714%'), None, 0),
    ]
    wrong = 0
    for name, on, off, expected in cases:
        got = run(name, on, off, 0, 2)
        if got != expected:
            wrong += 1
            print('SELFTEST %s: %d, expected %d' % (name, got, expected))
    if setting({'overhang_ramp_acceleration': '30'}) != 500 or setting({'overhang_ramp_acceleration': '1%', 'outer_wall_acceleration': '7000'}) != 500:
        wrong += 1
        print('SELFTEST the lowest acceleration')
    _, cuts, _, arcs = compare(parse(wall((), arc='arc'))[0], parse(wall((before, after), arc='cut'))[0])
    if (cuts, arcs) != (4 + 15, 1):
        wrong += 1
        print('SELFTEST cuts beside an arc: %d, %d' % (cuts, arcs))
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
