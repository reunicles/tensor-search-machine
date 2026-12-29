# SPDX-License-Identifier: BSD-2-Clause
"""The drawings of document.py, as SVG. No drawing knows anything about the chip."""
import html

INK, SOFT, LINE, FILL, BLUE = "#1f2328", "#59636e", "#8a8f98", "#f3f4f6", "#dde9f8"
WIDE = 680


def esc(text):
    return html.escape(str(text), quote=True)


def svg(width, height, parts, label):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width:g} {height:g}" width="{width:g}" '
            f'height="{height:g}" role="img" aria-label="{esc(label)}">' + "".join(parts) + "</svg>")


def text(x, y, words, size=10.5, anchor="middle", weight=400, fill=INK, mono=False):
    family = ' font-family="DejaVu Sans Mono, monospace"' if mono else ""
    return (f'<text x="{x:g}" y="{y:g}" font-size="{size}" text-anchor="{anchor}" font-weight="{weight}" '
            f'fill="{fill}"{family}>{esc(words)}</text>')


def box(x, y, w, h, fill="#fff", stroke=LINE, radius=0, dash=False):
    return (f'<rect x="{x:g}" y="{y:g}" width="{w:g}" height="{h:g}" rx="{radius}" fill="{fill}" stroke="{stroke}"'
            + (' stroke-dasharray="4 3"' if dash else "") + "/>")


def line(x1, y1, x2, y2, stroke=LINE, dash=False):
    return (f'<line x1="{x1:g}" y1="{y1:g}" x2="{x2:g}" y2="{y2:g}" stroke="{stroke}"'
            + (' stroke-dasharray="3 3"' if dash else "") + "/>")


def arrow(points, stroke=INK):
    """A line through the points, with a head at the last one."""
    (x0, y0), (x1, y1) = points[-2:]
    length = max(((x1 - x0) ** 2 + (y1 - y0) ** 2) ** 0.5, 0.01)
    ux, uy = (x1 - x0) / length, (y1 - y0) / length
    path = " ".join(f"{x:g},{y:g}" for x, y in points)
    head = " ".join(f"{x:g},{y:g}" for x, y in (
        (x1, y1), (x1 - 7 * ux - 3.2 * uy, y1 - 7 * uy + 3.2 * ux), (x1 - 7 * ux + 3.2 * uy, y1 - 7 * uy - 3.2 * ux)))
    return (f'<polyline points="{path}" fill="none" stroke="{stroke}"/><polygon points="{head}" fill="{stroke}"/>')


def wide(words, size=10.5, mono=False):
    return len(str(words)) * size * (0.61 if mono else 0.56)


def bits(fields, width, constants=False):
    """fields are (name, high, low). 32 bits to a line, bit 0 on the right, unused bits grey."""
    left, cell, parts, y = 8, (WIDE - 16) / 32, [], 4
    lines = range((width - 1) // 32, -1, -1)
    used = [n for n in lines if any(low // 32 <= n <= high // 32 for _, high, low in fields)]
    for n in used:
        top_bit = min(width, (n + 1) * 32) - 1
        shown = top_bit - n * 32 + 1
        x_of = lambda bit: left + (31 - (bit - n * 32)) * cell      # the left edge of a bit
        parts.append(box(x_of(top_bit), y + 12, shown * cell, 24, FILL))
        narrow = []
        for name, high, low in fields:
            if low // 32 > n or high // 32 < n:
                continue
            high, low = min(high, top_bit), max(low, n * 32)
            x, w = x_of(high), (high - low + 1) * cell
            parts.append(box(x, y + 12, w, 24, "#fff" if constants and set(name) <= {"0", "1"} else BLUE, INK))
            parts.append(text(x + 2, y + 9, high, 7.5, "start", fill=SOFT))
            if high != low:
                parts.append(text(x + w - 2, y + 9, low, 7.5, "end", fill=SOFT))
            if wide(name, 9.5, True) <= w - 3:
                parts.append(text(x + w / 2, y + 27.5, name, 9.5, mono=True))
            else:
                narrow.append((x + w / 2, name))
        # Labels below: on the left side they hang to the right of their line, elsewhere to the left.
        depth = 0
        for side in (sorted(p for p in narrow if p[0] < wide(p[1], 9.5, True) + 14)[::-1],
                     sorted(p for p in narrow if p[0] >= wide(p[1], 9.5, True) + 14)):
            hang = "start" if side and side[0][0] < wide(side[0][1], 9.5, True) + 14 else "end"
            for level, (x, name) in enumerate(side):
                end = y + 47 + level * 13
                parts.append(f'<polyline points="{x:g},{y + 36:g} {x:g},{end - 3:g} {x + (4 if hang == "start" else -4):g},{end - 3:g}" fill="none" stroke="{LINE}"/>')
                parts.append(text(x + (6 if hang == "start" else -6), end, name, 9.5, hang, mono=True))
                depth = max(depth, level + 1)
        y += 44 + depth * 13
    return svg(WIDE, y, parts, "Bits of the register: " + ", ".join(f"{n} {h}:{l}" for n, h, l in fields))


def memory(members):
    """members are (name, offset, bytes). Eight bytes to a line, the lowest address on the right."""
    left, cell, parts, y = 60, (WIDE - 68) / 8, [], 16
    parts += [text(left + (7 - b + 0.5) * cell, 10, f"+{b}", 8, fill=SOFT) for b in range(8)]
    size = max(offset + n for _, offset, n in members)
    for at in range(0, size, 8):
        parts.append(text(left - 8, y + 16, f"0x{at:02x}", 9, "end", fill=SOFT, mono=True))
        parts.append(box(left, y, 8 * cell, 24, FILL))
        for name, offset, n in members:
            if at <= offset < at + 8:
                x = left + (8 - (offset - at) - n) * cell
                parts += [box(x, y, n * cell, 24, BLUE, INK), text(x + n * cell / 2, y + 15.5, name, 9.5, mono=True)]
        y += 24
    return svg(WIDE, y + 4, parts, "Layout in memory: " + ", ".join(f"{n} at {o}" for n, o, _ in members))


def stages(steps, failed):
    """A chain of (from, to). Any step can end in the failed state instead."""
    order = [steps[0][0]]
    while (after := dict(steps)[order[-1]]) != order[-1]:
        order.append(after)
    gap = 26
    w = (WIDE - 8 - gap * (len(order) - 1)) / len(order)
    parts, bus = [], 78
    for i, name in enumerate(order):
        x = 4 + i * (w + gap)
        last = i == len(order) - 1
        parts += [box(x, 16, w, 34, BLUE if last else "#fff", INK, 6), text(x + w / 2, 37, name, 9)]
        if not last:
            parts.append(arrow([(x + w, 33), (x + w + gap, 33)]))
            parts.append(line(x + w / 2, 50, x + w / 2, bus, SOFT))
    end = 4 + (len(order) - 2) * (w + gap) + w / 2
    middle = WIDE / 2
    parts += [line(4 + w / 2, bus, end, bus, SOFT), arrow([(middle, bus), (middle, 102)], SOFT),
              box(middle - w / 2, 102, w, 30, FILL, INK, 6), text(middle, 121, failed, 9),
              text(middle + w / 2 + 10, 121, "if the step did not work. Only a reset leaves this state", 9, "start", fill=SOFT)]
    return svg(WIDE, 138, parts, "Stages: " + ", ".join(order) + ". A step that does not work ends in " + failed)


def sequence(lines):
    """First line: who takes part, with | between. Then "A > B: words", "A: words" or "-- words"."""
    who = [w.strip() for w in lines[0].split("|")]
    step = WIDE / len(who)
    x = {name: step * (i + 0.5) for i, name in enumerate(who)}
    parts, y = [], 44
    for entry in lines[1:]:
        if entry.startswith("--"):
            y += 6
            parts += [line(4, y, WIDE - 4, y, LINE, True), text(8, y + 13, entry[2:].strip(), 9.5, "start", 600, SOFT)]
            y += 22
            continue
        ends, words = (p.strip() for p in entry.split(":", 1))
        if ">" in ends:
            a, b = (x[p.strip()] for p in ends.split(">"))
            span = abs(a - b)
            parts.append(arrow([(a, y + 14), (b, y + 14)]))
            at = min(max((a + b) / 2, wide(words, 9.5) / 2 + 4), WIDE - wide(words, 9.5) / 2 - 4)
            parts.append(text(at, y + 9, words, 9.5))
            y += 25
        else:
            at, w = x[ends], wide(words, 9.5) + 12
            left = min(max(at - w / 2, 2), WIDE - w - 2)
            parts += [box(left, y + 1, w, 19, FILL, LINE, 4), text(left + w / 2, y + 14, words, 9.5)]
            y += 27
    heads = [line(at, 30, at, y + 4, LINE, True) for at in x.values()]
    heads += [p for name, at in x.items() for p in (box(at - step * 0.42, 4, step * 0.84, 26, BLUE, INK, 5), text(at, 21, name, 10, weight=600))]
    halo = [p.replace("<text ", '<text paint-order="stroke" stroke="#fff" stroke-width="3" ', 1) if p.startswith("<text") else p for p in parts]
    return svg(WIDE, y + 8, heads + halo, "Sequence between " + ", ".join(who))


def timeline(lines):
    """First line: end | unit. Then "from to: words" for a bar and "at: words" for a mark."""
    end, unit = (p.strip() for p in lines[0].split("|"))
    left, right = 16, WIDE - 60
    x = lambda t: left + (right - left) * float(t) / float(end)
    bars = [entry.split(":", 1) for entry in lines[1:] if len(entry.split(":", 1)[0].split()) == 2]
    marks = [entry.split(":", 1) for entry in lines[1:] if len(entry.split(":", 1)[0].split()) == 1]
    parts, y = [], 6
    base = 6 + 24 * len(bars) + 6
    for i, (span, words) in enumerate(bars):
        a, b = (x(t) for t in span.split())
        parts.append(box(a, y, max(b - a, 2), 18, BLUE, INK, 2))
        words = words.strip()
        inside = wide(words, 9.5) < b - a - 8
        after = b + 6 + wide(words, 9.5) < WIDE
        parts.append(text(*((a + 6, y + 13, words, 9.5, "start") if inside else (b + 6, y + 13, words, 9.5, "start") if after
                            else (a - 6, y + 13, words, 9.5, "end"))))
        y += 24
    parts.append(line(left, base, right, base, INK))
    for t in range(0, int(float(end)) + 1, 5 if float(end) <= 30 else 20):
        parts += [line(x(t), base, x(t), base + 5, INK), text(x(t), base + 16, f"{t}" + (f" {unit}" if t == 0 else ""), 8.5, fill=SOFT)]
    y = base + 34
    for i, (at, words) in enumerate(marks):
        words = words.strip()
        flip = x(at) + wide(words, 9.5) + 8 > WIDE
        parts += [line(x(at), 2, x(at), y - 3, "#b42318", True),
                  text(x(at) + (-5 if flip else 5), y, words, 9.5, "end" if flip else "start", 600, "#b42318")]
        y += 15
    return svg(WIDE, y - 6, parts, "Time line in " + unit)


def states(lines):
    """"NAME x y: words" places a state on a 0 to 100 grid. "A > B: words" joins two."""
    w, h, places, parts = 168, 44, {}, []
    joins = [entry for entry in lines if ">" in entry.split(":", 1)[0]]
    for entry in lines:
        if entry in joins:
            continue
        name, words = entry.split(":", 1)
        name, px, py = name.rsplit(None, 2)
        places[name] = (4 + (WIDE - 8 - w) * float(px) / 100, 14 + float(py) * 1.9, words.strip())
    height = max(y for _, y, _ in places.values()) + h + 16
    pairs = [tuple(p.strip() for p in entry.split(":", 1)[0].split(">")) for entry in joins]
    for entry in joins:
        ends, words = (p.strip() for p in entry.split(":", 1))
        a, b = (p.strip() for p in ends.split(">"))
        ax, ay, _ = places[a]
        bx, by, _ = places[b]
        shift = 9 if (b, a) in pairs else 0        # room for the way back
        if abs(ay - by) < 5:                                   # side by side
            right = bx > ax
            y = ay + h / 2 + (-shift if right else shift)
            parts.append(arrow([(ax + w if right else ax, y), (bx if right else bx + w, y)]))
            parts.append(text((ax + bx + w) / 2, y - 5 if right or not shift else y + 13, words, 9.5))
        elif abs(ax - bx) < 5:                                 # above each other
            down = by > ay
            x = ax + w / 2 + (-shift if down else shift)
            parts.append(arrow([(x, ay + h if down else ay), (x, by if down else by + h)]))
            parts.append(text(x + (-6 if down and shift else 6), (ay + by + h) / 2 + 3, words, 9.5, "end" if down and shift else "start"))
        else:                                                  # down first, then along to the side
            x, y = ax + w / 2, by + h / 2
            edge = bx if bx > ax else bx + w
            parts.append(arrow([(x, ay + h if by > ay else ay), (x, y), (edge, y)]))
            parts.append(text((edge + x) / 2, y - 5, words, 9.5))
    for name, (x, y, words) in places.items():
        parts += [box(x, y, w, h, BLUE if words.endswith("*") else "#fff", INK, 8), text(x + w / 2, y + 19, name, 10.5, weight=600),
                  text(x + w / 2, y + 34, words.rstrip("*").strip(), 9, fill=SOFT)]
    return svg(WIDE, height, parts, "States: " + ", ".join(places))
