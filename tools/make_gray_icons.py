#!/usr/bin/env python3
"""Draws InkDeck's greyscale home-screen icons (Metalio) and writes them as
4-bit C arrays: lib/Book32_Apps/GrayIcons.h. Also writes a preview PNG.

Shapes are drawn on a 160-unit grid, rendered at SIZE px with 4x4
supersampling (smooth edges), then stored as 16 grey levels (0 black,
15 white), two pixels per byte, high nibble first.

    python3 tools/make_gray_icons.py [preview.png]
"""
import math
import os
import struct
import sys
import zlib

SIZE = 240           # the largest the menu draws them (Ui::s(160) at 150 %)
GRID = 160.0
SS = 4               # supersamples per axis
K = SIZE / GRID

TILE = 228           # the soft tile behind each motif
INK = 38             # outlines and main shapes
MID = 128            # fills
LIGHT = 182          # details
PAPER = 250

# --- Shapes: predicates on the 160 grid, with a bounding box -----------------

class Shape:
    def __init__(self, test, box):
        self.test, self.box = test, box

    def __sub__(self, other):
        return Shape(lambda x, y: self.test(x, y) and not other.test(x, y), self.box)

    def __or__(self, other):
        b = (min(self.box[0], other.box[0]), min(self.box[1], other.box[1]),
             max(self.box[2], other.box[2]), max(self.box[3], other.box[3]))
        return Shape(lambda x, y: self.test(x, y) or other.test(x, y), b)


def rrect(x0, y0, x1, y1, r=0):
    def t(x, y):
        if x < x0 or x > x1 or y < y0 or y > y1:
            return False
        cx = min(max(x, x0 + r), x1 - r)
        cy = min(max(y, y0 + r), y1 - r)
        return (x - cx) ** 2 + (y - cy) ** 2 <= r * r
    return Shape(t, (x0, y0, x1, y1))


def circle(cx, cy, r):
    return Shape(lambda x, y: (x - cx) ** 2 + (y - cy) ** 2 <= r * r, (cx - r, cy - r, cx + r, cy + r))


def capsule(x0, y0, x1, y1, w):
    dx, dy = x1 - x0, y1 - y0
    l2 = dx * dx + dy * dy or 1e-9
    h = w / 2

    def t(x, y):
        u = max(0.0, min(1.0, ((x - x0) * dx + (y - y0) * dy) / l2))
        px, py = x0 + u * dx - x, y0 + u * dy - y
        return px * px + py * py <= h * h
    return Shape(t, (min(x0, x1) - h, min(y0, y1) - h, max(x0, x1) + h, max(y0, y1) + h))


def polyline(points, w):
    s = capsule(*points[0], *points[1], w)
    for a, b in zip(points[1:], points[2:]):
        s = s | capsule(*a, *b, w)
    return s


def polygon(points):
    xs = [p[0] for p in points]
    ys = [p[1] for p in points]

    def t(x, y):
        inside = False
        j = len(points) - 1
        for i in range(len(points)):
            xi, yi = points[i]
            xj, yj = points[j]
            if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
                inside = not inside
            j = i
        return inside
    return Shape(t, (min(xs), min(ys), max(xs), max(ys)))


def ring(cx, cy, r_out, r_in, a0=None, a1=None):
    """A ring, or the part of it from angle a0 to a1 (degrees, 0 = right,
    90 = down)."""
    def t(x, y):
        d = (x - cx) ** 2 + (y - cy) ** 2
        if d > r_out * r_out or d < r_in * r_in:
            return False
        if a0 is None:
            return True
        a = math.degrees(math.atan2(y - cy, x - cx)) % 360
        return (a0 <= a <= a1) if a0 <= a1 else (a >= a0 or a <= a1)
    return Shape(t, (cx - r_out, cy - r_out, cx + r_out, cy + r_out))


def rotated_rect(cx, cy, w, h, deg):
    c, s = math.cos(math.radians(deg)), math.sin(math.radians(deg))
    pts = []
    for px, py in ((-w / 2, -h / 2), (w / 2, -h / 2), (w / 2, h / 2), (-w / 2, h / 2)):
        pts.append((cx + px * c - py * s, cy + px * s + py * c))
    return polygon(pts)


# --- Rendering ------------------------------------------------------------------

def render(layers):
    img = [[255.0] * SIZE for _ in range(SIZE)]
    offs = [(i + 0.5) / SS for i in range(SS)]
    for shape, value in layers:
        x0, y0, x1, y1 = shape.box
        px0, py0 = max(0, int(x0 * K) - 1), max(0, int(y0 * K) - 1)
        px1, py1 = min(SIZE, int(math.ceil(x1 * K)) + 1), min(SIZE, int(math.ceil(y1 * K)) + 1)
        test = shape.test
        for py in range(py0, py1):
            row = img[py]
            for px in range(px0, px1):
                hits = 0
                for oy in offs:
                    gy = (py + oy) / K
                    for ox in offs:
                        if test((px + ox) / K, gy):
                            hits += 1
                if hits:
                    a = hits / (SS * SS)
                    row[px] = row[px] * (1 - a) + value * a
    return img


def tile():
    return (rrect(6, 6, 154, 154, 30), TILE)


# --- The icons ------------------------------------------------------------------

def ereader():
    # An open book, centred: pages with curved tops (they dip towards the
    # spine) on a dark cover that shows round their edges.
    def page(x_out, x_in):
        pts = []
        for i in range(21):
            t = i / 20
            x = x_out + (x_in - x_out) * t
            pts.append((x, 40 + 10 * math.sin(t * math.pi / 2) ** 2))
        pts += [(x_in, 118), (x_out, 110)]
        return polygon(pts)
    # The cover frames the pages on every side, so white pages never meet the
    # light tile without an edge (they looked cut off at the top).
    cover = polygon([(18, 33), (80, 45), (142, 33), (142, 122), (80, 132), (18, 122)])
    layers = [tile(), (cover, INK), (page(26, 77), PAPER), (page(134, 83), PAPER)]
    for i in range(5):
        y = 62 + i * 10
        layers.append((capsule(35, y, 69, y + 3, 4.5), LIGHT if i % 2 else MID))
        layers.append((capsule(91, y + 3, 125, y, 4.5), MID if i % 2 else LIGHT))
    layers.append((capsule(80, 52, 80, 122, 4), INK))
    return layers


def audiobooks():
    band = ring(80, 86, 50, 40, 180, 360)
    layers = [tile(), (band, INK)]
    for x0 in (24, 112):
        layers.append((rrect(x0, 78, x0 + 24, 128, 11), INK))
        layers.append((rrect(x0 + 6, 86, x0 + 18, 120, 6), MID))
    layers.append((circle(80, 104, 20), MID))
    layers.append((polygon([(73, 93), (73, 115), (92, 104)]), PAPER))
    return layers


def music():
    beam = polygon([(62, 40), (122, 28), (122, 46), (62, 58)])
    return [tile(), (rrect(58, 40, 68, 116, 3), INK), (rrect(112, 30, 122, 106, 3), INK), (beam, INK),
            (circle(52, 116, 16), INK), (circle(106, 106, 16), INK),
            (circle(47, 111, 5), MID), (circle(101, 101, 5), MID)]


def todo():
    layers = [tile(), (rrect(36, 26, 124, 140, 12), MID), (rrect(45, 40, 115, 130, 5), PAPER),
              (rrect(60, 18, 100, 40, 8), INK), (rrect(72, 24, 88, 32, 4), MID)]
    for i, y in enumerate((60, 84, 108)):
        layers.append((rrect(52, y - 8, 68, y + 8, 3) - rrect(55.5, y - 4.5, 64.5, y + 4.5, 1), INK))
        if i < 2:
            layers.append((polyline([(54, y - 1), (60, y + 6), (72, y - 10)], 5), INK))
        layers.append((capsule(78, y, 106, y, 6), LIGHT if i == 2 else MID))
    return layers


def klipper():
    # A 3D printer: frame, gantry, print head, a part on the bed.
    return [tile(), (rrect(24, 26, 136, 38, 5), INK), (rrect(26, 26, 38, 132, 4), INK),
            (rrect(122, 26, 134, 132, 4), INK), (rrect(18, 126, 142, 138, 5), INK),
            (rrect(36, 58, 124, 65, 3), MID),
            (rrect(66, 48, 94, 76, 5), INK), (polygon([(73, 76), (87, 76), (80, 88)]), INK),
            (rrect(42, 114, 118, 121, 2), MID),
            (rrect(64, 92, 96, 114, 3), LIGHT), (capsule(66, 99, 94, 99, 2.5), MID),
            (capsule(66, 106, 94, 106, 2.5), MID)]


def settings():
    gear = circle(80, 80, 42)
    for i in range(8):
        gear = gear | rotated_rect(80 + 46 * math.cos(math.radians(i * 45)),
                                   80 + 46 * math.sin(math.radians(i * 45)), 20, 22, i * 45)
    gear = gear - circle(80, 80, 20)
    return [tile(), (gear, INK), (ring(80, 80, 32, 24), MID)]


def usb_drive():
    def bar(x0, y0, x1, y1):
        return capsule(x0, y0, x1, y1, 11)
    trident = (polygon([(80, 14), (61, 42), (99, 42)]) | rrect(74.5, 38, 85.5, 126, 3)
               | bar(45, 66, 45, 86) | bar(45, 86, 80, 108) | circle(45, 60, 12)
               | bar(115, 58, 115, 74) | bar(115, 74, 80, 96) | rrect(103, 40, 127, 62, 3))
    return [tile(), (circle(80, 128, 20), MID), (trident, INK), (circle(80, 128, 11), INK)]


def inkade():
    body = (rrect(22, 52, 138, 108, 26) | circle(44, 108, 22) | circle(116, 108, 22))
    layers = [tile(), (body, INK),
              (rrect(37, 75, 63, 87, 3), PAPER), (rrect(44, 68, 56, 94, 3), PAPER),
              (circle(110, 70, 8), MID), (circle(124, 84, 8), PAPER), (circle(96, 84, 8), PAPER),
              (circle(110, 98, 8), MID), (rrect(70, 66, 90, 72, 3), MID)]
    return layers


def update():
    arrow = rrect(73, 26, 87, 86, 4) | polygon([(54, 78), (106, 78), (80, 108)])
    tray = polyline([(34, 96), (34, 128), (126, 128), (126, 96)], 12)
    return [tile(), (tray, INK), (arrow, MID)]


def takefive():
    # A word game's board: five tiles across, four rows; the top rows
    # scored (solid: right spot, grey: in the word), the last ones empty.
    layers = [tile()]
    marks = ["IMPPI", "PIMIP", "IIIII", "     "]
    for r, row in enumerate(marks):
        for c, m in enumerate(row):
            x0, y0 = 26 + c * 22, 37 + r * 22
            box = rrect(x0, y0, x0 + 18, y0 + 18, 3)
            if m == "I":
                layers.append((box, INK))
            elif m == "M":
                layers.append((box, MID))
            else:
                layers.append((box, PAPER))
                layers.append((box - rrect(x0 + 3, y0 + 3, x0 + 15, y0 + 15, 2), INK if m == "P" else MID))
    return layers


ICONS = [
    ("eReader", "ereader", ereader),
    ("Audiobooks", "audiobooks", audiobooks),
    ("Music", "music", music),
    ("Todo", "todo", todo),
    ("Klipper", "klipper", klipper),
    ("Settings", "settings", settings),
    ("USB drive", "usb_drive", usb_drive),
    ("Inkade", "inkade", inkade),
    ("Update", "update", update),
    ("TakeFive", "takefive", takefive),
]


# --- Output -----------------------------------------------------------------------

def levels(img):
    return [[max(0, min(15, int(round(v * 15 / 255)))) for v in row] for row in img]


def write_png(path, width, height, rows):
    raw = b"".join(b"\0" + bytes(r) for r in rows)

    def chunk(kind, data):
        c = struct.pack(">I", len(data)) + kind + data
        return c + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(chunk(b"IEND", b""))


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.join(root, "lib", "Book32_Apps", "GrayIcons.h")
    preview = sys.argv[1] if len(sys.argv) > 1 else None
    rendered = []
    for name, ident, fn in ICONS:
        rendered.append((name, ident, levels(render(fn()))))
        print("drew", name)

    lines = [
        "#pragma once",
        "// Generated by tools/make_gray_icons.py: do not edit by hand.",
        f"// Home-screen icons, {SIZE} x {SIZE}, 16 grey levels (0 black .. 15 white),",
        "// two pixels per byte, high nibble first.",
        "#include <Arduino.h>",
        "",
        "namespace GrayIcons {",
        f"constexpr int SIZE = {SIZE};",
        "struct Icon { const char* app; const uint8_t* data; };",
    ]
    for name, ident, lv in rendered:
        packed = []
        for row in lv:
            for i in range(0, SIZE, 2):
                packed.append((row[i] << 4) | row[i + 1])
        lines.append(f"const uint8_t {ident}[] PROGMEM = {{")
        for i in range(0, len(packed), 24):
            lines.append("    " + ",".join(f"0x{b:02x}" for b in packed[i:i + 24]) + ",")
        lines.append("};")
    lines.append("const Icon ICONS[] = {")
    for name, ident, _ in rendered:
        lines.append(f'    {{"{name}", {ident}}},')
    lines.append("};")
    lines.append("// The icon for an app's name (the update tile is \"Update\"), or nullptr.")
    lines.append("inline const uint8_t* find(const char* app) {")
    lines.append("    for (const Icon& icon : ICONS)")
    lines.append("        if (!strcmp(icon.app, app)) return icon.data;")
    lines.append("    return nullptr;")
    lines.append("}")
    lines.append("}  // namespace GrayIcons")
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote", out)

    if preview:
        cols, gap = 3, 30
        rows_n = (len(rendered) + cols - 1) // cols
        w, h = cols * SIZE + (cols + 1) * gap, rows_n * SIZE + (rows_n + 1) * gap
        canvas = [[255] * w for _ in range(h)]
        for i, (_, _, lv) in enumerate(rendered):
            ox = gap + (i % cols) * (SIZE + gap)
            oy = gap + (i // cols) * (SIZE + gap)
            for y in range(SIZE):
                for x in range(SIZE):
                    canvas[oy + y][ox + x] = lv[y][x] * 17
        write_png(preview, w, h, canvas)
        print("wrote", preview)


if __name__ == "__main__":
    main()
