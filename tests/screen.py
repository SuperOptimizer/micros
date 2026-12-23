"""screen.py: what is written on a machine's screen, read from a picture of it (QEMU's `screendump`) with the kernel's own font (kernel/fbcon.c)."""
import os
import re

here = os.path.dirname(os.path.abspath(__file__))
src = open(os.path.join(here, "..", "kernel", "fbcon.c")).read()
src = src[src.index("font[95][8]"):]
rows_of = [tuple(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", g)) for g in re.findall(r"\{((?:0x[0-9a-f]{2}, ){7}0x[0-9a-f]{2})\}", src)[:95]]
FONT = {g: chr(32 + i) for i, g in reversed(list(enumerate(rows_of)))}


def letter(cell):
    """eight rows of eight dots: the character, its two colours, and whether there is a line under it (a cursor; or a lone `_`, which looks the same)"""
    seen = {d for row in cell[:7] for d in row}
    found = (None, None, False)
    for bg in seen:  # one of the two is the ground: whichever makes a letter
        g = tuple(sum((d != bg) << x for x, d in enumerate(row)) for row in cell)
        for g, line in (g, False), (g[:7] + (0,), g[7] == 255), (g[:7] + (0x1f,), g[7] == 255):
            if g in FONT and found[0] in (None, " "):
                found = FONT[g], (next(iter(seen - {bg}), None), bg), line
    return found


def read(ppm):
    """The lines, without the blanks at their ends; the colours (text, ground) of every cell; and where there is a line under one."""
    data = open(ppm, "rb").read()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    if not m or len(data) < m.end() + int(m[1]) * int(m[2]) * 3:
        raise ValueError("not all of it is there yet")
    w, h, at = int(m[1]), int(m[2]), m.end()
    scale = 3 if h >= 2000 else 2 if h >= 900 else 1
    size = 8 * scale
    lines, colours, under, known = [], [], [], {}
    for r in range(min(h // size, 144)):
        strips = [data[at + 3 * (r * size + y * scale) * w:][:3 * w] for y in range(8)]
        line, cs = "", []
        for c in range(min(w // size, 256)):
            cell = b"".join(s[3 * c * size:3 * (c + 1) * size] for s in strips)
            if cell not in known:
                known[cell] = letter([[cell[(o := 3 * (y * size + x * scale)):o + 3] for x in range(8)] for y in range(8)])
            ch, pair, ul = known[cell]
            if ul: under.append((r, c))
            line += ch or "\ufffd"
            cs.append(pair)
        lines.append(line.rstrip())
        colours.append(cs)
    return lines, colours, under
